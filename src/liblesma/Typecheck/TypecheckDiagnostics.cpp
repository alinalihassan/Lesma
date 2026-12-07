// Typechecker: warnings and recoverable errors (unused bindings, shadowing, lossy conversions).
#include <filesystem>
#include <string>
#include <unordered_set>
#include <utility>

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/Support/SMLoc.h"

#include "Typechecker.h"
#include "fmt/format.h"

#include "liblesma/AST/AST.h"
#include "liblesma/Common/Stdlib.h"
#include "liblesma/Common/TypeCheckError.h"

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
  if (mainFileIsStdlib()) {
    throw TypeCheckError(err.getSpan(), std::string(err.what()));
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
    if (v->isUsed() || importedVariableRead.contains(v->getName() + "\n" +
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

void Typechecker::warnShadowingFromEnclosing(const std::string& name, llvm::SMRange span) {
  if (warningDiagnostics == nullptr || declarationPass || scope == nullptr ||
      scope->getParent() == nullptr || !span.isValid()) {
    return;
  }
  Value* outer = scope->getParent()->lookup(name);
  if (outer == nullptr) {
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

} // namespace lesma
