// Typechecker: imports (one analysis per module per program), the implicit stdlib and imported
// traits.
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

struct Typechecker::TypecheckImportActiveGuard {
  std::string key;

  explicit TypecheckImportActiveGuard(std::string normalizedPath) : key(std::move(normalizedPath)) {
    if (!typecheckingImportPathsInProgress().insert(key).second) {
      throw TypeCheckError(llvm::SMRange(), "Circular import detected: {}", key);
    }
  }

  ~TypecheckImportActiveGuard() { typecheckingImportPathsInProgress().erase(key); }

  TypecheckImportActiveGuard(TypecheckImportActiveGuard const&) = delete;
  auto operator=(TypecheckImportActiveGuard const&) -> TypecheckImportActiveGuard& = delete;
  TypecheckImportActiveGuard(TypecheckImportActiveGuard&&) = delete;
  auto operator=(TypecheckImportActiveGuard&&) -> TypecheckImportActiveGuard& = delete;
};

auto Typechecker::typecheckingImportPathsInProgress() -> std::unordered_set<std::string>& {
  thread_local std::unordered_set<std::string> paths;
  return paths;
}

void Typechecker::mergeImportedAnalysisTypeCachesInto(
    std::vector<std::unique_ptr<Type>>& dest, const std::shared_ptr<ImportedModuleAnalysis>& mod) {
  if (mod == nullptr) {
    return;
  }
  for (auto& t : mod->typeCache) {
    dest.push_back(std::move(t));
  }
  mod->typeCache.clear();
  if (mod->rootScope != nullptr) {
    mod->rootScope->releaseOwnedTypesInto(dest);
  }
  for (auto& [path, nested] : mod->importedModules) {
    (void) path;
    mergeImportedAnalysisTypeCachesInto(dest, nested);
  }
}

void Typechecker::insertImportedVariableAlias(const std::string& resolvedPath,
                                              const std::string& exportedName,
                                              const std::string& localName) {
  SymbolTable* importRoot = getOrTypecheckImport(resolvedPath);
  if (importRoot == nullptr) {
    return;
  }
  Value* vs = importRoot->lookup(exportedName);
  if (vs == nullptr || vs->getDeclarationKind() != ValueDeclarationKind::VARIABLE ||
      !vs->isExported()) {
    return;
  }
  auto clone = std::make_unique<Value>(localName, vs->getType());
  clone->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
  clone->setDeclarationKind(ValueDeclarationKind::VARIABLE);
  clone->setMutable(vs->getMutability());
  clone->setDeclarationSpan(vs->getDeclarationSpan());
  clone->setDeclarationFilePath(vs->getDeclarationFilePath());
  clone->setExported(false);
  scope->insertSymbol(std::move(clone));
}

auto Typechecker::resolveImportPath(const std::string& filepath, bool isStd) const -> std::string {
  if (isStd || mainFilePath.empty()) {
    return filepath;
  }
  return fmt::format("{}/{}", std::filesystem::absolute(mainFilePath).parent_path().string(),
                     filepath);
}

auto Typechecker::getOrTypecheckImport(const std::string& absolutePath) -> SymbolTable* {
  const std::string normPath = normalizeResolvedFilesystemPath(absolutePath);
  auto it = importedModuleCache.find(normPath);
  if (it != importedModuleCache.end()) {
    return it->second != nullptr ? it->second->rootScope.get() : nullptr;
  }
  // Another module of this program already analyzed it (every module imports base.les, for
  // one): reuse that analysis so the file is typechecked once and all importers share its types.
  if (auto shared = programImports->find(normPath); shared != programImports->end() &&
                                                    shared->second != nullptr &&
                                                    shared->second->rootScope != nullptr) {
    mergeImportedSpecializations(*shared->second);
    importedModuleCache[normPath] = shared->second;
    return shared->second->rootScope.get();
  }
  TypecheckImportActiveGuard const activeGuard(normPath);
  auto buffer =
      phaseTimer != nullptr
          ? phaseTimer->measureFile("Reading", normPath,
                                    [&]() -> llvm::ErrorOr<std::unique_ptr<llvm::MemoryBuffer>> {
                                      return Stdlib::openFile(normPath);
                                    })
          : Stdlib::openFile(normPath);
  if (!buffer) {
    return nullptr;
  }
  if (programSourceMgr == nullptr) {
    programSourceMgr = diagnosticUnitSourceMgr != nullptr ? diagnosticUnitSourceMgr
                                                          : std::make_shared<llvm::SourceMgr>();
  }
  std::shared_ptr<llvm::SourceMgr> srcMgr = programSourceMgr;
  unsigned const bufferId = srcMgr->AddNewSourceBuffer(std::move(*buffer), llvm::SMLoc());
  auto lexer = std::make_unique<Lexer>(srcMgr);
  if (phaseTimer != nullptr) {
    phaseTimer->measureFile("Lexing", normPath, [&]() -> void { lexer->scanAll(); });
  } else {
    lexer->scanAll();
  }
  auto parser = std::make_unique<Parser>(lexer->getTokens(), nullptr, srcMgr, bufferId, normPath);
  // The bodies this unit does not check (see skipStdlibFunctionBodies) need not be parsed.
  parser->setSkipFunctionBodies(skipStdlibFunctionBodies && Stdlib::contains(normPath));
  if (phaseTimer != nullptr) {
    phaseTimer->measureFile("Parsing", normPath, [&]() -> void { parser->parse(); });
  } else {
    parser->parse();
  }
  Compound* ast = parser->getAst();
  if (ast == nullptr) {
    return nullptr;
  }
  Typechecker sub(normPath, getExports, warningDiagnostics, srcMgr, bufferId, phaseTimer);
  sub.ownedProgramImports.reset();
  sub.programImports = programImports;
  sub.programSourceMgr = programSourceMgr;
  sub.buildImportIndexes = buildImportIndexes;
  sub.skipStdlibFunctionBodies = skipStdlibFunctionBodies;
  if (phaseTimer != nullptr) {
    phaseTimer->measureFile("Typecheck", normPath, [&]() -> void { sub.run(ast); });
  } else {
    sub.run(ast);
  }
  auto imported = std::make_shared<ImportedModuleAnalysis>();
  imported->sourceMgr = std::move(srcMgr);
  imported->mainBufferId = bufferId;
  imported->mainFilePath = normPath;
  imported->parser = std::move(parser);
  imported->typeCache = sub.takeTypeCache();
  imported->rootScope = sub.takeRootScope();
  imported->specializedTypeEnv = sub.takeSpecializedTypeEnv();
  imported->specializedTypeToTemplate = sub.takeSpecializedTypeToTemplate();
  imported->specializedClassTypes = sub.takeSpecializedClassTypes();
  mergeImportedSpecializations(*imported);
  if (buildImportIndexes) {
    imported->index = buildAnalysisIndex(
        imported->parser != nullptr ? imported->parser->getAst() : nullptr,
        imported->sourceMgr.get(), imported->mainBufferId, imported->mainFilePath);
  }
  imported->importAliasToPath = sub.takeImportAliasToPath();
  imported->importedNameToSource = sub.takeImportedNameToSource();
  imported->importedModules = sub.takeImportedModules();
  imported->functionBodiesSkipped = sub.skippedFunctionBodies;
  SymbolTable* scopePtr = imported->rootScope.get();
  (*programImports)[normPath] = imported;
  importedModuleCache[normPath] = std::move(imported);
  return scopePtr;
}

auto Typechecker::mergeImportedSpecializations(const ImportedModuleAnalysis& imported) -> void {
  for (const auto& [ty, env] : imported.specializedTypeEnv) {
    if (ty->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
      specializedTraitExistentialEnv[ty] = env;
    } else {
      specializedTypeEnv[ty] = env;
    }
  }
  for (const auto& [specPtr, tmplPtr] : imported.specializedTypeToTemplate) {
    specializedTypeToTemplate[specPtr] = tmplPtr;
  }
  for (const auto& kv : imported.specializedClassTypes) {
    specializedClassTypes[kv.first] = kv.second;
  }
}

void Typechecker::markImportNameStubUsedForQualifiedAccess(const std::string& modulePath,
                                                           const std::string& exportedName) {
  if (declarationPass) {
    return;
  }
  for (const auto& [localName, src] : importedNameToSource) {
    if (src.first != modulePath || src.second != exportedName) {
      continue;
    }
    Value* stub = scope->lookupImportModuleSymbol(localName);
    if (stub != nullptr) {
      markValueRead(stub);
    }
    return;
  }
}

auto Typechecker::registerTraitsFromImportedModule(std::unique_ptr<lesma::Value>& result,
                                                   const std::string& absolutePath) -> void {
  if (absolutePath.empty()) {
    return;
  }
  const std::string normPath = normalizeResolvedFilesystemPath(absolutePath);
  (void) getOrTypecheckImport(normPath);
  auto it = importedModuleCache.find(normPath);
  if (it == importedModuleCache.end() || it->second == nullptr || it->second->parser == nullptr) {
    return;
  }
  Compound* ast = it->second->parser->getAst();
  if (ast == nullptr || it->second->rootScope == nullptr) {
    return;
  }
  SymbolTable* savedScope = scope;
  scope = it->second->rootScope.get();
  for (Statement* stmt : ast->getChildren()) {
    if (auto* tr = llvm::dyn_cast_if_present<TraitDecl>(stmt)) {
      if (!traitRegistry.contains(tr->getIdentifier())) {
        traitRegistry[tr->getIdentifier()] = tr;
        traitMethodSignatures[tr->getIdentifier()].clear();
        auto savedImpTraitG = currentGenericTypes;
        for (const auto& p : tr->getGenericParamDecls()) {
          currentGenericTypes[p.name] = cacheType(std::make_unique<Type>(p.name));
        }
        Type* traitTy = scope->lookupType(tr->getIdentifier());
        for (FuncDecl* req : tr->getRequirements()) {
          if (traitTy != nullptr) {
            traitMethodSignatures[tr->getIdentifier()][req->getName()].push_back(
                buildMethodFunctionType(result, req, traitTy));
          }
        }
        currentGenericTypes = std::move(savedImpTraitG);
      }
    }
  }
  scope = savedScope;
}

auto Typechecker::visit(const Import* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  if (!declarationPass) {
    return result;
  }
  auto* importType = cacheType(std::make_unique<Type>(BaseType::TY_IMPORT));
  const std::string resolvedPath = resolveImportPath(node->getFilePath(), node->isStd());
  if (node->isStd()) {
    // The parser already resolved `import math` to its stdlib path.
    importType->setDeclarationFilePath(normalizeResolvedFilesystemPath(node->getFilePath()));
  } else {
    importType->setDeclarationFilePath(
        std::filesystem::absolute(std::filesystem::path(resolvedPath)).lexically_normal().string());
  }
  // A module that does not exist is an error here, at its import, not "void" at every use.
  if (!Stdlib::fileExists(importType->getDeclarationFilePath())) {
    std::string const name = getBasename(node->getFilePath());
    TypeCheckError const error =
        node->isStd()
            ? TypeCheckError(node->getSpan(),
                             "No module named `{}` in the standard library (a file of your own "
                             "is imported by path: `import \"{}.les\"`)",
                             name, name)
            : TypeCheckError(node->getSpan(), "Cannot find `{}` to import", node->getFilePath());
    if (warningDiagnostics == nullptr) {
      throw error;
    }
    recoverFromTypeError(error);
    return result;
  }
  registerTraitsFromImportedModule(result, importType->getDeclarationFilePath());
  auto addImportSymbol = [this, &importType](const std::string& name, llvm::SMRange declSpan) {
    if (!name.empty()) {
      auto symbol = std::make_unique<Value>(name, importType);
      symbol->setCategory(ValueCategory::MODULE_SYMBOL);
      symbol->setDeclarationKind(ValueDeclarationKind::NAMESPACE);
      symbol->setDeclarationSpan(declSpan.isValid() ? declSpan : llvm::SMRange());
      symbol->setDeclarationFilePath(mainFilePath);
      scope->insertSymbol(std::move(symbol));
    }
  };
  if (node->getImportAll() && node->getImportScope() && getExports) {
    ExportDiscoveryResult const discovery =
        getExports(node->getFilePath(), node->isStd(), mainFilePath);
    if (!discovery.failureMessage.empty()) {
      std::string const msg = fmt::format("Import * failed: {}", discovery.failureMessage);
      if (warningDiagnostics == nullptr) {
        throw TypeCheckError(node->getSpan(), msg);
      }
      recoverFromTypeError(TypeCheckError(node->getSpan(), msg));
      return result;
    }
    for (const std::string& name : discovery.names) {
      if (auto existing = importedNameToSource.find(name); existing != importedNameToSource.end()) {
        if (existing->second == std::make_pair(resolvedPath, name)) {
          continue; // overloads of one exported name are listed once per overload
        }
        // The prelude's names give way, as they do to `from m import name` and to local
        // declarations; two imported modules exporting one name still conflict.
        if (!Stdlib::isPrelude(existing->second.first)) {
          throw TypeCheckError(node->getSpan(),
                               "Import * conflicts: `{}` is already imported from another module",
                               name);
        }
      }
      addImportSymbol(name, node->getSpan());
      importedNameToSource[name] = std::make_pair(resolvedPath, name);
      insertImportedVariableAlias(resolvedPath, name, name);
    }
    std::string aliasName =
        node->getAlias().empty() ? getBasename(node->getFilePath()) : node->getAlias();
    addImportSymbol(aliasName,
                    node->getAliasSpan().isValid() ? node->getAliasSpan() : node->getSpan());
    importAliasToPath[aliasName] = resolvedPath;
    return result;
  }
  if (node->getImportedNames().empty()) {
    std::string aliasName =
        node->getAlias().empty() ? getBasename(node->getFilePath()) : node->getAlias();
    addImportSymbol(aliasName,
                    node->getAliasSpan().isValid() ? node->getAliasSpan() : node->getSpan());
    importAliasToPath[aliasName] = resolvedPath;
    return result;
  }
  for (const ImportedNameBinding& binding : node->getImportedNames()) {
    const std::string& name = binding.name;
    const std::string& alias = binding.alias;
    const std::string localName = alias.empty() ? name : alias;
    llvm::SMRange const localSpan =
        !alias.empty() && binding.aliasSpan.isValid()
            ? binding.aliasSpan
            : (binding.nameSpan.isValid() ? binding.nameSpan : node->getSpan());
    addImportSymbol(localName, localSpan);
    importedNameToSource[localName] = std::make_pair(resolvedPath, name);
    insertImportedVariableAlias(resolvedPath, name, localName);
  }
  return result;
}

} // namespace lesma
