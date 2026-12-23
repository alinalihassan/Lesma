// Decorators: `@name` / `@name(arguments)` before a function, method, class or enum.
//
// The built-in ones (`@deprecated`, `@mustUse`, `@inline`, `@noinline`, `@derive`) are facts
// about the declaration, known while compiling (as Rust's and Swift's attributes are). Any other
// is a function the program calls once, where the declaration is (as Python's and TypeScript's
// are): the parser writes those calls, so the typechecker and codegen see ordinary code.

#include <algorithm>
#include <functional>
#include <unordered_map>
#include <memory>
#include <optional>
#include <ranges>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <llvm/Support/Casting.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/SourceMgr.h>
#include <llvm/Support/SMLoc.h>

#include "Parser.h"
#include <fmt/format.h>

#include "liblesma/AST/AST.h"
#include "liblesma/Frontend/Lexer.h"
#include "liblesma/Common/DeclarationAttributes.h"
#include "liblesma/Common/OperatorUtils.h"
#include "liblesma/Token/Token.h"
#include "liblesma/Token/TokenType.h"

using namespace lesma;

auto Parser::parseDecorators() -> std::vector<Decorator> {
  std::vector<Decorator> decorators;
  while (check(TokenType::AT)) {
    const Token* atSign = advance();
    const Token* first = consume(TokenType::IDENTIFIER, "Expected a decorator's name after '@'");
    Decorator decorator;
    decorator.name = first->str();
    while (check(TokenType::DOT) && check(TokenType::IDENTIFIER, 1)) {
      advance();
      decorator.name += ".";
      decorator.name += advance()->lexeme;
    }
    decorator.nameSpan = llvm::SMRange{first->getStart(), previous()->getEnd()};
    if (check(TokenType::LEFT_PAREN)) {
      advance();
      decorator.hasArgumentList = true;
      decorator.arguments = parseExpressionList(TokenType::RIGHT_PAREN);
      consume(TokenType::RIGHT_PAREN);
    }
    decorator.span = llvm::SMRange{atSign->getStart(), previous()->getEnd()};
    decorators.push_back(std::move(decorator));
    skipNewlines();
  }
  return decorators;
}

auto Parser::takeDecorators() -> std::vector<Decorator> {
  std::vector<Decorator> decorators = std::move(pendingDecorators);
  pendingDecorators.clear();
  return decorators;
}

auto Parser::isBuiltinDecorator(std::string_view name) -> bool {
  return name == "deprecated" || name == "mustUse" || name == "inline" || name == "noinline" ||
         name == "derive" || name == "main" || isTestDecorator(name);
}

auto Parser::isTestDecorator(std::string_view name) -> bool {
  return name == "test" || name.starts_with("test.");
}

auto Parser::takeTestDecorator(std::vector<Decorator>& decorators, const FuncDecl& decl,
                               bool isMethod, bool isAsync) -> std::optional<TestDeclaration> {
  auto found = std::ranges::find_if(
      decorators, [](const Decorator& decorator) { return isTestDecorator(decorator.name); });
  if (found == decorators.end()) {
    return std::nullopt;
  }
  Decorator decorator = std::move(*found);
  decorators.erase(found);
  if (auto again = std::ranges::find_if(
          decorators, [](const Decorator& other) { return isTestDecorator(other.name); });
      again != decorators.end()) {
    error(again->span, "A function takes one `@test`");
  }
  TestDeclaration test;
  test.span = decorator.span;
  if (decorator.name == "test.skip") {
    test.kind = TestDeclaration::Kind::SKIP;
  } else if (decorator.name == "test.todo") {
    test.kind = TestDeclaration::Kind::TODO;
  } else if (decorator.name != "test") {
    error(decorator.nameSpan, fmt::format("Unknown `@{}`: a test is `@test`, `@test.skip` or "
                                          "`@test.todo`",
                                          decorator.name));
  }
  test.name = decl.getName();
  if (!decorator.arguments.empty()) {
    const auto* text = llvm::dyn_cast<Literal>(decorator.arguments.front().get());
    if (decorator.arguments.size() > 1U || text == nullptr ||
        text->getType() != TokenType::STRING) {
      error(decorator.span,
            fmt::format("`@{}` takes one string (the test's name) or nothing", decorator.name));
    }
    test.name = text->getValue();
    if (test.name.empty()) {
      error(decorator.span, "A test's name cannot be empty");
    }
  }
  if (isMethod || functionDepth > 0U) {
    error(decorator.span, "`@test` is for functions declared at the top level of a file");
  }
  if (!decl.getGenericParamDecls().empty()) {
    error(decorator.span, "A test cannot be generic");
  }
  if (!decl.getParameters().empty()) {
    error(decorator.span, "A test takes no parameters");
  }
  if (!isAsync && decl.getReturnType()->getType() != TokenType::VOID_TYPE) {
    error(decorator.span, "A test returns nothing: check its results with `expect` or `assert` "
                          "from the `test` module");
  }
  return test;
}

auto Parser::registerTest(const TestDeclaration& test, const FuncDecl& decl, bool isAsync,
                          bool throws) -> void {
  if (!testMode) {
    return;
  }
  llvm::SMRange const at = test.span;
  // An async test is run to its end: `func() { f().join() }`.
  std::unique_ptr<Expression> function = identifier(at, decl.getName());
  if (isAsync || throws) {
    std::unique_ptr<Expression> run =
        std::make_unique<FuncCall>(at, decl.getName(), std::vector<std::unique_ptr<TypeExpr>>{},
                                   std::vector<std::unique_ptr<Expression>>{});
    if (isAsync) {
      run = std::make_unique<DotOp>(
          at, std::move(run), TokenType::DOT,
          std::make_unique<FuncCall>(at, "join", std::vector<std::unique_ptr<TypeExpr>>{},
                                     std::vector<std::unique_ptr<Expression>>{}));
    }
    if (throws) {
      // A test that throws fails: `func() { try! f() }` stops it with the error and its trace.
      run = stopProgramOnError(at, std::move(run));
    }
    std::vector<std::unique_ptr<Statement>> statements;
    statements.push_back(std::make_unique<ExpressionStatement>(at, std::move(run)));
    function = std::make_unique<LambdaExpr>(
        at, std::vector<GenericParamDecl>{}, std::vector<std::unique_ptr<Parameter>>{},
        std::make_unique<TypeExpr>(at, "void", TokenType::VOID_TYPE), nullptr,
        std::make_unique<Compound>(at, std::move(statements)));
  }
  // __test.__register(f, "name", line, kind)
  std::vector<std::unique_ptr<Expression>> arguments;
  arguments.push_back(std::move(function));
  arguments.push_back(std::make_unique<Literal>(at, test.name, TokenType::STRING));
  unsigned const line =
      diagnosticSpanSrcMgr != nullptr ? lineOf(diagnosticSpanSrcMgr.get(), decl.getNameSpan()) : 0U;
  arguments.push_back(std::make_unique<Literal>(at, std::to_string(line), TokenType::INTEGER));
  arguments.push_back(std::make_unique<Literal>(
      at, std::to_string(static_cast<unsigned>(test.kind)), TokenType::INTEGER));
  auto call = std::make_unique<FuncCall>(at, "__register", std::vector<std::unique_ptr<TypeExpr>>{},
                                         std::move(arguments));
  trailingStatements.push_back(std::make_unique<ExpressionStatement>(
      at, std::make_unique<DotOp>(at, identifier(at, std::string{TEST_MODULE_ALIAS}),
                                  TokenType::DOT, std::move(call))));
}

auto Parser::decoratorMessage(const Decorator& decorator) -> std::string {
  if (decorator.arguments.empty()) {
    return {};
  }
  const auto* text = llvm::dyn_cast<Literal>(decorator.arguments.front().get());
  if (decorator.arguments.size() > 1U || text == nullptr || text->getType() != TokenType::STRING) {
    error(decorator.span,
          fmt::format("`@{}` takes one string (its message) or nothing", decorator.name));
  }
  return text->getValue();
}

auto Parser::takeBuiltinDecorators(std::vector<Decorator>& decorators, DecoratorTarget target,
                                   bool returnsValue, DerivedTraits* derived)
    -> std::shared_ptr<const DeclarationAttributes> {
  DeclarationAttributes attributes;
  bool any = false;
  std::vector<Decorator> others;
  std::vector<std::string> seen;
  bool const onFunction = target == DecoratorTarget::FUNCTION || target == DecoratorTarget::METHOD;
  for (Decorator& decorator : decorators) {
    const std::string& name = decorator.name;
    if (!isBuiltinDecorator(name)) {
      others.push_back(std::move(decorator));
      continue;
    }
    if (isTestDecorator(name)) {
      error(decorator.span, "`@test` is for functions declared at the top level of a file");
    }
    if (std::ranges::find(seen, name) != seen.end()) {
      error(decorator.span, fmt::format("Duplicate `@{}`", name));
    }
    seen.push_back(name);
    if (name == "deprecated") {
      attributes.deprecated = true;
      attributes.deprecationMessage = decoratorMessage(decorator);
      any = true;
      continue;
    }
    if (name == "derive") {
      if (target == DecoratorTarget::ENUM) {
        error(decorator.span,
              "`@derive` is for classes: an enum already compares with `==` and prints its values");
      }
      if (target != DecoratorTarget::CLASS) {
        error(decorator.span, "`@derive` is for classes");
      }
      if (decorator.arguments.empty()) {
        error(decorator.span, "`@derive` takes what to derive: `Eq`, `Display`, `Json`");
      }
      for (const auto& argument : decorator.arguments) {
        const auto* what = llvm::dyn_cast<Literal>(argument.get());
        std::string const trait =
            what != nullptr && what->getType() == TokenType::IDENTIFIER ? what->getValue() : "";
        bool* flag = trait == "Eq"        ? &derived->eq
                     : trait == "Display" ? &derived->display
                     : trait == "Json"    ? &derived->json
                                          : nullptr;
        if (flag == nullptr) {
          error(argument->getSpan(), "`@derive` takes `Eq`, `Display` and `Json`");
        }
        if (*flag) {
          error(argument->getSpan(), fmt::format("Duplicate `{}`", trait));
        }
        *flag = true;
        (trait == "Eq"        ? derived->eqSpan
         : trait == "Display" ? derived->displaySpan
                              : derived->jsonSpan) = argument->getSpan();
      }
      continue;
    }
    if (name == "main") {
      // Not an attribute of the function: the parser calls it at the end of the program.
      if (target != DecoratorTarget::FUNCTION) {
        error(decorator.span, "`@main` is for a function at the top level of the program");
      }
      if (decorator.hasArgumentList) {
        error(decorator.span, "`@main` takes no arguments");
      }
      entryPointSpan = decorator.span;
      ++entryPointCount;
      continue;
    }
    if (!onFunction) {
      error(decorator.span, fmt::format("`@{}` is for functions and methods", name));
    }
    any = true;
    if (name == "mustUse") {
      if (!returnsValue) {
        error(decorator.span, "`@mustUse` is for a function that returns a value");
      }
      attributes.mustUse = true;
      attributes.mustUseMessage = decoratorMessage(decorator);
      continue;
    }
    if (decorator.hasArgumentList) {
      error(decorator.span, fmt::format("`@{}` takes no arguments", name));
    }
    if (attributes.inlineHint != InlineHint::NONE) {
      error(decorator.span, "`@inline` and `@noinline` exclude each other");
    }
    attributes.inlineHint = name == "inline" ? InlineHint::ALWAYS : InlineHint::NEVER;
  }
  decorators = std::move(others);
  if (!any) {
    return nullptr;
  }
  return std::make_shared<const DeclarationAttributes>(std::move(attributes));
}

auto Parser::noteEntryPoint(const Statement* statement) -> void {
  if (statement == nullptr || statement != entryPointDecl) {
    error(entryPointSpan, "`@main` is for a function at the top level of the program");
  }
  if (entryPointCall != nullptr) {
    error(entryPointSpan, "A program may have only one `@main` function");
  }
  // run()            the program's exit code is its result (an int), or 0
  // run().join()     for an async one, as a top-level `await run()`
  const auto* decl = llvm::cast<FuncDecl>(statement);
  llvm::SMRange const at = decl->getNameSpan();
  std::unique_ptr<Expression> call =
      std::make_unique<FuncCall>(at, decl->getName(), std::vector<std::unique_ptr<TypeExpr>>{},
                                 std::vector<std::unique_ptr<Expression>>{});
  if (entryPointIsAsync) {
    auto join = std::make_unique<FuncCall>(at, "join", std::vector<std::unique_ptr<TypeExpr>>{},
                                           std::vector<std::unique_ptr<Expression>>{});
    join->markFromAsyncSyntax();
    call = std::make_unique<DotOp>(at, std::move(call), TokenType::DOT, std::move(join));
  }
  if (entryPointThrows) {
    // An error that leaves the program stops it with the error's message, as a top-level `try`.
    call = stopProgramOnError(at, std::move(call));
  }
  auto statementOfCall = std::make_unique<ExpressionStatement>(at, std::move(call));
  statementOfCall->markProgramResult();
  entryPointCall = std::move(statementOfCall);
}

auto Parser::identifier(llvm::SMRange span, std::string name) -> std::unique_ptr<Expression> {
  return std::make_unique<Literal>(span, std::move(name), TokenType::IDENTIFIER);
}

auto Parser::fieldOf(llvm::SMRange span, std::string object, std::string field)
    -> std::unique_ptr<Expression> {
  return std::make_unique<DotOp>(span, identifier(span, std::move(object)), TokenType::DOT,
                                 identifier(span, std::move(field)));
}

auto Parser::decoratorCall(Decorator& decorator, std::unique_ptr<Expression> first,
                           std::vector<std::unique_ptr<TypeExpr>> typeArgs)
    -> std::unique_ptr<Expression> {
  std::vector<std::unique_ptr<Expression>> arguments;
  if (first != nullptr) {
    arguments.push_back(std::move(first));
  }
  for (auto& argument : decorator.arguments) {
    arguments.push_back(std::move(argument));
  }
  decorator.arguments.clear();
  // The call is where the decorator's name is, so errors and the editor point at it.
  llvm::SMRange const span{decorator.nameSpan.Start, decorator.span.End};
  size_t const lastDot = decorator.name.rfind('.');
  if (lastDot == std::string::npos) {
    return std::make_unique<FuncCall>(span, decorator.name, std::move(typeArgs),
                                      std::move(arguments));
  }
  // `m.name(...)`, `registry.add(...)`: a module's function, or a method of an object.
  std::unique_ptr<Expression> receiver;
  size_t start = 0;
  while (start < lastDot) {
    size_t const dot = decorator.name.find('.', start);
    auto part = identifier(decorator.nameSpan, decorator.name.substr(start, dot - start));
    receiver = receiver == nullptr
                   ? std::move(part)
                   : std::make_unique<DotOp>(decorator.nameSpan, std::move(receiver),
                                             TokenType::DOT, std::move(part));
    start = dot + 1U;
  }
  auto call = std::make_unique<FuncCall>(span, decorator.name.substr(lastDot + 1U),
                                         std::move(typeArgs), std::move(arguments));
  return std::make_unique<DotOp>(span, std::move(receiver), TokenType::DOT, std::move(call));
}

auto Parser::lowerDecoratedFunction(std::unique_ptr<FuncDecl> original,
                                    std::vector<Decorator> decorators, const std::string& ownerType)
    -> std::unique_ptr<FuncDecl> {
  llvm::SMRange const at = decorators.front().span;
  std::string const name = original->getName();
  bool const isMethod = !ownerType.empty();
  bool const isStatic = original->getIsStatic();
  constexpr std::string_view onlyBuiltin = "takes only the built-in decorators";
  if (!original->getGenericParamDecls().empty()) {
    error(at, fmt::format("A generic function {}", onlyBuiltin));
  }
  if (isMethod && inGenericTypeBody) {
    error(at, fmt::format("A method of a generic class or enum {}", onlyBuiltin));
  }
  if (isMethod &&
      (name == "new" || name == "deinit" || original->getOverloadGlyphSpan().isValid())) {
    error(at, fmt::format("A constructor, `deinit` or operator {}", onlyBuiltin));
  }

  std::string const suffix = fmt::format("{}_{}", name, decoratedFunctionCount++);
  std::string const hiddenName = std::string{UNDECORATED_PREFIX} + suffix;
  std::string const decoratedName = std::string{DECORATED_PREFIX} + suffix;
  std::string const ranName = "__decorators_ran_" + suffix;
  constexpr std::string_view receiverName = "__self";

  // The function that takes the declaration's place has its parameters (and their defaults);
  // the decorators see a function of the same parameters, after the object for a method.
  std::vector<std::unique_ptr<Parameter>> wrapperParameters;
  std::vector<std::unique_ptr<Parameter>> adapterParameters;
  std::vector<std::unique_ptr<TypeExpr>> signature;
  std::vector<std::unique_ptr<Expression>> forwarded;
  std::vector<std::unique_ptr<Expression>> adapted;
  auto ownerTypeExpr = [&] {
    return std::make_unique<TypeExpr>(at, ownerType, TokenType::CUSTOM_TYPE);
  };
  if (isMethod && !isStatic) {
    signature.push_back(ownerTypeExpr());
    forwarded.push_back(identifier(at, "self"));
    adapterParameters.push_back(
        std::make_unique<Parameter>(std::string{receiverName}, at, ownerTypeExpr()));
  }
  for (Parameter* parameter : original->getParameters()) {
    if (parameter->type == nullptr) {
      error(parameter->nameSpan,
            fmt::format("Parameter {} of a decorated function needs its type written out",
                        parameter->name));
    }
    wrapperParameters.push_back(
        std::make_unique<Parameter>(parameter->name, parameter->nameSpan, parameter->type->clone(),
                                    parameter->variadic, std::move(parameter->defaultVal)));
    parameter->variadic = false;
    signature.push_back(parameter->type->clone());
    forwarded.push_back(identifier(at, parameter->name));
    if (isMethod) {
      adapterParameters.push_back(std::make_unique<Parameter>(parameter->name, parameter->nameSpan,
                                                              parameter->type->clone()));
      adapted.push_back(identifier(at, parameter->name));
    }
  }
  const TypeExpr* returnType = original->getReturnType();
  // A function that `throws` stays one through its decorators: they are given, and give back,
  // a function of the same `throws`, and the calls the parser writes are inside a `try`.
  bool const throws = original->canThrow();
  const TypeExpr* errors = original->getThrowsType();
  auto passingErrorsOn = [throws,
                          at](std::unique_ptr<Expression> call) -> std::unique_ptr<Expression> {
    if (!throws) {
      return call;
    }
    return std::make_unique<TryExpr>(at, TryMode::PROPAGATE, std::move(call),
                                     std::vector<CatchClause>{});
  };
  std::string functionTypeName = "func (" + joinTypeNames(signature, ", ") + ")";
  if (throws) {
    functionTypeName += errors != nullptr ? " throws " + errors->getName() : " throws";
  }
  if (returnType->getType() != TokenType::VOID_TYPE) {
    functionTypeName += " -> " + returnType->getName();
  }
  auto functionType =
      std::make_unique<TypeExpr>(at, std::move(functionTypeName), TokenType::FUNC_TYPE,
                                 std::move(signature), returnType->clone());
  if (throws) {
    functionType->markThrowing(errors != nullptr ? errors->clone() : nullptr);
  }

  // What the innermost decorator is given: the hidden function, or for a method
  // `func(__self: Owner, p: P) -> R { return __self.__undecorated_m_0(p) }`.
  std::unique_ptr<Expression> decorated = identifier(at, hiddenName);
  if (isMethod) {
    auto call = std::make_unique<FuncCall>(at, hiddenName, std::vector<std::unique_ptr<TypeExpr>>{},
                                           std::move(adapted));
    auto receiver = identifier(at, isStatic ? ownerType : std::string{receiverName});
    std::vector<std::unique_ptr<Statement>> statements;
    statements.push_back(std::make_unique<Return>(
        at, passingErrorsOn(std::make_unique<DotOp>(at, std::move(receiver), TokenType::DOT,
                                                    std::move(call)))));
    decorated = std::make_unique<LambdaExpr>(
        at, std::vector<GenericParamDecl>{}, std::move(adapterParameters), returnType->clone(),
        nullptr, std::make_unique<Compound>(at, std::move(statements)));
  }
  // The decorator nearest the declaration is applied first.
  for (Decorator& decorator : std::views::reverse(decorators)) {
    decorated = decoratorCall(decorator, std::move(decorated), {});
  }

  // func f(p: P) -> R {
  //   if not __decorators_ran_f_0 { __decoratorsNotRun("f") }
  //   return __decorated_f_0(p)
  // }
  std::unique_ptr<Compound> body;
  if (!original->isBodySkipped()) {
    std::vector<std::unique_ptr<Expression>> notRunArguments;
    notRunArguments.push_back(
        std::make_unique<Literal>(at, isMethod ? ownerType + "." + name : name, TokenType::STRING));
    std::vector<std::unique_ptr<Statement>> notRun;
    notRun.push_back(std::make_unique<ExpressionStatement>(
        at, std::make_unique<FuncCall>(at, std::string{DECORATORS_NOT_RUN_NAME},
                                       std::vector<std::unique_ptr<TypeExpr>>{},
                                       std::move(notRunArguments))));
    std::vector<std::unique_ptr<Expression>> conditions;
    conditions.push_back(std::make_unique<UnaryOp>(at, TokenType::NOT, identifier(at, ranName)));
    std::vector<std::unique_ptr<Compound>> blocks;
    blocks.push_back(std::make_unique<Compound>(at, std::move(notRun)));
    std::vector<std::unique_ptr<Statement>> statements;
    statements.push_back(std::make_unique<If>(at, std::move(conditions), std::move(blocks)));
    statements.push_back(std::make_unique<Return>(
        at,
        passingErrorsOn(std::make_unique<FuncCall>(
            at, decoratedName, std::vector<std::unique_ptr<TypeExpr>>{}, std::move(forwarded)))));
    body = std::make_unique<Compound>(original->getBody()->getSpan(), std::move(statements));
  }
  auto wrapper = std::make_unique<FuncDecl>(
      original->getSpan(), name, original->getNameSpan(), llvm::SMRange{},
      std::vector<GenericParamDecl>{}, returnType->clone(), std::move(wrapperParameters),
      std::move(body), false, original->isExported(), original->getIsPrivate(),
      original->getDeclaresOverload(), isStatic);
  if (original->isBodySkipped()) {
    wrapper->markBodySkipped();
  }
  if (throws) {
    ThrowsClause clause;
    clause.present = true;
    clause.span = original->getThrowsSpan();
    clause.type = errors != nullptr ? errors->clone() : nullptr;
    wrapper->setThrows(std::move(clause));
  }
  // Callers see the declared function: it is the deprecated or must-use one. Inlining concerns
  // the body.
  wrapper->setAttributes(original->getAttributes());
  if (const auto& declared = original->getAttributes(); declared != nullptr) {
    DeclarationAttributes ofBody;
    ofBody.inlineHint = declared->inlineHint;
    original->setAttributes(std::make_shared<const DeclarationAttributes>(std::move(ofBody)));
  }
  original->markDecoratedImplementation(hiddenName);

  if (isMethod) {
    trailingMethods.push_back(std::move(original));
  } else {
    trailingStatements.push_back(std::move(original));
  }
  // let __decorated_f_0: func(P) -> R = a(b(__undecorated_f_0, x))
  // var __decorators_ran_f_0 = false     (the variable is false until this point)
  // __decorators_ran_f_0 = true
  auto declare = [&](const std::string& variable, std::unique_ptr<TypeExpr> type,
                     std::unique_ptr<Expression> value, bool isMutable) {
    std::vector<std::unique_ptr<Literal>> names;
    names.push_back(std::make_unique<Literal>(at, variable, TokenType::IDENTIFIER));
    auto declaration = std::make_unique<VarDecl>(at, std::move(names), std::move(type),
                                                 std::move(value), isMutable);
    if (!isMutable) {
      declaration->setHoldsDecoratedFunction();
    }
    trailingStatements.push_back(std::move(declaration));
  };
  declare(decoratedName, std::move(functionType), std::move(decorated), false);
  declare(ranName, nullptr, std::make_unique<Literal>(at, "false", TokenType::BOOL), true);
  trailingStatements.push_back(
      std::make_unique<Assignment>(at, identifier(at, ranName), TokenType::EQUAL,
                                   std::make_unique<Literal>(at, "true", TokenType::BOOL)));
  return wrapper;
}

auto Parser::lowerTypeDecorators(std::vector<Decorator> decorators, const std::string& typeName,
                                 llvm::SMRange nameSpan, bool isGeneric) -> void {
  if (decorators.empty()) {
    return;
  }
  if (isGeneric) {
    error(decorators.front().span, "A generic class or enum takes only the built-in decorators");
  }
  for (Decorator& decorator : std::views::reverse(decorators)) {
    std::vector<std::unique_ptr<TypeExpr>> typeArgs;
    typeArgs.push_back(std::make_unique<TypeExpr>(nameSpan, typeName, TokenType::CUSTOM_TYPE));
    llvm::SMRange const span = decorator.span;
    trailingStatements.push_back(std::make_unique<ExpressionStatement>(
        span, decoratorCall(decorator, nullptr, std::move(typeArgs))));
  }
}

auto Parser::deriveClassMethods(const DerivedTraits& derived, const std::string& className,
                                const std::vector<GenericParamDecl>& genericParams,
                                const std::vector<std::unique_ptr<VarDecl>>& fields,
                                std::vector<std::unique_ptr<FuncDecl>>& methods) -> void {
  auto defines = [&](std::string_view name, size_t parameters) {
    return std::ranges::any_of(methods, [&](const std::unique_ptr<FuncDecl>& method) {
      return method->getName() == name && method->getParameters().size() == parameters;
    });
  };
  std::vector<std::string> fieldNames;
  for (const auto& field : fields) {
    if (!field->getIsStatic()) {
      fieldNames.push_back(field->getIdentifier()->getValue());
    }
  }
  auto addMethod = [&](llvm::SMRange span, std::string_view name,
                       std::vector<std::unique_ptr<Parameter>> parameters,
                       std::string_view resultName, TokenType resultType,
                       std::unique_ptr<Expression> result) {
    std::vector<std::unique_ptr<Statement>> statements;
    statements.push_back(std::make_unique<Return>(span, std::move(result)));
    methods.push_back(std::make_unique<FuncDecl>(
        span, std::string{name}, span, llvm::SMRange{}, std::vector<GenericParamDecl>{},
        std::make_unique<TypeExpr>(span, std::string{resultName}, resultType),
        std::move(parameters), std::make_unique<Compound>(span, std::move(statements)), false,
        false));
  };

  if (derived.eq) {
    llvm::SMRange const span = derived.eqSpan;
    std::string const equalName{*OperatorUtils::getBinaryOperatorName(TokenType::EQUAL_EQUAL)};
    if (defines(equalName, 1U)) {
      error(span,
            fmt::format("Class {} defines `==` itself: it cannot derive `Eq` too", className));
    }
    // `rhs: Name` (`rhs: Name<T>` in a generic class)
    auto otherParameter = [&] {
      std::unique_ptr<TypeExpr> type;
      if (genericParams.empty()) {
        type = std::make_unique<TypeExpr>(span, className, TokenType::CUSTOM_TYPE);
      } else {
        std::vector<std::unique_ptr<TypeExpr>> typeArgs;
        for (const GenericParamDecl& param : genericParams) {
          typeArgs.push_back(std::make_unique<TypeExpr>(span, param.name, TokenType::CUSTOM_TYPE));
        }
        std::string spelled = className + "<" + joinTypeNames(typeArgs, ", ") + ">";
        type = std::make_unique<TypeExpr>(span, std::move(spelled), TokenType::CUSTOM_TYPE,
                                          std::move(typeArgs));
      }
      std::vector<std::unique_ptr<Parameter>> parameters;
      parameters.push_back(std::make_unique<Parameter>("rhs", span, std::move(type)));
      return parameters;
    };
    // return self.a == rhs.a and self.b == rhs.b
    std::unique_ptr<Expression> equal;
    for (const std::string& field : fieldNames) {
      auto same = std::make_unique<BinaryOp>(span, fieldOf(span, "self", field),
                                             TokenType::EQUAL_EQUAL, fieldOf(span, "rhs", field));
      equal = equal == nullptr ? std::move(same)
                               : std::make_unique<BinaryOp>(span, std::move(equal), TokenType::AND,
                                                            std::move(same));
    }
    if (equal == nullptr) {
      equal = std::make_unique<Literal>(span, "true", TokenType::BOOL);
    }
    // `!=` is `not (a == b)` for a class that defines only `==`.
    addMethod(span, equalName, otherParameter(), "bool", TokenType::BOOL_TYPE, std::move(equal));
    if (!fieldNames.empty()) {
      // The same fields, hashed: `return __hash((self.a, self.b))`. What a dict calls for its keys.
      std::vector<std::unique_ptr<Expression>> values;
      for (const std::string& field : fieldNames) {
        values.push_back(fieldOf(span, "self", field));
      }
      std::unique_ptr<Expression> hashed =
          values.size() == 1U ? std::move(values.front())
                              : std::make_unique<TupleLiteral>(span, std::move(values));
      std::vector<std::unique_ptr<Expression>> arguments;
      arguments.push_back(std::move(hashed));
      auto call = std::make_unique<FuncCall>(
          span, "__hash", std::vector<std::unique_ptr<TypeExpr>>{}, std::move(arguments));
      call->markFromAsyncSyntax();
      addMethod(span, DERIVED_HASH_NAME, {}, "int", TokenType::INT_TYPE, std::move(call));
      methods.back()->markWrittenByDerive();
    }
  }

  if (derived.display) {
    llvm::SMRange const span = derived.displaySpan;
    if (defines("str", 0U)) {
      error(span, fmt::format("Class {} defines `str()` itself: it cannot derive `Display` too",
                              className));
    }
    // return "Name(a: ${__display_element(self.a)}, b: ${__display_element(self.b)})"
    std::unique_ptr<Expression> text;
    if (fieldNames.empty()) {
      text = std::make_unique<Literal>(span, className + "()", TokenType::STRING);
    } else {
      std::vector<std::string> chunks;
      std::vector<std::unique_ptr<Expression>> values;
      for (const std::string& field : fieldNames) {
        chunks.push_back((chunks.empty() ? className + "(" : std::string{", "}) + field + ": ");
        std::vector<std::unique_ptr<Expression>> arguments;
        arguments.push_back(fieldOf(span, "self", field));
        values.push_back(std::make_unique<FuncCall>(span, std::string{DISPLAY_ELEMENT_NAME},
                                                    std::vector<std::unique_ptr<TypeExpr>>{},
                                                    std::move(arguments)));
      }
      chunks.emplace_back(")");
      text = std::make_unique<StringInterpolation>(span, std::move(chunks), std::move(values));
    }
    addMethod(span, "str", {}, "str", TokenType::CUSTOM_TYPE, std::move(text));
  }
}

auto Parser::isJsonScalarTypeName(const std::string& name) -> bool {
  return name == "str" || name == "int" || name == "float" || name == "bool";
}

auto Parser::isJsonStrType(const TypeExpr* type) -> bool {
  return type->getType() == TokenType::STRING_TYPE ||
         (type->getType() == TokenType::CUSTOM_TYPE && type->getName() == "str");
}

auto Parser::deriveJsonMethods(llvm::SMRange span, const std::string& className,
                               const std::vector<std::unique_ptr<VarDecl>>& fields,
                               std::vector<std::unique_ptr<FuncDecl>>& methods) -> void {
  for (const auto& method : methods) {
    if (method->getName() == "toJson" || method->getName() == "fromJson") {
      error(span, fmt::format("Class {} defines `{}` itself: it cannot derive `Json` too",
                              className, method->getName()));
      return;
    }
  }
  if (diagnosticSpanSrcMgr == nullptr) {
    return; // nothing to read the written methods from (no unit parses without one)
  }
  std::string const alias{JSON_MODULE_ALIAS};
  std::string const error = alias + ".JsonError";
  std::string const jsonValue = alias + ".JsonValue";
  // Containers and optionals get a static method of their own each (`__encode0(items)`,
  // `__decode0(value, path)`), with every type written out: the code stays free of generic
  // calls.
  std::string helpers;
  std::unordered_map<std::string, std::string> encoders;
  std::unordered_map<std::string, std::string> decoders;
  unsigned helperCount = 0;

  // The expression for `value` (of `type`) as a JsonValue, or nullopt.
  std::function<std::optional<std::string>(const TypeExpr*, const std::string&)> encode;
  // The expression (throwing JsonError, so written after a `try`) that decodes the Json `value`
  // at `path` into a `type`, or nullopt.
  std::function<std::optional<std::string>(const TypeExpr*, const std::string&,
                                           const std::string&)>
      decode;

  // What a container or optional of `type` needs: its element type (and whether it is a
  // dict); nullopt for any other type.
  struct Shape {
    const TypeExpr* element;
    std::string_view kind;
  };
  auto shapeOf = [](const TypeExpr* type) -> std::optional<Shape> {
    if (type->getType() == TokenType::UNION_TYPE) {
      const auto params = type->getParams();
      if (params.size() == 2U && params[1]->getType() == TokenType::NIL) {
        return Shape{params[0], "optional"};
      }
      return std::nullopt;
    }
    if (type->getType() != TokenType::CUSTOM_TYPE) {
      return std::nullopt;
    }
    const auto args = type->getTypeArgs();
    if (type->getLookupName() == "list" && args.size() == 1U) {
      return Shape{args[0], "list"};
    }
    if (type->getLookupName() == "dict" && args.size() == 2U && isJsonStrType(args[0])) {
      return Shape{args[1], "dict"};
    }
    return std::nullopt;
  };
  auto scalarName = [](const TypeExpr* type) -> std::string {
    switch (type->getType()) {
    case TokenType::INT_TYPE:
      return "int";
    case TokenType::FLOAT_TYPE:
      return "float";
    case TokenType::STRING_TYPE:
      return "str";
    case TokenType::BOOL_TYPE:
      return "bool";
    case TokenType::CUSTOM_TYPE:
      return type->getTypeArgs().empty() && isJsonScalarTypeName(type->getLookupName())
                 ? type->getLookupName()
                 : "";
    default:
      return "";
    }
  };

  encode = [&](const TypeExpr* type, const std::string& value) -> std::optional<std::string> {
    if (!scalarName(type).empty()) {
      return value;
    }
    std::string const typeName = type->getName();
    if (std::optional<Shape> shape = shapeOf(type)) {
      auto known = encoders.find(typeName);
      if (known == encoders.end()) {
        std::string const helper = fmt::format("__encode{}", helperCount++);
        known = encoders.emplace(typeName, helper).first;
        std::string body;
        if (shape->kind == "optional") {
          std::optional<std::string> inner = encode(shape->element, "__value");
          if (!inner.has_value()) {
            return std::nullopt;
          }
          body = fmt::format("    if __value is null {{\n      return null\n    }}\n    return {}\n",
                             *inner);
        } else if (shape->kind == "list") {
          std::optional<std::string> inner = encode(shape->element, "__item");
          if (!inner.has_value()) {
            return std::nullopt;
          }
          body = fmt::format("    var __out: list<{0}> = []\n    for __item in __value {{\n"
                             "      __out.push({1})\n    }}\n    return __out\n",
                             jsonValue, *inner);
        } else {
          std::optional<std::string> inner = encode(shape->element, "__item");
          if (!inner.has_value()) {
            return std::nullopt;
          }
          body = fmt::format("    var __out: dict<str, {0}> = {{}}\n    let __keys = __value.keys()\n"
                             "    let __values = __value.values()\n    var __i = 0\n"
                             "    while __i < __keys.len() {{\n      let __item = __values[__i]\n"
                             "      __out[__keys[__i]] = {1}\n      __i += 1\n    }}\n    return __out\n",
                             jsonValue, *inner);
        }
        helpers += fmt::format("\n  private static func {}(__value: {}) -> {} {{\n{}  }}\n",
                               known->second, typeName, jsonValue, body);
      }
      return fmt::format("{}.{}({})", className, known->second, value);
    }
    if (type->getType() != TokenType::CUSTOM_TYPE || !type->getTypeArgs().empty()) {
      return std::nullopt;
    }
    std::string const name = type->getLookupName();
    if (name == "JsonValue" || name.ends_with(".JsonValue")) {
      return value;
    }
    if (name == "Json" || name.ends_with(".Json")) {
      return value + ".value";
    }
    // A class or enum that converts itself (`@derive(Json)`, or `impl JsonConvertible`).
    return value + ".toJson().value";
  };

  decode = [&](const TypeExpr* type, const std::string& value,
               const std::string& path) -> std::optional<std::string> {
    if (std::string const scalar = scalarName(type); !scalar.empty()) {
      std::string const function = scalar == "str"   ? "decodeStr"
                                   : scalar == "int" ? "decodeInt"
                                   : scalar == "float"
                                       ? "decodeFloat"
                                       : "decodeBool";
      return fmt::format("{}.{}({}, {})", alias, function, value, path);
    }
    std::string const typeName = type->getName();
    if (std::optional<Shape> shape = shapeOf(type)) {
      auto known = decoders.find(typeName);
      if (known == decoders.end()) {
        std::string const helper = fmt::format("__decode{}", helperCount++);
        known = decoders.emplace(typeName, helper).first;
        std::string body;
        if (shape->kind == "optional") {
          std::optional<std::string> inner = decode(shape->element, "__value", "__path");
          if (!inner.has_value()) {
            return std::nullopt;
          }
          body = fmt::format("    if __value.isNull() {{\n      return null\n    }}\n"
                             "    return try {}\n",
                             *inner);
        } else if (shape->kind == "list") {
          std::optional<std::string> inner =
              decode(shape->element, "__item", "\"${__path}[${__i}]\"");
          if (!inner.has_value()) {
            return std::nullopt;
          }
          body = fmt::format("    if not __value.isArray() {{\n      throw {0}.typeError(__value, "
                             "__path, \"an array\")\n    }}\n    var __out: {1} = []\n"
                             "    var __i = 0\n    for __item in __value.asList() {{\n"
                             "      __out.push(try {2})\n      __i += 1\n    }}\n"
                             "    return __out\n",
                             alias, typeName, *inner);
        } else {
          std::optional<std::string> inner =
              decode(shape->element, "__value[__key]", alias + ".memberPath(__path, __key)");
          if (!inner.has_value()) {
            return std::nullopt;
          }
          body = fmt::format("    if not __value.isObject() {{\n      throw {0}.typeError(__value, "
                             "__path, \"an object\")\n    }}\n    var __out: {1} = {{}}\n"
                             "    for __key in __value.keys() {{\n      __out[__key] = try {2}\n"
                             "    }}\n    return __out\n",
                             alias, typeName, *inner);
        }
        helpers += fmt::format("\n  private static func {}(__value: {}.Json, __path: str) throws "
                               "{} -> {} {{\n{}  }}\n",
                               known->second, alias, error, typeName, body);
      }
      return fmt::format("{}.{}({}, {})", className, known->second, value, path);
    }
    if (type->getType() != TokenType::CUSTOM_TYPE || !type->getTypeArgs().empty()) {
      return std::nullopt;
    }
    std::string const name = type->getLookupName();
    if (name == "JsonValue" || name.ends_with(".JsonValue")) {
      return fmt::format("{}.decodeValue({}, {})", alias, value, path);
    }
    if (name == "Json" || name.ends_with(".Json")) {
      return fmt::format("{}.decodeJson({}, {})", alias, value, path);
    }
    return fmt::format("{}.decodeObject<{}>({}, {})", alias, typeName, value, path);
  };

  bool const hasConstructor = std::ranges::any_of(
      methods, [](const std::unique_ptr<FuncDecl>& method) { return method->getName() == "new"; });
  std::string encodeLines;
  std::string decodeLines;
  std::string constructorParameters;
  std::string constructorBody;
  std::string constructorArguments;
  std::string memberwiseParameters;
  std::string memberwiseBody;
  unsigned index = 0;
  for (const auto& field : fields) {
    if (field->getIsStatic()) {
      continue;
    }
    std::string const name = field->getIdentifier()->getValue();
    const TypeExpr* type = field->getType();
    if (type == nullptr) {
      Parser::error(field->getSpan(),
                    fmt::format("`@derive(Json)` needs the type of field `{}` written", name));
      return;
    }
    std::string const key = fmt::format("\"{}\"", name);
    std::optional<std::string> encoded = encode(type, "self." + name);
    std::optional<std::string> decoded = decode(type, fmt::format("__value[{}]", key), key);
    if (!encoded.has_value() || !decoded.has_value()) {
      Parser::error(type->getSpan(),
                    fmt::format("`@derive(Json)` cannot convert field `{}` of type {}: use bool, "
                                "int, float, str, Json, a class that converts itself, and list, "
                                "dict<str, ...> and optionals of them",
                                name, type->getName()));
      return;
    }
    std::string const typeName = type->getName();
    encodeLines += fmt::format("    __out[{}] = {}\n", key, *encoded);
    std::string const decodedName = fmt::format("__f{}", index);
    if (field->getValue() != nullptr) {
      // A field with a default keeps it when the object does not have the key: its value
      // arrives as a list of none or one.
      decodeLines += fmt::format("    var {0}: list<{1}> = []\n    if __value.has({2}) {{\n"
                                 "      {0}.push(try {3})\n    }}\n",
                                 decodedName, typeName, key, *decoded);
      constructorParameters += fmt::format(", {}: list<{}>", decodedName, typeName);
      constructorBody += fmt::format("    if {0}.len() > 0 {{\n      self.{1} = {0}[0]\n    }}\n",
                                     decodedName, name);
    } else {
      decodeLines += fmt::format("    let {} = try {}\n", decodedName, *decoded);
      constructorParameters += fmt::format(", {}: {}", decodedName, typeName);
      constructorBody += fmt::format("    self.{} = {}\n", name, decodedName);
      memberwiseParameters +=
          fmt::format("{}{}: {}", memberwiseParameters.empty() ? "" : ", ", name, typeName);
      memberwiseBody += fmt::format("    self.{} = {}\n", name, name);
    }
    constructorArguments += ", " + decodedName;
    ++index;
  }

  std::string source = fmt::format(R"(class __DerivedJson {{
  func toJson() -> {0}.Json {{
    var __out: dict<str, {0}.JsonValue> = {{}}
{1}    return {0}.Json(__out)
  }}

  static func fromJson(__value: {0}.Json) throws {0}.JsonError -> {2} {{
    if not __value.isObject() {{
      throw {0}.typeError(__value, "", "an object")
    }}
{3}    return {2}({0}.__JsonFields(){4})
  }}

  private func new(__fields: {0}.__JsonFields{5}) {{
{6}  }}
{7})",
                                   alias, encodeLines, className, decodeLines, constructorArguments,
                                   constructorParameters, constructorBody, helpers);
  if (!hasConstructor) {
    // A class without a constructor is given the memberwise one; with the one above it would
    // not be.
    source += fmt::format("\n  func new({}) {{\n{}  }}\n", memberwiseParameters, memberwiseBody);
  }
  source += "}\n";

  auto buffer = llvm::MemoryBuffer::getMemBufferCopy(
      source, fmt::format("<@derive(Json) of {}>", className));
  unsigned const bufferId = diagnosticSpanSrcMgr->AddNewSourceBuffer(std::move(buffer), span.Start);
  Lexer lexer(diagnosticSpanSrcMgr);
  lexer.setSkipComments(true);
  lexer.scanAll();
  Parser written(lexer.tokensView(), true, diagnosticsOut, diagnosticSpanSrcMgr, bufferId,
                 fmt::format("<@derive(Json) of {}>", className));
  written.parse();
  Compound* tree = written.getAst();
  auto* derived = tree != nullptr && !tree->getChildren().empty()
                      ? llvm::dyn_cast<Class>(tree->getChildren()[0])
                      : nullptr;
  if (derived == nullptr) {
    Parser::error(span, "`@derive(Json)` could not write its methods");
    return;
  }
  for (auto& method : derived->takeMethods()) {
    method->markWrittenByDerive();
    methods.push_back(std::move(method));
  }
  usesJsonDerive = true;
}
