// Typechecker: warnings and recoverable errors (unused bindings, shadowing, lossy conversions).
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

#include "Typechecker.h"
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

void Typechecker::appendSemanticDiagnostic(llvm::SMRange span, std::string message,
                                           AnalysisDiagnosticSeverity severity) {
  if (warningDiagnostics == nullptr) {
    return;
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
  if (warningDiagnostics == nullptr || !span.isValid()) {
    return;
  }
  if (mainFileIsStdlib()) {
    return;
  }
  for (const AnalysisDiagnostic& existing : *warningDiagnostics) {
    if (existing.severity == AnalysisDiagnosticSeverity::Warning && existing.message == message &&
        existing.span.Start.getPointer() == span.Start.getPointer() &&
        existing.span.End.getPointer() == span.End.getPointer() &&
        existing.spanSourceMgr.get() == diagnosticUnitSourceMgr.get() &&
        existing.spanBufferId == diagnosticUnitBufferId) {
      return;
    }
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
  llvm::SMRange const span = err.getSpan().isValid() ? err.getSpan() : llvm::SMRange();
  std::string const message = std::string(err.what());
  for (const AnalysisDiagnostic& existing : *warningDiagnostics) {
    if (existing.severity == AnalysisDiagnosticSeverity::Error && existing.message == message &&
        existing.span.Start.getPointer() == span.Start.getPointer() &&
        existing.span.End.getPointer() == span.End.getPointer() &&
        existing.spanSourceMgr.get() == diagnosticUnitSourceMgr.get() &&
        existing.spanBufferId == diagnosticUnitBufferId) {
      return;
    }
  }
  appendSemanticDiagnostic(span, message, AnalysisDiagnosticSeverity::Error);
}

void Typechecker::markValueRead(Value* sym) {
  if (sym == nullptr || declarationPass) {
    return;
  }
  const std::string& n = sym->getName();
  if (!n.empty() && n[0] == '_') {
    return;
  }
  if (n == "self") {
    return;
  }
  const auto kind = sym->getDeclarationKind();
  if (kind == ValueDeclarationKind::VARIABLE || kind == ValueDeclarationKind::PARAMETER ||
      kind == ValueDeclarationKind::PROPERTY) {
    sym->setUsed(true);
    return;
  }
  if (kind == ValueDeclarationKind::METHOD || kind == ValueDeclarationKind::FUNCTION) {
    sym->setUsed(true);
    return;
  }
  if (sym->getCategory() == ValueCategory::MODULE_SYMBOL && sym->getType() != nullptr &&
      sym->getType()->is(BaseType::TY_IMPORT)) {
    sym->setUsed(true);
  }
}

void Typechecker::checkUnusedBindingsInScope(SymbolTable* blockScope) {
  if (warningDiagnostics == nullptr || blockScope == nullptr || declarationPass) {
    return;
  }
  // Declaration + definition passes each insert a symbol for the same VarDecl, so the multimap
  // can hold duplicate names; emit at most one unused diagnostic per declaration span per scope
  // (same span => same VarDecl), while still warning for distinct bindings that share a name.
  std::unordered_set<std::string> variableNameReadInScope;
  for (Value* u : blockScope->getSymbols()) {
    if (u->getDeclarationKind() == ValueDeclarationKind::VARIABLE && u->isUsed()) {
      variableNameReadInScope.insert(u->getName());
    }
  }
  struct UnusedVarDeclSpanHash {
    auto operator()(llvm::SMRange s) const noexcept -> std::size_t {
      const void* a = s.Start.getPointer();
      const void* b = s.End.getPointer();
      const std::size_t ha = std::hash<const void*>{}(a);
      const std::size_t hb = std::hash<const void*>{}(b);
      return ha ^ (hb + 0x9e3779b9U + (ha << 6U) + (ha >> 2U));
    }
  };
  struct UnusedVarDeclSpanEq {
    auto operator()(llvm::SMRange lhs, llvm::SMRange rhs) const noexcept -> bool {
      return lhs.Start.getPointer() == rhs.Start.getPointer() &&
             lhs.End.getPointer() == rhs.End.getPointer();
    }
  };
  std::unordered_set<llvm::SMRange, UnusedVarDeclSpanHash, UnusedVarDeclSpanEq>
      warnedUnusedVariableDecl;
  std::unordered_set<std::string> warnedUnusedParameter;
  std::unordered_set<std::string> warnedUnusedImport;
  // `from m import *` binds every exported name to the same import statement: it is used if any of
  // them is, and is reported once otherwise.
  auto isImportStub = [](Value* v) {
    return v->getCategory() == ValueCategory::MODULE_SYMBOL && v->getType() != nullptr &&
           v->getType()->is(BaseType::TY_IMPORT);
  };
  std::unordered_set<llvm::SMRange, UnusedVarDeclSpanHash, UnusedVarDeclSpanEq> usedImportSpans;
  // The name to report for each import statement: the module's own binding when there is one.
  std::unordered_map<llvm::SMRange, std::string, UnusedVarDeclSpanHash, UnusedVarDeclSpanEq>
      importReportName;
  for (Value* v : blockScope->getSymbols()) {
    if (!isImportStub(v)) {
      continue;
    }
    if (v->isUsed()) {
      usedImportSpans.insert(v->getDeclarationSpan());
    }
    std::string const moduleName =
        std::filesystem::path(v->getType()->getDeclarationFilePath()).stem().string();
    auto [it, inserted] = importReportName.try_emplace(v->getDeclarationSpan(), v->getName());
    if (!inserted && v->getName() == moduleName) {
      it->second = v->getName();
    }
  }
  std::unordered_set<llvm::SMRange, UnusedVarDeclSpanHash, UnusedVarDeclSpanEq> warnedImportSpans;
  for (Value* v : blockScope->getSymbols()) {
    const std::string& n = v->getName();
    if (!n.empty() && n[0] == '_') {
      continue;
    }
    if (n == "self") {
      continue;
    }
    if (v->isExported()) {
      continue;
    }
    if (v->getDeclarationKind() == ValueDeclarationKind::VARIABLE && !v->isUsed()) {
      if (variableNameReadInScope.contains(n)) {
        continue;
      }
      llvm::SMRange const declSpan = v->getDeclarationSpan();
      if (warnedUnusedVariableDecl.insert(declSpan).second) {
        emitWarning(declSpan, "Unused variable '" + n + "'");
      }
      continue;
    }
    if (v->getDeclarationKind() == ValueDeclarationKind::PARAMETER && !v->isUsed()) {
      if (warnedUnusedParameter.insert(n).second) {
        emitWarning(v->getDeclarationSpan(), "Unused parameter '" + n + "'");
      }
      continue;
    }
    if (isImportStub(v) && !v->isUsed()) {
      llvm::SMRange const span = v->getDeclarationSpan();
      if (usedImportSpans.contains(span) || !warnedImportSpans.insert(span).second) {
        continue;
      }
      std::string const& reported = importReportName.contains(span) ? importReportName[span] : n;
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
  if (outer->getCategory() == ValueCategory::MODULE_SYMBOL && outer->getType() != nullptr &&
      outer->getType()->is(BaseType::TY_IMPORT)) {
    emitWarning(span, "Declaration of '" + name + "' shadows an import");
    return;
  }
  emitWarning(span, "Declaration of '" + name + "' shadows an outer binding");
}

auto Typechecker::tryGetLiteralBool(const Expression* e, bool& outValue) -> bool {
  const auto* lit = llvm::dyn_cast_if_present<Literal>(e);
  if (lit == nullptr) {
    return false;
  }
  switch (lit->getType()) {
  case TokenType::TRUE_:
    outValue = true;
    return true;
  case TokenType::FALSE_:
    outValue = false;
    return true;
  case TokenType::BOOL: {
    const std::string& v = lit->getValue();
    if (v == "true") {
      outValue = true;
      return true;
    }
    if (v == "false") {
      outValue = false;
      return true;
    }
    return false;
  }
  default:
    return false;
  }
}

void Typechecker::warnIfTrivialBoolCondition(const Expression* cond) {
  if (warningDiagnostics == nullptr || declarationPass || cond == nullptr) {
    return;
  }
  if (llvm::dyn_cast_if_present<Else>(cond) != nullptr) {
    return;
  }
  bool v = false;
  if (!tryGetLiteralBool(cond, v)) {
    return;
  }
  emitWarning(cond->getSpan(), v ? "Condition is always true" : "Condition is always false");
}

void Typechecker::warnIfEmptyCompoundBody(const Compound* block, const char* context) {
  if (warningDiagnostics == nullptr || declarationPass || block == nullptr) {
    return;
  }
  if (!block->getChildren().empty()) {
    return;
  }
  emitWarning(block->getSpan(), std::string("Empty ") + context);
}

auto Typechecker::isLossyImplicitConversion(Type* from, Type* to) -> bool {
  if (from == nullptr || to == nullptr) {
    return false;
  }
  if (from->is(BaseType::TY_GENERIC) || to->is(BaseType::TY_GENERIC)) {
    return false;
  }
  if (from->isEqual(to)) {
    return false;
  }
  if (to->is(BaseType::TY_FLOAT) || to->is(BaseType::TY_FLOAT32)) {
    return from->is(BaseType::TY_INT) ||
           (to->is(BaseType::TY_FLOAT32) && from->is(BaseType::TY_FLOAT));
  }
  if (to->is(BaseType::TY_INT)) {
    return from->isFloatingPoint();
  }
  return false;
}

void Typechecker::warnIfLossyConversion(llvm::SMRange span, Type* from, Type* to) {
  if (warningDiagnostics == nullptr || declarationPass || from == nullptr || to == nullptr ||
      !span.isValid()) {
    return;
  }
  if (!isAssignableTo(from, to) || !isLossyImplicitConversion(from, to)) {
    return;
  }
  emitWarning(span, fmt::format("Implicit conversion from {} to {} may lose precision",
                                from->toString(), to->toString()));
}

} // namespace lesma
