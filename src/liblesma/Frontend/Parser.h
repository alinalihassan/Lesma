#pragma once

#include <algorithm>
#include <iterator>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <llvm/Support/SourceMgr.h>

#include <sysexits.h>

#include "liblesma/AST/AST.h"
#include "liblesma/Common/LesmaError.h"
#include "liblesma/Common/OperatorPrecedence.h"
#include "liblesma/Driver/AnalysisDiagnostic.h"
#include "liblesma/Token/Token.h"
#include "liblesma/Token/TokenType.h"

namespace lesma {
[[nodiscard]] inline auto isCommentToken(TokenType type) -> bool {
  return type == TokenType::LINE_COMMENT || type == TokenType::BLOCK_COMMENT;
}

class ParserError : public LesmaErrorWithExitCode<EX_DATAERR> {
public:
  using LesmaErrorWithExitCode<EX_DATAERR>::LesmaErrorWithExitCode;
};

class Parser {
  [[nodiscard]] static auto lineOf(llvm::SourceMgr* srcMgr, llvm::SMLoc loc) -> unsigned;

  [[nodiscard]] static auto lineOf(llvm::SourceMgr* srcMgr, llvm::SMRange span, bool useEnd = false)
      -> unsigned;

  struct LeadingTriviaBlock;

  class TriviaAttacher;

public:
  explicit Parser(const std::vector<Token>& flatTokens, bool commentsAlreadySkipped,
                  std::vector<AnalysisDiagnostic>* diagnosticSink = nullptr,
                  std::shared_ptr<llvm::SourceMgr> diagnosticSpanSrcMgr = nullptr,
                  unsigned diagnosticSpanBufferId = 0, std::string diagnosticSpanDisplayPath = {})
      : diagnosticsOut(diagnosticSink), diagnosticSpanSrcMgr(std::move(diagnosticSpanSrcMgr)),
        diagnosticSpanBufferId(diagnosticSpanBufferId),
        diagnosticSpanDisplayPath(std::move(diagnosticSpanDisplayPath)) {
    if (commentsAlreadySkipped) {
      tokenData = flatTokens.data();
      tokenCount = flatTokens.size();
    } else {
      ownedTokens.reserve(flatTokens.size());
      for (const Token& tok : flatTokens) {
        if (isCommentToken(tok.type)) {
          comments.push_back(tok);
        } else {
          ownedTokens.push_back(tok);
        }
      }
      tokenData = ownedTokens.data();
      tokenCount = ownedTokens.size();
    }
  }

  explicit Parser(std::vector<Token*> tokens,
                  std::vector<AnalysisDiagnostic>* diagnosticSink = nullptr,
                  std::shared_ptr<llvm::SourceMgr> diagnosticSpanSrcMgr = nullptr,
                  unsigned diagnosticSpanBufferId = 0, std::string diagnosticSpanDisplayPath = {})
      : diagnosticsOut(diagnosticSink), diagnosticSpanSrcMgr(std::move(diagnosticSpanSrcMgr)),
        diagnosticSpanBufferId(diagnosticSpanBufferId),
        diagnosticSpanDisplayPath(std::move(diagnosticSpanDisplayPath)) {
    ownedTokens.reserve(tokens.size());
    for (const Token* tok : tokens) {
      if (isCommentToken(tok->type)) {
        comments.push_back(*tok);
      } else {
        ownedTokens.push_back(*tok);
      }
    }
    tokenData = ownedTokens.data();
    tokenCount = ownedTokens.size();
  }
  ~Parser() = default;

  Parser(const Parser&) = delete;
  auto operator=(const Parser&) -> Parser& = delete;
  Parser(Parser&&) = delete;
  auto operator=(Parser&&) -> Parser& = delete;

  /** Build the AST. Comments and blank lines are not attached to it; see parseWithTrivia(). */
  auto parse() -> void;
  /** parse(), then attach comments and blank-line trivia to the AST (only the formatter needs it,
   * and attaching it costs as much as parsing). */
  auto parseWithTrivia() -> void;

  [[nodiscard]] auto getAst() -> Compound* { return tree.get(); }
  /** Leave out the bodies of non-generic functions and of methods of non-generic classes and
   *  enums (FuncDecl::isBodySkipped): for stdlib modules whose shipped objects supply that code
   *  (Typechecker::skipBodiesOf). */
  auto setSkipFunctionBodies(bool skip) -> void { skipFunctionBodies = skip; }
  /** `lesma test`: the unit is the program's main file, and its `@test` functions are registered
   *  with the `test` module, which runs them after the top-level code (see parseCompound). */
  auto setTestMode(bool on) -> void { testMode = on; }
  /** The alias the `thread` module has in a unit that uses `async` or `await`. */
  static constexpr std::string_view ASYNC_MODULE_ALIAS = "__async";
  /** The alias the `test` module has in the main unit of a `lesma test` program. */
  static constexpr std::string_view TEST_MODULE_ALIAS = "__test";
  /** The prelude function a slice in a subscript calls (`a[1:3]` is `a[__slice(1, 3, null)]`). */
  static constexpr std::string_view SLICE_FUNCTION = "__slice";
  /** Starts an extension (`extension int { ... }`) where a declaration may start. */
  static constexpr std::string_view EXTENSION_KEYWORD = "extension";
  /** The name a unit with `@derive(Json)` imports the `json` module under. */
  static constexpr std::string_view JSON_MODULE_ALIAS = "__json";
  /** The hidden loop variable of `for k, v in xs`, which the names take apart. */
  static constexpr std::string_view FOR_ITEM_NAME = "__for_item";
  /** The hidden names `a, b = b, a` holds its values in (`__value0`, ...). */
  static constexpr std::string_view PARALLEL_VALUE_PREFIX = "__value";
  /** The variable holding an async function's task. */
  static constexpr std::string_view ASYNC_TASK_NAME = "__task";
  /** The `thread` module's task of an `async func` that `throws` (`try await` it). */
  static constexpr std::string_view ASYNC_THROWING_TASK_CLASS = "ThrowingTask";
  /** What the hidden name of a decorated function's own body starts with. */
  static constexpr std::string_view UNDECORATED_PREFIX = "__undecorated_";
  /** What the hidden name of the variable holding what its decorators returned starts with. */
  static constexpr std::string_view DECORATED_PREFIX = "__decorated_";
  /** The prelude function a decorated function calls when its decorators have not run yet. */
  static constexpr std::string_view DECORATORS_NOT_RUN_NAME = "__decoratorsNotRun";
  /** The prelude function `@derive(Display)` writes a field with (strings quoted). */
  static constexpr std::string_view DISPLAY_ELEMENT_NAME = "__display_element";

private:
  auto peek() const noexcept -> const Token* { return &tokenData[index]; }
  /** The token \p i ahead; past the end, the last one (EOF). */
  auto peek(unsigned long i) const noexcept -> const Token* {
    return &tokenData[std::min(index + i, tokenCount - 1U)];
  }
  [[nodiscard]] auto previous() const noexcept -> const Token* {
    return index > 0U ? &tokenData[index - 1U] : nullptr;
  }

  auto consume(TokenType type) -> const Token*;
  auto consume(TokenType type, llvm::StringRef errorMessage) -> const Token*;
  auto consumeNewline() -> const Token*;
  /** Like `consumeNewline` but allows closing `}` without a newline (last stmt in `{` … `}`). */
  auto consumeNewlineOrBlockEnd() -> void;
  /** Skips newlines while the next line is indented further than \p anchorLoc's column. */
  auto consumeIndentedContinuationNewlines(llvm::SMLoc anchorLoc) -> void;
  auto skipNewlines() -> void;

  auto isAtEnd() const noexcept -> bool { return peek()->type == TokenType::EOF_TOKEN; }

  auto advance() noexcept -> const Token* {
    const Token* current = peek();
    if (!isAtEnd()) {
      index++;
    }
    return current;
  }

  auto check(TokenType type) -> bool { return check(type, 0); }

  auto check(TokenType type, unsigned long pos) -> bool { return peek(pos)->type == type; }

  auto isTypeArgClose() -> bool;
  auto consumeTypeArgClose(llvm::StringRef errorMessage = "Expected '>' after type arguments")
      -> void;
  auto isTypeArgClose(unsigned long off, unsigned short pendingTypeArgClosers) -> bool;
  auto consumeTypeArgClose(unsigned long& off, unsigned short& pendingTypeArgClosers) -> bool;

  template <TokenType type, TokenType... remaining_types>
  auto advanceIfMatchAny() -> bool;

  template <TokenType type, TokenType... remaining_types>
  auto checkAny() -> bool;

  /** `int`, `str`, `void`, `null`, ...: a token that is a type on its own. */
  auto checkBuiltinType(unsigned long pos) -> bool;
  /** `=`, `+=`, `??=`, ... */
  auto checkAssignmentOperator(unsigned long pos) -> bool;
  /** Skips newlines while the next line starts with one of \p types (it continues this one). */
  template <TokenType... types>
  auto continueLineBefore() -> void;
  /** `item, item, ...` up to (not including) \p close: newlines around items and a trailing
   *  comma are allowed. */
  template <typename ParseItem>
  auto parseCommaList(TokenType close, ParseItem parseItem) -> void;
  /** True if the line from token \p pos on has an assignment operator (`=`, `+=`, ...). */
  auto lineHasAssignmentOperatorAt(unsigned long pos) -> bool;

  template <TokenType type, TokenType... remaining_types>
  auto checkAny(unsigned long pos) -> bool;

  /** Flat token view (zero-copy when comments were skipped by Lexer); the last one is EOF. */
  std::vector<Token> ownedTokens;
  const Token* tokenData = nullptr;
  size_t tokenCount = 0;
  std::vector<Token> comments;
  size_t index = 0;
  unsigned short pendingTypeArgClosers = 0;
  bool inClass = false;
  bool inEnum = false;
  /** In an extension's body (methods of a built-in type). */
  bool inExtension = false;
  bool skipFunctionBodies = false;
  /** Keep the source's syntax where the parser otherwise rewrites it (parseWithTrivia: the
   *  formatter prints what was written): `async func` and `await` (FuncDecl::isAsync, a UnaryOp)
   *  instead of the `thread` module's calls, and `var x, y: T` fields as one declaration. */
  bool keepSourceSyntax = false;
  /** Declarations split off the statement just parsed (`var a, b: int`), which the statement
   *  loops add after it. */
  std::vector<std::unique_ptr<VarDecl>> splitDeclarations;
  /** The decorators just parsed, which the declaration after them takes (takeDecorators). */
  std::vector<Decorator> pendingDecorators;
  /** Statements a declaration adds after itself (a decorated function's hidden function and the
   *  variable holding what its decorators returned), which the statement loops add after it. */
  std::vector<std::unique_ptr<Statement>> trailingStatements;
  /** `@main`: the decorator's span, the declaration it marked (as returned to the statement
   * parser), whether it is async, how many were seen, and the call of it that parseCompound
   * appends to the program (see noteEntryPoint). */
  llvm::SMRange entryPointSpan;
  const Statement* entryPointDecl = nullptr;
  bool entryPointIsAsync = false;
  bool entryPointThrows = false;
  /** The `try`s of the program's own statements lowered to stop the program (parseTry), until
   *  an enclosing `try` that handles errors takes them over. */
  std::vector<TryExpr*> topLevelTries;
  unsigned entryPointCount = 0;
  std::unique_ptr<Statement> entryPointCall;
  /** Methods a decorated method adds to its class or enum (its hidden implementation). */
  std::vector<std::unique_ptr<FuncDecl>> trailingMethods;
  /** Decorated functions so far: each one's hidden names end in its number. */
  unsigned decoratedFunctionCount = 0;
  /** The class, enum or extension type whose members are being parsed. */
  std::string enclosingTypeName;
  /** Function bodies (declarations and lambdas) the parser is inside. */
  unsigned functionDepth = 0;
  /** Directly inside the body of an `async func` (not a lambda in it): `await` suspends. */
  bool inAsyncBody = false;
  bool asyncBodyReturnsValue = false;
  /** The unit has an `async func` or an `await`: it imports the `thread` module (see
   *  parseCompound). */
  bool usesAsync = false;
  /** See setTestMode. */
  bool testMode = false;
  /** A class has `@derive(Json)`: the unit imports `json` (see parseCompound). */
  bool usesJsonDerive = false;
  /** Calls of expressions so far (CallExpr): each one's FuncCall gets a unique name. */
  unsigned callExpressionCount = 0;
  /** Parsing the members of a generic class or enum (their bodies are never skipped). */
  bool inGenericTypeBody = false;
  bool isExported = false;
  std::unique_ptr<Compound> tree;
  /** When non-null, parse errors are recorded here and parsing continues where possible. */
  std::vector<AnalysisDiagnostic>* diagnosticsOut = nullptr;
  std::shared_ptr<llvm::SourceMgr> diagnosticSpanSrcMgr;
  unsigned diagnosticSpanBufferId = 0;
  std::string diagnosticSpanDisplayPath;

  auto pushParserDiagnostic(llvm::SMRange span, std::string message) -> void;

  [[noreturn]] auto error(const Token* token, const std::string& errorMessage) -> void;
  [[noreturn]] auto error(llvm::SMRange span, const std::string& errorMessage) -> void;
  /** Skip tokens until the next newline (or EOF) after a recovered parse error. */
  auto synchronizeToNextLine() -> void;
  auto recoverFromParserError(const ParserError& err) -> void;

  auto parseCompound() -> std::unique_ptr<Compound>;
  /** `func` or `async func` starting a declaration. */
  /** At `extension int {`: the contextual keyword, then a type. */
  auto atExtensionDeclaration() -> bool;
  auto atFunctionDeclaration() -> bool;
  /** `async func f(a: A) -> R { body }` is the coroutine
   *  `func f(a: A) -> Task<R> { let __task = Task<R>(); __coro_begin(__task); body }` on the
   *  `thread` module (`Task<void>` for a null \p resultType, when it returns nothing), in which
   *  `return x` is `return __task.__set(x)`. The type the function's callers see: */
  /** The type argument that says what awaiting an async function's task can throw: its `throws`
   *  list, `Error` for a bare `throws`, null without one. */
  static auto asyncErrorType(const ThrowsClause& clause) -> std::unique_ptr<TypeExpr>;
  auto asyncTaskType(std::unique_ptr<TypeExpr> resultType, llvm::SMRange span,
                     std::unique_ptr<TypeExpr> errorType) -> std::unique_ptr<TypeExpr>;
  /** the statements added to its body: */
  auto lowerAsyncBody(Compound& body, std::unique_ptr<TypeExpr> resultType,
                      std::unique_ptr<TypeExpr> errorType, std::unique_ptr<TypeExpr> declaredErrors)
      -> void;
  /** a use of its task, */
  auto asyncTaskReference(llvm::SMRange span) -> std::unique_ptr<Expression>;
  /** `__task.__set(value)`, what its `return value` becomes, */
  auto asyncTaskResult(llvm::SMRange span, std::unique_ptr<Expression> value)
      -> std::unique_ptr<Expression>;
  /** and `__async.__finished()`, the void value a function without a result sets. */
  auto asyncNoResult(llvm::SMRange span) -> std::unique_ptr<Expression>;
  /** `{ statements }`. With \p tailExpr (a block expression), a final expression directly before
   *  the `}` is stored there instead of becoming a statement. */
  auto parseBlock(std::unique_ptr<Expression>* tailExpr = nullptr) -> std::unique_ptr<Compound>;
  /** Consumes a `{ ... }` block without building it; returns the closing brace. */
  auto skipBlock() -> const Token*;

  struct ParameterListParseResult {
    std::vector<std::unique_ptr<Parameter>> parameters;
    bool varargs = false;
  };
  /// Parses `(` … `)`. When `allowVarargsEllipsis` is true, `...` is accepted as a trailing
  /// varargs marker.
  /// With \p allowPack (a lambda), the last parameter may be a pack: `args: A...`; otherwise
  /// (a named function, not an extern) it may be variadic: `xs: T...` (Parameter::variadic).
  auto parseParameterList(bool allowVarargsEllipsis, bool allowPack = false)
      -> ParameterListParseResult;
  /** `-> T`, or a `void` type (at the token before) when there is no arrow. */
  auto parseReturnTypeOrVoid() -> std::unique_ptr<TypeExpr>;
  /** `throws`, `throws E`, `throws A | B` (nothing when the next token is not `throws`). */
  auto parseThrowsClause() -> ThrowsClause;
  /** The names written after `throws` in \p type (in the function types inside it too). */
  static auto collectThrowsNames(const TypeExpr* type, bool afterThrows,
                                 std::vector<std::string>& names, std::vector<std::string>& others)
      -> void;
  /** Takes the error parameters (the type parameters named after a `throws` of the signature)
   *  out of \p genericParams; their names. */
  auto takeErrorParameters(std::vector<GenericParamDecl>& genericParams,
                           const std::vector<std::unique_ptr<Parameter>>& parameters,
                           const ThrowsClause& throwsClause, const TypeExpr* returnType)
      -> std::vector<std::string>;

  auto parseFunctionDeclaration(bool methodIsPrivate = false,
                                bool declaresInheritanceOverload = false,
                                bool methodIsStatic = false) -> std::unique_ptr<Statement>;

  // Decorators (ParserDecorators.cpp).
  enum class DecoratorTarget : std::uint8_t { FUNCTION, METHOD, CLASS, ENUM };
  /** What `@derive(...)` asks for, and where each name is written. */
  struct DerivedTraits {
    bool eq = false;
    bool display = false;
    bool json = false;
    llvm::SMRange eqSpan;
    llvm::SMRange displaySpan;
    llvm::SMRange jsonSpan;
  };
  /** `@name`, `@m.name(arguments)`, ...: the decorators before a declaration, one per line or on
   *  its line. */
  auto parseDecorators() -> std::vector<Decorator>;
  /** The decorators of the declaration being parsed. */
  auto takeDecorators() -> std::vector<Decorator>;
  /** What `@test`, `@test("name")`, `@test.skip` or `@test.todo` says about a function. */
  struct TestDeclaration {
    enum class Kind : std::uint8_t { RUN, SKIP, TODO };
    Kind kind = Kind::RUN;
    /** The name the runner shows: the string given, else the function's name. */
    std::string name;
    llvm::SMRange span;
  };
  /** `test`, `test.skip`, ...: the decorators `takeTestDecorator` takes. */
  [[nodiscard]] static auto isTestDecorator(std::string_view name) -> bool;
  /** Removes the `@test` decorator from \p decorators, checking that \p decl can be a test (a
   *  top-level function without parameters or type parameters that returns nothing). */
  auto takeTestDecorator(std::vector<Decorator>& decorators, const FuncDecl& decl, bool isMethod,
                         bool isAsync) -> std::optional<TestDeclaration>;
  /** In test mode, `__test.__register(f, "name", line, kind)` after the declaration. */
  auto registerTest(const TestDeclaration& test, const FuncDecl& decl, bool isAsync, bool throws)
      -> void;
  [[nodiscard]] static auto isBuiltinDecorator(std::string_view name) -> bool;
  /** The message of `@deprecated("...")` / `@mustUse("...")`: one optional string literal. */
  auto decoratorMessage(const Decorator& decorator) -> std::string;
  /** Removes the built-in decorators from \p decorators and returns what they say (null when
   *  there is none); `@derive`'s names go to \p derived. What is left are functions to call. */
  /** Called for a top-level statement during which `@main` was seen: checks it marked that
   * statement (a top-level function) and builds the call that ends the program. */
  auto noteEntryPoint(const Statement* statement) -> void;
  auto takeBuiltinDecorators(std::vector<Decorator>& decorators, DecoratorTarget target,
                             bool returnsValue, DerivedTraits* derived)
      -> std::shared_ptr<const DeclarationAttributes>;
  /** `name(first, arguments...)` (`m.name(...)` for a module's function), with \p typeArgs. */
  auto decoratorCall(Decorator& decorator, std::unique_ptr<Expression> first,
                     std::vector<std::unique_ptr<TypeExpr>> typeArgs)
      -> std::unique_ptr<Expression>;
  /** `@a @b(x) func f(p: P) -> R { body }` is
   *    func f(p: P) -> R { return __decorated_f_0(p) }       (returned; checks they have run)
   *    func __undecorated_f_0(p: P) -> R { body }
   *    let __decorated_f_0: func(P) -> R = a(b(__undecorated_f_0, x))
   *  the last two added after the declaration (a method's hidden one to its class, and its
   *  decorators get a function taking the object first). */
  auto lowerDecoratedFunction(std::unique_ptr<FuncDecl> original, std::vector<Decorator> decorators,
                              const std::string& ownerType) -> std::unique_ptr<FuncDecl>;
  /** `@a("x") class C` / `enum C`: `a<C>("x")` after the declaration. */
  auto lowerTypeDecorators(std::vector<Decorator> decorators, const std::string& typeName,
                           llvm::SMRange nameSpan, bool isGeneric) -> void;
  /** The methods `@derive(Eq, Display)` gives a class: `==` and `str()` over its fields. */
  auto deriveClassMethods(const DerivedTraits& derived, const std::string& className,
                          const std::vector<GenericParamDecl>& genericParams,
                          const std::vector<std::unique_ptr<VarDecl>>& fields,
                          std::vector<std::unique_ptr<FuncDecl>>& methods) -> void;
  /** The methods `@derive(Json)` gives a class: `toJson()`, `static fromJson(value)`, and the
   *  constructor `fromJson` builds it with (plus the memberwise one, when the class has no
   *  constructor, since a class with one is not given that). They are written as Lesma source,
   *  in a buffer of their own, and parsed. */
  auto deriveJsonMethods(llvm::SMRange span, const std::string& className,
                         const std::vector<std::unique_ptr<VarDecl>>& fields,
                         std::vector<std::unique_ptr<FuncDecl>>& methods) -> void;
  /** `str`, `int`, `float`, `bool` written as names (the parser makes `str` a named type). */
  static auto isJsonScalarTypeName(const std::string& name) -> bool;
  static auto isJsonStrType(const TypeExpr* type) -> bool;
  [[nodiscard]] static auto identifier(llvm::SMRange span, std::string name)
      -> std::unique_ptr<Expression>;
  /** `object.field` */
  [[nodiscard]] static auto fieldOf(llvm::SMRange span, std::string object, std::string field)
      -> std::unique_ptr<Expression>;

  auto parseExport() -> std::unique_ptr<Statement>;
  auto parseReExport(Token const* exportToken) -> std::unique_ptr<Statement>;
  auto parseImport() -> std::unique_ptr<Statement>;
  auto parseTypeAlias() -> std::unique_ptr<Statement>;
  auto parseClass() -> std::unique_ptr<Statement>;
  auto parseTrait() -> std::unique_ptr<Statement>;
  /** `<T, U: Bound>`; with \p allowPack (a named function) also a pack `A...`. */
  auto parseGenericParamList(bool allowPack = false) -> std::vector<GenericParamDecl>;
  auto parseIgnoredTypeArgList() -> void;
  auto parseTraitMethodDeclaration() -> std::unique_ptr<FuncDecl>;
  auto parseEnum() -> std::unique_ptr<Statement>;
  auto parseExtension() -> std::unique_ptr<Statement>;
  /** One index of `a[...]`: an expression, or a slice `start:end:step` (each part optional). */
  auto parseSubscriptIndex() -> std::unique_ptr<Expression>;
  auto parseStatement(bool isTopLevel) -> std::unique_ptr<Statement>;
  auto parseIf() -> std::unique_ptr<Statement>;
  auto parseWhile() -> std::unique_ptr<Statement>;
  auto parseFor() -> std::unique_ptr<Statement>;
  auto parseVarDecl(bool fieldIsPrivate = false, bool fieldIsStatic = false)
      -> std::unique_ptr<VarDecl>;
  /** A class field declaration: one field per name (`var x, y: float` is two `float` fields,
   *  `var x, y = (0.0, 1.0)` two fields with those defaults). The formatter's parse keeps the
   *  declaration whole, as written. */
  auto parseClassFields(bool fieldIsPrivate, bool fieldIsStatic)
      -> std::vector<std::unique_ptr<VarDecl>>;
  /** One declaration per name of \p declaration (parsed from token \p declStart): each with the
   *  type, or with its element of a tuple literal value (and of a tuple type). */
  auto splitDeclaration(std::unique_ptr<VarDecl> declaration, size_t declStart)
      -> std::vector<std::unique_ptr<VarDecl>>;
  /** A `let` / `var` statement. `var a, b: int` is one declaration per name: the first is
   *  returned, the others wait in splitDeclarations. */
  auto parseLocalVarDecl() -> std::unique_ptr<Statement>;
  /** Appends \p statement, then the declarations split off it. */
  auto appendStatement(std::vector<std::unique_ptr<Statement>>& statements,
                       std::unique_ptr<Statement> statement) -> void;
  auto parseAssignment() -> std::unique_ptr<Statement>;
  auto parseAssignmentTarget() -> std::unique_ptr<Expression>;
  auto parseParallelAssignment(std::unique_ptr<Expression> first) -> std::unique_ptr<Statement>;
  auto parseBreak() -> std::unique_ptr<Statement>;
  auto parseContinue() -> std::unique_ptr<Statement>;
  auto parseReturn() -> std::unique_ptr<Statement>;
  auto parseDefer() -> std::unique_ptr<Statement>;
  auto parseThrow() -> std::unique_ptr<Statement>;
  /** `try e`, `try? e`, `try! e`, `try e catch ...`, `try { ... } catch ...`. */
  auto parseTry() -> std::unique_ptr<Expression>;
  /** Whether the statement starting at `try` is an assignment it covers (`try a[i] = v`). */
  auto tryStatementAssigns() -> bool;
  auto parseTryAssignment() -> std::unique_ptr<Statement>;
  /** The clause of an error nothing handles: it reports the error and stops the program. */
  static auto uncaughtErrorClause(llvm::SMRange at) -> CatchClause;
  /** `try covered catch __error { __uncaughtError(__error) }`: what `try!` is lowered to. */
  static auto stopProgramOnError(llvm::SMRange at, std::unique_ptr<Expression> covered)
      -> std::unique_ptr<Expression>;
  auto parseType() -> std::unique_ptr<TypeExpr>;
  /** Parses `<` … `>` as a comma-separated list of types (caller ensures current token is `<`). */
  auto parseAngleBracketTypeArgList() -> std::vector<std::unique_ptr<TypeExpr>>;
  /** True for value-position type receivers like `Result<int, bool>.Ok(...)`. */
  auto hasTypeArgsAndDot() -> bool { return hasTypeArgsFollowedBy(TokenType::DOT); }
  /** `a | b`, `a, b`: the types' names joined by \p separator. */
  [[nodiscard]] static auto joinTypeNames(const std::vector<std::unique_ptr<TypeExpr>>& types,
                                          std::string_view separator) -> std::string;
  /** `name<args>`, from \p start to the token just consumed (the closing `>`). */
  auto makeTypeWithArgs(llvm::SMLoc start, const std::string& name,
                        std::vector<std::unique_ptr<TypeExpr>> typeArgs)
      -> std::unique_ptr<TypeExpr>;
  /** Parses a value-position nominal type expression like `Result<int, bool>`. */
  auto parseValueTypeExpr() -> std::unique_ptr<Expression>;
  /** One union arm: no top-level `|` (inner `parseType` still allows unions in parens / ptr). */
  auto parseTypePrimary() -> std::unique_ptr<TypeExpr>;
  auto parseExpression() -> std::unique_ptr<Expression>;
  auto parsePostfix() -> std::unique_ptr<Expression>;
  /** An expression of precedence \p level or tighter: its operands, joined by the infix
   *  operators of that level (`infixPrecedence`). */
  auto parseInfix(Precedence level) -> std::unique_ptr<Expression>;
  auto parseCast() -> std::unique_ptr<Expression>;
  auto parseUnary() -> std::unique_ptr<Expression>;
  auto parseTerm() -> std::unique_ptr<Expression>;
  auto parseMatchExpr() -> std::unique_ptr<Expression>;
  auto parseMatchPattern() -> MatchPattern;
  auto parseBlockExpr() -> std::unique_ptr<Expression>;
  auto parseStringInterpolation() -> std::unique_ptr<Expression>;
  auto parseLambda() -> std::unique_ptr<Expression>;
  auto parseFunctionCall() -> std::unique_ptr<Expression>;
  /** A call's arguments, up to (not including) `)`; \p spread when the last one is `args...`. */
  auto parseCallArguments(bool& spread) -> std::vector<std::unique_ptr<Expression>>;
  /** Comma-separated expressions up to (not including) \p close. */
  auto parseExpressionList(TokenType close) -> std::vector<std::unique_ptr<Expression>>;
  auto parseListLiteral() -> std::unique_ptr<Expression>;
  auto parseDictLiteral() -> std::unique_ptr<Expression>;
  /** After `=>`, when the arm body starts with `{`, disambiguate dict literal `{ "k": v }` vs
   * block. */
  [[nodiscard]] auto matchArmOpeningBraceBeginsDictLiteral() -> bool;

  // Lookahead: true if from current position we have IDENTIFIER LESS type-list
  // GREATER LEFT_PAREN (so parsing as call with explicit type args is valid).
  auto hasExplicitTypeArgsAndParen() -> bool {
    return hasTypeArgsFollowedBy(TokenType::LEFT_PAREN);
  }
  /** Lookahead: `Name<type-list>` here, then \p next. */
  auto hasTypeArgsFollowedBy(TokenType next) -> bool;
  /** Advances \p off past NEWLINE tokens (lookahead counterpart of skipping blank lines). */
  auto skipNewlinesAt(unsigned long& off) -> void;
  /** Lookahead counterparts of parseType / parseTypePrimary: advance \p off past a type. */
  auto parseTypeAt(unsigned long& off, unsigned short& pendingTypeArgClosers) -> bool;
  auto parseTypePrimaryAt(unsigned long& off, unsigned short& pendingTypeArgClosers) -> bool;
};
} // namespace lesma
