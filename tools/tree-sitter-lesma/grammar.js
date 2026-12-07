/**
 * Tree-sitter grammar for Lesma (`.les`), used for highlighting, indentation, folding and outlines
 * in editors that use tree-sitter (Zed, Neovim, Helix, Emacs). It follows the compiler's parser
 * (src/liblesma/Frontend/Parser.cpp): `scripts/test_tree_sitter.sh` parses every test program and
 * the standard library with it and fails on any error.
 *
 * A newline ends a statement unless the next line continues it (it starts with an infix operator,
 * `.`, `as`, `is`, `and`, `or`, `else`, `impl` or `{`), and newlines inside brackets are
 * whitespace; src/scanner.c decides, as the compiler's lexer and parser do.
 */

/// <reference types="tree-sitter-cli/dsl" />
// @ts-check

// Loosest first, as in src/liblesma/Common/OperatorPrecedence.h.
const PREC = {
  lambda: 1, // a lambda with an expression body, and `match`: as far right as they can
  or: 2,
  and: 3,
  not: 4,
  comparison: 5,
  coalesce: 6,
  bitwise_or: 7,
  bitwise_xor: 8,
  bitwise_and: 9,
  shift: 10,
  additive: 11,
  multiplicative: 12,
  power: 13,
  cast: 14,
  prefix: 15,
  postfix: 16,
  // Types: `T?` binds tighter than `*T` (a pointer to an optional), which binds tighter than
  // `T | U`; `x as A | B` casts to the union, as the parser does.
  union_type: 17,
  pointer_type: 18,
  optional_type: 19,
};

const ASSIGNMENT_OPERATORS = ['=', '+=', '-=', '*=', '/=', '%=', '**=', '&=', '|=', '^=', '<<=',
  '>>=', '??='];

const PRIMITIVE_TYPES = ['int', 'int8', 'int16', 'int32', 'int64', 'uint', 'uint8', 'uint16',
  'uint32', 'uint64', 'float', 'float32', 'float64', 'bool', 'void', 'any', 'cstr'];

// `func operator + (...)`: the operators a class may define.
const OVERLOADABLE_OPERATORS = ['+', '-', '*', '/', '%', '**', '==', '!=', '<', '<=', '>', '>=',
  '&', '|', '^', '<<', '>>', '~', '!'];

/**
 * @param {RuleOrLiteral} rule
 * @returns {SeqRule}
 */
function commaSep1(rule) {
  return seq(rule, repeat(seq(',', rule)));
}

/**
 * One or more \p rule separated by commas, with an optional trailing comma (lists, calls, ...).
 * @param {RuleOrLiteral} rule
 * @returns {ChoiceRule}
 */
function commaSepTrailing(rule) {
  return optional(seq(commaSep1(rule), optional(',')));
}

module.exports = grammar({
  name: 'lesma',

  externals: $ => [
    $._terminator,
    // Never valid: tree-sitter marks every token valid during error recovery, which the scanner
    // tells by this one.
    $._error_sentinel,
  ],

  extras: $ => [
    /\s/,
    $.line_comment,
    $.block_comment,
    // `\` at the end of a line continues the statement on the next one.
    $.line_continuation,
  ],

  word: $ => $.identifier,

  supertypes: $ => [
    $._statement,
    $._expression,
    $._type,
  ],

  conflicts: $ => [
    // `f < a > (b)`: a comparison, or a call with type arguments, which the compiler picks when
    // they parse as types; `Box<int>.of(5)` calls through a generic type.
    [$._expression, $._generic_callee, $._generic_type_expression],
  ],

  rules: {
    source_file: $ => seq(
      repeat(choice(seq($._statement, $._terminator), $._terminator)),
      optional($._statement),
    ),

    // Statements

    _statement: $ => choice(
      $.import_statement,
      $.export_statement,
      $._declaration,
      $.if_statement,
      $.while_statement,
      $.for_statement,
      $.return_statement,
      $.break_statement,
      $.continue_statement,
      $.defer_statement,
      $.assignment,
      $.expression_statement,
    ),

    _declaration: $ => choice(
      $.function_declaration,
      $.class_declaration,
      $.trait_declaration,
      $.enum_declaration,
      $.type_alias,
      $.variable_declaration,
    ),

    // `import json`, `import "shapes.les" as shapes`, `from math import sqrt, pi as PI`.
    import_statement: $ => choice(
      seq(
        'import',
        field('module', $._module_path),
        optional(seq('as', field('alias', $.identifier))),
      ),
      seq(
        'from',
        field('module', $._module_path),
        'import',
        choice($.wildcard_import, commaSep1($.imported_name)),
      ),
    ),

    _module_path: $ => choice($.identifier, $.string),

    wildcard_import: _ => '*',

    imported_name: $ => seq(
      field('name', $.identifier),
      optional(seq('as', field('alias', $.identifier))),
    ),

    export_statement: $ => seq('export', $._declaration),

    // `let x = 1`, `var a, b: int`, `let (q, r) = ...` is written `let q, r = ...`.
    variable_declaration: $ => seq(
      field('kind', choice('let', 'var')),
      commaSep1(field('name', $.identifier)),
      optional(seq(':', field('type', $._type))),
      optional(seq('=', field('value', $._expression))),
    ),

    function_declaration: $ => seq(
      optional($.modifiers),
      optional('async'),
      'func',
      optional($.extern_clause),
      field('name', choice($.identifier, $.operator_name)),
      optional(field('type_parameters', $.type_parameters)),
      field('parameters', $.parameters),
      optional(seq('->', field('return_type', $._type))),
      // Extern functions and trait requirements have none.
      optional(field('body', $.block)),
    ),

    // `private`, `static`, `overload` on class members (`static` also in traits and enums).
    modifiers: _ => repeat1(choice('private', 'static', 'overload')),

    // `func extern "curl" curl_easy_init()`: a C function, and the library that defines it.
    extern_clause: $ => seq('extern', optional(field('library', $.string))),

    operator_name: _ => seq(
      'operator',
      choice(...OVERLOADABLE_OPERATORS, seq('[', ']', optional('='))),
    ),

    parameters: $ => seq('(', commaSepTrailing(choice($.parameter, $.variadic_parameter)), ')'),

    parameter: $ => seq(
      field('name', $.identifier),
      optional(seq(':', field('type', $._type))),
      optional(seq('=', field('default', $._expression))),
    ),

    variadic_parameter: _ => '...',

    type_parameters: $ => seq('<', commaSepTrailing($.type_parameter), '>'),

    // `T`, `T: Display`, `T: Iterable<int> & Display`.
    type_parameter: $ => seq(
      field('name', $.identifier),
      optional(seq(':', $.trait_bound, repeat(seq('&', $.trait_bound)))),
    ),

    trait_bound: $ => seq($._type_name, optional($.type_arguments)),

    class_declaration: $ => seq(
      'class',
      field('name', $.identifier),
      optional(field('type_parameters', $.type_parameters)),
      optional(seq(':', field('superclass', $._type))),
      optional($.impl_clause),
      field('body', $.class_body),
    ),

    impl_clause: $ => seq('impl', commaSep1($.trait_bound)),

    class_body: $ => seq(
      '{',
      repeat(choice(seq($._class_member, $._terminator), $._terminator)),
      optional($._class_member),
      '}',
    ),

    _class_member: $ => choice($.field_declaration, $.function_declaration),

    field_declaration: $ => seq(optional($.modifiers), $.variable_declaration),

    trait_declaration: $ => seq(
      'trait',
      field('name', $.identifier),
      optional(field('type_parameters', $.type_parameters)),
      field('body', $.trait_body),
    ),

    trait_body: $ => seq(
      '{',
      repeat(choice(seq($.function_declaration, $._terminator), $._terminator)),
      optional($.function_declaration),
      '}',
    ),

    enum_declaration: $ => seq(
      'enum',
      field('name', $.identifier),
      optional(field('type_parameters', $.type_parameters)),
      field('body', $.enum_body),
    ),

    enum_body: $ => seq(
      '{',
      repeat(choice(seq($._enum_member, $._terminator), $._terminator)),
      optional($._enum_member),
      '}',
    ),

    _enum_member: $ => choice($.enum_variant, $.function_declaration),

    // `Circle(float)`, `Empty`.
    enum_variant: $ => seq(
      field('name', $.identifier),
      optional(seq('(', commaSepTrailing($._type), ')')),
    ),

    type_alias: $ => seq('type', field('name', $.identifier), '=', field('type', $._type)),

    if_statement: $ => seq(
      'if',
      field('condition', $._expression),
      field('consequence', $.block),
      repeat($.else_if_clause),
      optional($.else_clause),
    ),

    else_if_clause: $ => seq('else', 'if', field('condition', $._expression),
      field('consequence', $.block)),

    else_clause: $ => seq('else', field('body', $.block)),

    while_statement: $ => seq('while', field('condition', $._expression), field('body', $.block)),

    // `for x in xs`, `for key, value in pairs`.
    for_statement: $ => seq(
      'for',
      commaSep1(field('name', $.identifier)),
      'in',
      field('iterable', $._expression),
      field('body', $.block),
    ),

    return_statement: $ => seq('return', optional(field('value', $._expression))),

    break_statement: _ => 'break',

    continue_statement: _ => 'continue',

    defer_statement: $ => seq('defer', $._statement),

    // `x = 1`, `self.n += 1`, `*p = v`, `a, b = b, a`.
    assignment: $ => seq(
      commaSep1(field('left', $._expression)),
      field('operator', choice(...ASSIGNMENT_OPERATORS)),
      commaSep1(field('right', $._expression)),
    ),

    expression_statement: $ => $._expression,

    block: $ => seq(
      '{',
      repeat(choice(seq($._statement, $._terminator), $._terminator)),
      optional($._statement),
      '}',
    ),

    // Expressions

    _expression: $ => choice(
      $.identifier,
      $.integer,
      $.float,
      $.string,
      $.true,
      $.false,
      $.null,
      $.super,
      $.list,
      $.dictionary,
      $.tuple,
      $.parenthesized_expression,
      $.call_expression,
      $.member_expression,
      $.subscript_expression,
      $.unary_expression,
      $.binary_expression,
      $.cast_expression,
      $.is_expression,
      $.lambda_expression,
      $.match_expression,
      // `Box<int>.of(5)`: a static call through a generic type.
      alias($._generic_type_expression, $.generic_type),
    ),

    // `Pair<int>`, `m.Pair<int>` (a module's generic type).
    _generic_type_expression: $ => prec.dynamic(1, seq(
      choice(alias($.identifier, $.type_identifier), $.member_expression),
      field('type_arguments', $.type_arguments),
    )),

    call_expression: $ => choice(
      prec(PREC.postfix, seq(field('function', $._expression), field('arguments', $.arguments))),
      // `dict<str, int>()`, `xs.map<str>(f)`: type arguments only follow a name, as in the
      // compiler, which reads them as such when a `(` follows the `>`.
      // Above `_generic_type_expression`'s, which the comparison reading of `f<A<B>>(x)` has too.
      prec.dynamic(2, seq(
        field('function', $._generic_callee),
        field('type_arguments', $.type_arguments),
        field('arguments', $.arguments),
      )),
    ),

    _generic_callee: $ => choice($.identifier, $.member_expression),

    arguments: $ => seq('(', commaSepTrailing($._expression), ')'),

    member_expression: $ => prec(PREC.postfix, seq(
      field('object', $._expression),
      '.',
      field('property', $.identifier),
    )),

    subscript_expression: $ => prec(PREC.postfix, seq(
      field('object', $._expression),
      '[',
      field('index', $._expression),
      ']',
    )),

    unary_expression: $ => choice(
      prec(PREC.prefix, seq(
        field('operator', choice('-', '*', '**', '&', '!', '~', 'await')),
        field('operand', $._expression),
      )),
      prec(PREC.not, seq(field('operator', 'not'), field('operand', $._expression))),
    ),

    binary_expression: $ => {
      /** @type {[number, RuleOrLiteral][]} */
      const leftAssociative = [
        [PREC.or, 'or'],
        [PREC.and, 'and'],
        [PREC.comparison, choice('==', '!=', '<', '<=', '>', '>=')],
        [PREC.bitwise_or, '|'],
        [PREC.bitwise_xor, '^'],
        [PREC.bitwise_and, '&'],
        [PREC.shift, choice('<<', '>>')],
        [PREC.additive, choice('+', '-')],
        [PREC.multiplicative, choice('*', '/', '%')],
        [PREC.power, '**'],
      ];
      return choice(
        ...leftAssociative.map(([precedence, operator]) => prec.left(precedence, seq(
          field('left', $._expression),
          field('operator', operator),
          field('right', $._expression),
        ))),
        prec.right(PREC.coalesce, seq(
          field('left', $._expression),
          field('operator', '??'),
          field('right', $._expression),
        )),
      );
    },

    cast_expression: $ => prec.left(PREC.cast, seq(
      field('value', $._expression),
      'as',
      field('type', $._type),
    )),

    // `x is str`, `x is not null`.
    is_expression: $ => prec.left(PREC.comparison, seq(
      field('value', $._expression),
      'is',
      optional('not'),
      field('type', $._type),
    )),

    // `func(x: int) => x * 2`, `func<T>(x: T) -> T { return x }`.
    lambda_expression: $ => prec.right(PREC.lambda, seq(
      'func',
      optional(field('type_parameters', $.type_parameters)),
      field('parameters', $.parameters),
      optional(seq('->', field('return_type', $._type))),
      choice(seq('=>', field('body', $._expression)), field('body', $.block)),
    )),

    // Arms are separated by commas or newlines: as in the compiler, `(` or `[` starting a line
    // starts the next arm's pattern, not a call or subscript of the arm before.
    match_expression: $ => seq(
      'match',
      field('value', $._expression),
      '{',
      repeat(choice(seq($.match_arm, choice(',', $._terminator)), $._terminator)),
      optional($.match_arm),
      '}',
    ),

    match_arm: $ => seq(
      field('pattern', $._pattern),
      '=>',
      field('body', choice($._expression, $.block)),
    ),

    // An identifier starts an enum variant pattern (`Some(x)`, `Shape.Circle(r)`, `_`); anything
    // else is a value compared with `==`.
    _pattern: $ => choice($.else_pattern, $.variant_pattern, $._value_pattern),

    else_pattern: _ => 'else',

    variant_pattern: $ => seq(
      optional(seq(field('enum', $.identifier), '.')),
      field('variant', $.identifier),
      optional(seq('(', commaSepTrailing(field('binding', $.identifier)), ')')),
    ),

    _value_pattern: $ => choice(
      $.integer,
      $.float,
      $.string,
      $.true,
      $.false,
      $.null,
      $.unary_expression,
      $.tuple,
      $.parenthesized_expression,
      $.list,
      $.dictionary,
    ),

    parenthesized_expression: $ => seq('(', $._expression, ')'),

    tuple: $ => seq('(', $._expression, ',', commaSepTrailing($._expression), ')'),

    list: $ => seq('[', commaSepTrailing($._expression), ']'),

    // An empty `{}` after a match arm's `=>` is a dictionary, as in the compiler.
    dictionary: $ => prec(1, seq('{', commaSepTrailing($.pair), '}')),

    pair: $ => seq(field('key', $._expression), ':', field('value', $._expression)),

    string: $ => seq(
      '"',
      repeat(choice($.string_content, $.escape_sequence, $.interpolation)),
      token.immediate('"'),
    ),

    // A lone `$` is text; `${` (longer, and of the same precedence) starts an interpolation.
    string_content: _ => choice(token.immediate(prec(1, /[^"\\$]+/)), token.immediate('$')),

    escape_sequence: _ => token.immediate(seq('\\', /[nrtb0"e'\\$]/)),

    interpolation: $ => seq(token.immediate('${'), field('value', $._expression), '}'),

    // `1_000`, `0xFF`, `0b1010`, `0o17`.
    integer: _ => token(choice(
      /[0-9][0-9_]*/,
      /0[xX][0-9a-fA-F_]+/,
      /0[bB][01_]+/,
      /0[oO][0-7_]+/,
    )),

    // `1.5`, `2e10`, `2.5E-3`.
    float: _ => token(choice(
      /[0-9][0-9_]*\.[0-9][0-9_]*([eE][+-]?[0-9][0-9_]*)?/,
      /[0-9][0-9_]*[eE][+-]?[0-9][0-9_]*/,
    )),

    true: _ => 'true',
    false: _ => 'false',
    null: _ => 'null',
    super: _ => 'super',

    identifier: _ => /[A-Za-z_][A-Za-z0-9_]*/,

    // Types

    _type: $ => choice(
      $.primitive_type,
      $._type_name,
      $.generic_type,
      $.function_type,
      $.tuple_type,
      $.parenthesized_type,
      $.pointer_type,
      $.optional_type,
      $.union_type,
      $.null,
    ),

    primitive_type: _ => choice(...PRIMITIVE_TYPES),

    _type_name: $ => choice(alias($.identifier, $.type_identifier), $.qualified_type),

    // `shapes.Circle`: a type exported by an imported module.
    // The parser reads `.Name` after a type name as part of it: `x as m.T` is a cast to `m.T`.
    qualified_type: $ => prec.right(1, seq(
      field('module', $.identifier),
      repeat1(seq('.', alias($.identifier, $.type_identifier))),
    )),

    generic_type: $ => prec(PREC.postfix, seq($._type_name, field('type_arguments',
      $.type_arguments))),

    type_arguments: $ => seq('<', commaSepTrailing($._type), '>'),

    // `func(int, str) -> bool`; without `->` it returns nothing.
    function_type: $ => prec.right(seq(
      'func',
      '(',
      commaSepTrailing($._type),
      ')',
      optional(seq('->', field('return_type', $._type))),
    )),

    tuple_type: $ => seq('(', $._type, ',', commaSepTrailing($._type), ')'),

    parenthesized_type: $ => seq('(', $._type, ')'),

    pointer_type: $ => prec(PREC.pointer_type, seq(choice('*', '**'), $._type)),

    optional_type: $ => prec(PREC.optional_type, seq($._type, '?')),

    union_type: $ => prec.left(PREC.union_type, seq($._type, '|', $._type)),

    // Comments

    line_comment: _ => token(seq('//', /[^\n]*/)),

    block_comment: _ => token(seq('/*', /[^*]*\*+([^/*][^*]*\*+)*/, '/')),

    line_continuation: _ => token(seq('\\', /[ \t]*/, /\r?\n/)),
  },
});
