// Typechecker: warnings and recoverable errors (unused bindings, shadowing, lossy conversions).
#include <filesystem>
#include <string>
#include <unordered_set>
#include <utility>

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/SMLoc.h"

#include "Typechecker.h"
#include "fmt/format.h"

#include "liblesma/AST/AST.h"
#include "liblesma/Common/Stdlib.h"
#include "liblesma/Common/TypeCheckError.h"
#include "liblesma/Common/Utils.h"
#include "liblesma/Frontend/Parser.h"
#include "liblesma/Symbol/SymbolTable.h"
#include "liblesma/Symbol/TypeUtils.h"

namespace lesma {

void Typechecker::appendSemanticDiagnostic(llvm::SMRange span, std::string message,
                                           AnalysisDiagnosticSeverity severity) {
  if (warningDiagnostics == nullptr) {
    return;
  }
  // A diagnostic is reported once, though both passes (or retries) may find it.
  for (const AnalysisDiagnostic& existing : *warningDiagnostics) {
    if (existing.severity == severity && existing.message == message &&
        existing.span.Start.getPointer() == span.Start.getPointer() &&
        existing.span.End.getPointer() == span.End.getPointer() &&
        existing.spanSourceMgr.get() == diagnosticUnitSourceMgr.get() &&
        existing.spanBufferId == diagnosticUnitBufferId) {
      return;
    }
  }
  warningDiagnostics->push_back(AnalysisDiagnostic{.message = std::move(message),
                                                   .span = span,
                                                   .severity = severity,
                                                   .spanSourceMgr = diagnosticUnitSourceMgr,
                                                   .spanBufferId = diagnosticUnitBufferId,
                                                   .spanDisplayPath = mainFilePath});
}

auto Typechecker::noteModuleVariableUse(const std::string& name, Value* sym) -> void {
  if (currentFunction == nullptr || sym == nullptr || rootScope == nullptr ||
      sym->getDeclarationKind() != ValueDeclarationKind::VARIABLE) {
    return;
  }
  // Only the module's own top-level binding (not a local that shadows it).
  if (rootScope->lookup(name) == sym) {
    sym->setReferencedFromFunction(true);
  }
}

auto Typechecker::mainFileIsStdlib() -> bool {
  if (!mainFileIsStdlibMemo.has_value() || mainFileIsStdlibMemo->first != mainFilePath) {
    mainFileIsStdlibMemo.emplace(mainFilePath, Stdlib::contains(mainFilePath));
  }
  return mainFileIsStdlibMemo->second;
}

auto Typechecker::mainFileIsPrelude() -> bool {
  if (!mainFileIsPreludeMemo.has_value() || mainFileIsPreludeMemo->first != mainFilePath) {
    mainFileIsPreludeMemo.emplace(mainFilePath, Stdlib::isPrelude(mainFilePath));
  }
  return mainFileIsPreludeMemo->second;
}

auto Typechecker::noteDeprecatedUse(llvm::SMRange span, const Value* symbol) -> void {
  const DeclarationAttributes* attributes = symbol != nullptr ? symbol->getAttributes() : nullptr;
  if (attributes == nullptr || !attributes->deprecated) {
    return;
  }
  // The declaration may use itself: a recursive function, a class's methods naming the class.
  if (symbol == currentFunction ||
      (currentClassType != nullptr && symbol->getCategory() == ValueCategory::TYPE_SYMBOL &&
       symbol->getType() != nullptr &&
       symbol->getType()->getDisplayName() == currentClassType->getDisplayName())) {
    return;
  }
  std::string message = fmt::format("'{}' is deprecated", symbol->getName());
  if (!attributes->deprecationMessage.empty()) {
    message += ": " + attributes->deprecationMessage;
  }
  emitWarning(span, std::move(message));
}

auto Typechecker::noteUnusedResult(const ExpressionStatement* node) -> void {
  // `f(x)`, `object.f(x)`, `m.f(x)`
  const Expression* expression = node->getExpression();
  if (const auto* dot = llvm::dyn_cast_if_present<DotOp>(expression)) {
    expression = dot->getRight();
  }
  const auto* call = llvm::dyn_cast_if_present<FuncCall>(expression);
  const Value* callee = call != nullptr ? call->getResolvedSymbol() : nullptr;
  const DeclarationAttributes* attributes = callee != nullptr ? callee->getAttributes() : nullptr;
  if (attributes == nullptr || !attributes->mustUse) {
    return;
  }
  std::string message = fmt::format("The result of '{}' is not used", callee->getName());
  if (!attributes->mustUseMessage.empty()) {
    message += ": " + attributes->mustUseMessage;
  }
  emitWarning(node->getSpan(), std::move(message));
}

void Typechecker::emitWarning(llvm::SMRange span, std::string message) {
  if (warningDiagnostics == nullptr || !span.isValid() || mainFileIsStdlib()) {
    return;
  }
  appendSemanticDiagnostic(span, std::move(message), AnalysisDiagnosticSeverity::Warning);
}

void Typechecker::recoverFromTypeError(const TypeCheckError& err) {
  if (warningDiagnostics == nullptr || deferringTopLevelStatement) {
    throw err;
  }
  if (mainFileIsStdlib() && !checkingInstantiation) {
    throw TypeCheckError(err.getSpan(), std::string(err.what()));
  }
  // A function whose decorators did not compile has no decorated function to call: the error
  // is the one already reported at the decorator.
  if (std::string_view(err.what()).contains(Parser::DECORATED_PREFIX)) {
    return;
  }
  appendSemanticDiagnostic(err.getSpan().isValid() ? err.getSpan() : llvm::SMRange(),
                           std::string(err.what()), AnalysisDiagnosticSeverity::Error);
}

void Typechecker::markValueRead(Value* sym) {
  if (sym == nullptr || declarationPass) {
    return;
  }
  const std::string& n = sym->getName();
  if ((!n.empty() && n[0] == '_') || n == "self") {
    return;
  }
  switch (sym->getDeclarationKind()) {
  case ValueDeclarationKind::VARIABLE:
  case ValueDeclarationKind::PARAMETER:
  case ValueDeclarationKind::PROPERTY:
  case ValueDeclarationKind::METHOD:
  case ValueDeclarationKind::FUNCTION:
    sym->setUsed(true);
    return;
  default:
    if (sym->getCategory() == ValueCategory::MODULE_SYMBOL && sym->getType() != nullptr &&
        sym->getType()->is(BaseType::TY_IMPORT)) {
      sym->setUsed(true);
    }
  }
}

void Typechecker::checkUnusedBindingsInScope(SymbolTable* blockScope) {
  if (warningDiagnostics == nullptr || blockScope == nullptr || declarationPass) {
    return;
  }
  // A declaration's span identifies it (both passes declare it, and several names an import).
  using SpanKey = std::pair<const char*, const char*>;
  auto spanKey = [](llvm::SMRange span) {
    return SpanKey(span.Start.getPointer(), span.End.getPointer());
  };
  const std::vector<Value*> symbols = blockScope->getSymbols();
  // Declaration + definition passes each insert a symbol for the same VarDecl, so the multimap
  // can hold duplicate names; emit at most one unused diagnostic per declaration span per scope
  // (same span => same VarDecl), while still warning for distinct bindings that share a name.
  std::unordered_set<std::string> variableNameReadInScope;
  // `from m import x` with x a variable: reading x uses the import. Keyed by name and module.
  std::unordered_set<std::string> importedVariableRead;
  for (Value* u : symbols) {
    if (u->getDeclarationKind() == ValueDeclarationKind::VARIABLE && u->isUsed()) {
      variableNameReadInScope.insert(u->getName());
      importedVariableRead.insert(u->getName() + "\n" + u->getDeclarationFilePath());
    }
  }
  llvm::DenseSet<SpanKey> warnedUnusedVariableDecl;
  std::unordered_set<std::string> warnedUnusedParameter;
  std::unordered_set<std::string> warnedUnusedImport;
  // `from m import *` binds every exported name to the same import statement: it is used if any of
  // them is, and is reported once otherwise.
  auto isImportStub = [](Value* v) {
    return v->getCategory() == ValueCategory::MODULE_SYMBOL && v->getType() != nullptr &&
           v->getType()->is(BaseType::TY_IMPORT);
  };
  llvm::DenseSet<SpanKey> usedImportSpans;
  // The name to report for each import statement: the module's own binding when there is one.
  llvm::DenseMap<SpanKey, std::string> importReportName;
  for (Value* v : symbols) {
    if (!isImportStub(v)) {
      continue;
    }
    // A re-exported variable is read where it is declared (canonicalImportSource).
    auto source = importedNameToSource.find(v->getName());
    bool const readThroughSource =
        source != importedNameToSource.end() &&
        (importedVariableRead.contains(v->getName() + "\n" + source->second.first) ||
         importedVariableRead.contains(v->getName() + "\n" +
                                       normalizeResolvedFilesystemPath(source->second.first)));
    if (v->isUsed() || readThroughSource ||
        importedVariableRead.contains(v->getName() + "\n" +
                                      v->getType()->getDeclarationFilePath())) {
      usedImportSpans.insert(spanKey(v->getDeclarationSpan()));
    }
    std::string const moduleName =
        std::filesystem::path(v->getType()->getDeclarationFilePath()).stem().string();
    auto [it, inserted] =
        importReportName.try_emplace(spanKey(v->getDeclarationSpan()), v->getName());
    if (!inserted && v->getName() == moduleName) {
      it->second = v->getName();
    }
  }
  llvm::DenseSet<SpanKey> warnedImportSpans;
  for (Value* v : symbols) {
    const std::string& n = v->getName();
    if ((!n.empty() && n[0] == '_') || n == "self" || v->isExported() || v->isUsed()) {
      continue;
    }
    llvm::SMRange const span = v->getDeclarationSpan();
    if (v->getDeclarationKind() == ValueDeclarationKind::VARIABLE) {
      if (!variableNameReadInScope.contains(n) &&
          warnedUnusedVariableDecl.insert(spanKey(span)).second) {
        emitWarning(span, "Unused variable '" + n + "'");
      }
    } else if (v->getDeclarationKind() == ValueDeclarationKind::PARAMETER) {
      if (warnedUnusedParameter.insert(n).second) {
        emitWarning(span, "Unused parameter '" + n + "'");
      }
    } else if (isImportStub(v) && !usedImportSpans.contains(spanKey(span)) &&
               warnedImportSpans.insert(spanKey(span)).second) {
      auto reportIt = importReportName.find(spanKey(span));
      std::string const& reported = reportIt != importReportName.end() ? reportIt->second : n;
      if (warnedUnusedImport.insert(reported).second) {
        emitWarning(span, "Unused import '" + reported + "'");
      }
    }
  }
}

auto Typechecker::rejectModuleVariableNamedLikeOwnType(const std::string& name, llvm::SMRange span)
    -> void {
  // A variable shadows a type in expressions (`let list = ...; list.push(1)`). A module variable
  // is in scope in the whole module, so one named like a type the module itself declares would
  // hide that type's constructor and static methods everywhere, its own methods included.
  if (scope == nullptr || scope != rootScope.get()) {
    return;
  }
  Value* type = rootScope->lookupStruct(name);
  if (type == nullptr || type->getCategory() != ValueCategory::TYPE_SYMBOL ||
      type->getType() == nullptr || type->getType()->getDeclarationFilePath() != mainFilePath) {
    return;
  }
  throw TypeCheckError(span,
                       "A module variable cannot be named `{}`, like the type this module "
                       "declares: it would hide the type's constructor and static methods in the "
                       "whole module. Rename the variable (or declare it inside a function, where "
                       "it shadows the type only there)",
                       name);
}

void Typechecker::warnShadowingFromEnclosing(const std::string& name, llvm::SMRange span) {
  if (warningDiagnostics == nullptr || declarationPass || scope == nullptr ||
      scope->getParent() == nullptr || !span.isValid()) {
    return;
  }
  // Names the compiler writes (`__task`, the code `@derive(Json)` writes) shadow nothing a
  // program meant.
  if (name.starts_with("__")) {
    return;
  }
  Value* outer = scope->getParent()->lookup(name);
  // A variable named like a type (`let list = ...`) shadows it only in expressions: the type
  // stays usable in type positions.
  if (outer == nullptr || outer->getCategory() == ValueCategory::TYPE_SYMBOL) {
    return;
  }
  bool const outerIsImport = outer->getCategory() == ValueCategory::MODULE_SYMBOL &&
                             outer->getType() != nullptr &&
                             outer->getType()->is(BaseType::TY_IMPORT);
  emitWarning(span, "Declaration of '" + name +
                        (outerIsImport ? "' shadows an import" : "' shadows an outer binding"));
}

auto Typechecker::tryGetLiteralBool(const Expression* e, bool& outValue) -> bool {
  const auto* lit = llvm::dyn_cast_if_present<Literal>(e);
  if (lit == nullptr) {
    return false;
  }
  bool const isTrue = lit->getType() == TokenType::TRUE_ ||
                      (lit->getType() == TokenType::BOOL && lit->getValue() == "true");
  bool const isFalse = lit->getType() == TokenType::FALSE_ ||
                       (lit->getType() == TokenType::BOOL && lit->getValue() == "false");
  outValue = isTrue;
  return isTrue || isFalse;
}

void Typechecker::warnIfTrivialBoolCondition(const Expression* cond) {
  if (warningDiagnostics == nullptr || declarationPass || llvm::isa_and_present<Else>(cond)) {
    return;
  }
  if (bool v = false; tryGetLiteralBool(cond, v)) {
    emitWarning(cond->getSpan(), v ? "Condition is always true" : "Condition is always false");
  }
}

void Typechecker::warnIfEmptyCompoundBody(const Compound* block, const char* context) {
  if (warningDiagnostics == nullptr || declarationPass || block == nullptr ||
      !block->getChildren().empty()) {
    return;
  }
  emitWarning(block->getSpan(), std::string("Empty ") + context);
}

auto Typechecker::isLossyImplicitConversion(Type* from, Type* to) -> bool {
  if (from == nullptr || to == nullptr || from->is(BaseType::TY_GENERIC) ||
      to->is(BaseType::TY_GENERIC) || from->isEqual(to)) {
    return false;
  }
  if (to->is(BaseType::TY_FLOAT) || to->is(BaseType::TY_FLOAT32)) {
    return from->is(BaseType::TY_INT) ||
           (to->is(BaseType::TY_FLOAT32) && from->is(BaseType::TY_FLOAT));
  }
  if (to->is(BaseType::TY_INT) && from->is(BaseType::TY_INT)) {
    // `let b: uint8 = n` with an `int` would keep the low bits; `let n: int = b` loses nothing.
    return !TypeUtils::isLosslessNumericWidening(from, to);
  }
  return to->is(BaseType::TY_INT) && from->isFloatingPoint();
}

void Typechecker::warnIfLossyConversion(llvm::SMRange span, Type* from, Type* to) {
  if (warningDiagnostics == nullptr || declarationPass || from == nullptr || to == nullptr ||
      !span.isValid() || !isAssignableTo(from, to) || !isLossyImplicitConversion(from, to)) {
    return;
  }
  emitWarning(span, fmt::format("Implicit conversion from {} to {} may lose precision",
                                from->toString(), to->toString()));
}

auto Typechecker::notAssignableHint(Type* from, Type* to) -> std::string {
  if (to != nullptr && to->is(BaseType::TY_INOUT) &&
      (from == nullptr || !from->is(BaseType::TY_INOUT))) {
    return " (an `inout` parameter changes a place of the caller's: pass one, `&x`)";
  }
  if (from != nullptr && to != nullptr && from->is(BaseType::TY_INOUT) &&
      to->is(BaseType::TY_INOUT)) {
    return " (an `inout` parameter takes a place of exactly its type: the function may store any "
           "value of it there)";
  }
  if (from != nullptr && from->is(BaseType::TY_INOUT)) {
    return " (`&x` is for an `inout` parameter, or a C function's pointer parameter)";
  }
  // `let b: uint8 = n` with an `int`: numbers convert on their own only without loss.
  auto isNumber = [](Type* type) -> bool {
    return type != nullptr && (type->is(BaseType::TY_INT) || type->isFloatingPoint());
  };
  if (isNumber(from) && isNumber(to)) {
    return fmt::format(" (a number converts on its own only when no value is lost: write `as {}`)",
                       to->toString());
  }
  if (from != nullptr && to != nullptr && pointeeOrSelf(to)->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
    return otherTraitOfNameHint(from, traitKeyOf(to));
  }
  if (from == nullptr || to == nullptr || !from->is(BaseType::TY_NULL) ||
      !to->is(BaseType::TY_FUNCTION)) {
    return "";
  }
  Type* ret = to->getReturnType();
  if (ret == nullptr || !ret->is(BaseType::TY_UNION) ||
      std::ranges::none_of(ret->getUnionMembers(), [](Type* member) -> bool {
        return member != nullptr && member->is(BaseType::TY_NULL);
      })) {
    return "";
  }
  std::vector<std::string> params;
  for (Field* field : to->getFields()) {
    params.push_back(field->type != nullptr ? field->type->toString() : "?");
  }
  std::vector<std::string> results;
  for (Type* member : ret->getUnionMembers()) {
    if (member != nullptr && !member->is(BaseType::TY_NULL)) {
      results.push_back(member->toString());
    }
  }
  std::string const function =
      fmt::format("func({}) -> {}", llvm::join(params, ", "), llvm::join(results, " | "));
  return fmt::format(" (`{}?` is a function whose result is optional; an optional function is "
                     "written in parentheses: `({})?`)",
                     function, function);
}

auto Typechecker::callDiagnosticTypeName(Type* type) -> std::string {
  type = classPointeeOrSelf(type);
  if (type == nullptr) {
    return "?";
  }
  if (!type->is(BaseType::TY_FUNCTION)) {
    return type->toString();
  }
  std::vector<std::string> params;
  for (Field* field : type->getFields()) {
    params.push_back(callDiagnosticTypeName(field->type));
  }
  Type* ret = type->getReturnType();
  return fmt::format(
      "func({}){}{}", llvm::join(params, ", "), type->canThrow() ? " throws" : "",
      ret == nullptr || ret->is(BaseType::TY_VOID) ? "" : " -> " + callDiagnosticTypeName(ret));
}

auto Typechecker::variadicElementType(Type* fnType) -> Type* {
  if (fnType == nullptr || !fnType->isVariadic() || fnType->getFieldCount() == 0U) {
    return nullptr;
  }
  Type* list = classPointeeOrSelf(fnType->getField(fnType->getFieldCount() - 1U)->type);
  return list != nullptr && list->getSpecializationArgs().size() == 1U
             ? list->getSpecializationArgs().front()
             : nullptr;
}

auto Typechecker::rejectDuplicateFunction(const FuncDecl* node, Type* declared, Value* existing,
                                          SymbolTable* insertScope) -> void {
  // Only one declaration may stand for a name and its parameters in a scope: otherwise the later
  // one silently took the earlier one's place (overloads that differ only in their bounds, too:
  // bounds are not part of a function's identity). One in an enclosing scope (the prelude's) is
  // shadowed instead, and a `func extern` is what a Lesma function of its name and parameters
  // wraps (math's `ceil(x: float)` calls C's `ceil`).
  if (existing == nullptr || existing->getFunctionDeclaration() == nullptr ||
      existing->getFunctionDeclaration() == node || !insertScope->declares(existing)) {
    return;
  }
  std::string const signature = describeCallSignature(node->getName(), existing->getType());
  Type* const owner = existing->getMemberDeclaredInClass();
  std::string const what = owner != nullptr
                               ? fmt::format("{}.{}", templateOrSelf(owner)->toString(), signature)
                               : signature;
  Type* const earlier = existing->getType();
  bool const differsInBounds =
      earlier->getGenericParamTraitBounds() != declared->getGenericParamTraitBounds();
  Type* const earlierResult = earlier->getReturnType();
  Type* const result = declared->getReturnType();
  bool const differsInResult = (earlierResult == nullptr) != (result == nullptr) ||
                               (result != nullptr && !result->isEqual(earlierResult));
  throw TypeCheckError(node->getNameSpan(), "Duplicate {} definition: {}{}",
                       owner != nullptr ? "method" : "function", what,
                       differsInBounds   ? " (functions are not told apart by their bounds)"
                       : differsInResult ? " (functions are not told apart by their results)"
                                         : "");
}

auto Typechecker::describeCallSignature(const std::string& name, Type* fnType) -> std::string {
  std::string out = name + "(";
  bool first = true;
  for (Field* field : fnType->getFields()) {
    if (first && field->name == "self") {
      first = false;
      continue;
    }
    if (out.back() != '(') {
      out += ", ";
    }
    first = false;
    if (Type* element = field == fnType->getFields().back() && fnType->isVariadic()
                            ? variadicElementType(fnType)
                            : nullptr) {
      out += fmt::format("{}: {}...", field->name, callDiagnosticTypeName(element));
      continue;
    }
    out += fmt::format("{}: {}", field->name, callDiagnosticTypeName(field->type));
    if (field->defaultValue != nullptr) {
      out += " = ...";
    }
  }
  if (fnType->isVarArgs()) {
    out += out.back() == '(' ? "..." : ", ...";
  }
  return out + ")";
}

auto Typechecker::describeCallMismatch(const Value* candidate, bool calledOnObject,
                                       const std::vector<Type*>& argTypes,
                                       const std::vector<std::string>& displayedArgTypes)
    -> std::string {
  Type* fnType = candidate->getType();
  std::vector<Field*> formals = fnType->getFields();
  bool const takesSelf = !formals.empty() && formals.front()->name == "self";
  Type* owner = candidate->getMemberDeclaredInClass();
  std::string const ownerName = owner != nullptr ? templateOrSelf(owner)->toString() : "";
  if (!calledOnObject && takesSelf && candidate->getName() != "new") {
    return fmt::format("it is a method{}: call it on an object (`self.{}(...)` inside the class)",
                       owner != nullptr ? " of " + ownerName : "", candidate->getName());
  }
  if (calledOnObject && !takesSelf && owner != nullptr) {
    return fmt::format("it is static: call it on the class (`{}.{}(...)`)", ownerName,
                       candidate->getName());
  }
  if (takesSelf) {
    formals.erase(formals.begin());
  }
  if (Type* element = variadicElementType(fnType)) {
    return describeVariadicCallMismatch(candidate->getName(), fnType, formals, element, argTypes,
                                        displayedArgTypes);
  }
  size_t const required = static_cast<size_t>(
      llvm::count_if(formals, [](const Field* field) { return field->defaultValue == nullptr; }));
  if (argTypes.size() < required || (argTypes.size() > formals.size() && !fnType->isVarArgs())) {
    std::string const expected = required == formals.size()
                                     ? fmt::format("{}", required)
                                     : fmt::format("{} to {}", required, formals.size());
    return fmt::format("takes {} argument{}, got {}", expected, formals.size() == 1U ? "" : "s",
                       argTypes.size());
  }
  std::unordered_map<std::string, Type*> bindings;
  for (size_t i = 0; i < argTypes.size() && i < formals.size(); ++i) {
    if (!SymbolTable::matchGenericParameter(formals[i]->type, argTypes[i], bindings,
                                            FunctionLookupKind::VALUE)) {
      return fmt::format("argument {} ({}) is {}, expected {}{}", i + 1, formals[i]->name,
                         displayedArgTypes[i], callDiagnosticTypeName(formals[i]->type),
                         notAssignableHint(argTypes[i], formals[i]->type));
    }
  }
  return describeUnsatisfiedBounds(fnType, bindings);
}

auto Typechecker::describeVariadicCallMismatch(const std::string& name, Type* functionType,
                                               const std::vector<Field*>& formals, Type* element,
                                               const std::vector<Type*>& argTypes,
                                               const std::vector<std::string>& displayedArgTypes)
    -> std::string {
  size_t const fixed = formals.size() - 1U;
  size_t const required = static_cast<size_t>(
      llvm::count_if(llvm::ArrayRef(formals).drop_back(),
                     [](const Field* field) { return field->defaultValue == nullptr; }));
  if (argTypes.size() < required) {
    return fmt::format("takes at least {} argument{}, got {}", required, required == 1U ? "" : "s",
                       argTypes.size());
  }
  std::unordered_map<std::string, Type*> bindings;
  for (size_t i = 0; i < argTypes.size(); ++i) {
    bool const gathered = i >= fixed;
    Type* formal = gathered ? element : formals[i]->type;
    if (SymbolTable::matchGenericParameter(formal, argTypes[i], bindings,
                                           FunctionLookupKind::VALUE)) {
      continue;
    }
    // `T` already bound by an earlier argument is shown as that type: `expected int (T)`.
    std::string expected = callDiagnosticTypeName(formal);
    if (auto bound = formal->is(BaseType::TY_GENERIC) ? bindings.find(formal->getGenericName())
                                                      : bindings.end();
        bound != bindings.end() && bound->second != nullptr) {
      expected = fmt::format("{} ({})", callDiagnosticTypeName(bound->second), expected);
    }
    std::string mismatch =
        fmt::format("argument {} ({}) is {}, expected {}", i + 1, formals[std::min(i, fixed)]->name,
                    displayedArgTypes[i], expected);
    // `f(items)` for `f(xs: int...)`: the list itself, which the call must spread.
    std::unordered_map<std::string, Type*> asList = bindings;
    if (gathered && i + 1U == argTypes.size() &&
        SymbolTable::matchGenericParameter(formals.back()->type, argTypes[i], asList,
                                           FunctionLookupKind::VALUE)) {
      mismatch += "; to pass a list's elements, spread it (`items...`)";
    }
    return mismatch;
  }
  // `f()` for `f<T>(xs: T...)`: nothing says what T is.
  if (element->is(BaseType::TY_GENERIC) && !bindings.contains(element->getGenericName())) {
    return fmt::format("no argument says what `{0}` is: name it (`{1}<int>(...)`)",
                       element->getGenericName(), name);
  }
  return describeUnsatisfiedBounds(functionType, bindings);
}

auto Typechecker::describeUnsatisfiedBounds(Type* functionType,
                                            const std::unordered_map<std::string, Type*>& bindings)
    -> std::string {
  auto const bounds = traitBoundsOf(functionType);
  for (const std::string& name : functionType->getGenericParams()) {
    auto bound = bindings.find(name);
    auto traits = bounds.find(name);
    if (bound == bindings.end() || bound->second == nullptr || traits == bounds.end()) {
      continue;
    }
    for (const std::string& trait : traits->second) {
      if (std::optional<std::string> problem = traitBoundProblem(name, bound->second, trait)) {
        problem->front() = llvm::toLower(problem->front()); // it follows a colon
        return *problem;
      }
    }
  }
  return "the arguments do not satisfy its type parameters' bounds";
}

auto Typechecker::noMatchingCallError(const FuncCall* call, bool calledOnObject, llvm::SMRange span,
                                      const std::string& name,
                                      const std::vector<Value*>& candidates,
                                      const std::vector<Type*>& argTypes) -> TypeCheckError {
  // One entry per function (a symbol may be found through several scopes).
  std::vector<const Value*> functions;
  for (Value* candidate : candidates) {
    Type* fnType = candidate != nullptr ? candidate->getType() : nullptr;
    if (fnType != nullptr && fnType->is(BaseType::TY_FUNCTION) &&
        llvm::none_of(functions,
                      [fnType](const Value* seen) { return seen->getType() == fnType; })) {
      functions.push_back(candidate);
    }
  }
  if (functions.empty() || llvm::is_contained(argTypes, nullptr)) {
    return TypeCheckError(span, "Function not found: {}", name);
  }
  std::vector<std::string> displayed;
  const std::vector<Expression*> callArgs = call->getArguments();
  for (size_t i = 0; i < argTypes.size(); ++i) {
    // A string literal no overload took is typed as a `cstr`; it is a `str` to the reader.
    const auto* literal = i < callArgs.size() ? llvm::dyn_cast<Literal>(callArgs[i]) : nullptr;
    bool const stringLiteral =
        argTypes[i]->is(BaseType::TY_STRING) &&
        ((literal != nullptr && literal->getType() == TokenType::STRING) ||
         (i < callArgs.size() && llvm::isa<StringInterpolation>(callArgs[i])));
    displayed.push_back(stringLiteral ? std::string("str") : callDiagnosticTypeName(argTypes[i]));
  }
  std::string const args = "(" + llvm::join(displayed, ", ") + ")";
  // `f<int>(x)` for an `f` with another number of type parameters, before its arguments.
  size_t const typeArgCount = call->getExplicitTypeArgs().size();
  auto mismatch = [&](const Value* candidate) -> std::string {
    if (call->spreadsLastArgument() && !candidate->getType()->endsInPackSpread() &&
        !candidate->getType()->isVariadic()) {
      return "it has no variadic parameter (`xs: T...`) for `...` to spread a list into";
    }
    if (!call->spreadsLastArgument() && candidate->getType()->endsInPackSpread()) {
      return fmt::format("it takes the pack `{}`: forward one with `...` (`{}(args...)`)",
                         candidate->getType()->getFields().back()->type->toString(), name);
    }
    size_t const typeParamCount = candidate->getType()->getGenericParams().size();
    if (typeArgCount > 0U && typeParamCount != typeArgCount) {
      return fmt::format("it takes {} type argument{}, got {}",
                         typeParamCount == 0U ? "no" : std::to_string(typeParamCount),
                         typeParamCount == 1U ? "" : "s", typeArgCount);
    }
    return describeCallMismatch(candidate, calledOnObject, argTypes, displayed);
  };
  auto describe = [&](const Value* candidate) {
    return fmt::format("{}: {}", describeCallSignature(name, candidate->getType()),
                       mismatch(candidate));
  };
  if (functions.size() == 1U) {
    const Value* only = functions.front();
    return TypeCheckError(span, "Cannot call {} with {}: {}",
                          describeCallSignature(name, only->getType()), args, mismatch(only));
  }
  constexpr size_t MAX_LISTED = 6;
  std::string message = fmt::format("No overload of {} accepts {}:", name, args);
  for (size_t i = 0; i < functions.size() && i < MAX_LISTED; ++i) {
    message += "\n  " + describe(functions[i]);
  }
  if (functions.size() > MAX_LISTED) {
    message += fmt::format("\n  and {} more", functions.size() - MAX_LISTED);
  }
  return TypeCheckError(span, "{}", message);
}

} // namespace lesma
