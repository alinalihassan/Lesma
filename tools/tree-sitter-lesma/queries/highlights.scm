; Highlights for Lesma. When several patterns capture the same node the last one wins, so general
; patterns come first and more specific ones after them.

; Identifiers

(identifier) @variable

((identifier) @variable.builtin
  (#eq? @variable.builtin "self"))

; A capitalized name is usually a class, enum or trait (`Box(1)`, `Shape.Circle`).
((identifier) @type
  (#match? @type "^[A-Z]"))

; An all-caps name is a constant (`MAX_SIZE`).
((identifier) @constant
  (#match? @constant "^[A-Z][A-Z0-9_]+$"))

(type_identifier) @type

(primitive_type) @type.builtin

(type_parameter
  name: (identifier) @type.parameter)

(qualified_type
  module: (identifier) @module)

(parameter
  name: (identifier) @variable.parameter)

(member_expression
  property: (identifier) @property)

; Declarations

(class_declaration
  name: (identifier) @type.definition)

(trait_declaration
  name: (identifier) @type.definition)

(enum_declaration
  name: (identifier) @type.definition)

(type_alias
  name: (identifier) @type.definition)

(enum_variant
  name: (identifier) @constant)

(variant_pattern
  enum: (identifier) @type)

(variant_pattern
  variant: (identifier) @constant)

(variant_pattern
  binding: (identifier) @variable)

(function_declaration
  name: (identifier) @function)

(class_body
  (function_declaration
    name: (identifier) @function.method))

(enum_body
  (function_declaration
    name: (identifier) @function.method))

(trait_body
  (function_declaration
    name: (identifier) @function.method))

((function_declaration
  name: (identifier) @constructor)
  (#any-of? @constructor "new" "deinit"))

(operator_name) @function.method

; Calls

(call_expression
  function: (identifier) @function.call)

(call_expression
  function: (member_expression
    property: (identifier) @function.method.call))

; `Box(1)`, `Shape.Circle(2.0)`: constructing a class or an enum variant.
((call_expression
  function: (identifier) @constructor)
  (#match? @constructor "^[A-Z]"))

((call_expression
  function: (member_expression
    property: (identifier) @constructor))
  (#match? @constructor "^[A-Z]"))

; Modules

(import_statement
  module: (identifier) @module)

(import_statement
  alias: (identifier) @module)

(imported_name
  alias: (identifier) @variable)

; Literals

(string) @string

(escape_sequence) @string.escape

(extern_clause
  library: (string) @string.special)

(integer) @number

(float) @number.float

[
  (true)
  (false)
] @boolean

(null) @constant.builtin

(super) @variable.builtin

(wildcard_import) @character.special

; Comments

[
  (line_comment)
  (block_comment)
] @comment

((block_comment) @comment.documentation
  (#match? @comment.documentation "^/[*][*][^*/]"))

; Keywords

[
  "class"
  "enum"
  "trait"
  "type"
  "impl"
] @keyword.type

[
  "let"
  "var"
] @keyword

"func" @keyword.function

[
  "private"
  "static"
  "overload"
  "export"
  "extern"
] @keyword.modifier

[
  "if"
  "else"
  "match"
] @keyword.conditional

(else_pattern) @keyword.conditional

[
  "while"
  "for"
  (break_statement)
  (continue_statement)
] @keyword.repeat

(for_statement
  "in" @keyword.repeat)

[
  "return"
  "defer"
] @keyword.return

[
  "import"
  "from"
] @keyword.import

(import_statement
  "as" @keyword.import)

(imported_name
  "as" @keyword.import)

[
  "async"
  "await"
] @keyword.coroutine

[
  "and"
  "or"
  "not"
  "is"
] @keyword.operator

(cast_expression
  "as" @keyword.operator)

"operator" @keyword.function

; Operators and punctuation

[
  "="
  "+="
  "-="
  "*="
  "/="
  "%="
  "**="
  "&="
  "|="
  "^="
  "<<="
  ">>="
  "??="
  "=="
  "!="
  "<"
  "<="
  ">"
  ">="
  "+"
  "-"
  "*"
  "**"
  "/"
  "%"
  "&"
  "|"
  "^"
  "~"
  "!"
  "<<"
  ">>"
  "??"
  "->"
  "=>"
  "?"
] @operator

(variadic_parameter) @operator

[
  "("
  ")"
  "["
  "]"
  "{"
  "}"
] @punctuation.bracket

(type_arguments
  [
    "<"
    ">"
  ] @punctuation.bracket)

(type_parameters
  [
    "<"
    ">"
  ] @punctuation.bracket)

[
  ","
  "."
  ":"
] @punctuation.delimiter

(line_continuation) @punctuation.special

(interpolation
  "${" @punctuation.special
  "}" @punctuation.special)
