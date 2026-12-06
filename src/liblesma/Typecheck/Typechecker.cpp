#include "Typechecker.h"

#include <algorithm>
#include <filesystem>
#include <memory>
#include <optional>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/SMLoc.h"
#include "llvm/Support/SourceMgr.h"

#include "fmt/format.h"
#include "nameof.hpp"

#include "liblesma/AST/AST.h"
#include "liblesma/Common/IntegerLiteralParse.h"
#include "liblesma/Common/OperatorUtils.h"
#include "liblesma/Common/Stdlib.h"
#include "liblesma/Common/TypeCheckError.h"
#include "liblesma/Common/Utils.h"
#include "liblesma/Driver/AnalysisDiagnostic.h"
#include "liblesma/Frontend/Lexer.h"
#include "liblesma/Frontend/Parser.h"
#include "liblesma/Symbol/TypeUtils.h"
#include "liblesma/Token/TokenType.h"

namespace lesma {

auto Typechecker::isControlFlowTerminator(const Statement* stmt) -> bool {
  return stmt != nullptr && (llvm::dyn_cast_if_present<Return>(stmt) != nullptr ||
                             llvm::dyn_cast_if_present<Break>(stmt) != nullptr ||
                             llvm::dyn_cast_if_present<Continue>(stmt) != nullptr);
}

auto Typechecker::pathLeadsToEndWithoutReturn(const std::vector<Statement*>& statements,
                                              size_t index) -> bool {
  if (index >= statements.size()) {
    return true; // fell off the end
  }
  std::function<bool(const Expression*)> expressionFallsThrough = [&](const Expression* expr) {
    if (expr == nullptr) {
      return true;
    }
    if (expressionCallsStdlibBaseLesExit(const_cast<Expression*>(expr))) {
      return false;
    }
    if (auto const* blockExpr = llvm::dyn_cast_if_present<BlockExpr>(expr)) {
      bool bodyFallsThrough = blockExpr->getBody() == nullptr ||
                              pathLeadsToEndWithoutReturn(blockExpr->getBody()->getChildren(), 0);
      if (!bodyFallsThrough) {
        return false;
      }
      return expressionFallsThrough(blockExpr->getTailExpr());
    }
    if (auto const* matchExpr = llvm::dyn_cast_if_present<MatchExpr>(expr)) {
      for (const MatchArm& arm : matchExpr->getArms()) {
        if (expressionFallsThrough(arm.body.get())) {
          return true;
        }
      }
      return false;
    }
    return true;
  };
  Statement* s = statements[index];
  if (llvm::dyn_cast_if_present<Return>(s) != nullptr) {
    return false; // this path returns
  }
  if (auto* exprStmt = llvm::dyn_cast_if_present<ExpressionStatement>(s)) {
    if (!expressionFallsThrough(exprStmt->getExpression())) {
      return false; // noreturn (stdlib extern exit in base.les)
    }
  }
  if (auto* comp = llvm::dyn_cast_if_present<Compound>(s)) {
    // If inner block always returns, we never fall off it.
    if (!pathLeadsToEndWithoutReturn(comp->getChildren(), 0)) {
      return false;
    }
    return pathLeadsToEndWithoutReturn(statements, index + 1);
  }
  if (auto* ifStmt = llvm::dyn_cast_if_present<If>(s)) {
    const auto& blocks = ifStmt->getBlocks();
    const bool someBranchFallsThrough =
        std::any_of(blocks.begin(), blocks.end(), [this](Compound* block) {
          return pathLeadsToEndWithoutReturn(block->getChildren(), 0);
        });
    // Any branch that falls through continues with the following statements.
    // Without an else-branch, skipping the whole if also falls through.
    if (blocks.size() == 1U || someBranchFallsThrough) {
      return pathLeadsToEndWithoutReturn(statements, index + 1);
    }
    return false; // all branches return
  }
  if (llvm::dyn_cast_if_present<While>(s) != nullptr) {
    // Can skip loop (0 iterations) and reach next statement.
    return pathLeadsToEndWithoutReturn(statements, index + 1);
  }
  if (llvm::dyn_cast_if_present<ForIn>(s) != nullptr) {
    return pathLeadsToEndWithoutReturn(statements, index + 1);
  }
  // VarDecl, Assignment, ExpressionStatement, Break, Continue, Defer, etc.: fall through
  return pathLeadsToEndWithoutReturn(statements, index + 1);
}

auto Typechecker::bindingForbidsContentMutation(const Value* sym) -> bool {
  // A `let` list is immutable all the way down. A parameter cannot be rebound, but the caller's
  // list (like the caller's object, whose fields a parameter may already set) can be changed.
  return sym != nullptr && !sym->getMutability() &&
         sym->getDeclarationKind() != ValueDeclarationKind::PARAMETER;
}

auto Typechecker::blockAlwaysReturns(const Compound* body) -> bool {
  return !pathLeadsToEndWithoutReturn(body->getChildren(), 0);
}

auto Typechecker::visitExprWithExpectedType(std::unique_ptr<lesma::Value>& result,
                                            const Expression* node, Type* expected) -> void {
  expectedTypes.push_back(expected);
  result = node->accept(*this);
  expectedTypes.pop_back();
  checkIntegerLiteralFits(node, expected);
  if (!declarationPass && warningDiagnostics != nullptr && expected != nullptr &&
      result != nullptr) {
    Type* got = result->getType();
    if (got != nullptr && isAssignableTo(got, expected) &&
        isLossyImplicitConversion(got, expected)) {
      emitWarning(node->getSpan(),
                  fmt::format("Implicit conversion from {} to {} may lose precision",
                              got->toString(), expected->toString()));
    }
  }
}

auto Typechecker::checkIntegerLiteralFits(const Expression* node, Type* expected) -> void {
  // `let b: uint8 = 300` would silently keep the low bits.
  if (expected == nullptr || !expected->is(BaseType::TY_INT)) {
    return;
  }
  bool negated = false;
  const auto* literal = llvm::dyn_cast_if_present<Literal>(node);
  if (const auto* unary = llvm::dyn_cast_if_present<UnaryOp>(node);
      unary != nullptr && unary->getOperator() == TokenType::MINUS) {
    literal = llvm::dyn_cast_if_present<Literal>(unary->getExpression());
    negated = true;
  }
  if (literal == nullptr || literal->getType() != TokenType::INTEGER) {
    return;
  }
  std::optional<unsigned long long> const bits = parseLesmaIntegerLiteralBits(literal->getValue());
  unsigned const width = expected->getIntWidth();
  if (!bits.has_value() || width == 0U || width > 64U) {
    return;
  }
  bool const isSigned = expected->isSigned();
  unsigned long long const value = *bits;
  bool fits = true;
  if (!isSigned) {
    unsigned long long const max = width == 64U ? ~0ULL : (1ULL << width) - 1ULL;
    fits = (!negated || value == 0ULL) && value <= max;
  } else if (width < 64U) {
    unsigned long long const limit = 1ULL << (width - 1U); // |min|; max is one less
    fits = negated ? value <= limit : value < limit;
  }
  if (!fits) {
    throw TypeCheckError(node->getSpan(), "Integer literal {}{} does not fit in {}",
                         negated ? "-" : "", literal->getValue(), expected->toString());
  }
}

auto Typechecker::currentExpectedType() const -> Type* {
  if (expectedTypes.empty()) {
    return nullptr;
  }
  return expectedTypes.back();
}

auto Typechecker::currentFunctionRootScope() const -> SymbolTable* {
  if (functionScopeStack.empty()) {
    return nullptr;
  }
  return functionScopeStack.back();
}

auto Typechecker::getOrCreateLambdaCaptureShadow(Value* outerSym, const std::string& name,
                                                 llvm::SMRange span) -> Value* {
  if (currentFunction == nullptr || currentFunction->getBodyScope() == nullptr) {
    throw TypeCheckError(span, "Internal error: lambda capture outside lambda");
  }
  SymbolTable* body = currentFunction->getBodyScope();
  if (Value* shallow = body->lookupShallow(name); shallow != nullptr) {
    if (shallow->getClosureSlotOuter() != nullptr) {
      return shallow;
    }
    throw TypeCheckError(span, "Lambda capture '{}' conflicts with a parameter or local", name);
  }
  currentFunction->pushClosureCaptureOuterIfNew(outerSym);
  auto shadow = std::make_unique<Value>(name, outerSym->getType());
  shadow->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
  shadow->setDeclarationKind(ValueDeclarationKind::VARIABLE);
  shadow->setClosureSlotOuter(outerSym);
  shadow->setDeclarationSpan(span);
  shadow->setDeclarationFilePath(mainFilePath);
  Value* raw = shadow.get();
  body->insertSymbol(std::move(shadow));
  return raw;
}

auto Typechecker::lambdaCaptureShadowFor(Value* sym, const std::string& name, llvm::SMRange span)
    -> Value* {
  // A variable, loop variable or parameter of an enclosing function (not a module global) used
  // inside a lambda is captured: the lambda reads it through a shadow slot filled from its
  // environment.
  if (sym == nullptr || currentFunction == nullptr ||
      !currentFunction->getName().starts_with("__lambda_") ||
      (sym->getDeclarationKind() != ValueDeclarationKind::VARIABLE &&
       sym->getDeclarationKind() != ValueDeclarationKind::PARAMETER && !sym->isLoopVariable())) {
    return nullptr;
  }
  SymbolTable* foundScope = nullptr;
  for (SymbolTable* s = scope; s != nullptr && foundScope == nullptr; s = s->getParent()) {
    for (Value* candidate : s->getSymbols()) {
      if (candidate == sym) {
        foundScope = s;
        break;
      }
    }
  }
  if (foundScope == nullptr || foundScope->getParent() == nullptr) {
    return nullptr;
  }
  for (SymbolTable* s = foundScope; s != nullptr; s = s->getParent()) {
    if (s == currentFunctionRootScope()) {
      return nullptr; // declared inside this lambda
    }
  }
  return getOrCreateLambdaCaptureShadow(sym, name, span);
}

auto Typechecker::cacheType(std::unique_ptr<Type> type) -> Type* {
  typeCache.push_back(std::move(type));
  return typeCache.back().get();
}

auto Typechecker::typecheckBinaryOpResult(TokenType op, Type* leftTy, Type* rightTy,
                                          llvm::SMRange span) -> Type* {
  bool hasGeneric = leftTy->is(BaseType::TY_GENERIC) || rightTy->is(BaseType::TY_GENERIC);
  Type* unified = getExtendedType(leftTy, rightTy);
  auto tryOverload = [this, op, leftTy, rightTy, span]() -> Type* {
    auto operatorName = OperatorUtils::getBinaryOperatorName(op);
    if (!operatorName.has_value()) {
      return nullptr;
    }
    return resolveMethodReturnType(leftTy, std::string{*operatorName}, {rightTy}, span);
  };

  switch (op) {
  case TokenType::PLUS:
  case TokenType::MINUS:
  case TokenType::STAR:
  case TokenType::SLASH:
  case TokenType::MOD:
  case TokenType::POWER:
    if (hasGeneric) {
      return leftTy->is(BaseType::TY_GENERIC) ? leftTy : rightTy;
    }
    if (unified == nullptr) {
      if (Type* overloadedType = tryOverload(); overloadedType != nullptr) {
        return overloadedType;
      }
      throw TypeCheckError(span, "Operator {} not applicable to {} and {}", NAMEOF_ENUM(op),
                           leftTy->toString(), rightTy->toString());
    }
    if (!unified->is(BaseType::TY_INT) && !unified->isFloatingPoint()) {
      if (Type* overloadedType = tryOverload(); overloadedType != nullptr) {
        return overloadedType;
      }
      throw TypeCheckError(span, "Arithmetic operator requires numeric types");
    }
    return unified;
  case TokenType::AMPERSAND:
  case TokenType::PIPE:
  case TokenType::XOR:
    if (hasGeneric) {
      return leftTy->is(BaseType::TY_GENERIC) ? leftTy : rightTy;
    }
    if (unified == nullptr) {
      if (Type* overloadedType = tryOverload(); overloadedType != nullptr) {
        return overloadedType;
      }
      throw TypeCheckError(span, "Operator {} not applicable to {} and {}", NAMEOF_ENUM(op),
                           leftTy->toString(), rightTy->toString());
    }
    if (!unified->is(BaseType::TY_INT)) {
      if (Type* overloadedType = tryOverload(); overloadedType != nullptr) {
        return overloadedType;
      }
      throw TypeCheckError(span, "Bitwise operator requires integer types");
    }
    return unified;
  case TokenType::SHIFT_LEFT:
  case TokenType::SHIFT_RIGHT:
    if (hasGeneric) {
      return leftTy != nullptr ? leftTy : rightTy;
    }
    if (leftTy == nullptr || rightTy == nullptr || !leftTy->is(BaseType::TY_INT) ||
        !rightTy->is(BaseType::TY_INT)) {
      if (Type* overloadedType = tryOverload(); overloadedType != nullptr) {
        return overloadedType;
      }
      throw TypeCheckError(span, "Shift operator requires integer types");
    }
    return leftTy;
  case TokenType::EQUAL_EQUAL:
  case TokenType::BANG_EQUAL:
  case TokenType::GREATER:
  case TokenType::GREATER_EQUAL:
  case TokenType::LESS:
  case TokenType::LESS_EQUAL:
    if (!(op == TokenType::EQUAL_EQUAL || op == TokenType::BANG_EQUAL) ||
        (!leftTy->is(BaseType::TY_NULL) && !rightTy->is(BaseType::TY_NULL))) {
      if (Type* overloadedType = tryOverload(); overloadedType != nullptr) {
        return overloadedType;
      }
    }
    if ((op == TokenType::EQUAL_EQUAL || op == TokenType::BANG_EQUAL) &&
        leftTy->is(BaseType::TY_NULL) && rightTy->is(BaseType::TY_NULL)) {
      return types.primitive(BaseType::TY_BOOL);
    }
    if ((op == TokenType::EQUAL_EQUAL || op == TokenType::BANG_EQUAL) &&
        ((leftTy->is(BaseType::TY_NULL) && isNullableType(rightTy)) ||
         (rightTy->is(BaseType::TY_NULL) && isNullableType(leftTy)))) {
      return types.primitive(BaseType::TY_BOOL);
    }
    if ((op == TokenType::EQUAL_EQUAL || op == TokenType::BANG_EQUAL) && leftTy != nullptr &&
        rightTy != nullptr &&
        ((leftTy->is(BaseType::TY_PTR) && rightTy->is(BaseType::TY_INT)) ||
         (leftTy->is(BaseType::TY_INT) && rightTy->is(BaseType::TY_PTR)))) {
      return types.primitive(BaseType::TY_BOOL);
    }
    if (op == TokenType::EQUAL_EQUAL || op == TokenType::BANG_EQUAL) {
      // `T? == U`: null equals only null, otherwise the payloads compare as `T == U` would.
      auto singlePayload = [this](Type* t) -> Type* {
        Type* payload = getOptionalPayloadType(t);
        return payload != nullptr && !payload->is(BaseType::TY_UNION) ? payload : nullptr;
      };
      Type* leftPayload = singlePayload(leftTy);
      Type* rightPayload = singlePayload(rightTy);
      // A side that is not `T?` must not be another union either.
      bool const otherSideIsPlain = (leftPayload != nullptr || !leftTy->is(BaseType::TY_UNION)) &&
                                    (rightPayload != nullptr || !rightTy->is(BaseType::TY_UNION));
      if ((leftPayload != nullptr || rightPayload != nullptr) && otherSideIsPlain) {
        typecheckBinaryOpResult(op, leftPayload != nullptr ? leftPayload : leftTy,
                                rightPayload != nullptr ? rightPayload : rightTy, span);
        return types.primitive(BaseType::TY_BOOL);
      }
    }
    if (leftTy->isOneOf({BaseType::TY_ENUM, BaseType::TY_CLASS}) ||
        rightTy->isOneOf({BaseType::TY_ENUM, BaseType::TY_CLASS})) {
      if (leftTy != rightTy) {
        // `for c in "abc"` yields bytes: `c == "a"` compares a uint8 with a str.
        bool const byteAndStr = (leftTy->is(BaseType::TY_INT) && isStdStrClassType(rightTy)) ||
                                (rightTy->is(BaseType::TY_INT) && isStdStrClassType(leftTy));
        if (byteAndStr) {
          throw TypeCheckError(span,
                               "Cannot compare {} with {}: iterating a str yields its bytes, so "
                               "compare with a byte (`ord(\"a\")`, `s.byteAt(0)`) or use "
                               "`s.charAt(i)` to get a str",
                               leftTy->toString(), rightTy->toString());
        }
        throw TypeCheckError(span,
                             "Comparison requires operands of the same enum or class type, "
                             "got {} and {}",
                             leftTy->toString(), rightTy->toString());
      }
    }
    if ((op == TokenType::EQUAL_EQUAL || op == TokenType::BANG_EQUAL) &&
        (isAssignableTo(leftTy, rightTy) || isAssignableTo(rightTy, leftTy))) {
      return types.primitive(BaseType::TY_BOOL);
    }
    if (!hasGeneric && unified == nullptr && !leftTy->isEqual(rightTy)) {
      throw TypeCheckError(span, "Comparison requires compatible types: {} and {}",
                           leftTy->toString(), rightTy->toString());
    }
    return types.primitive(BaseType::TY_BOOL);
  case TokenType::AND:
  case TokenType::OR:
    if (!hasGeneric && (leftTy == nullptr || !leftTy->is(BaseType::TY_BOOL) || rightTy == nullptr ||
                        !rightTy->is(BaseType::TY_BOOL))) {
      throw TypeCheckError(span, "Logical operator requires Bool operands");
    }
    return types.primitive(BaseType::TY_BOOL);
  case TokenType::NULL_COALESCE: {
    Type* payloadType = getOptionalPayloadType(leftTy);
    if (payloadType == nullptr) {
      throw TypeCheckError(span, "Nil-coalescing requires an optional left operand, got {}",
                           leftTy != nullptr ? leftTy->toString() : "unknown");
    }
    if (rightTy == nullptr || !isAssignableTo(rightTy, payloadType) ||
        isLossyImplicitConversion(rightTy, payloadType)) {
      throw TypeCheckError(
          span, "Nil-coalescing default type {} does not match optional payload {}",
          rightTy != nullptr ? rightTy->toString() : "unknown", payloadType->toString());
    }
    return payloadType;
  }
  default:
    throw TypeCheckError(span, "Unsupported binary operator: {}", NAMEOF_ENUM(op));
  }
}

Typechecker::Typechecker()
    : rootScope(std::make_unique<SymbolTable>(nullptr)), scope(rootScope.get()) {}

Typechecker::Typechecker(std::string mainFilePath, GetExportsFn getExports,
                         std::vector<AnalysisDiagnostic>* warningDiagnosticsOut,
                         std::shared_ptr<llvm::SourceMgr> diagnosticUnitSourceMgrIn,
                         unsigned diagnosticUnitBufferIdIn, Timer* phaseTimerIn)
    : rootScope(std::make_unique<SymbolTable>(nullptr)), scope(rootScope.get()),
      mainFilePath(std::move(mainFilePath)), getExports(std::move(getExports)),
      phaseTimer(phaseTimerIn), warningDiagnostics(warningDiagnosticsOut),
      diagnosticUnitSourceMgr(std::move(diagnosticUnitSourceMgrIn)),
      diagnosticUnitBufferId(diagnosticUnitBufferIdIn) {}

void Typechecker::loadImplicitStdModule(const std::string& moduleFilename) {
  const std::string basePath = Stdlib::modulePath(moduleFilename);
  if (!mainFilePath.empty() && normalizeResolvedFilesystemPath(mainFilePath) == basePath) {
    return;
  }

  SymbolTable* baseScope = getOrTypecheckImport(basePath);
  if (baseScope == nullptr) {
    return;
  }

  auto* importType = cacheType(std::make_unique<Type>(BaseType::TY_IMPORT));
  importType->setDeclarationFilePath(basePath);
  for (auto* sym : baseScope->getSymbols()) {
    // Methods of exported classes (`file.text`, `dict.values`) are not names of the prelude: a
    // local `text` shadows nothing. (An enum's members are: `Ok(v)` names `Result.Ok`.)
    Type* const memberOf = sym->getMemberDeclaredInClass();
    if (!sym->isExported() || (memberOf != nullptr && memberOf->is(BaseType::TY_CLASS))) {
      continue;
    }
    const std::string& name = sym->getName();
    if (importedNameToSource.contains(name)) {
      continue;
    }
    // Nominal types need a TYPE_SYMBOL so `file.write` and `str` resolve as types; keep the
    // TY_IMPORT stub too so importedNameToSource / FuncCall logic still opens the defining scope.
    if (sym->getType()->isOneOf(
            {BaseType::TY_CLASS, BaseType::TY_ENUM, BaseType::TY_TRAIT_EXISTENTIAL})) {
      auto typeSym = std::make_unique<Value>(name, sym->getType());
      typeSym->setCategory(ValueCategory::TYPE_SYMBOL);
      typeSym->setDeclarationKind(sym->getDeclarationKind());
      typeSym->setExported(sym->isExported());
      typeSym->setGenericClassTemplate(sym->getGenericClassTemplate());
      typeSym->setDeclarationSpan(sym->getDeclarationSpan());
      typeSym->setDeclarationFilePath(sym->getDeclarationFilePath());
      scope->insertTypeRef(name, sym->getType());
      scope->insertSymbol(std::move(typeSym));
    }
    if (sym->getDeclarationKind() == ValueDeclarationKind::VARIABLE) {
      auto varSym = std::make_unique<Value>(name, sym->getType());
      varSym->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
      varSym->setDeclarationKind(ValueDeclarationKind::VARIABLE);
      varSym->setMutable(sym->getMutability());
      varSym->setDeclarationSpan(sym->getDeclarationSpan());
      varSym->setDeclarationFilePath(sym->getDeclarationFilePath());
      varSym->setExported(sym->isExported());
      scope->insertSymbol(std::move(varSym));
    }
    auto symbol = std::make_unique<Value>(name, importType);
    symbol->setCategory(ValueCategory::MODULE_SYMBOL);
    scope->insertSymbol(std::move(symbol));
    importedNameToSource[name] = std::make_pair(basePath, name);
  }
  // Non-exported classes/enums may appear in exported members' signatures; resolve them
  // via the same module path as for exported types (not added as top-level module names).
  for (auto* sym : baseScope->getSymbols()) {
    if (sym->isExported()) {
      continue;
    }
    if (!sym->getType()->isOneOf({BaseType::TY_ENUM, BaseType::TY_CLASS})) {
      continue;
    }
    const std::string& name = sym->getName();
    if (importedNameToSource.contains(name)) {
      continue;
    }
    importedNameToSource[name] = std::make_pair(basePath, name);
  }
}

void Typechecker::validateParameterDefaultOrdering(llvm::SMRange span,
                                                   const std::vector<Parameter*>& params) {
  bool seenDefault = false;
  for (Parameter* param : params) {
    if (param->defaultVal != nullptr) {
      seenDefault = true;
    } else if (seenDefault) {
      throw TypeCheckError(span, "Parameters without default values must appear before parameters "
                                 "with default values");
    }
  }
}

auto Typechecker::run(const Compound* ast) -> void {
  std::unique_ptr<lesma::Value> result;
  // Every module sees the prelude, except the prelude itself.
  if (!mainFileIsPrelude()) {
    loadImplicitStdModule(std::string(Stdlib::PRELUDE_FILE));
    registerTraitsFromImportedModule(result, Stdlib::preludePath());
  }
  classesPendingUnusedMemberDiagnosis.clear();
  declarationPass = true;
  result = ast->accept(*this);
  declarationPass = false;
  result = ast->accept(*this);
  for (auto& [blockScope, symbol] : hiddenBlockSymbols) {
    blockScope->unhideSymbol(symbol);
  }
  hiddenBlockSymbols.clear();
  if (warningDiagnostics != nullptr && rootScope != nullptr) {
    for (const Class* classNode : classesPendingUnusedMemberDiagnosis) {
      diagnoseUnusedNonExportedClassMembers(classNode);
    }
    classesPendingUnusedMemberDiagnosis.clear();
    checkUnusedBindingsInScope(rootScope.get());
  }
}

auto Typechecker::takeRootScope() -> std::unique_ptr<SymbolTable> {
  scope = nullptr;
  return std::move(rootScope);
}

auto Typechecker::takeTypeCache() -> std::vector<std::unique_ptr<Type>> {
  for (auto& [path, mod] : importedModuleCache) {
    (void) path;
    mergeImportedAnalysisTypeCachesInto(typeCache, mod);
  }
  if (rootScope != nullptr) {
    rootScope->releaseOwnedTypesInto(typeCache);
  }
  types.clear(); // the interned types leave with the cache
  return std::move(typeCache);
}

auto Typechecker::takeSpecializedTypeEnv()
    -> std::unordered_map<Type*, std::unordered_map<std::string, Type*>> {
  auto result = std::move(specializedTypeEnv);
  for (auto& [ty, env] : specializedTraitExistentialEnv) {
    result.insert_or_assign(ty, std::move(env));
  }
  specializedTraitExistentialEnv.clear();
  return result;
}

auto Typechecker::takeSpecializedTypeToTemplate() -> std::unordered_map<Type*, Type*> {
  return std::move(specializedTypeToTemplate);
}

auto Typechecker::takeSpecializedClassTypes() -> std::unordered_map<std::string, Type*> {
  return std::move(specializedClassTypes);
}

auto Typechecker::takeImportAliasToPath() -> ImportAliasMap { return std::move(importAliasToPath); }

auto Typechecker::takeImportedNameToSource() -> ImportedNameSourceMap {
  return std::move(importedNameToSource);
}

auto Typechecker::takeImportedModules()
    -> std::unordered_map<std::string, std::shared_ptr<ImportedModuleAnalysis>> {
  return std::move(importedModuleCache);
}

auto Typechecker::visit(const Statement* /*node*/) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  return result;
}
auto Typechecker::visit(const Expression* /*node*/) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  return result;
}
auto Typechecker::visit(const Else* /*node*/) -> std::unique_ptr<lesma::Value> {
  // The condition of an `else` arm: always true (codegen lowers it to `true` too). This used to
  // leave the previous condition's result in place, which the `if` check then read.
  return std::make_unique<Value>(types.primitive(BaseType::TY_BOOL));
}

auto Typechecker::visit(const Compound* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  bool precededByTerminator = false;
  unionNarrowingStack.emplace_back();
  size_t const followingStatementNarrowingIndex = unionNarrowingStack.size() - 1U;
  bool const topLevelDeclarations = declarationPass && scope == rootScope.get();
  if (topLevelDeclarations) {
    hoistClassDeclarations(node);
    deferTraitImplChecks = true;
  }
  // Top-level statements that failed before the functions and classes below them were declared.
  std::vector<Statement*> retryAfterDeclarations;
  for (Statement* elem : node->getChildren()) {
    if (precededByTerminator) {
      emitWarning(elem->getSpan(), "Unreachable code");
    }
    // A run of class declarations may refer to each other; anything else (top-level code calling
    // a trait default method, say) needs the classes' impls checked first.
    if (topLevelDeclarations && llvm::dyn_cast_if_present<Class>(elem) == nullptr) {
      runPendingTraitImplChecks(result);
    }
    if (topLevelDeclarations && isDeferrableTopLevelStatement(elem)) {
      if (!tryTopLevelStatementBeforeDeclarations(result, elem)) {
        retryAfterDeclarations.push_back(elem);
      }
      precededByTerminator = isControlFlowTerminator(elem);
      continue;
    }
    try {
      result = elem->accept(*this);
    } catch (const TypeCheckError& err) {
      recoverFromTypeError(err);
    }
    if (auto* ifStmt = llvm::dyn_cast_if_present<If>(elem)) {
      fillUnionNarrowingForFollowingStatements(
          result, ifStmt, unionNarrowingStack[followingStatementNarrowingIndex]);
    }
    precededByTerminator = isControlFlowTerminator(elem);
  }
  if (topLevelDeclarations) {
    runPendingTraitImplChecks(result);
    deferTraitImplChecks = false;
    for (Statement* elem : retryAfterDeclarations) {
      elem->setUsesLaterDeclarations(true);
      try {
        result = elem->accept(*this);
      } catch (const TypeCheckError& err) {
        recoverFromTypeError(err);
      }
    }
  }
  unionNarrowingStack.pop_back();
  return result;
}

auto Typechecker::isDeferrableTopLevelStatement(const Statement* stmt) -> bool {
  return llvm::isa_and_present<VarDecl, ExpressionStatement>(stmt);
}

auto Typechecker::tryTopLevelStatementBeforeDeclarations(std::unique_ptr<lesma::Value>& result,
                                                         Statement* stmt) -> bool {
  // An error can leave the visitors mid-way (a lambda's scope entered, narrowing pushed), so the
  // state they change is restored before the statement is retried.
  SymbolTable* const savedScope = scope;
  Value* const savedFunction = currentFunction;
  bool const savedInTopLevel = inTopLevel;
  auto savedGenerics = currentGenericTypes;
  size_t const savedFunctionScopes = functionScopeStack.size();
  size_t const savedExpectedTypes = expectedTypes.size();
  size_t const savedNarrowing = unionNarrowingStack.size();
  deferringTopLevelStatement = true;
  try {
    result = stmt->accept(*this);
    deferringTopLevelStatement = false;
    return true;
  } catch (const TypeCheckError&) {
    deferringTopLevelStatement = false;
    scope = savedScope;
    currentFunction = savedFunction;
    inTopLevel = savedInTopLevel;
    currentGenericTypes = std::move(savedGenerics);
    functionScopeStack.resize(savedFunctionScopes);
    expectedTypes.resize(savedExpectedTypes);
    unionNarrowingStack.resize(savedNarrowing);
    return false;
  }
}

auto Typechecker::visit(const VarDecl* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  std::vector<Literal*> const names = node->getVarLiterals();
  if (node->isExported() && names.size() > 1U) {
    throw TypeCheckError(node->getSpan(), "Cannot export destructuring declarations");
  }
  if (names.size() > 1U) {
    Type* declTupleType = nullptr;
    if (node->getType() != nullptr) {
      declTupleType = (result = node->getType()->accept(*this))->getType();
      if (declTupleType == nullptr || !declTupleType->is(BaseType::TY_TUPLE)) {
        throw TypeCheckError(
            node->getSpan(),
            "Destructuring declaration requires a tuple type or tuple initializer");
      }
      std::vector<Field*> const fields = declTupleType->getFields();
      if (fields.size() != names.size()) {
        throw TypeCheckError(node->getSpan(), "Tuple type has {} elements but {} names were given",
                             fields.size(), names.size());
      }
    }
    if (node->getValue() == nullptr) {
      throw TypeCheckError(node->getSpan(), "Destructuring declaration requires an initializer");
    }
    visitExprWithExpectedType(result, node->getValue(), declTupleType);
    Type* initType = result->getType();
    if (initType == nullptr || !initType->is(BaseType::TY_TUPLE)) {
      throw TypeCheckError(node->getSpan(),
                           "Destructuring requires a tuple on the right-hand side, got {}",
                           initType != nullptr ? initType->toString() : "unknown");
    }
    if (declTupleType != nullptr && !initType->isEqual(declTupleType)) {
      throw TypeCheckError(node->getSpan(),
                           "Initializer type {} does not match declared tuple type {}",
                           initType->toString(), declTupleType->toString());
    }
    std::vector<Field*> const rhsFields = initType->getFields();
    if (rhsFields.size() != names.size()) {
      throw TypeCheckError(node->getSpan(), "Tuple has {} elements but {} names were given",
                           rhsFields.size(), names.size());
    }
    std::vector<Value*> resolved;
    resolved.reserve(names.size());
    for (size_t i = 0; i < names.size(); ++i) {
      Type* elemTy = rhsFields[i]->type;
      auto symbol = std::make_unique<Value>(names[i]->getValue(), elemTy, SymbolState::INITIALIZED);
      symbol->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
      symbol->setDeclarationKind(ValueDeclarationKind::VARIABLE);
      symbol->setMutable(node->getMutability());
      symbol->setExported(node->isExported());
      symbol->setDeclarationSpan(names[i]->getSpan());
      symbol->setDeclarationFilePath(mainFilePath);
      resolved.push_back(symbol.get());
      warnShadowingFromEnclosing(names[i]->getValue(), names[i]->getSpan());
      insertBlockLocalSymbol(std::move(symbol));
    }
    node->setResolvedSymbols(std::move(resolved));
    return result;
  }

  Type* declType = nullptr;
  if (node->getType() != nullptr) {
    declType = (result = node->getType()->accept(*this))->getType();
  }
  if (node->getValue() != nullptr) {
    visitExprWithExpectedType(result, node->getValue(), declType);
    Type* initType = result->getType();
    if (declType != nullptr) {
      if (!isLosslesslyAssignableTo(initType, declType)) {
        throw TypeCheckError(node->getSpan(),
                             "Variable initializer type {} is not assignable "
                             "to declared type {}",
                             initType->toString(), declType->toString());
      }
    } else {
      declType = initType;
    }
  }
  if (declType == nullptr) {
    throw TypeCheckError(node->getSpan(), "Variable {} has no type and no initializer",
                         node->getIdentifier()->getValue());
  }
  // Typechecker does not allocate; we only register the symbol for lookup.
  auto symbol = std::make_unique<Value>(node->getIdentifier()->getValue(), declType,
                                        SymbolState::INITIALIZED);
  symbol->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
  symbol->setDeclarationKind(ValueDeclarationKind::VARIABLE);
  symbol->setMutable(node->getMutability());
  symbol->setExported(node->isExported());
  symbol->setDeclarationSpan(node->getIdentifier()->getSpan());
  symbol->setDeclarationFilePath(mainFilePath);
  if (declType != nullptr && declType->is(BaseType::TY_FUNCTION)) {
    symbol->setStoresFuncValuePair(true);
  }
  if (auto* lam = llvm::dyn_cast_if_present<LambdaExpr>(node->getValue())) {
    symbol->setOriginLambdaExpr(lam);
  }
  node->setResolvedSymbol(symbol.get());
  warnShadowingFromEnclosing(node->getIdentifier()->getValue(), node->getIdentifier()->getSpan());
  insertBlockLocalSymbol(std::move(symbol));
  return result;
}

auto Typechecker::visitBlockInOwnScope(const Compound* block) -> std::unique_ptr<lesma::Value> {
  // If/else and while bodies share the function's scope (lambdas declared in them are looked up
  // there), so the names a body declares are hidden when it ends: a later block may declare the
  // same name with another type, and code after the block sees the outer binding again. Codegen
  // rebinds per block the same way (Codegen::blockRebindings). Codegen looks the bindings up
  // by name in these scopes too, so run() makes them visible again when checking is done.
  blockDeclarations.push_back(BlockDeclarations{.scope = scope});
  auto finish = [this]() -> void {
    BlockDeclarations done = std::move(blockDeclarations.back());
    blockDeclarations.pop_back();
    for (Value* declared : done.declared) {
      done.scope->hideSymbol(declared);
      hiddenBlockSymbols.emplace_back(done.scope, declared);
    }
    for (Value* shadowed : done.shadowed) {
      done.scope->unhideSymbol(shadowed);
    }
  };
  try {
    auto result = block->accept(*this);
    finish();
    return result;
  } catch (...) {
    finish();
    throw;
  }
}

auto Typechecker::insertBlockLocalSymbol(std::unique_ptr<Value> symbol) -> void {
  if (!blockDeclarations.empty() && blockDeclarations.back().scope == scope) {
    BlockDeclarations& block = blockDeclarations.back();
    // A redeclaration shadows the earlier binding (of this scope) until the block ends.
    for (Value* earlier : scope->visibleSymbolsNamed(symbol->getName())) {
      if (std::ranges::find(block.declared, earlier) == block.declared.end() &&
          (earlier->getDeclarationKind() == ValueDeclarationKind::VARIABLE ||
           earlier->getDeclarationKind() == ValueDeclarationKind::PARAMETER)) {
        block.shadowed.push_back(earlier);
        scope->hideSymbol(earlier);
      }
    }
    block.declared.push_back(symbol.get());
  }
  scope->insertSymbol(std::move(symbol));
}

auto Typechecker::visit(const If* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  for (Expression* cond : node->getConds()) {
    try {
      result = cond->accept(*this);
      if (result->getType() != nullptr && !result->getType()->is(BaseType::TY_BOOL) &&
          !result->getType()->is(BaseType::TY_GENERIC)) {
        throw TypeCheckError(cond->getSpan(), "Condition must be Bool, got {}",
                             result->getType()->toString());
      }
      warnIfTrivialBoolCondition(cond);
    } catch (const TypeCheckError& err) {
      recoverFromTypeError(err);
    }
  }
  std::vector<Compound*> const blocks = node->getBlocks();
  for (unsigned bi = 0; bi < blocks.size(); ++bi) {
    std::unordered_map<UnionNarrowingStableKey, Type*, UnionNarrowingStableKeyHash,
                       UnionNarrowingStableKeyEq>
        narrowMap;
    fillUnionNarrowingForIfBlock(result, node, bi, narrowMap);
    bool const pushedNarrowing = !narrowMap.empty();
    if (pushedNarrowing) {
      unionNarrowingStack.push_back(std::move(narrowMap));
    }
    try {
      warnIfEmptyCompoundBody(blocks[bi], "if/else branch");
      result = visitBlockInOwnScope(blocks[bi]);
    } catch (const TypeCheckError& err) {
      recoverFromTypeError(err);
    }
    if (pushedNarrowing) {
      unionNarrowingStack.pop_back();
    }
  }
  return result;
}

auto Typechecker::visit(const While* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  try {
    result = node->getCond()->accept(*this);
    if (result->getType() != nullptr && !result->getType()->is(BaseType::TY_BOOL) &&
        !result->getType()->is(BaseType::TY_GENERIC)) {
      throw TypeCheckError(node->getCond()->getSpan(), "Condition must be Bool, got {}",
                           result->getType()->toString());
    }
    warnIfTrivialBoolCondition(node->getCond());
  } catch (const TypeCheckError& err) {
    recoverFromTypeError(err);
  }
  try {
    warnIfEmptyCompoundBody(node->getBlock(), "while body");
    result = visitBlockInOwnScope(node->getBlock());
  } catch (const TypeCheckError& err) {
    recoverFromTypeError(err);
  }
  return result;
}

auto Typechecker::visit(const ForIn* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  Type* iterableType = (result = node->getIterable()->accept(*this))->getType();
  Type* loopVarType = nullptr;
  auto peelPtr = [](Type* type) -> Type* {
    Type* t = type;
    while (t != nullptr && t->is(BaseType::TY_PTR) && t->getElementType() != nullptr) {
      t = t->getElementType();
    }
    return t;
  };
  auto getBufferIterableArrayFieldType = [this, peelPtr](Type* type) -> Type* {
    Type* t = peelPtr(type);
    if (t == nullptr || !t->is(BaseType::TY_CLASS) || !classDeclaresTrait(t, "Iterable")) {
      return nullptr;
    }
    auto fields = t->getFields();
    if (fields.empty() || fields.front()->type == nullptr ||
        !fields.front()->type->is(BaseType::TY_ARRAY)) {
      return nullptr;
    }
    return fields.front()->type;
  };
  if (iterableType != nullptr && iterableType->is(BaseType::TY_ARRAY) &&
      iterableType->getElementType() != nullptr) {
    loopVarType = iterableType->getElementType();
  } else if (Type* bufferType = getBufferIterableArrayFieldType(iterableType);
             bufferType != nullptr && bufferType->getElementType() != nullptr) {
    loopVarType = bufferType->getElementType();
  } else {
    auto loopItemTypeForNext = [this](Type* nextType) -> Type* {
      if (nextType == nullptr || !nextType->is(BaseType::TY_UNION)) {
        return nextType;
      }
      std::vector<Type*> nonNullMembers;
      bool sawNull = false;
      for (Type* member : nextType->getUnionMembers()) {
        if (member != nullptr && member->is(BaseType::TY_NULL)) {
          sawNull = true;
          continue;
        }
        if (member != nullptr) {
          nonNullMembers.push_back(member);
        }
      }
      if (!sawNull || nonNullMembers.empty()) {
        return nextType;
      }
      auto [canonical, displayName] =
          TypeUtils::canonicalizeUnionMembers(std::move(nonNullMembers));
      if (canonical.size() == 1U) {
        return canonical.front();
      }
      auto out = std::make_unique<Type>(BaseType::TY_UNION);
      out->setDisplayName(displayName);
      out->setUnionMembers(std::move(canonical));
      return cacheType(std::move(out));
    };
    Type* iteratorType = resolveMethodReturnType(iterableType, "iter", {}, node->getSpan());
    if (iteratorType == nullptr) {
      throw TypeCheckError(
          node->getIterable()->getSpan(),
          "For-in requires an array type, Iterable with __buffer-backed first field, "
          "or iter() returning Iterator (next), got {}",
          iterableType != nullptr ? iterableType->toString() : "unknown");
    }
    Type* nextType = resolveMethodReturnType(iteratorType, "next", {}, node->getSpan());
    if (nextType == nullptr) {
      throw TypeCheckError(node->getIterable()->getSpan(), "For-in iterator must define next()");
    }
    if (getOptionalPayloadType(nextType) == nullptr) {
      throw TypeCheckError(node->getIterable()->getSpan(),
                           "For-in iterator next() must return an optional item type");
    }
    Type* payloadType = getOptionalPayloadType(nextType);
    if (isNullableType(payloadType)) {
      throw TypeCheckError(node->getIterable()->getSpan(),
                           "For-in iterator next() payload type {} cannot be nullable because nil "
                           "marks the end of iteration",
                           payloadType->toString());
    }
    loopVarType = loopItemTypeForNext(nextType);
  }

  SymbolTable* child = scope->createChildBlock("for");
  node->setBodyScope(child);
  SymbolTable* savedScope = scope;
  scope = child;

  auto symbol = std::make_unique<Value>(node->getIdentifier()->getValue(), loopVarType,
                                        SymbolState::INITIALIZED);
  symbol->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
  symbol->setLoopVariable(true);
  symbol->setMutable(false);
  symbol->setDeclarationSpan(node->getIdentifier()->getSpan());
  symbol->setDeclarationFilePath(mainFilePath);
  node->getIdentifier()->setResolvedSymbol(symbol.get());
  scope->insertSymbol(std::move(symbol));

  warnIfEmptyCompoundBody(node->getBlock(), "for-in body");
  result = node->getBlock()->accept(*this);
  checkUnusedBindingsInScope(child);
  scope = savedScope;
  return result;
}

[[nodiscard]] auto Typechecker::cloneFieldForInheritance(Field* source) -> std::unique_ptr<Field> {
  std::unique_ptr<Field> nf;
  if (source->defaultValue != nullptr) {
    nf = std::make_unique<Field>(source->name, source->type,
                                 std::make_unique<Value>(*source->defaultValue));
  } else {
    nf = std::make_unique<Field>(source->name, source->type);
  }
  nf->setDeclarationSpan(source->getDeclarationSpan());
  nf->setDeclarationFilePath(source->getDeclarationFilePath());
  if (Value* declarationSymbol = source->getDeclarationSymbol()) {
    nf->setDeclarationSymbol(std::make_unique<Value>(*declarationSymbol));
  }
  return nf;
}

[[nodiscard]] auto Typechecker::findVarDeclWithName(const std::vector<VarDecl*>& fields,
                                                    const std::string& name) -> VarDecl* {
  for (VarDecl* v : fields) {
    if (v != nullptr && v->getIdentifier()->getValue() == name) {
      return v;
    }
  }
  return nullptr;
}

auto Typechecker::visit(const FuncDecl* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  auto savedGenerics = currentGenericTypes;
  SymbolTable* genericsScope = scope->createChildBlock("generics");
  scope = genericsScope;
  node->setGenericScope(genericsScope);
  for (const auto& param : node->getGenericParamDecls()) {
    auto* genericType = cacheType(std::make_unique<Type>(param.name));
    currentGenericTypes[param.name] = genericType;
  }
  insertGenericParamSymbols(genericsScope, node->getGenericParamDecls(), currentGenericTypes,
                            mainFilePath);
  if (node->getIsStatic() && node->getName() == "new") {
    throw TypeCheckError(node->getNameSpan(), "Constructor `new` cannot be declared `static`");
  }
  // A signature error is reported, and the part it concerns becomes `any`, so the function is
  // still declared: otherwise every call reported "Function not found" (and a method's error
  // dropped its whole class) on top of the real error.
  bool signatureHadError = false;
  auto reportSignatureError = [this, &signatureHadError](const TypeCheckError& err) {
    signatureHadError = true;
    recoverFromTypeError(err);
  };
  auto typeOrAnyOnError = [this, &result,
                           &reportSignatureError](const TypeExpr* typeExpr) -> Type* {
    try {
      return (result = typeExpr->accept(*this))->getType();
    } catch (const TypeCheckError& err) {
      reportSignatureError(err);
      return types.primitive(BaseType::TY_ANY);
    }
  };
  Type* returnType = wrapReturnTypeIfNominal(typeOrAnyOnError(node->getReturnType()));
  std::vector<std::unique_ptr<Field>> paramFields;
  std::vector<Type*> paramTypes;
  if (currentClassType != nullptr && !node->getIsStatic()) {
    Type* selfPtr = types.pointerTo(currentClassType);
    paramFields.push_back(std::make_unique<Field>("self", selfPtr));
    paramTypes.push_back(selfPtr);
  } else if (currentEnumType != nullptr && !node->getIsStatic()) {
    paramFields.push_back(std::make_unique<Field>("self", currentEnumType));
    paramTypes.push_back(currentEnumType);
  }
  validateParameterDefaultOrdering(node->getSpan(), node->getParameters());
  for (Parameter* param : node->getParameters()) {
    Type* nominalParamType = nullptr;
    if (param->type != nullptr) {
      nominalParamType = typeOrAnyOnError(param->type.get());
    }
    Type* defaultType = nullptr;
    // With the type written out, the default is checked in the definition pass, when everything
    // the file declares later (`s: Shape = Shape(2)` before `class Shape`) is known.
    bool const deferDefault =
        declarationPass && param->defaultVal != nullptr && nominalParamType != nullptr;
    if (param->defaultVal != nullptr && !deferDefault) {
      try {
        if (nominalParamType != nullptr) {
          visitExprWithExpectedType(result, param->defaultVal.get(), nominalParamType);
        } else {
          result = param->defaultVal->accept(*this);
          nominalParamType = result->getType();
        }
        defaultType = result->getType();
      } catch (const TypeCheckError& err) {
        reportSignatureError(err);
        nominalParamType =
            nominalParamType != nullptr ? nominalParamType : types.primitive(BaseType::TY_ANY);
      }
    } else if (nominalParamType == nullptr) {
      throw TypeCheckError(node->getSpan(), "Parameter {} has no type and no default value",
                           param->name);
    }
    Type* paramType = typeAsPtrIfClassForOverload(nominalParamType);
    if (defaultType != nullptr && !isLosslesslyAssignableTo(defaultType, paramType)) {
      reportSignatureError(
          TypeCheckError(param->defaultVal->getSpan(),
                         "Default value type {} is not assignable to parameter type {}",
                         defaultType->toString(), paramType->toString()));
    }
    paramTypes.push_back(paramType);
    std::unique_ptr<Field> field;
    if (param->defaultVal != nullptr) {
      field = std::make_unique<Field>(param->name, paramType, std::make_unique<Value>(paramType));
    } else {
      field = std::make_unique<Field>(param->name, paramType);
    }
    paramFields.push_back(std::move(field));
  }
  auto funcType = std::make_unique<Type>(BaseType::TY_FUNCTION, nullptr, std::move(paramFields));
  funcType->setReturnType(returnType);
  funcType->setVarArgs(node->getVarArgs());
  Type* funcTypePtr = cacheType(std::move(funcType));
  funcTypePtr->setGenericParams(node->getGenericParams());
  {
    std::vector<std::vector<std::string>> tb;
    tb.reserve(node->getGenericParamDecls().size());
    for (const auto& p : node->getGenericParamDecls()) {
      tb.push_back(p.traitBounds);
    }
    funcTypePtr->setGenericParamTraitBounds(std::move(tb));
  }
  SymbolTable* insertScope =
      currentMethodInsertScope != nullptr ? currentMethodInsertScope : scope->getParent();
  Value* funcSymbol = nullptr;
  if (!declarationPass) {
    funcSymbol = node->getResolvedSymbol();
  }
  if (funcSymbol == nullptr) {
    funcSymbol = insertScope->lookupFunction(node->getName(), paramTypes,
                                             FunctionLookupKind::OVERLOAD_IDENTITY, nullptr,
                                             nullptr, node->getGenericParams().size());
    // Same name and parameters is not the same function when another class (or none) declares
    // it: a free `make(v: int)` beside a `static func make(v: int)` is a separate function.
    Type* const memberOwner = currentClassType != nullptr ? currentClassType : currentEnumType;
    Type* const foundOwner =
        funcSymbol != nullptr ? funcSymbol->getMemberDeclaredInClass() : nullptr;
    if (funcSymbol != nullptr && ((memberOwner == nullptr) != (foundOwner == nullptr) ||
                                  (memberOwner != nullptr && !foundOwner->isEqual(memberOwner)))) {
      funcSymbol = nullptr;
    }
  }
  bool const effectiveFuncExported = (currentClassType != nullptr || currentEnumType != nullptr)
                                         ? currentClassExported
                                         : node->isExported();

  if (declarationPass) {
    if (funcSymbol == nullptr) {
      auto declaredFunc = std::make_unique<Value>(node->getName(), funcTypePtr);
      declaredFunc->setCategory(ValueCategory::CALLABLE_SYMBOL);
      declaredFunc->setDeclarationKind((currentClassType != nullptr || currentEnumType != nullptr)
                                           ? ValueDeclarationKind::METHOD
                                           : ValueDeclarationKind::FUNCTION);
      declaredFunc->setExported(effectiveFuncExported);
      if (currentClassType != nullptr || currentEnumType != nullptr) {
        declaredFunc->setPrivateMember(node->getIsPrivate());
        declaredFunc->setMemberDeclaredInClass(currentClassType != nullptr ? currentClassType
                                                                           : currentEnumType);
      }
      declaredFunc->setDeclarationSpan(node->getNameSpan());
      declaredFunc->setDeclarationFilePath(mainFilePath);
      declaredFunc->setStaticMethod(node->getIsStatic());
      // This exact overload (a lookup could find a same-signature function of another owner).
      funcSymbol = declaredFunc.get();
      insertScope->insertSymbol(std::move(declaredFunc));
      // Set resolvedSymbol immediately after we get the symbol for this exact overload
      if (funcSymbol != nullptr) {
        node->setResolvedSymbol(funcSymbol);
      }
    } else {
      funcSymbol->setType(funcTypePtr);
      funcSymbol->setDeclarationKind((currentClassType != nullptr || currentEnumType != nullptr)
                                         ? ValueDeclarationKind::METHOD
                                         : ValueDeclarationKind::FUNCTION);
      funcSymbol->setExported(effectiveFuncExported);
      if (currentClassType != nullptr || currentEnumType != nullptr) {
        funcSymbol->setPrivateMember(node->getIsPrivate());
        funcSymbol->setMemberDeclaredInClass(currentClassType != nullptr ? currentClassType
                                                                         : currentEnumType);
      }
      funcSymbol->setStaticMethod(node->getIsStatic());
      funcSymbol->setDeclarationSpan(node->getNameSpan());
      funcSymbol->setDeclarationFilePath(mainFilePath);
      // Set resolvedSymbol for existing symbol (this exact overload)
      node->setResolvedSymbol(funcSymbol);
    }

    if (signatureHadError && funcSymbol != nullptr) {
      functionsWithSignatureErrors.insert(funcSymbol);
    }
    if (funcSymbol != nullptr && funcSymbol->getBodyScope() == nullptr) {
      SymbolTable* child = scope->createChildBlock("function");
      funcSymbol->setBodyScope(child);
      SymbolTable* savedScopePtr = scope;
      scope = child;
      const size_t paramOffset =
          (currentClassType != nullptr || currentEnumType != nullptr) && !node->getIsStatic() ? 1U
                                                                                              : 0U;
      for (size_t i = 0; i < node->getParameters().size(); ++i) {
        Parameter* param = node->getParameters()[i];
        auto paramSymbol = std::make_unique<Value>(param->name, paramTypes[paramOffset + i]);
        paramSymbol->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
        paramSymbol->setDeclarationKind(ValueDeclarationKind::PARAMETER);
        paramSymbol->setDeclarationSpan(param->nameSpan);
        paramSymbol->setDeclarationFilePath(mainFilePath);
        if (paramTypes[paramOffset + i] != nullptr &&
            paramTypes[paramOffset + i]->is(BaseType::TY_FUNCTION)) {
          paramSymbol->setStoresFuncValuePair(true);
        }
        param->setResolvedSymbol(paramSymbol.get());
        warnShadowingFromEnclosing(param->name, param->nameSpan);
        scope->insertSymbol(std::move(paramSymbol));
      }
      scope = savedScopePtr;
    }
  } else {
    currentFunction = funcSymbol;
    if (currentFunction == nullptr) {
      throw TypeCheckError(node->getSpan(), "Function not found during definition pass: {}",
                           node->getName());
    }
    // Set resolvedSymbol in definition pass (should already be set in declaration pass, but ensure
    // it)
    node->setResolvedSymbol(currentFunction);
    scope = currentFunction->getBodyScope();
    functionScopeStack.push_back(scope);
    inTopLevel = false;
    auto savedTraitBounds = currentGenericParamTraitBounds;
    currentGenericParamTraitBounds.clear();
    for (const auto& p : node->getGenericParamDecls()) {
      currentGenericParamTraitBounds[p.name] = p.traitBounds;
    }
    // A stdlib function whose code comes from the stdlib's shipped objects: its body is
    // neither generated nor checked (generic code is instantiated by the program, so it is).
    bool const skipBody =
        node->isBodySkipped() || (skipStdlibFunctionBodies && node->getBody() != nullptr &&
                                  currentGenericTypes.empty() && mainFileIsStdlib());
    if (skipBody) {
      skippedFunctionBodies = true;
    }
    // With a broken signature the body would only repeat errors about the `any` stand-ins.
    bool const checkBody = !skipBody && node->getBody() != nullptr &&
                           !functionsWithSignatureErrors.contains(currentFunction);
    if (checkBody) {
      result = node->getBody()->accept(*this);
      checkUnusedBindingsInScope(scope);
    }
    currentGenericParamTraitBounds = std::move(savedTraitBounds);
    Type* funcReturnType = currentFunction->getType()->getReturnType();
    if (checkBody && funcReturnType != nullptr && !funcReturnType->is(BaseType::TY_VOID) &&
        !blockAlwaysReturns(node->getBody())) {
      throw TypeCheckError(node->getSpan(), "Non-void function may reach end without returning");
    }
    scope = scope->getParent();
    currentFunction = nullptr;
    functionScopeStack.pop_back();
    inTopLevel = true;
  }
  scope = scope->getParent(); // pop generics scope so generic param names are not visible to outer
                              // lookups
  currentGenericTypes = std::move(savedGenerics);
  return result;
}

auto Typechecker::visit(const ExternFuncDecl* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  if (!declarationPass) {
    return result;
  }
  auto savedGenerics = currentGenericTypes;
  SymbolTable* genericsScope = scope->createChildBlock("generics");
  scope = genericsScope;
  node->setGenericScope(genericsScope);
  for (const auto& param : node->getGenericParamDecls()) {
    auto* genericType = cacheType(std::make_unique<Type>(param.name));
    currentGenericTypes[param.name] = genericType;
  }
  insertGenericParamSymbols(genericsScope, node->getGenericParamDecls(), currentGenericTypes,
                            mainFilePath);
  result = node->getReturnType()->accept(*this);
  Type* returnType = wrapReturnTypeIfNominal(result->getType());
  std::vector<std::unique_ptr<Field>> paramFields;
  std::vector<Type*> paramTypes;
  validateParameterDefaultOrdering(node->getSpan(), node->getParameters());
  for (Parameter* param : node->getParameters()) {
    Type* nominalParamType = nullptr;
    if (param->type != nullptr) {
      nominalParamType = (result = param->type->accept(*this))->getType();
    }
    if (param->defaultVal != nullptr) {
      if (nominalParamType != nullptr) {
        Type* expectedForDefault = nominalParamType;
        // Match codegen: extern params use pointer-to-class; defaults must check against that type
        // so overload resolution agrees with Codegen::visit(ExternFuncDecl).
        if (expectedForDefault->is(BaseType::TY_CLASS)) {
          expectedForDefault = types.pointerTo(expectedForDefault);
        }
        visitExprWithExpectedType(result, param->defaultVal.get(), expectedForDefault);
      } else {
        nominalParamType = (result = param->defaultVal->accept(*this))->getType();
      }
    } else if (nominalParamType == nullptr) {
      throw TypeCheckError(node->getSpan(), "Parameter {} has no type and no default value",
                           param->name);
    }
    Type* paramType = typeAsPtrIfClassForOverload(nominalParamType);
    if (param->defaultVal != nullptr && !isLosslesslyAssignableTo(result->getType(), paramType)) {
      throw TypeCheckError(param->defaultVal->getSpan(),
                           "Default value type {} is not assignable to parameter type {}",
                           result->getType()->toString(), paramType->toString());
    }
    paramTypes.push_back(paramType);
    if (param->defaultVal != nullptr) {
      paramFields.push_back(
          std::make_unique<Field>(param->name, paramType, std::make_unique<Value>(paramType)));
    } else {
      paramFields.push_back(std::make_unique<Field>(param->name, paramType));
    }
  }
  auto funcType = std::make_unique<Type>(BaseType::TY_FUNCTION, nullptr, std::move(paramFields));
  funcType->setReturnType(returnType);
  funcType->setVarArgs(node->getVarArgs());
  Type* funcTypePtr = cacheType(std::move(funcType));
  funcTypePtr->setGenericParams(node->getGenericParams());
  {
    std::vector<std::vector<std::string>> tb;
    tb.reserve(node->getGenericParamDecls().size());
    for (const auto& p : node->getGenericParamDecls()) {
      tb.push_back(p.traitBounds);
    }
    funcTypePtr->setGenericParamTraitBounds(std::move(tb));
  }
  Value* existingFunc = scope->getParent()->lookupFunction(node->getName(), paramTypes);
  if (existingFunc == nullptr) {
    auto funcSymbol = std::make_unique<Value>(node->getName(), funcTypePtr);
    funcSymbol->setCategory(ValueCategory::CALLABLE_SYMBOL);
    funcSymbol->setDeclarationKind(ValueDeclarationKind::FUNCTION);
    funcSymbol->setExported(node->isExported());
    funcSymbol->setDeclarationSpan(node->getNameSpan());
    funcSymbol->setDeclarationFilePath(mainFilePath);
    scope->getParent()->insertSymbol(
        std::move(funcSymbol)); // insert into enclosing scope, not generics
    existingFunc = scope->getParent()->lookupFunction(node->getName(), paramTypes);
  } else {
    existingFunc->setType(funcTypePtr);
    existingFunc->setDeclarationKind(ValueDeclarationKind::FUNCTION);
    existingFunc->setExported(node->isExported());
    existingFunc->setDeclarationSpan(node->getNameSpan());
    existingFunc->setDeclarationFilePath(mainFilePath);
  }
  if (existingFunc != nullptr) {
    node->setResolvedSymbol(existingFunc);
  }
  if (existingFunc != nullptr && existingFunc->getBodyScope() == nullptr) {
    SymbolTable* child = scope->createChildBlock("extern_function");
    existingFunc->setBodyScope(child);
    SymbolTable* savedScopePtr = scope;
    scope = child;
    for (size_t i = 0; i < node->getParameters().size(); ++i) {
      Parameter* param = node->getParameters()[i];
      auto paramSymbol = std::make_unique<Value>(param->name, paramTypes[i]);
      paramSymbol->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
      paramSymbol->setDeclarationKind(ValueDeclarationKind::PARAMETER);
      paramSymbol->setDeclarationSpan(param->nameSpan);
      paramSymbol->setDeclarationFilePath(mainFilePath);
      param->setResolvedSymbol(paramSymbol.get());
      scope->insertSymbol(std::move(paramSymbol));
    }
    scope = savedScopePtr;
  }
  scope = scope->getParent(); // pop generics scope
  currentGenericTypes = std::move(savedGenerics);
  return result;
}

auto Typechecker::compoundToBinaryOp(TokenType op) -> std::optional<TokenType> {
  switch (op) {
  case TokenType::PLUS_EQUAL:
    return TokenType::PLUS;
  case TokenType::MINUS_EQUAL:
    return TokenType::MINUS;
  case TokenType::STAR_EQUAL:
    return TokenType::STAR;
  case TokenType::SLASH_EQUAL:
    return TokenType::SLASH;
  case TokenType::MOD_EQUAL:
    return TokenType::MOD;
  case TokenType::POWER_EQUAL:
    return TokenType::POWER;
  case TokenType::AMPERSAND_EQUAL:
    return TokenType::AMPERSAND;
  case TokenType::PIPE_EQUAL:
    return TokenType::PIPE;
  case TokenType::XOR_EQUAL:
    return TokenType::XOR;
  case TokenType::SHIFT_LEFT_EQUAL:
    return TokenType::SHIFT_LEFT;
  case TokenType::SHIFT_RIGHT_EQUAL:
    return TokenType::SHIFT_RIGHT;
  default:
    return std::nullopt;
  }
}

auto Typechecker::visit(const Assignment* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  TokenType assignOp = node->getOperator();
  std::optional<TokenType> binaryOp = compoundToBinaryOp(assignOp);
  auto validateNullCoalesceAssignment = [this, node](Type* targetType, Type* rhsType,
                                                     std::string_view targetKind) {
    Type* payloadType = getOptionalPayloadType(targetType);
    if (payloadType == nullptr) {
      throw TypeCheckError(node->getSpan(),
                           "Null-coalescing assignment requires {} to have an "
                           "optional type",
                           targetKind);
    }
    if (rhsType == nullptr || !isAssignableTo(rhsType, payloadType) ||
        isLossyImplicitConversion(rhsType, payloadType)) {
      throw TypeCheckError(node->getSpan(),
                           "Null-coalescing assignment value type {} is not assignable to {} "
                           "optional payload type {}",
                           rhsType != nullptr ? rhsType->toString() : "void", targetKind,
                           payloadType->toString());
    }
  };

  if (auto* lit = llvm::dyn_cast_if_present<Literal>(node->getLeftHandSide())) {
    Value* sym = scope->lookup(lit->getValue());
    if (sym == nullptr) {
      throw TypeCheckError(node->getSpan(), "Variable not found: {}", lit->getValue());
    }
    if (!sym->getMutability()) {
      throw TypeCheckError(node->getSpan(), "Cannot assign to immutable variable {}",
                           lit->getValue());
    }
    // A top-level variable assigned inside a function or lambda lives in module storage, as when
    // it is read there.
    noteModuleVariableUse(lit->getValue(), sym);
    if (binaryOp.has_value()) {
      markValueRead(sym);
    }
    Type* lhsType = sym->getType();
    Type* rhsExpectedType = lhsType;
    if (assignOp == TokenType::NULL_COALESCE_EQUAL) {
      rhsExpectedType = getOptionalPayloadType(lhsType);
      if (rhsExpectedType == nullptr) {
        throw TypeCheckError(node->getSpan(),
                             "Null-coalescing assignment requires variable {} to have an optional "
                             "type",
                             lit->getValue());
      }
    }
    visitExprWithExpectedType(result, node->getRightHandSide(), rhsExpectedType);
    Type* rhsType = result->getType();
    if (binaryOp.has_value()) {
      Type* resultType = typecheckBinaryOpResult(*binaryOp, lhsType, rhsType, node->getSpan());
      if (!isLosslesslyAssignableTo(resultType, lhsType)) {
        throw TypeCheckError(
            node->getSpan(),
            "Compound assignment result type {} is not assignable to variable of type {}",
            resultType->toString(), lhsType->toString());
      }
    } else {
      if (assignOp == TokenType::NULL_COALESCE_EQUAL) {
        validateNullCoalesceAssignment(lhsType, rhsType, "variable");
      } else if (assignOp != TokenType::EQUAL) {
        throw TypeCheckError(node->getSpan(), "Unsupported assignment operator: {}",
                             NAMEOF_ENUM(assignOp));
      } else if (!isLosslesslyAssignableTo(rhsType, lhsType)) {
        throw TypeCheckError(node->getSpan(), "Cannot assign type {} to variable of type {}",
                             rhsType->toString(), lhsType->toString());
      }
    }
    invalidateUnionNarrowingForSymbol(sym);
    return result;
  }
  if (llvm::dyn_cast_if_present<DotOp>(node->getLeftHandSide()) != nullptr) {
    auto* dotLhs = static_cast<DotOp*>(node->getLeftHandSide());
    if (auto* dot = llvm::dyn_cast_if_present<DotOp>(node->getLeftHandSide())) {
      if (auto* leftLit = llvm::dyn_cast_if_present<Literal>(dot->getLeft())) {
        if (leftLit->getType() == TokenType::IDENTIFIER &&
            importAliasToPath.contains(leftLit->getValue())) {
          if (auto* rightLit = llvm::dyn_cast_if_present<Literal>(dot->getRight())) {
            if (rightLit->getType() == TokenType::IDENTIFIER) {
              SymbolTable* imp = getOrTypecheckImport(importAliasToPath[leftLit->getValue()]);
              if (imp != nullptr) {
                Value* globalSym = imp->lookup(rightLit->getValue());
                if (globalSym != nullptr &&
                    globalSym->getDeclarationKind() == ValueDeclarationKind::VARIABLE &&
                    globalSym->isExported() && !globalSym->getMutability()) {
                  throw TypeCheckError(node->getSpan(), "Cannot assign to immutable variable {}",
                                       rightLit->getValue());
                }
              }
            }
          }
        }
      }
    }
    Type* lhsType = (result = node->getLeftHandSide()->accept(*this))->getType();
    Type* targetType = assignmentStorageTypeForDotLhs(result, dotLhs, lhsType);
    Type* rhsExpectedType = targetType;
    if (assignOp == TokenType::NULL_COALESCE_EQUAL) {
      rhsExpectedType = getOptionalPayloadType(targetType);
      if (rhsExpectedType == nullptr) {
        throw TypeCheckError(node->getSpan(),
                             "Null-coalescing assignment requires field target to have an "
                             "optional type");
      }
    }
    visitExprWithExpectedType(result, node->getRightHandSide(), rhsExpectedType);
    Type* rhsType = result->getType();
    if (binaryOp.has_value()) {
      Type* resultType = typecheckBinaryOpResult(*binaryOp, targetType, rhsType, node->getSpan());
      if (targetType != nullptr && !isLosslesslyAssignableTo(resultType, targetType)) {
        throw TypeCheckError(
            node->getSpan(),
            "Compound assignment result type {} is not assignable to field of type {}",
            resultType->toString(), targetType->toString());
      }
    } else {
      if (assignOp == TokenType::NULL_COALESCE_EQUAL) {
        validateNullCoalesceAssignment(targetType, rhsType, "field");
      } else if (assignOp != TokenType::EQUAL) {
        throw TypeCheckError(node->getSpan(), "Unsupported assignment operator: {}",
                             NAMEOF_ENUM(assignOp));
      } else if (targetType != nullptr && !isLosslesslyAssignableTo(rhsType, targetType)) {
        throw TypeCheckError(node->getSpan(), "Cannot assign type {} to field of type {}",
                             rhsType->toString(), targetType->toString());
      }
    }
    invalidateUnionNarrowingForSymbol(rootStorageSymbolForAssignmentLhs(node->getLeftHandSide()));
    return result;
  }
  if (auto* subscript = llvm::dyn_cast_if_present<SubscriptOp>(node->getLeftHandSide())) {
    if (auto* baseLit = llvm::dyn_cast_if_present<Literal>(subscript->getLeft())) {
      Value* sym = scope->lookup(baseLit->getValue());
      if (bindingForbidsContentMutation(sym)) {
        throw TypeCheckError(node->getSpan(), "Cannot assign through immutable variable {}",
                             baseLit->getValue());
      }
    }
    Type* baseType = (result = subscript->getLeft()->accept(*this))->getType();
    Type* indexType = (result = subscript->getIndex()->accept(*this))->getType();
    if (baseType != nullptr && baseType->is(BaseType::TY_ARRAY) &&
        baseType->getElementType() != nullptr) {
      result = node->getLeftHandSide()->accept(*this);
      Type* targetType = baseType->getElementType();
      Type* rhsExpectedType = targetType;
      if (assignOp == TokenType::NULL_COALESCE_EQUAL) {
        rhsExpectedType = getOptionalPayloadType(targetType);
        if (rhsExpectedType == nullptr) {
          throw TypeCheckError(node->getSpan(),
                               "Null-coalescing assignment requires list element type to be "
                               "optional");
        }
      }
      visitExprWithExpectedType(result, node->getRightHandSide(), rhsExpectedType);
      Type* rhsType = result->getType();
      if (binaryOp.has_value()) {
        Type* resultType = typecheckBinaryOpResult(*binaryOp, targetType, rhsType, node->getSpan());
        if (targetType != nullptr && !isLosslesslyAssignableTo(resultType, targetType)) {
          throw TypeCheckError(
              node->getSpan(),
              "Compound assignment result type {} is not assignable to list element type {}",
              resultType->toString(), targetType->toString());
        }
      } else {
        if (assignOp == TokenType::NULL_COALESCE_EQUAL) {
          validateNullCoalesceAssignment(targetType, rhsType, "list element");
        } else if (assignOp != TokenType::EQUAL) {
          throw TypeCheckError(node->getSpan(), "Unsupported assignment operator: {}",
                               NAMEOF_ENUM(assignOp));
        } else if (targetType != nullptr && !isLosslesslyAssignableTo(rhsType, targetType)) {
          throw TypeCheckError(node->getSpan(), "Cannot assign type {} to list element of type {}",
                               rhsType->toString(), targetType->toString());
        }
      }
      invalidateUnionNarrowingForSymbol(rootStorageSymbolForAssignmentLhs(node->getLeftHandSide()));
      return result;
    }

    if (binaryOp.has_value()) {
      Type* lhsType = resolveMethodReturnType(
          baseType, std::string{OperatorUtils::SUBSCRIPT_GET_NAME}, {indexType}, node->getSpan());
      if (lhsType == nullptr) {
        throw TypeCheckError(node->getSpan(), "Operator [] not found for assignment target");
      }
      visitExprWithExpectedType(result, node->getRightHandSide(), lhsType);
      Type* rhsType = result->getType();
      Type* resultType = typecheckBinaryOpResult(*binaryOp, lhsType, rhsType, node->getSpan());
      if (resolveMethodReturnType(baseType, std::string{OperatorUtils::SUBSCRIPT_SET_NAME},
                                  {indexType, resultType}, node->getSpan()) == nullptr) {
        throw TypeCheckError(node->getSpan(), "Operator []= not found for assignment target");
      }
    } else {
      if (assignOp == TokenType::NULL_COALESCE_EQUAL) {
        Type* lhsType = resolveMethodReturnType(
            baseType, std::string{OperatorUtils::SUBSCRIPT_GET_NAME}, {indexType}, node->getSpan());
        if (lhsType == nullptr) {
          throw TypeCheckError(node->getSpan(), "Operator [] not found for assignment target");
        }
        Type* payloadType = getOptionalPayloadType(lhsType);
        if (payloadType == nullptr) {
          throw TypeCheckError(node->getSpan(),
                               "Null-coalescing assignment requires subscript target to have an "
                               "optional type");
        }
        visitExprWithExpectedType(result, node->getRightHandSide(), payloadType);
        Type* rhsType = result->getType();
        validateNullCoalesceAssignment(lhsType, rhsType, "subscript target");
        auto hasSetter = [this, baseType, indexType, node](Type* valueType) -> bool {
          try {
            return resolveMethodReturnType(baseType, std::string{OperatorUtils::SUBSCRIPT_SET_NAME},
                                           {indexType, valueType}, node->getSpan()) != nullptr;
          } catch (const TypeCheckError&) {
            return false;
          }
        };
        if (!hasSetter(rhsType) && !hasSetter(lhsType)) {
          throw TypeCheckError(node->getSpan(), "Operator []= not found for assignment target");
        }
      } else if (assignOp != TokenType::EQUAL) {
        throw TypeCheckError(node->getSpan(), "Unsupported assignment operator: {}",
                             NAMEOF_ENUM(assignOp));
      } else {
        Type* rhsType = (result = node->getRightHandSide()->accept(*this))->getType();
        if (resolveMethodReturnType(baseType, std::string{OperatorUtils::SUBSCRIPT_SET_NAME},
                                    {indexType, rhsType}, node->getSpan()) == nullptr) {
          throw TypeCheckError(node->getSpan(), "Operator []= not found for assignment target");
        }
      }
    }
    invalidateUnionNarrowingForSymbol(rootStorageSymbolForAssignmentLhs(node->getLeftHandSide()));
    return result;
  }
  if (auto* deref = llvm::dyn_cast_if_present<UnaryOp>(node->getLeftHandSide());
      deref != nullptr && deref->getOperator() == TokenType::STAR) {
    typecheckStoreThroughPointer(result, node, deref, binaryOp);
    return result;
  }
  throw TypeCheckError(node->getSpan(), "Invalid assignment target");
}

auto Typechecker::typecheckStoreThroughPointer(std::unique_ptr<lesma::Value>& result,
                                               const Assignment* node, const UnaryOp* deref,
                                               std::optional<TokenType> binaryOp) -> void {
  Type* pointerType = (result = deref->getExpression()->accept(*this))->getType();
  if (pointerType == nullptr || !pointerType->is(BaseType::TY_PTR) ||
      !pointerType->isRawPointer()) {
    throw TypeCheckError(deref->getSpan(), "Storing through `*` requires a raw pointer, got {}",
                         pointerType != nullptr ? pointerType->toString() : "void");
  }
  // Raw memory holds plain values: a managed value (str, list, class, ...) stored there would
  // escape reference counting.
  Type* targetType = pointerType->getElementType();
  bool const plainPointee = targetType->isOneOf({BaseType::TY_INT, BaseType::TY_FLOAT,
                                                 BaseType::TY_FLOAT32, BaseType::TY_BOOL}) ||
                            targetType->isRawPointer();
  if (!plainPointee) {
    throw TypeCheckError(deref->getSpan(),
                         "Cannot store through a pointer to {}: only integer, float, bool and "
                         "raw pointer values can be stored through `*`",
                         targetType->toString());
  }
  TokenType const assignOp = node->getOperator();
  if (assignOp == TokenType::NULL_COALESCE_EQUAL) {
    throw TypeCheckError(node->getSpan(),
                         "Null-coalescing assignment requires an optional target, got {}",
                         targetType->toString());
  }
  visitExprWithExpectedType(result, node->getRightHandSide(), targetType);
  Type* rhsType = result->getType();
  if (binaryOp.has_value()) {
    Type* resultType = typecheckBinaryOpResult(*binaryOp, targetType, rhsType, node->getSpan());
    if (!isLosslesslyAssignableTo(resultType, targetType)) {
      throw TypeCheckError(node->getSpan(),
                           "Compound assignment result type {} is not assignable to pointee "
                           "type {}",
                           resultType->toString(), targetType->toString());
    }
  } else if (assignOp != TokenType::EQUAL) {
    throw TypeCheckError(node->getSpan(), "Unsupported assignment operator: {}",
                         NAMEOF_ENUM(assignOp));
  } else if (!isLosslesslyAssignableTo(rhsType, targetType)) {
    throw TypeCheckError(node->getSpan(), "Cannot assign type {} through a pointer to {}",
                         rhsType != nullptr ? rhsType->toString() : "void", targetType->toString());
  }
}
auto Typechecker::visit(const Break* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  (void) node;
  // We don't track break targets in typecheck; Codegen will enforce.
  return result;
}

auto Typechecker::visit(const Continue* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  (void) node;
  return result;
}

auto Typechecker::visit(const Return* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  if (currentFunction == nullptr) {
    throw TypeCheckError(node->getSpan(), "Return not allowed outside function");
  }
  Type* expected = currentFunction->getType()->getReturnType();
  if (node->getValue() == nullptr) {
    if (expected == nullptr || !expected->is(BaseType::TY_VOID)) {
      throw TypeCheckError(node->getSpan(), "Return type does not match: expected {}, got void",
                           expected != nullptr ? expected->toString() : "?");
    }
    return result;
  }
  visitExprWithExpectedType(result, node->getValue(), expected);
  if (!isLosslesslyAssignableTo(result->getType(), expected)) {
    throw TypeCheckError(node->getSpan(), "Return type does not match: expected {}, got {}",
                         expected->toString(), result->getType()->toString());
  }
  return result;
}

auto Typechecker::visit(const Defer* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  result = node->getStatement()->accept(*this);
  return result;
}

auto Typechecker::visit(const UnimplementedStatement* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  emitWarning(node->getSpan(), std::string("Unimplemented: ") + node->getMessage());
  throw TypeCheckError(node->getSpan(), "{}", node->getMessage());
}

auto Typechecker::visit(const ExpressionStatement* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  result = node->getExpression()->accept(*this);
  return result;
}

auto Typechecker::visit(const LambdaExpr* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  auto savedGenerics = currentGenericTypes;
  SymbolTable* genericsScope = nullptr;
  SymbolTable* savedScopeBeforeGenerics = scope;
  if (!node->getGenericParamDecls().empty()) {
    genericsScope = scope->createChildBlock("lambda_generics");
    scope = genericsScope;
    for (const auto& param : node->getGenericParamDecls()) {
      auto* genericType = cacheType(std::make_unique<Type>(param.name));
      currentGenericTypes[param.name] = genericType;
    }
    insertGenericParamSymbols(genericsScope, node->getGenericParamDecls(), currentGenericTypes,
                              mainFilePath);
  }

  std::vector<std::unique_ptr<Field>> paramFields;
  std::vector<Type*> paramTypes;
  for (Parameter* param : node->getParameters()) {
    if (param->defaultVal != nullptr) {
      throw TypeCheckError(param->nameSpan, "Lambda parameters cannot have default values");
    }
    if (param->type == nullptr) {
      throw TypeCheckError(param->nameSpan, "Lambda parameter {} requires an explicit type",
                           param->name);
    }
    result = param->type->accept(*this);
    Type* paramType = typeAsPtrIfClassForOverload(result->getType());
    paramTypes.push_back(paramType);
    paramFields.push_back(std::make_unique<Field>(param->name, paramType));
  }

  Type* returnType = nullptr;
  if (node->getReturnType() != nullptr) {
    result = node->getReturnType()->accept(*this);
    returnType = wrapReturnTypeIfNominal(result->getType());
  }

  auto funcType = std::make_unique<Type>(BaseType::TY_FUNCTION, nullptr, std::move(paramFields));
  if (returnType != nullptr) {
    funcType->setReturnType(returnType);
  }
  Type* funcTypePtr = cacheType(std::move(funcType));
  funcTypePtr->setGenericParams(node->getGenericParams());
  if (!node->getGenericParamDecls().empty()) {
    std::vector<std::vector<std::string>> tb;
    tb.reserve(node->getGenericParamDecls().size());
    for (const auto& p : node->getGenericParamDecls()) {
      tb.push_back(p.traitBounds);
    }
    funcTypePtr->setGenericParamTraitBounds(std::move(tb));
  }

  auto lambdaName = fmt::format("__lambda_{}", lambdaCounter++);
  auto lambdaSymbol = std::make_unique<Value>(lambdaName, funcTypePtr);
  lambdaSymbol->setCategory(ValueCategory::CALLABLE_SYMBOL);
  lambdaSymbol->setDeclarationKind(ValueDeclarationKind::FUNCTION);
  lambdaSymbol->setDeclarationSpan(node->getSpan());
  lambdaSymbol->setDeclarationFilePath(mainFilePath);
  SymbolTable* lambdaBodyScope = scope->createChildBlock("lambda");
  lambdaSymbol->setBodyScope(lambdaBodyScope);
  lambdaSymbol->clearClosureCaptureOuters();
  savedScopeBeforeGenerics->insertSymbol(std::move(lambdaSymbol));
  Value* lambdaSymbolPtr = savedScopeBeforeGenerics->lookup(lambdaName);
  if (lambdaSymbolPtr == nullptr) {
    throw TypeCheckError(node->getSpan(), "Internal error creating lambda symbol");
  }
  node->setResolvedSymbol(lambdaSymbolPtr);

  SymbolTable* savedScope = scope;
  scope = lambdaBodyScope;
  for (size_t i = 0; i < node->getParameters().size(); ++i) {
    Parameter* param = node->getParameters()[i];
    auto paramSymbol = std::make_unique<Value>(param->name, paramTypes[i]);
    paramSymbol->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
    paramSymbol->setDeclarationKind(ValueDeclarationKind::PARAMETER);
    paramSymbol->setDeclarationSpan(param->nameSpan);
    paramSymbol->setDeclarationFilePath(mainFilePath);
    if (paramTypes[i] != nullptr && paramTypes[i]->is(BaseType::TY_FUNCTION)) {
      paramSymbol->setStoresFuncValuePair(true);
    }
    param->setResolvedSymbol(paramSymbol.get());
    scope->insertSymbol(std::move(paramSymbol));
  }

  Value* savedFunction = currentFunction;
  bool const savedTopLevel = inTopLevel;
  currentFunction = lambdaSymbolPtr;
  functionScopeStack.push_back(scope);
  inTopLevel = false;
  // A lambda sees the enclosing function's bounds (`x.encode()` on its T: Codec); its own type
  // parameters shadow them.
  auto savedTraitBounds = currentGenericParamTraitBounds;
  for (const auto& p : node->getGenericParamDecls()) {
    currentGenericParamTraitBounds[p.name] = p.traitBounds;
  }
  if (node->isExpressionBody()) {
    if (returnType != nullptr) {
      visitExprWithExpectedType(result, node->getExpressionBody(), returnType);
    } else {
      // The expected type is the lambda's own (function) type, not its body's.
      visitExprWithExpectedType(result, node->getExpressionBody(), nullptr);
      returnType = wrapReturnTypeIfNominal(result->getType());
      lambdaSymbolPtr->getType()->setReturnType(returnType);
    }
  } else if (!declarationPass && node->getBlockBody() != nullptr) {
    if (returnType == nullptr) {
      returnType = types.primitive(BaseType::TY_VOID);
      lambdaSymbolPtr->getType()->setReturnType(returnType);
    }
    // Statements in the body are not checked against the lambda's own (function) type.
    expectedTypes.push_back(nullptr);
    result = node->getBlockBody()->accept(*this);
    expectedTypes.pop_back();
    if (returnType != nullptr && !returnType->is(BaseType::TY_VOID) &&
        !blockAlwaysReturns(node->getBlockBody())) {
      throw TypeCheckError(node->getSpan(), "Non-void lambda may reach end without returning");
    }
  } else if (returnType == nullptr) {
    returnType = types.primitive(BaseType::TY_VOID);
    lambdaSymbolPtr->getType()->setReturnType(returnType);
  }

  currentGenericParamTraitBounds = std::move(savedTraitBounds);
  functionScopeStack.pop_back();
  currentFunction = savedFunction;
  inTopLevel = savedTopLevel;
  scope = savedScope;
  if (genericsScope != nullptr) {
    scope = genericsScope->getParent();
    currentGenericTypes = std::move(savedGenerics);
  }
  if (!node->getGenericParamDecls().empty() &&
      !lambdaSymbolPtr->getClosureCaptureOuters().empty()) {
    throw TypeCheckError(node->getSpan(),
                         "Generic lambdas that capture outer variables are not supported yet");
  }
  result = std::make_unique<Value>(*lambdaSymbolPtr);
  return result;
}

auto Typechecker::visit(const BinaryOp* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  result = node->getLeft()->accept(*this);
  std::unique_ptr<Value> left = std::move(result);
  bool pushedConditionNarrowing = false;
  if (node->getOperator() == TokenType::AND || node->getOperator() == TokenType::OR) {
    std::unordered_map<UnionNarrowingStableKey, Type*, UnionNarrowingStableKeyHash,
                       UnionNarrowingStableKeyEq>
        conditionNarrowing;
    bool const assumeLeftTrue = node->getOperator() == TokenType::AND;
    collectUnionNarrowingForConditionAssumption(result, node->getLeft(), assumeLeftTrue,
                                                conditionNarrowing);
    if (!conditionNarrowing.empty()) {
      unionNarrowingStack.push_back(std::move(conditionNarrowing));
      pushedConditionNarrowing = true;
    }
  }
  if (Type* payload = node->getOperator() == TokenType::NULL_COALESCE
                          ? getOptionalPayloadType(left->getType())
                          : nullptr;
      payload != nullptr) {
    // `find(k) ?? []`: the default is typed by the optional's payload, as an initializer is by a
    // declared type.
    visitExprWithExpectedType(result, node->getRight(), payload);
  } else {
    result = node->getRight()->accept(*this);
  }
  if (pushedConditionNarrowing) {
    unionNarrowingStack.pop_back();
  }
  std::unique_ptr<Value> right = std::move(result);
  auto getNullableStorageTypeForComparison = [this, &result](const Expression* expr,
                                                             Type* currentType) -> Type* {
    if (expr == nullptr || currentType == nullptr || isNullableType(currentType)) {
      return nullptr;
    }
    if (Value* root = rootStorageSymbolForAssignmentLhs(const_cast<Expression*>(expr));
        root != nullptr && root->getType() != nullptr && isNullableType(root->getType())) {
      return root->getType();
    }
    if (auto const* dot = llvm::dyn_cast_if_present<DotOp>(expr)) {
      Type* storageType =
          assignmentStorageTypeForDotLhs(result, const_cast<DotOp*>(dot), currentType);
      if (storageType != nullptr && isNullableType(storageType)) {
        return storageType;
      }
    }
    return nullptr;
  };
  auto const* leftNullLit = llvm::dyn_cast_if_present<Literal>(node->getLeft());
  auto const* rightNullLit = llvm::dyn_cast_if_present<Literal>(node->getRight());
  bool const leftIsNull = leftNullLit != nullptr && leftNullLit->getType() == TokenType::NIL;
  bool const rightIsNull = rightNullLit != nullptr && rightNullLit->getType() == TokenType::NIL;
  Type* leftTypeForCheck = left->getType();
  Type* rightTypeForCheck = right->getType();
  bool emitAlwaysFalseWarning = false;
  bool emitAlwaysTrueWarning = false;
  if (node->getOperator() == TokenType::EQUAL_EQUAL ||
      node->getOperator() == TokenType::BANG_EQUAL) {
    if (rightIsNull) {
      if (Type* nullableStorage =
              getNullableStorageTypeForComparison(node->getLeft(), left->getType())) {
        leftTypeForCheck = nullableStorage;
        emitAlwaysFalseWarning = node->getOperator() == TokenType::EQUAL_EQUAL;
        emitAlwaysTrueWarning = node->getOperator() == TokenType::BANG_EQUAL;
      }
    } else if (leftIsNull) {
      if (Type* nullableStorage =
              getNullableStorageTypeForComparison(node->getRight(), right->getType())) {
        rightTypeForCheck = nullableStorage;
        emitAlwaysFalseWarning = node->getOperator() == TokenType::EQUAL_EQUAL;
        emitAlwaysTrueWarning = node->getOperator() == TokenType::BANG_EQUAL;
      }
    }
  }
  Type* resultType = typecheckBinaryOpResult(node->getOperator(), leftTypeForCheck,
                                             rightTypeForCheck, node->getSpan());
  if (emitAlwaysFalseWarning) {
    emitWarning(node->getSpan(), "Comparison is always false after flow narrowing");
  } else if (emitAlwaysTrueWarning) {
    emitWarning(node->getSpan(), "Comparison is always true after flow narrowing");
  }
  auto extractConstantShiftCount = [](const Expression* expr) -> std::optional<long long> {
    if (auto const* lit = llvm::dyn_cast_if_present<Literal>(expr)) {
      if (lit->getType() == TokenType::INTEGER) {
        if (auto v = parseLesmaIntegerLiteral(lit->getValue())) {
          return *v;
        }
        throw TypeCheckError(expr->getSpan(), "Invalid shift count literal");
      }
      return std::nullopt;
    }
    if (auto const* unary = llvm::dyn_cast_if_present<UnaryOp>(expr)) {
      if (unary->getOperator() != TokenType::MINUS) {
        return std::nullopt;
      }
      auto const* lit = llvm::dyn_cast_if_present<Literal>(unary->getExpression());
      if (lit == nullptr || lit->getType() != TokenType::INTEGER) {
        return std::nullopt;
      }
      if (auto v = parseLesmaIntegerLiteral(lit->getValue())) {
        return -*v;
      }
      throw TypeCheckError(expr->getSpan(), "Invalid shift count literal");
    }
    return std::nullopt;
  };
  if ((node->getOperator() == TokenType::SLASH || node->getOperator() == TokenType::MOD) &&
      left->getType() != nullptr && right->getType() != nullptr &&
      !left->getType()->is(BaseType::TY_GENERIC) && !right->getType()->is(BaseType::TY_GENERIC)) {
    auto* zeroLit = llvm::dyn_cast_if_present<Literal>(node->getRight());
    if (zeroLit != nullptr && zeroLit->getType() == TokenType::INTEGER) {
      auto const z = parseLesmaIntegerLiteral(zeroLit->getValue());
      if (z.has_value() && *z == 0) {
        Type* unified = getExtendedType(left->getType(), right->getType());
        if (unified != nullptr && unified->is(BaseType::TY_INT)) {
          throw TypeCheckError(node->getSpan(), "Division or remainder by zero");
        }
      }
    }
  }
  if ((node->getOperator() == TokenType::SHIFT_LEFT ||
       node->getOperator() == TokenType::SHIFT_RIGHT) &&
      resultType != nullptr && resultType->is(BaseType::TY_INT) && left->getType() != nullptr &&
      right->getType() != nullptr && !left->getType()->is(BaseType::TY_GENERIC) &&
      !right->getType()->is(BaseType::TY_GENERIC)) {
    if (auto count = extractConstantShiftCount(node->getRight()); count.has_value()) {
      if (*count < 0 || static_cast<unsigned long long>(*count) >= resultType->getIntWidth()) {
        throw TypeCheckError(node->getSpan(), "Shift count {} is out of range for {}-bit integer",
                             *count, resultType->getIntWidth());
      }
    }
  }
  result = std::make_unique<Value>(resultType);
  return result;
}

auto Typechecker::visit(const SubscriptOp* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  node->setLspFlowSensitiveType(nullptr);
  auto applyFlowNarrowing = [this, node, &result]() {
    if (result != nullptr) {
      if (Type* narrowed = lookupUnionNarrowedType(node)) {
        result->setType(narrowed);
        node->setLspFlowSensitiveType(narrowed);
      }
    }
  };
  Type* baseType = (result = node->getLeft()->accept(*this))->getType();
  Type* indexType = (result = node->getIndex()->accept(*this))->getType();
  if (baseType != nullptr && baseType->is(BaseType::TY_TUPLE)) {
    auto* idxLit = llvm::dyn_cast_if_present<Literal>(node->getIndex());
    if (idxLit == nullptr || idxLit->getType() != TokenType::INTEGER) {
      throw TypeCheckError(node->getIndex()->getSpan(),
                           "Tuple index must be a non-negative integer literal");
    }
    long long idxVal = 0;
    if (auto idxOpt = parseLesmaIntegerLiteral(idxLit->getValue())) {
      idxVal = *idxOpt;
    } else {
      throw TypeCheckError(node->getIndex()->getSpan(), "Invalid tuple index literal");
    }
    if (idxVal < 0) {
      throw TypeCheckError(node->getIndex()->getSpan(), "Tuple index must be non-negative");
    }
    std::vector<Field*> const fields = baseType->getFields();
    auto const idx = static_cast<size_t>(idxVal);
    if (idx >= fields.size()) {
      throw TypeCheckError(node->getSpan(), "Invalid index on type {}", baseType->toString());
    }
    if (indexType == nullptr || !indexType->is(BaseType::TY_INT)) {
      throw TypeCheckError(node->getIndex()->getSpan(), "Tuple index must be int, got {}",
                           indexType != nullptr ? indexType->toString() : "unknown");
    }
    result = std::make_unique<Value>(fields[idx]->type);
    applyFlowNarrowing();
    return result;
  }
  if (baseType != nullptr && baseType->is(BaseType::TY_ARRAY) &&
      baseType->getElementType() != nullptr) {
    if (indexType == nullptr || !indexType->is(BaseType::TY_INT)) {
      throw TypeCheckError(node->getIndex()->getSpan(), "List index must be int, got {}",
                           indexType != nullptr ? indexType->toString() : "unknown");
    }
    if (auto* idxLit = llvm::dyn_cast_if_present<Literal>(node->getIndex());
        idxLit != nullptr && idxLit->getType() == TokenType::INTEGER) {
      long long idxVal = 0;
      if (auto idxOpt = parseLesmaIntegerLiteral(idxLit->getValue())) {
        idxVal = *idxOpt;
      } else {
        throw TypeCheckError(node->getIndex()->getSpan(), "Invalid list index literal");
      }
      if (idxVal < 0) {
        throw TypeCheckError(node->getIndex()->getSpan(), "List index must be non-negative");
      }
    }
    result = std::make_unique<Value>(baseType->getElementType());
    applyFlowNarrowing();
    return result;
  }
  Type* overloadType = resolveMethodReturnType(
      baseType, std::string{OperatorUtils::SUBSCRIPT_GET_NAME}, {indexType}, node->getSpan());
  if (overloadType == nullptr) {
    throw TypeCheckError(node->getSpan(), "Subscript requires an array type or operator [], got {}",
                         baseType != nullptr ? baseType->toString() : "unknown");
  }
  result = std::make_unique<Value>(overloadType);
  applyFlowNarrowing();
  return result;
}

auto Typechecker::visit(const MatchExpr* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  Type* scrutineeType = (result = node->getScrutinee()->accept(*this))->getType();
  if (scrutineeType == nullptr) {
    throw TypeCheckError(node->getSpan(), "match requires a scrutinee with a known type");
  }
  bool const enumScrutinee = scrutineeType->is(BaseType::TY_ENUM);
  std::string enumBaseName;
  if (enumScrutinee) {
    Type* templateEnumType = scrutineeType;
    if (auto it = specializedTypeToTemplate.find(scrutineeType);
        it != specializedTypeToTemplate.end()) {
      templateEnumType = it->second;
    }
    enumBaseName = templateEnumType->getDisplayName();
    if (enumBaseName.empty()) {
      enumBaseName = scrutineeType->getDisplayName();
    }
    if (size_t anglePos = enumBaseName.find('<'); anglePos != std::string::npos) {
      enumBaseName = enumBaseName.substr(0, anglePos);
    }
  }

  const auto& arms = node->getArms();
  if (arms.empty()) {
    throw TypeCheckError(node->getSpan(), "match requires at least one arm");
  }

  std::vector<bool> seenVariants(enumScrutinee ? scrutineeType->getEnumVariants().size() : 0U,
                                 false);
  bool catchAllSeen = false;
  bool usesEnumDispatch = enumScrutinee;
  Type* expectedType = currentExpectedType();
  Type* matchResultType = nullptr;
  std::function<bool(const Expression*)> expressionFallsThrough = [&](const Expression* expr) {
    if (expr == nullptr) {
      return true;
    }
    if (expressionCallsStdlibBaseLesExit(const_cast<Expression*>(expr))) {
      return false;
    }
    if (auto const* blockExpr = llvm::dyn_cast_if_present<BlockExpr>(expr)) {
      bool bodyFallsThrough = blockExpr->getBody() == nullptr ||
                              pathLeadsToEndWithoutReturn(blockExpr->getBody()->getChildren(), 0);
      if (!bodyFallsThrough) {
        return false;
      }
      return expressionFallsThrough(blockExpr->getTailExpr());
    }
    if (auto const* matchExpr = llvm::dyn_cast_if_present<MatchExpr>(expr)) {
      for (const MatchArm& nestedArm : matchExpr->getArms()) {
        if (expressionFallsThrough(nestedArm.body.get())) {
          return true;
        }
      }
      return false;
    }
    return true;
  };

  for (size_t armIndex = 0; armIndex < arms.size(); ++armIndex) {
    const MatchArm& arm = arms[armIndex];
    Type* armType = nullptr;
    {
      SymbolTable* savedScope = scope;
      SymbolTable* armScope = scope->createChildBlock("match_arm");
      arm.bodyScope = armScope;
      struct MatchArmScopeGuard {
        Typechecker* typechecker;
        SymbolTable* savedScope;

        ~MatchArmScopeGuard() { typechecker->scope = savedScope; }
      } armScopeGuard{this, savedScope};
      scope = armScope;

      const MatchPattern& pattern = arm.pattern;
      if (catchAllSeen) {
        throw TypeCheckError(pattern.span, "No match arms are allowed after a catch-all arm");
      }

      if (pattern.kind == MatchPatternKind::WILDCARD || pattern.kind == MatchPatternKind::ELSE_) {
        if (!pattern.bindings.empty()) {
          throw TypeCheckError(pattern.span, "Wildcard match arm cannot bind payload names");
        }
        if (pattern.valueExpr != nullptr) {
          throw TypeCheckError(pattern.span, "Catch-all match arm cannot have a value pattern");
        }
        if (catchAllSeen) {
          throw TypeCheckError(pattern.span, "Duplicate catch-all match arm");
        }
        if (armIndex + 1U != arms.size()) {
          throw TypeCheckError(pattern.span, "Catch-all match arm must be the final arm");
        }
        catchAllSeen = true;
        usesEnumDispatch = usesEnumDispatch && enumScrutinee;
      } else if (pattern.kind == MatchPatternKind::VARIANT) {
        if (!enumScrutinee) {
          throw TypeCheckError(pattern.span, "Enum variant patterns require an enum scrutinee");
        }
        if (!pattern.enumName.empty() && pattern.enumName != enumBaseName) {
          throw TypeCheckError(pattern.span, "Match arm enum {} does not match scrutinee enum {}",
                               pattern.enumName, enumBaseName);
        }
        int variantIndex = TypeUtils::findIndexInEnumVariants(scrutineeType, pattern.variantName);
        if (variantIndex < 0) {
          throw TypeCheckError(pattern.span, "Unknown enum variant {} for {}", pattern.variantName,
                               scrutineeType->toString());
        }
        if (seenVariants[static_cast<size_t>(variantIndex)]) {
          throw TypeCheckError(pattern.span, "Duplicate match arm for variant {}",
                               pattern.variantName);
        }
        seenVariants[static_cast<size_t>(variantIndex)] = true;
        EnumVariant* variant = scrutineeType->getEnumVariants()[static_cast<size_t>(variantIndex)];
        if (variant == nullptr) {
          throw TypeCheckError(pattern.span, "Invalid enum variant {}", pattern.variantName);
        }
        if (pattern.bindings.size() != variant->payloadTypes.size()) {
          throw TypeCheckError(
              pattern.span, "Match arm for variant {} expects {} payload binding(s), got {}",
              pattern.variantName, variant->payloadTypes.size(), pattern.bindings.size());
        }
        for (size_t i = 0; i < pattern.bindings.size(); ++i) {
          if (pattern.bindings[i] == "_") {
            continue;
          }
          auto bindingSym = std::make_unique<Value>(pattern.bindings[i], variant->payloadTypes[i]);
          bindingSym->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
          bindingSym->setDeclarationKind(ValueDeclarationKind::VARIABLE);
          bindingSym->setDeclarationSpan(pattern.span);
          bindingSym->setDeclarationFilePath(mainFilePath);
          warnShadowingFromEnclosing(pattern.bindings[i], pattern.span);
          scope->insertSymbol(std::move(bindingSym));
        }
        pattern.resolvedEnumType = scrutineeType;
        pattern.resolvedVariantIndex = static_cast<unsigned>(variantIndex);
      } else {
        usesEnumDispatch = false;
        if (!pattern.bindings.empty()) {
          throw TypeCheckError(pattern.span, "Value match arms cannot bind payload names");
        }
        if (pattern.valueExpr == nullptr) {
          throw TypeCheckError(pattern.span, "Value match arm is missing its pattern expression");
        }
        visitExprWithExpectedType(result, pattern.valueExpr.get(), scrutineeType);
        Type* patternType = result->getType();
        if (patternType == nullptr) {
          throw TypeCheckError(pattern.span, "Match pattern value has unknown type");
        }
        (void) typecheckBinaryOpResult(TokenType::EQUAL_EQUAL, scrutineeType, patternType,
                                       pattern.valueExpr->getSpan());
        pattern.resolvedValueType = patternType;
      }

      visitExprWithExpectedType(result, arm.body.get(), expectedType);
      armType = result->getType();
    }
    bool armFallsThrough = expressionFallsThrough(arm.body.get());

    if (armType == nullptr && armFallsThrough) {
      throw TypeCheckError(arm.body->getSpan(), "Match arm has unknown result type");
    }
    if (armType != nullptr && expectedType == nullptr) {
      if (matchResultType == nullptr) {
        matchResultType = armType;
      } else if (Type* unified = getExtendedType(matchResultType, armType); unified != nullptr) {
        matchResultType = unified;
      } else if (isAssignableTo(armType, matchResultType)) {
        // Keep accumulated matchResultType (armType is assignable to it).
      } else if (isAssignableTo(matchResultType, armType)) {
        matchResultType = armType;
      } else {
        throw TypeCheckError(arm.body->getSpan(),
                             "Match arms must have a common type, got {} and {}",
                             matchResultType->toString(), armType->toString());
      }
    }
    if (!armFallsThrough) {
      continue;
    }
    if (expectedType != nullptr) {
      if (!isAssignableTo(armType, expectedType)) {
        throw TypeCheckError(arm.body->getSpan(),
                             "Match arm type {} is not assignable to expected type {}",
                             armType->toString(), expectedType->toString());
      }
      matchResultType = expectedType;
    }
  }

  if (enumScrutinee && matchResultType != nullptr) {
    for (const MatchArm& arm : arms) {
      if (arm.pattern.kind != MatchPatternKind::VARIANT) {
        continue;
      }
      EnumVariant* v =
          scrutineeType->getEnumVariants()[static_cast<size_t>(arm.pattern.resolvedVariantIndex)];
      if (v == nullptr || v->payloadTypes.size() != 1U) {
        continue;
      }
      Type* payloadT = v->payloadTypes[0];
      if (payloadT != nullptr && !payloadT->is(BaseType::TY_GENERIC) &&
          !matchResultType->is(BaseType::TY_GENERIC) && isAssignableTo(matchResultType, payloadT)) {
        matchResultType = payloadT;
        break;
      }
    }
  }

  if (enumScrutinee && usesEnumDispatch && !catchAllSeen) {
    for (size_t i = 0; i < seenVariants.size(); ++i) {
      if (!seenVariants[i]) {
        EnumVariant* variant = scrutineeType->getEnumVariants()[i];
        throw TypeCheckError(node->getSpan(), "Non-exhaustive match; missing variant {}",
                             variant != nullptr ? variant->name : "<unknown>");
      }
    }
  } else if (!catchAllSeen) {
    throw TypeCheckError(node->getSpan(), "Non-exhaustive match requires an else arm");
  }

  if (matchResultType == nullptr) {
    matchResultType = types.primitive(BaseType::TY_VOID);
  }

  if (!matchResultType->is(BaseType::TY_VOID)) {
    for (const MatchArm& arm : arms) {
      SymbolTable* savedScope = scope;
      scope = scope->createChildBlock("match_arm_unified");
      // The arm body is checked again here, so codegen must use this scope's symbols.
      arm.bodyScope = scope;
      const MatchPattern& pattern = arm.pattern;
      if (pattern.kind == MatchPatternKind::WILDCARD || pattern.kind == MatchPatternKind::ELSE_) {
        // No pattern bindings.
      } else if (pattern.kind == MatchPatternKind::VARIANT) {
        EnumVariant* variant =
            scrutineeType->getEnumVariants()[static_cast<size_t>(pattern.resolvedVariantIndex)];
        if (variant == nullptr) {
          throw TypeCheckError(pattern.span, "Invalid enum variant {}", pattern.variantName);
        }
        for (size_t i = 0; i < pattern.bindings.size(); ++i) {
          if (pattern.bindings[i] == "_") {
            continue;
          }
          auto bindingSym = std::make_unique<Value>(pattern.bindings[i], variant->payloadTypes[i]);
          bindingSym->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
          bindingSym->setDeclarationKind(ValueDeclarationKind::VARIABLE);
          bindingSym->setDeclarationSpan(pattern.span);
          bindingSym->setDeclarationFilePath(mainFilePath);
          scope->insertSymbol(std::move(bindingSym));
        }
      } else {
        visitExprWithExpectedType(result, pattern.valueExpr.get(), scrutineeType);
        Type* patternType = result->getType();
        if (patternType == nullptr) {
          throw TypeCheckError(pattern.span, "Match pattern value has unknown type");
        }
        (void) typecheckBinaryOpResult(TokenType::EQUAL_EQUAL, scrutineeType, patternType,
                                       pattern.valueExpr->getSpan());
      }
      visitExprWithExpectedType(result, arm.body.get(), matchResultType);
      scope = savedScope;
    }
  }

  node->setUsesEnumDispatch(usesEnumDispatch);
  node->setResolvedType(matchResultType);
  result = std::make_unique<Value>(matchResultType);
  return result;
}

auto Typechecker::visit(const BlockExpr* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  if (node->getBody() != nullptr) {
    // Only the tail expression produces the block's value: the statements before it (a `for`
    // iterable, a `let` initializer) must not be checked against the match's expected type.
    expectedTypes.push_back(nullptr);
    result = node->getBody()->accept(*this);
    expectedTypes.pop_back();
  }
  bool const bodyFallsThrough =
      node->getBody() == nullptr || pathLeadsToEndWithoutReturn(node->getBody()->getChildren(), 0);
  if (node->getTailExpr() != nullptr) {
    visitExprWithExpectedType(result, node->getTailExpr(), currentExpectedType());
    Type* tailTy = result != nullptr ? result->getType() : nullptr;
    if (bodyFallsThrough) {
      node->setResolvedType(tailTy);
      result = std::make_unique<Value>(tailTy);
      return result;
    }
    node->setResolvedType(types.primitive(BaseType::TY_VOID));
    result = std::make_unique<Value>(tailTy);
    return result;
  }

  Type* blockType = types.primitive(BaseType::TY_VOID);
  node->setResolvedType(blockType);
  result = std::make_unique<Value>(blockType);
  return result;
}

auto Typechecker::visit(const UnaryOp* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  Type* operand = (result = node->getExpression()->accept(*this))->getType();
  auto tryOverload = [this, node, operand]() -> Type* {
    auto operatorName = OperatorUtils::getUnaryOperatorName(node->getOperator());
    if (!operatorName.has_value()) {
      return nullptr;
    }
    return resolveMethodReturnType(operand, std::string{*operatorName}, {}, node->getSpan());
  };
  switch (node->getOperator()) {
  case TokenType::MINUS:
    if (operand != nullptr && operand->is(BaseType::TY_GENERIC)) {
      result = std::make_unique<Value>(operand);
      break;
    }
    if (operand == nullptr || (!operand->is(BaseType::TY_INT) && !operand->isFloatingPoint())) {
      if (Type* overloadedType = tryOverload(); overloadedType != nullptr) {
        result = std::make_unique<Value>(overloadedType);
        break;
      }
      throw TypeCheckError(node->getSpan(), "Unary minus requires numeric type");
    }
    if (node->isNegatedInt64MinLiteral()) {
      // `-9223372036854775808` is INT64_MIN, although its magnitude alone is a uint64.
      result = std::make_unique<Value>(types.integer(64, true));
      break;
    }
    result = std::make_unique<Value>(operand);
    break;
  case TokenType::BANG:
  case TokenType::NOT:
    if (operand != nullptr && operand->is(BaseType::TY_GENERIC)) {
      result = std::make_unique<Value>(types.primitive(BaseType::TY_BOOL));
      break;
    }
    if (operand == nullptr || !operand->is(BaseType::TY_BOOL)) {
      if (Type* overloadedType = tryOverload(); overloadedType != nullptr) {
        result = std::make_unique<Value>(overloadedType);
        break;
      }
      throw TypeCheckError(node->getSpan(), "Unary not requires Bool type");
    }
    result = std::make_unique<Value>(types.primitive(BaseType::TY_BOOL));
    break;
  case TokenType::AMPERSAND:
    if (operand == nullptr) {
      throw TypeCheckError(node->getSpan(), "Address-of requires a value");
    }
    result = std::make_unique<Value>(types.pointerTo(operand));
    break;
  case TokenType::STAR:
    if (operand == nullptr || !operand->is(BaseType::TY_PTR)) {
      throw TypeCheckError(node->getSpan(), "Dereference requires pointer type");
    }
    if (operand->getElementType() == nullptr) {
      throw TypeCheckError(node->getSpan(),
                           "Cannot dereference pointer without a known pointee type");
    }
    result = std::make_unique<Value>(operand->getElementType());
    break;
  case TokenType::TILDE:
    if (operand != nullptr && operand->is(BaseType::TY_GENERIC)) {
      result = std::make_unique<Value>(operand);
      break;
    }
    if (operand == nullptr || !operand->is(BaseType::TY_INT)) {
      if (Type* overloadedType = tryOverload(); overloadedType != nullptr) {
        result = std::make_unique<Value>(overloadedType);
        break;
      }
      throw TypeCheckError(node->getSpan(), "Bitwise not requires integer type");
    }
    result = std::make_unique<Value>(operand);
    break;
  default:
    throw TypeCheckError(node->getSpan(), "Unsupported unary operator: {}",
                         NAMEOF_ENUM(node->getOperator()));
  }
  return result;
}

auto Typechecker::visit(const ListLiteral* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  Type* expectedType = currentExpectedType();
  auto getStdListType = [this, node](Type* elementType) -> Type* {
    SymbolTable* listScope = getOrTypecheckImport(Stdlib::preludePath());
    if (listScope == nullptr) {
      throw TypeCheckError(node->getSpan(), "Unable to load stdlib list class");
    }
    Value* listSymbol = listScope->lookupStruct("list");
    Type* listTemplate = listSymbol != nullptr
                             ? materializeImportedType(listSymbol->getType())
                             : materializeImportedType(listScope->lookupType("list"));
    if (listTemplate == nullptr || !listTemplate->is(BaseType::TY_CLASS)) {
      throw TypeCheckError(node->getSpan(), "Stdlib list class not found");
    }
    std::unordered_map<std::string, Type*> env = {{"T", elementType}};
    return getOrCreateSpecializedClassType(listTemplate, listTemplate->getGenericParams(), env);
  };
  auto resolveExpectedListShape = [this](Type* type) -> Type* {
    // Return contexts wrap nominal types (`list<T>` arrives as ptr list<T>), as for dict literals;
    // the literal resolves to the class itself (`return [a, b]` failed in codegen otherwise).
    auto unwrapNominal = [](Type* t) -> Type* {
      while (t != nullptr && t->is(BaseType::TY_PTR) && t->getElementType() != nullptr &&
             t->getElementType()->is(BaseType::TY_CLASS)) {
        t = t->getElementType();
      }
      return t;
    };
    type = unwrapNominal(type);
    if (type == nullptr) {
      return nullptr;
    }
    if (type->is(BaseType::TY_ARRAY) || getStdListElementType(type) != nullptr) {
      return type;
    }
    if (!type->is(BaseType::TY_UNION)) {
      return nullptr;
    }
    Type* resolved = nullptr;
    for (Type* member : type->getUnionMembers()) {
      member = unwrapNominal(member);
      if (member == nullptr) {
        continue;
      }
      if (member->is(BaseType::TY_ARRAY) || getStdListElementType(member) != nullptr) {
        if (resolved != nullptr) {
          return nullptr;
        }
        resolved = member;
      }
    }
    return resolved;
  };
  Type* listExpectedShape = resolveExpectedListShape(expectedType);
  Type* expectedElementType = nullptr;
  if (listExpectedShape != nullptr) {
    if (listExpectedShape->is(BaseType::TY_ARRAY)) {
      expectedElementType = listExpectedShape->getElementType();
    } else {
      expectedElementType = getStdListElementType(listExpectedShape);
    }
  }
  std::vector<Expression*> elements = node->getElements();
  if (elements.empty()) {
    if (listExpectedShape == nullptr || expectedElementType == nullptr) {
      throw TypeCheckError(node->getSpan(),
                           "Empty list literal requires an explicit list<T> context");
    }
    node->setResolvedType(listExpectedShape);
    result = std::make_unique<Value>(listExpectedShape);
    return result;
  }

  Type* elementType = expectedElementType;
  for (Expression* element : elements) {
    visitExprWithExpectedType(result, element, expectedElementType);
    Type* current = result->getType();
    if (current == nullptr) {
      throw TypeCheckError(element->getSpan(), "List element has unknown type");
    }
    if (expectedElementType != nullptr) {
      if (!isLosslesslyAssignableTo(current, expectedElementType)) {
        throw TypeCheckError(element->getSpan(),
                             "List element type {} is not assignable to expected type {}",
                             current->toString(), expectedElementType->toString());
      }
      continue;
    }
    if (elementType == nullptr) {
      elementType = current;
      continue;
    }
    Type* unified = getExtendedType(elementType, current);
    if (unified != nullptr) {
      elementType = unified;
      continue;
    }
    if (!current->isEqual(elementType)) {
      throw TypeCheckError(element->getSpan(),
                           "List elements must have a common type, got {} and {}",
                           elementType->toString(), current->toString());
    }
  }

  if (expectedType != nullptr && listExpectedShape == nullptr) {
    throw TypeCheckError(node->getSpan(), "List literal is not compatible with expected type {}",
                         expectedType->toString());
  }

  Type* listType = listExpectedShape != nullptr ? listExpectedShape : expectedType;
  if (listType == nullptr) {
    listType = getStdListType(elementType);
  }
  node->setResolvedType(listType);
  result = std::make_unique<Value>(listType);
  return result;
}

auto Typechecker::visit(const DictLiteral* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  Type* expectedType = currentExpectedType();
  // Return contexts use wrapReturnTypeIfNominal(), so e.g. dict<K,V> may appear as ptr dict<K,V>.
  // Stdlib dict specialization maps live on the class type, not the pointer wrapper.
  Type* dictExpectedShape = expectedType;
  while (dictExpectedShape != nullptr && dictExpectedShape->is(BaseType::TY_PTR) &&
         dictExpectedShape->getElementType() != nullptr &&
         dictExpectedShape->getElementType()->is(BaseType::TY_CLASS)) {
    dictExpectedShape = dictExpectedShape->getElementType();
  }
  auto isStdDictClassType = [this](Type* type) -> bool {
    if (type == nullptr || !type->is(BaseType::TY_CLASS)) {
      return false;
    }
    Type* baseType = type;
    if (auto it = specializedTypeToTemplate.find(type); it != specializedTypeToTemplate.end()) {
      baseType = it->second;
    }
    const std::string& displayName = baseType->getDisplayName();
    return displayName == "dict<K, V>" || displayName == "dict";
  };
  auto getStdDictKeyType = [this, &isStdDictClassType](Type* type) -> Type* {
    if (!isStdDictClassType(type)) {
      return nullptr;
    }
    if (auto it = specializedTypeEnv.find(type); it != specializedTypeEnv.end()) {
      auto envIt = it->second.find("K");
      if (envIt != it->second.end()) {
        return envIt->second;
      }
    }
    return nullptr;
  };
  auto getStdDictValueType = [this, &isStdDictClassType](Type* type) -> Type* {
    if (!isStdDictClassType(type)) {
      return nullptr;
    }
    if (auto it = specializedTypeEnv.find(type); it != specializedTypeEnv.end()) {
      auto envIt = it->second.find("V");
      if (envIt != it->second.end()) {
        return envIt->second;
      }
    }
    return nullptr;
  };
  auto getStdDictType = [this, node](Type* keyType, Type* valueType) -> Type* {
    SymbolTable* dictScope = getOrTypecheckImport(Stdlib::preludePath());
    if (dictScope == nullptr) {
      throw TypeCheckError(node->getSpan(), "Unable to load stdlib dict class");
    }
    Value* dictSymbol = dictScope->lookupStruct("dict");
    Type* dictTemplate = dictSymbol != nullptr
                             ? materializeImportedType(dictSymbol->getType())
                             : materializeImportedType(dictScope->lookupType("dict"));
    if (dictTemplate == nullptr || !dictTemplate->is(BaseType::TY_CLASS)) {
      throw TypeCheckError(node->getSpan(), "Stdlib dict class not found");
    }
    std::unordered_map<std::string, Type*> env = {{"K", keyType}, {"V", valueType}};
    return getOrCreateSpecializedClassType(dictTemplate, dictTemplate->getGenericParams(), env);
  };
  auto resolveExpectedDictShape = [&getStdDictKeyType, &getStdDictValueType](Type* type) -> Type* {
    if (type == nullptr) {
      return nullptr;
    }
    Type* shape = type;
    while (shape != nullptr && shape->is(BaseType::TY_PTR) && shape->getElementType() != nullptr &&
           shape->getElementType()->is(BaseType::TY_CLASS)) {
      shape = shape->getElementType();
    }
    if (shape != nullptr && getStdDictKeyType(shape) != nullptr &&
        getStdDictValueType(shape) != nullptr) {
      return shape;
    }
    if (shape == nullptr || !shape->is(BaseType::TY_UNION)) {
      return nullptr;
    }
    Type* resolved = nullptr;
    for (Type* member : shape->getUnionMembers()) {
      if (member == nullptr) {
        continue;
      }
      Type* memberShape = member;
      while (memberShape != nullptr && memberShape->is(BaseType::TY_PTR) &&
             memberShape->getElementType() != nullptr &&
             memberShape->getElementType()->is(BaseType::TY_CLASS)) {
        memberShape = memberShape->getElementType();
      }
      if (memberShape != nullptr && getStdDictKeyType(memberShape) != nullptr &&
          getStdDictValueType(memberShape) != nullptr) {
        if (resolved != nullptr) {
          return nullptr;
        }
        resolved = memberShape;
      }
    }
    return resolved;
  };
  dictExpectedShape = resolveExpectedDictShape(expectedType);

  Type* expectedKeyType = nullptr;
  Type* expectedValueType = nullptr;
  if (dictExpectedShape != nullptr) {
    expectedKeyType = getStdDictKeyType(dictExpectedShape);
    expectedValueType = getStdDictValueType(dictExpectedShape);
  }

  std::vector<Expression*> const keys = node->getKeys();
  std::vector<Expression*> const values = node->getValues();
  if (keys.empty()) {
    if (dictExpectedShape == nullptr || expectedKeyType == nullptr ||
        expectedValueType == nullptr) {
      throw TypeCheckError(node->getSpan(),
                           "Empty dict literal requires an explicit dict<K, V> context");
    }
    node->setResolvedType(dictExpectedShape);
    result = std::make_unique<Value>(dictExpectedShape);
    return result;
  }

  if (keys.size() != values.size()) {
    throw TypeCheckError(node->getSpan(), "Dict literal key/value count mismatch");
  }

  Type* keyType = expectedKeyType;
  Type* valueType = expectedValueType;
  for (size_t i = 0; i < keys.size(); ++i) {
    visitExprWithExpectedType(result, keys[i], expectedKeyType);
    Type* keyT = result->getType();
    if (keyT == nullptr) {
      throw TypeCheckError(keys[i]->getSpan(), "Dict key has unknown type");
    }
    if (expectedKeyType != nullptr) {
      if (!isLosslesslyAssignableTo(keyT, expectedKeyType)) {
        throw TypeCheckError(keys[i]->getSpan(),
                             "Dict key type {} is not assignable to expected type {}",
                             keyT->toString(), expectedKeyType->toString());
      }
    } else if (keyType == nullptr) {
      keyType = keyT;
    } else {
      keyType = mergeLiteralInferredType(keyType, keyT);
    }

    visitExprWithExpectedType(result, values[i], expectedValueType);
    Type* valT = result->getType();
    if (valT == nullptr) {
      throw TypeCheckError(values[i]->getSpan(), "Dict value has unknown type");
    }
    if (expectedValueType != nullptr) {
      if (!isLosslesslyAssignableTo(valT, expectedValueType)) {
        throw TypeCheckError(values[i]->getSpan(),
                             "Dict value type {} is not assignable to expected type {}",
                             valT->toString(), expectedValueType->toString());
      }
    } else if (valueType == nullptr) {
      valueType = valT;
    } else {
      valueType = mergeLiteralInferredType(valueType, valT);
    }
  }

  if (expectedType != nullptr && dictExpectedShape == nullptr) {
    throw TypeCheckError(node->getSpan(), "Dict literal is not compatible with expected type {}",
                         expectedType->toString());
  }

  Type* dictTy = dictExpectedShape != nullptr ? dictExpectedShape : expectedType;
  if (dictTy == nullptr) {
    dictTy = getStdDictType(keyType, valueType);
  }
  node->setResolvedType(dictTy);
  result = std::make_unique<Value>(dictTy);
  return result;
}

auto Typechecker::visit(const TupleLiteral* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  Type* expectedType = currentExpectedType();
  std::vector<Expression*> const els = node->getElements();
  std::vector<Type*> elemTypes;
  elemTypes.reserve(els.size());
  for (size_t i = 0; i < els.size(); ++i) {
    Type* expectedElem = nullptr;
    if (expectedType != nullptr && expectedType->is(BaseType::TY_TUPLE)) {
      std::vector<Field*> const fs = expectedType->getFields();
      if (i < fs.size()) {
        expectedElem = fs[i]->type;
      }
    }
    visitExprWithExpectedType(result, els[i], expectedElem);
    Type* t = result->getType();
    if (t == nullptr) {
      throw TypeCheckError(els[i]->getSpan(), "Tuple element has unknown type");
    }
    elemTypes.push_back(t);
  }
  std::vector<std::unique_ptr<Field>> fields;
  std::string displayName = "tuple<";
  for (size_t i = 0; i < elemTypes.size(); ++i) {
    if (i > 0) {
      displayName += ", ";
    }
    displayName += elemTypes[i]->toString();
    fields.push_back(std::make_unique<Field>("_" + std::to_string(i), elemTypes[i]));
  }
  displayName += ">";
  auto tup = std::make_unique<Type>(BaseType::TY_TUPLE, nullptr, std::move(fields));
  tup->setDisplayName(displayName);
  Type* cached = cacheType(std::move(tup));
  if (expectedType != nullptr) {
    if (expectedType->is(BaseType::TY_TUPLE)) {
      std::vector<Field*> const expFields = expectedType->getFields();
      if (expFields.size() != elemTypes.size()) {
        throw TypeCheckError(node->getSpan(),
                             "Tuple literal type {} is not compatible with expected {}",
                             cached->toString(), expectedType->toString());
      }
      for (size_t i = 0; i < elemTypes.size(); ++i) {
        Type* toElem = expFields[i]->type;
        if (toElem == nullptr) {
          continue;
        }
        if (!isAssignableTo(elemTypes[i], toElem)) {
          throw TypeCheckError(els[i]->getSpan(), "Tuple element type {} is not assignable to {}",
                               elemTypes[i]->toString(), toElem->toString());
        }
      }
    } else if (!isLosslesslyAssignableTo(cached, expectedType)) {
      throw TypeCheckError(node->getSpan(),
                           "Tuple literal type {} is not compatible with expected {}",
                           cached->toString(), expectedType->toString());
    }
  }
  node->setResolvedType(cached);
  result = std::make_unique<Value>(cached);
  return result;
}

auto Typechecker::visit(const Literal* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  switch (node->getType()) {
  case TokenType::INTEGER: {
    // A literal is an `int` unless its value only fits in 64 unsigned bits (`0xcbf29ce484222325`):
    // then it is a `uint64` with exactly those bits.
    if (!parseLesmaIntegerLiteralBits(node->getValue()).has_value()) {
      throw TypeCheckError(node->getSpan(),
                           "Integer literal {} does not fit in 64 bits (the largest is "
                           "18446744073709551615, a uint64)",
                           node->getValue());
    }
    bool const isSigned = !integerLiteralNeedsUnsigned64(node->getValue());
    result = std::make_unique<Value>(types.integer(64, isSigned));
    break;
  }
  case TokenType::DOUBLE:
    result = std::make_unique<Value>(types.primitive(BaseType::TY_FLOAT));
    break;
  case TokenType::STRING: {
    Type* expected = currentExpectedType();
    if (expected != nullptr && expected->is(BaseType::TY_STRING)) {
      node->setResolvedStrClassType(nullptr);
      result = std::make_unique<Value>(types.primitive(BaseType::TY_STRING));
      break;
    }
    Type* strClassFromExpected = nullptr;
    if (expected != nullptr) {
      if (isStdStrClassType(expected)) {
        strClassFromExpected =
            expected->is(BaseType::TY_PTR) && expected->getElementType() != nullptr
                ? expected->getElementType()
                : expected;
      }
    }
    if (strClassFromExpected != nullptr) {
      node->setResolvedStrClassType(strClassFromExpected);
      result = std::make_unique<Value>(strClassFromExpected);
      break;
    }
    Type* strClass = getStdStrType(node->getSpan());
    node->setResolvedStrClassType(strClass);
    result = std::make_unique<Value>(strClass);
    break;
  }
  case TokenType::BOOL:
  case TokenType::TRUE_:
  case TokenType::FALSE_:
    result = std::make_unique<Value>(types.primitive(BaseType::TY_BOOL));
    break;
  case TokenType::NIL:
    result = std::make_unique<Value>(types.primitive(BaseType::TY_NULL));
    break;
  case TokenType::IDENTIFIER: {
    Value* sym = scope->lookup(node->getValue());
    if (sym == nullptr) {
      throw TypeCheckError(node->getSpan(), "Unknown name: {}", node->getValue());
    }
    noteModuleVariableUse(node->getValue(), sym);
    // Bare `ErrMsg` after `return`: same as `PairOrErr<int, str>.ErrMsg` when the expected type is
    // a matching specialized enum and the variant has no payload (constructors are registered as
    // zero-arg callables, so lookup would otherwise yield a function value).
    if (sym->getDeclarationKind() == ValueDeclarationKind::METHOD && sym->isStaticMethod() &&
        sym->getMemberDeclaredInClass() != nullptr &&
        sym->getMemberDeclaredInClass()->is(BaseType::TY_ENUM)) {
      Type* ft = sym->getType();
      if (ft != nullptr && ft->is(BaseType::TY_FUNCTION) && ft->getFields().empty()) {
        Type* expectedShape = currentExpectedType();
        if (expectedShape != nullptr && expectedShape->is(BaseType::TY_PTR) &&
            expectedShape->getElementType() != nullptr) {
          expectedShape = expectedShape->getElementType();
        }
        if (expectedShape != nullptr && expectedShape->is(BaseType::TY_ENUM)) {
          Type* expectedTemplate = expectedShape;
          if (auto it = specializedTypeToTemplate.find(expectedShape);
              it != specializedTypeToTemplate.end()) {
            expectedTemplate = it->second;
          }
          Type* ctorEnum = sym->getMemberDeclaredInClass();
          if (expectedTemplate->isEqual(ctorEnum)) {
            const EnumVariant* variant =
                TypeUtils::findEnumVariant(expectedShape, node->getValue());
            if (variant != nullptr && variant->payloadTypes.empty()) {
              if (Field* variantField =
                      TypeUtils::findFieldInFields(expectedShape, node->getValue());
                  variantField != nullptr && variantField->getDeclarationSymbol() != nullptr) {
                node->setResolvedSymbol(variantField->getDeclarationSymbol());
                markValueRead(variantField->getDeclarationSymbol());
                result = std::make_unique<Value>(expectedShape);
                node->setLspFlowSensitiveType(nullptr);
                break;
              }
            }
          }
        }
      }
    }
    if (Value* shadow = lambdaCaptureShadowFor(sym, node->getValue(), node->getSpan())) {
      markValueRead(sym);
      node->setResolvedSymbol(shadow);
      result = std::make_unique<Value>(*shadow);
      node->setLspFlowSensitiveType(nullptr);
      if (Type* n = lookupUnionNarrowedType(node)) {
        result->setType(n);
        node->setLspFlowSensitiveType(n);
      }
      break;
    }
    node->setResolvedSymbol(sym);
    markValueRead(sym);
    result = std::make_unique<Value>(*sym);
    node->setLspFlowSensitiveType(nullptr);
    if (Type* n = lookupUnionNarrowedType(node)) {
      result->setType(n);
      node->setLspFlowSensitiveType(n);
    }
    break;
  }
  default:
    throw TypeCheckError(node->getSpan(), "Unsupported literal type: {}",
                         NAMEOF_ENUM(node->getType()));
  }
  return result;
}

auto Typechecker::isAllowedStringInterpolationExprType(Type* t, bool allowOptional) -> bool {
  if (t == nullptr) {
    return false;
  }
  if (t->is(BaseType::TY_UNION)) {
    // `T?`: "null" or the payload's text.
    Type* payload = allowOptional ? getOptionalPayloadType(t) : nullptr;
    return payload != nullptr && !payload->is(BaseType::TY_UNION) &&
           isAllowedStringInterpolationExprType(payload, false);
  }
  if (t->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
    return traitExistentialBaseName(t->toString()) == "Display";
  }
  if (t->is(BaseType::TY_ARRAY)) {
    return isAllowedStringInterpolationExprType(t->getElementType()); // `list.str()`: `[1, 2]`
  }
  if (t->is(BaseType::TY_GENERIC)) {
    // Generic code (`list<T>.str()`): each specialization is checked when it is compiled, and one
    // whose type has no text becomes an error if it is called.
    return true;
  }
  if (Type* nominal = t->is(BaseType::TY_PTR) ? t->getElementType() : t;
      nominal != nullptr && nominal->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM}) &&
      !isStdStrClassType(nominal) && classDeclaresTrait(nominal, "Display")) {
    return true; // its `str()`
  }
  if (t->is(BaseType::TY_STRING)) {
    return true;
  }
  if (t->is(BaseType::TY_INT)) {
    return true;
  }
  if (t->is(BaseType::TY_FLOAT) || t->is(BaseType::TY_FLOAT32)) {
    return true;
  }
  if (t->is(BaseType::TY_BOOL)) {
    return true;
  }
  return isStdStrClassType(t);
}

auto Typechecker::visit(const StringInterpolation* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  const auto& chunks = node->getChunks();
  const std::vector<Expression*> exprs = node->getExprs();
  if (chunks.size() != exprs.size() + 1U) {
    throw TypeCheckError(node->getSpan(),
                         "Malformed string interpolation: expected {} literal segment(s) for {} "
                         "embedded expression(s), got {} segment(s)",
                         exprs.size() + 1, exprs.size(), chunks.size());
  }
  node->clearInterpolatedExprTypes();
  for (Expression* e : exprs) {
    result = e->accept(*this);
    Type* t = result != nullptr ? result->getType() : nullptr;
    if (!isAllowedStringInterpolationExprType(t)) {
      throw TypeCheckError(e->getSpan(), "Unsupported type in string interpolation: {}",
                           t != nullptr ? t->toString() : "?");
    }
    node->pushInterpolatedExprType(t);
  }
  Type* expected = currentExpectedType();
  if (expected != nullptr && expected->is(BaseType::TY_STRING)) {
    node->setResolvedStrClassType(nullptr);
    result = std::make_unique<Value>(types.primitive(BaseType::TY_STRING));
    return result;
  }
  Type* strClassFromExpected = nullptr;
  if (expected != nullptr) {
    if (isStdStrClassType(expected)) {
      strClassFromExpected = expected->is(BaseType::TY_PTR) && expected->getElementType() != nullptr
                                 ? expected->getElementType()
                                 : expected;
    }
  }
  if (strClassFromExpected != nullptr) {
    node->setResolvedStrClassType(strClassFromExpected);
    result = std::make_unique<Value>(strClassFromExpected);
    return result;
  }
  Type* strClass = getStdStrType(node->getSpan());
  node->setResolvedStrClassType(strClass);
  result = std::make_unique<Value>(strClass);
  return result;
}

} // namespace lesma
