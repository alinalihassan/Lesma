// Typechecker: imports (one analysis per module per program), the implicit stdlib and imported
// traits.
#include <filesystem>
#include <memory>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/SMLoc.h"
#include "llvm/Support/SaveAndRestore.h"
#include "llvm/Support/SourceMgr.h"

#include "Typechecker.h"
#include "fmt/format.h"

#include "liblesma/AST/AST.h"
#include "liblesma/Common/Stdlib.h"
#include "liblesma/Common/TypeCheckError.h"
#include "liblesma/Common/Utils.h"
#include "liblesma/Driver/PackageGraph.h"
#include "liblesma/Frontend/Lexer.h"
#include "liblesma/Frontend/Parser.h"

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
  for (auto& [_, nested] : mod->importedModules) {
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
  // Named as imported, declared as in its module (a re-export of it names that storage).
  auto clone = newStorageSymbol(vs->getDeclaredName(), vs->getType(),
                                ValueDeclarationKind::VARIABLE, vs->getDeclarationSpan());
  clone->renameAsReExport(localName);
  clone->setMutable(vs->getMutability());
  clone->setDeclarationFilePath(vs->getDeclarationFilePath().empty() ? resolvedPath
                                                                      : vs->getDeclarationFilePath());
  clone->setExported(false);
  scope->insertSymbol(std::move(clone));
}

auto Typechecker::resolveStdlibImport(const Import* node) -> std::optional<std::string> {
  std::string const& name = node->getTarget();
  std::string path = Stdlib::modulePath(name + ".les");
  if (Stdlib::fileExists(path)) {
    return path;
  }
  const Package* own =
      packageGraph != nullptr ? packageGraph->packageContaining(mainFilePath) : nullptr;
  if (own != nullptr) {
    recoverFromTypeError(TypeCheckError(
        node->getSpan(),
        "No module named `{}`: it is neither a dependency of package `{}` (declare it in "
        "\"dependencies\" in {}) nor a standard library module",
        name, own->describe(), own->manifest.path.string()));
  } else {
    recoverFromTypeError(TypeCheckError(node->getSpan(),
                                        "No module named `{}` in the standard library (a file of "
                                        "your own is imported by path: `import \"{}.les\"`)",
                                        name, name));
  }
  return std::nullopt;
}

auto Typechecker::resolveImport(const Import* node) -> std::optional<std::string> {
  std::string path;
  if (node->isModuleName()) {
    PackageGraph::NamedImport named;
    if (packageGraph != nullptr) {
      named = packageGraph->resolveNamedImport(mainFilePath, node->getPackageName(),
                                               node->getExportName());
    }
    switch (named.kind) {
    case PackageGraph::NamedImport::Kind::Error:
      recoverFromTypeError(TypeCheckError(node->getSpan(), "{}", named.error));
      return std::nullopt;
    case PackageGraph::NamedImport::Kind::Module:
      path = std::move(named.path);
      break;
    case PackageGraph::NamedImport::Kind::NotADependency: {
      if (!node->isDotted()) {
        std::optional<std::string> stdlibPath = resolveStdlibImport(node);
        if (stdlibPath) {
          node->setResolvedPath(*stdlibPath);
        }
        return stdlibPath;
      }
      const Package* own =
          packageGraph != nullptr ? packageGraph->packageContaining(mainFilePath) : nullptr;
      if (own != nullptr) {
        recoverFromTypeError(TypeCheckError(
            node->getSpan(),
            "`{}` is not a dependency of package `{}`: `import {}` names an export of a "
            "dependency (the standard library has no submodules)",
            node->getPackageName(), own->describe(), node->getTarget()));
      } else {
        recoverFromTypeError(TypeCheckError(
            node->getSpan(),
            "`import {}` names an export of a dependency, but this file is not part of a project "
            "(a les.jsonc with \"dependencies\")",
            node->getTarget()));
      }
      return std::nullopt;
    }
    }
  } else {
    std::filesystem::path const base = mainFilePath.empty()
                                           ? std::filesystem::current_path()
                                           : std::filesystem::absolute(mainFilePath).parent_path();
    path = (base / node->getTarget()).lexically_normal().string();
    if (!Stdlib::fileExists(path)) {
      recoverFromTypeError(
          TypeCheckError(node->getSpan(), "Cannot find `{}` to import", node->getTarget()));
      return std::nullopt;
    }
    if (packageGraph != nullptr) {
      std::string const error =
          packageGraph->checkPathImport(mainFilePath, path, node->getTarget());
      if (!error.empty()) {
        recoverFromTypeError(TypeCheckError(node->getSpan(), "{}", error));
        return std::nullopt;
      }
    }
  }
  node->setResolvedPath(path);
  return path;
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
    adoptImportsOf(*shared->second);
    return shared->second->rootScope.get();
  }
  TypecheckImportActiveGuard const activeGuard(normPath);
  // Each phase of reading the module is timed when phase timing is on.
  auto measured = [this, &normPath](const char* phase, auto&& work) -> decltype(auto) {
    return phaseTimer != nullptr ? phaseTimer->measureFile(phase, normPath, work) : work();
  };
  auto buffer = measured("Reading", [&]() { return Stdlib::openFile(normPath); });
  if (!buffer) {
    return nullptr;
  }
  if (programSourceMgr == nullptr) {
    programSourceMgr = diagnosticUnitSourceMgr != nullptr ? diagnosticUnitSourceMgr
                                                          : std::make_shared<llvm::SourceMgr>();
  }
  // The bodies an object supplies (see skipBodiesOf) are neither parsed nor checked.
  bool const skipsBodies = skipBodiesOf && skipBodiesOf(normPath, (*buffer)->getBuffer());
  std::shared_ptr<llvm::SourceMgr> srcMgr = programSourceMgr;
  unsigned const bufferId = srcMgr->AddNewSourceBuffer(std::move(*buffer), llvm::SMLoc());
  auto lexer = std::make_unique<Lexer>(srcMgr);
  lexer->setSkipComments(true);
  measured("Lexing", [&]() { lexer->scanAll(); });
  auto parser =
      std::make_unique<Parser>(lexer->tokensView(), true, nullptr, srcMgr, bufferId, normPath);
  parser->setSkipFunctionBodies(skipsBodies);
  measured("Parsing", [&]() { parser->parse(); });
  Compound* ast = parser->getAst();
  if (ast == nullptr) {
    return nullptr;
  }
  auto subChecker = std::make_shared<Typechecker>(normPath, getExports, warningDiagnostics, srcMgr,
                                                  bufferId, phaseTimer);
  Typechecker& sub = *subChecker;
  sub.ownedProgramImports.reset();
  sub.programImports = programImports;
  sub.programSourceMgr = programSourceMgr;
  sub.buildImportIndexes = buildImportIndexes;
  sub.skipBodiesOf = skipBodiesOf;
  sub.skipsOwnBodies = skipsBodies;
  sub.packageGraph = packageGraph;
  measured("Typecheck", [&]() { sub.run(ast); });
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
  for (Statement* stmt : ast->getChildren()) {
    if (auto* trait = llvm::dyn_cast_if_present<TraitDecl>(stmt)) {
      std::string const key = sub.traitKeyOfDecl(trait);
      if (auto sigIt = sub.traitMethodSignatures.find(key);
          sigIt != sub.traitMethodSignatures.end()) {
        imported->traitMethodSignatures[key] = sigIt->second;
      }
    }
  }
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
  sub.warningDiagnostics = nullptr; // the importer's list may not outlive this checker
  imported->checker = std::move(subChecker);
  SymbolTable* scopePtr = imported->rootScope.get();
  (*programImports)[normPath] = imported;
  importedModuleCache[normPath] = imported;
  adoptImportsOf(*imported);
  return scopePtr;
}

auto Typechecker::adoptDeclaringModule(const std::string& declarationFilePath) -> bool {
  if (declarationFilePath.empty() || declarationFilePath == mainFilePath) {
    return false;
  }
  const std::string normPath = normalizeResolvedFilesystemPath(declarationFilePath);
  if (importedModuleCache.contains(normPath)) {
    return true;
  }
  // Only a finished analysis: the module may be the one being checked (an import cycle).
  auto shared = programImports->find(normPath);
  if (shared == programImports->end() || shared->second == nullptr ||
      shared->second->rootScope == nullptr) {
    return false;
  }
  mergeImportedSpecializations(*shared->second);
  importedModuleCache[normPath] = shared->second;
  adoptImportsOf(*shared->second);
  return true;
}

auto Typechecker::registerTraitOfType(Type* traitType) -> void {
  if (traitType == nullptr || !traitType->is(BaseType::TY_TRAIT_EXISTENTIAL) ||
      !registeredTraitKey(traitKeyOf(traitType)).empty()) {
    return;
  }
  Type* declared = traitType->getSpecializationTemplate() != nullptr
                       ? traitType->getSpecializationTemplate()
                       : traitType;
  // Calls through the trait read its requirements, registered per unit from the modules that
  // declare traits: the one declaring this trait may never have been imported here.
  const std::string& path = declared->getDeclarationFilePath();
  if (adoptDeclaringModule(path)) {
    registerTraitsFromImportedModule(path);
  }
}

auto Typechecker::adoptImportsOf(const ImportedModuleAnalysis& module) -> void {
  // Every type an imported module's declarations name (a method's result, a field, a payload) is
  // declared in it or in a module it reached, whose analysis is finished: that whole closure
  // joins this unit's lookups, so the methods of such a type are found wherever its values go.
  for (const auto& [path, nested] : module.importedModules) {
    if (nested == nullptr || nested->rootScope == nullptr || path == mainFilePath ||
        importedModuleCache.contains(path)) {
      continue;
    }
    mergeImportedSpecializations(*nested);
    importedModuleCache[path] = nested;
    adoptImportsOf(*nested);
  }
}

auto Typechecker::mergeImportedSpecializations(const ImportedModuleAnalysis& imported) -> void {
  for (const auto& [ty, env] : imported.specializedTypeEnv) {
    if (ty->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
      specializedTraitExistentialEnv[ty] = env;
    } else {
      specializedTypeEnv[ty] = env;
    }
  }
  for (const auto& [specialized, classTemplate] : imported.specializedTypeToTemplate) {
    specializedTypeToTemplate[specialized] = classTemplate;
  }
  for (const auto& [key, specialized] : imported.specializedClassTypes) {
    specializedClassTypes[key] = specialized;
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
    markValueRead(scope->lookupImportModuleSymbol(localName));
    return;
  }
}

auto Typechecker::registerTraitsFromImportedModule(const std::string& absolutePath) -> void {
  if (absolutePath.empty()) {
    return;
  }
  const std::string normPath = normalizeResolvedFilesystemPath(absolutePath);
  (void) getOrTypecheckImport(normPath);
  auto it = importedModuleCache.find(normPath);
  const ImportedModuleAnalysis* imported =
      it != importedModuleCache.end() ? it->second.get() : nullptr;
  Compound* ast =
      imported != nullptr && imported->parser != nullptr ? imported->parser->getAst() : nullptr;
  if (ast == nullptr || imported->rootScope == nullptr) {
    return;
  }
  llvm::SaveAndRestore<SymbolTable*> const moduleScope(scope, imported->rootScope.get());
  for (Statement* stmt : ast->getChildren()) {
    auto* tr = llvm::dyn_cast_if_present<TraitDecl>(stmt);
    if (tr == nullptr) {
      continue;
    }
    // Keyed by the module that declares it: another module's trait of this name is another one.
    std::string const key = Type::makeTraitKey(
        normalizeResolvedFilesystemPath(imported->mainFilePath), tr->getIdentifier());
    if (traitRegistry.contains(key)) {
      continue;
    }
    traitRegistry[key] = tr;
    traitDeclKeys[tr] = key;
    importedTraitScopes[tr] = imported->rootScope.get();
    auto& signatures = traitMethodSignatures[key];
    signatures.clear();
    // Resolved by the module itself: its requirements may name types only it imports. The
    // program's modules share their types.
    if (auto ownIt = imported->traitMethodSignatures.find(key);
        ownIt != imported->traitMethodSignatures.end()) {
      signatures = ownIt->second;
      continue;
    }
    llvm::SaveAndRestore<std::unordered_map<std::string, Type*>> const traitGenerics(
        currentGenericTypes);
    for (const auto& p : tr->getGenericParamDecls()) {
      currentGenericTypes[p.name] = cacheType(std::make_unique<Type>(p.name));
    }
    if (Type* traitTy = scope->lookupType(tr->getIdentifier())) {
      for (FuncDecl* req : tr->getRequirements()) {
        signatures[req->getName()].push_back(buildMethodFunctionType(req, traitTy));
      }
    }
  }
}

auto Typechecker::visit(const Import* node) -> void {
  if (!declarationPass) {
    return;
  }
  // A module that does not exist (or may not be imported from here) is an error at its import,
  // not "void" at every use.
  std::optional<std::string> const resolved = resolveImport(node);
  if (!resolved) {
    return;
  }
  const std::string& resolvedPath = *resolved;
  directImports.insert(normalizeResolvedFilesystemPath(resolvedPath));
  auto* importType = cacheType(std::make_unique<Type>(BaseType::TY_IMPORT));
  importType->setDeclarationFilePath(
      node->isModuleName() ? normalizeResolvedFilesystemPath(resolvedPath) : resolvedPath);
  registerTraitsFromImportedModule(importType->getDeclarationFilePath());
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
  // `import m` / `import m as alias`: the module's own name.
  auto addModuleAlias = [&]() {
    std::string aliasName = node->getAlias();
    if (aliasName.empty()) {
      aliasName = node->isModuleName() ? node->getTarget().substr(node->getTarget().rfind('.') + 1)
                                       : getBasename(node->getTarget());
    }
    addImportSymbol(aliasName,
                    node->getAliasSpan().isValid() ? node->getAliasSpan() : node->getSpan());
    importAliasToPath[aliasName] = resolvedPath;
  };
  if (node->getImportAll() && node->getImportScope() && getExports) {
    ExportDiscoveryResult const discovery = getExports(resolvedPath);
    if (!discovery.failureMessage.empty()) {
      recoverFromTypeError(
          TypeCheckError(node->getSpan(), "Import * failed: {}", discovery.failureMessage));
      return;
    }
    for (const std::string& name : discovery.names) {
      // Where the name is declared: one declaration reached through two modules is no conflict.
      auto const [sourcePath, sourceName] = canonicalImportSource({resolvedPath, name});
      if (auto existing = importedNameToSource.find(name); existing != importedNameToSource.end()) {
        if (existing->second == std::make_pair(sourcePath, sourceName)) {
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
      importedNameToSource[name] = std::make_pair(sourcePath, sourceName);
      insertImportedVariableAlias(sourcePath, sourceName, name);
    }
    addModuleAlias();
    return;
  }
  if (node->getImportedNames().empty()) {
    addModuleAlias();
    return;
  }
  // `from m import name`: only what the module exports. A name it declares without `export`
  // is an error here; one it does not declare at all is reported where it is used.
  SymbolTable* importScope = getOrTypecheckImport(resolvedPath);
  for (const ImportedNameBinding& binding : node->getImportedNames()) {
    const std::string& name = binding.name;
    const std::string& alias = binding.alias;
    if (importScope != nullptr) {
      bool declared = false;
      bool exported = false;
      for (Value* symbol : importScope->getSymbols()) {
        if (symbol != nullptr && symbol->getName() == name) {
          declared = true;
          exported = exported || symbol->isExported();
        }
      }
      if (declared && !exported) {
        recoverFromTypeError(TypeCheckError(
            binding.nameSpan.isValid() ? binding.nameSpan : node->getSpan(),
            "`{}` is not exported by `{}`", name,
            node->isModuleName() ? node->getTarget() : getBasename(node->getTarget())));
        continue;
      }
    }
    const std::string localName = alias.empty() ? name : alias;
    llvm::SMRange const localSpan =
        !alias.empty() && binding.aliasSpan.isValid()
            ? binding.aliasSpan
            : (binding.nameSpan.isValid() ? binding.nameSpan : node->getSpan());
    // A name the module re-exports is imported from the module declaring it.
    auto const [sourcePath, sourceName] = canonicalImportSource({resolvedPath, name});
    // The same declaration twice (`from a import P`, `from b import P` re-exporting a's) is fine;
    // two different ones cannot share the name.
    if (auto existing = importedNameToSource.find(localName);
        existing != importedNameToSource.end() && !Stdlib::isPrelude(existing->second.first) &&
        existing->second != std::make_pair(sourcePath, sourceName)) {
      recoverFromTypeError(TypeCheckError(
          localSpan,
          "`{}` is already imported from `{}`, and names something else there: import one of "
          "them under another name (`from ... import {} as ...`)",
          localName, getBasename(existing->second.first), name));
      continue;
    }
    addImportSymbol(localName, localSpan);
    importedNameToSource[localName] = std::make_pair(sourcePath, sourceName);
    insertImportedVariableAlias(sourcePath, sourceName, localName);
  }
}

auto Typechecker::canonicalImportSource(std::pair<std::string, std::string> source)
    -> std::pair<std::string, std::string> {
  // Follow `export Name` chains (a module may re-export what another one re-exported) to the
  // module declaring the name: importing it from there is the same as importing it from here.
  for (int depth = 0; depth < MAX_RE_EXPORT_CHAIN; ++depth) {
    SymbolTable* moduleScope = getOrTypecheckImport(source.first);
    if (moduleScope == nullptr) {
      return source;
    }
    const std::pair<std::string, std::string>* next = nullptr;
    for (Value* symbol : moduleScope->getSymbols()) {
      if (symbol != nullptr && symbol->getName() == source.second && symbol->isExported() &&
          !symbol->getReExportSource().first.empty()) {
        next = &symbol->getReExportSource();
        break;
      }
    }
    if (next == nullptr) {
      return source;
    }
    source = *next;
  }
  return source;
}

auto Typechecker::visit(const ReExport* node) -> void {
  if (!declarationPass) {
    return;
  }
  if (currentFunction != nullptr || scope != rootScope.get()) {
    throw TypeCheckError(node->getSpan(), "`export Name` is only allowed at the top level");
  }
  for (const ImportedNameBinding& binding : node->getNames()) {
    try {
      reExportImportedName(binding);
    } catch (const TypeCheckError& err) {
      recoverFromTypeError(err);
    }
  }
}

auto Typechecker::reExportImportedName(const ImportedNameBinding& binding) -> void {
  const std::string& name = binding.name;
  const std::string& exported = binding.alias.empty() ? name : binding.alias;
  llvm::SMRange const span = binding.alias.empty() ? binding.nameSpan : binding.aliasSpan;
  if (!reExportedNames.insert(exported).second) {
    throw TypeCheckError(span, "`{}` is already exported", exported);
  }
  auto source = importedNameToSource.find(name);
  if (source == importedNameToSource.end()) {
    if (importAliasToPath.contains(name)) {
      throw TypeCheckError(binding.nameSpan,
                           "`{}` is a module: export the names you want from it (`from ... import "
                           "Name`, then `export Name`)",
                           name);
    }
    if (Value* own = rootScope->lookup(name); own != nullptr) {
      throw TypeCheckError(binding.nameSpan,
                           "`{}` is declared in this file: write `export` on its declaration; "
                           "`export {}` is for names imported from another module",
                           name, name);
    }
    throw TypeCheckError(binding.nameSpan,
                         "`{}` is not in scope: import it first (`from \"file.les\" import {}`)",
                         name, name);
  }
  // The exported name must not mean something else here.
  for (Value* existing : rootScope->getSymbols()) {
    if (existing != nullptr && existing->getName() == exported && existing->isExported() &&
        existing->getDeclarationFilePath() == mainFilePath) {
      throw TypeCheckError(span, "`{}` is already exported by its declaration in this file",
                           exported);
    }
  }
  SymbolTable* sourceScope = getOrTypecheckImport(source->second.first);
  if (sourceScope == nullptr) {
    return;
  }
  const std::string& sourceName = source->second.second;
  // Uses the import: the import is not "unused".
  for (Value* stub : rootScope->getSymbols()) {
    if (stub != nullptr && stub->getName() == name &&
        stub->getCategory() == ValueCategory::MODULE_SYMBOL) {
      stub->setUsed(true);
    }
  }
  std::vector<Value*> originals;
  for (Value* symbol : sourceScope->getSymbols()) {
    if (symbol != nullptr && symbol->getName() == sourceName && symbol->isExported() &&
        symbol->getCategory() != ValueCategory::MODULE_SYMBOL &&
        SymbolTable::isReachableByBareName(symbol)) {
      originals.push_back(symbol);
    }
  }
  if (originals.empty()) {
    throw TypeCheckError(binding.nameSpan, "`{}` is not exported by `{}`", sourceName,
                         getBasename(source->second.first));
  }
  for (Value* original : originals) {
    if (original->getDeclarationKind() == ValueDeclarationKind::VARIABLE) {
      // The importer's own alias of the variable (insertImportedVariableAlias), now exported:
      // reads and writes through this module reach the one variable.
      Value* alias = nullptr;
      for (Value* candidate : rootScope->getSymbols()) {
        if (candidate != nullptr && candidate->getName() == exported &&
            candidate->getDeclarationKind() == ValueDeclarationKind::VARIABLE) {
          alias = candidate;
        }
      }
      if (alias == nullptr) {
        auto clone =
            newStorageSymbol(original->getDeclaredName(), original->getType(),
                             ValueDeclarationKind::VARIABLE, original->getDeclarationSpan());
        clone->renameAsReExport(exported);
        clone->setMutable(original->getMutability());
        clone->setDeclarationFilePath(original->getDeclarationFilePath());
        alias = clone.get();
        rootScope->insertSymbol(std::move(clone));
      }
      alias->setExported(true);
      alias->setReExportSource(source->second.first, sourceName);
      continue;
    }
    // Classes, enums, traits, type aliases and every overload of a function: the same types, so
    // a value of the type is the same whichever module named it.
    auto copy = std::make_unique<Value>(*original);
    copy->renameAsReExport(exported);
    copy->setExported(true);
    copy->setReExportSource(source->second.first, sourceName);
    if (copy->getCategory() == ValueCategory::TYPE_SYMBOL && copy->getType() != nullptr) {
      rootScope->insertTypeRef(exported, copy->getType());
    }
    rootScope->insertSymbol(std::move(copy));
  }
}

} // namespace lesma
