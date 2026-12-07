#include <algorithm>
#include <memory>
#include <string>
#include <system_error>
#include <unordered_set>
#include <vector>

#include <llvm/ADT/SmallString.h>
#include <llvm/ExecutionEngine/Orc/Core.h>
#include <llvm/ExecutionEngine/Orc/ExecutionUtils.h>
#include <llvm/ExecutionEngine/Orc/ThreadSafeModule.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalValue.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/SourceMgr.h>

#include "Codegen.h"
#include <fmt/format.h>

#include "liblesma/AST/AST.h"
#include "liblesma/Backend/CodegenError.h"
#include "liblesma/Backend/MangleUtils.h"
#include "liblesma/Common/ExportDiscovery.h"
#include "liblesma/Common/LesmaError.h"
#include "liblesma/Common/Stdlib.h"
#include "liblesma/Common/Utils.h"
#include "liblesma/Frontend/Lexer.h"
#include "liblesma/Frontend/Parser.h"
#include "liblesma/Typecheck/Typechecker.h"

using namespace lesma;
using namespace llvm;
using namespace llvm::orc;

template <typename F>
auto Codegen::timedFile(const char* phase, const std::string& file, F&& fn) -> decltype(auto) {
  if (performanceTimer != nullptr) {
    return performanceTimer->measureFile(phase, file, std::forward<F>(fn));
  }
  return std::forward<F>(fn)();
}

auto Codegen::findImportedName(const std::vector<ImportedNameBinding>& importedNames,
                               const std::string& importName) -> const ImportedNameBinding* {
  auto it = std::ranges::find(importedNames, importName, &ImportedNameBinding::name);
  return it != importedNames.end() ? &*it : nullptr;
}

auto Codegen::methodClassName(const std::string& mangledMethod) -> std::string {
  // `prefix=>Class::method...`: the class a method's mangled name names.
  const size_t colcol = mangledMethod.find("::");
  if (colcol == std::string::npos) {
    return {};
  }
  std::string classPart = mangledMethod.substr(0, colcol);
  const size_t arrow = classPart.find("=>");
  return arrow != std::string::npos ? classPart.substr(arrow + 2) : classPart;
}

auto Codegen::insertImportAlias(const std::string& moduleAlias, bool importToScope,
                                const std::string& importedModuleAbsolutePath) -> void {
  if (importToScope) {
    return;
  }
  if (!moduleAlias.empty()) {
    importAliasToModulePath[moduleAlias] = importedModuleAbsolutePath;
  }

  auto importTyp = std::make_unique<Type>(BaseType::TY_IMPORT);
  importTyp->setDeclarationFilePath(importedModuleAbsolutePath);
  auto* importTypPtr = importTyp.get();
  auto importSym = std::make_unique<Value>(moduleAlias, importTypPtr);
  importSym->setCategory(ValueCategory::MODULE_SYMBOL);
  scope->insertSymbol(std::move(importSym));
  scope->insertType(moduleAlias, std::move(importTyp));
}

auto Codegen::exposeImportedSymbols(llvm::SMRange /*span*/, SymbolTable* importedScope,
                                    bool importAll, bool importToScope,
                                    const std::vector<ImportedNameBinding>& importedNames) -> void {
  for (auto* sym : importedScope->getSymbols()) {
    const ImportedNameBinding* binding = findImportedName(importedNames, sym->getName());
    const bool importedByName = binding != nullptr;
    const std::string localName =
        binding != nullptr && !binding->alias.empty() ? binding->alias : sym->getName();
    // A variable of a class or enum type (`export let os: OS`) is a variable, handled below.
    const bool isVariable = sym->getDeclarationKind() == ValueDeclarationKind::VARIABLE;
    const bool exposeClassForModuleImport =
        !importToScope && !isVariable && sym->getType()->is(BaseType::TY_CLASS);
    // Class/enum types from the module are always merged for lookup: exported APIs
    // may reference non-exported helper types in signatures.
    if (!isVariable && sym->getType()->isOneOf({BaseType::TY_ENUM, BaseType::TY_CLASS}) &&
        (importAll || importedByName || exposeClassForModuleImport)) {
      llvm::StructType* structType =
          StructType::getTypeByName(theModule->getContext(), sym->getName());
      auto structSymbol = std::make_unique<Value>(localName, sym->getType());
      structSymbol->setCategory(ValueCategory::TYPE_SYMBOL);
      structSymbol->setDeclarationKind(sym->getDeclarationKind());
      structSymbol->setDeclarationSpan(sym->getDeclarationSpan());
      structSymbol->setDeclarationFilePath(sym->getDeclarationFilePath());
      structSymbol->setExported(sym->isExported());
      structSymbol->getType()->setLlvmType(structType);
      structSymbol->setGenericClassTemplate(sym->getGenericClassTemplate());
      structSymbol->setConstructor(sym->getConstructor());
      scope->insertTypeRef(sym->getName(), sym->getType());
      scope->insertSymbol(std::move(structSymbol));
      continue;
    }

    // `from m import Speaker`: the trait is a type the importer's signatures name.
    if (sym->getDeclarationKind() == ValueDeclarationKind::TRAIT &&
        sym->getType()->is(BaseType::TY_TRAIT_EXISTENTIAL) && (importAll || importedByName)) {
      auto traitSymbol = std::make_unique<Value>(*sym);
      traitSymbol->setName(localName);
      scope->insertTypeRef(localName, sym->getType());
      scope->insertSymbol(std::move(traitSymbol));
      continue;
    }

    if (sym->getDeclarationKind() == ValueDeclarationKind::VARIABLE && sym->isExported()) {
      if (!importAll && !importedByName) {
        continue;
      }
      lesma::Type* memTy = sym->getType();
      getOrCreateLlvmType(memTy);
      llvm::Type* storageTy = memTy->is(BaseType::TY_CLASS) || isLesmaPtrToClass(memTy)
                                  ? builder->getPtrTy()
                                  : memTy->getLlvmType();
      std::string const mangled = MangleUtils::getGlobalVariableSymbolName(
          normalizeResolvedFilesystemPath(sym->getDeclarationFilePath()), sym->getDeclaredName(),
          packageGraph());
      llvm::GlobalVariable* gv = theModule->getGlobalVariable(mangled, true);
      if (gv == nullptr) {
        gv = new llvm::GlobalVariable(*theModule, storageTy, false,
                                      llvm::GlobalValue::ExternalLinkage, nullptr, mangled);
      }
      auto vs = std::make_unique<Value>(sym->getDeclaredName(), memTy);
      vs->renameAsReExport(localName);
      vs->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
      vs->setDeclarationKind(ValueDeclarationKind::VARIABLE);
      vs->setMutable(sym->getMutability());
      vs->setLlvmValue(gv);
      vs->setMangledName(mangled);
      vs->setDeclarationFilePath(sym->getDeclarationFilePath());
      scope->insertSymbol(std::move(vs));
      continue;
    }

    if (!sym->getType()->is(BaseType::TY_FUNCTION) || !sym->isExported()) {
      continue;
    }

    if (sym->getType()->getLlvmType() == nullptr) {
      continue;
    }

    auto* fTy = llvm::cast<FunctionType>(sym->getType()->getLlvmType());
    auto name = sym->getName();
    std::vector<lesma::Type*> paramTypes;
    for (auto* field : sym->getType()->getFields()) {
      paramTypes.push_back(field->type);
    }

    Value* funcSymbol =
        importedScope->lookupFunction(name, paramTypes, FunctionLookupKind::VALUE, nullptr, nullptr,
                                      sym->getType()->getGenericParams().size());
    // The lookup can match another function with this name and parameters (a free `twice(n: int)`
    // for the static `Vec.twice(n: int)`): describe the symbol being exposed, not that one.
    if (funcSymbol != nullptr && funcSymbol->getMangledName() != sym->getMangledName()) {
      funcSymbol = sym;
    }
    const bool isMethodSym = MangleUtils::isMethod(sym->getMangledName());
    bool methodClassImported = true;
    if (isMethodSym && !importAll && importToScope) {
      methodClassImported =
          findImportedName(importedNames, methodClassName(sym->getMangledName())) != nullptr;
    }
    if (funcSymbol == nullptr || !funcSymbol->isExported() ||
        (!importAll && !importedByName &&
         (!isMethodSym || (importToScope && !methodClassImported)))) {
      continue;
    }

    Value* localSymbol =
        scope->lookupFunction(localName, paramTypes, FunctionLookupKind::VALUE, nullptr, nullptr,
                              sym->getType()->getGenericParams().size());
    // Reuse only when we are updating the same mangled symbol; lookupFunction(name, params) alone
    // can match the wrong overload when many symbols share a name (e.g. `new`).
    const bool reuseExistingLocal = localSymbol != nullptr &&
                                    localSymbol->getLlvmValue() == nullptr &&
                                    localSymbol->getMangledName() == sym->getMangledName();
    auto symbol =
        reuseExistingLocal ? nullptr : std::make_unique<Value>(localName, funcSymbol->getType());
    Value* targetSymbol = reuseExistingLocal ? localSymbol : symbol.get();
    targetSymbol->setCategory(ValueCategory::CALLABLE_SYMBOL);
    // A module imported twice (`import m`, then `from m import f as g`) declares each function
    // once: a second declaration would be renamed by LLVM (`name.1`) and never be defined.
    llvm::Function* declared = theModule->getFunction(sym->getMangledName());
    auto* fn = declared != nullptr && declared->getFunctionType() == fTy ? declared
               : isJit ? llvm::cast<Function>(
                             theModule->getOrInsertFunction(sym->getMangledName(), fTy).getCallee())
                       : Function::Create(fTy, Function::ExternalLinkage, sym->getMangledName(),
                                          *theModule);
    targetSymbol->setType(funcSymbol->getType());
    targetSymbol->getType()->setLlvmType(fTy);
    targetSymbol->setLlvmValue(fn);
    targetSymbol->setExported(false);
    targetSymbol->setMangledName(sym->getMangledName());
    targetSymbol->setDeclarationKind(funcSymbol->getDeclarationKind());
    targetSymbol->setDeclarationSpan(funcSymbol->getDeclarationSpan());
    targetSymbol->setDeclarationFilePath(funcSymbol->getDeclarationFilePath());
    targetSymbol->setStaticMethod(funcSymbol->isStaticMethod());
    targetSymbol->setMemberDeclaredInClass(funcSymbol->getMemberDeclaredInClass());
    targetSymbol->setPrivateMember(funcSymbol->isPrivateMember());
    targetSymbol->setGenericClassTemplate(funcSymbol->getGenericClassTemplate());
    if (!reuseExistingLocal) {
      scope->insertSymbol(std::move(symbol));
    }
  }
}

auto Codegen::compileModule(llvm::SMRange span, const std::string& filepath,
                            const std::string& moduleAlias, bool importAll, bool importToScope,
                            const std::vector<ImportedNameBinding>& importedNames) -> void {
  const std::string resolvedPath = normalizeModuleImportPath(filename, filepath);
  const std::string canonicalPath = normalizeResolvedFilesystemPath(resolvedPath);

  static thread_local std::unordered_set<std::string> compiling;
  if (compiling.contains(canonicalPath)) {
    throw CodegenError(span, "Circular import detected: {}", filepath);
  }

  // If this codegen already compiled this module, only merge its symbols (no
  // recompilation). Only skip when we have the scope (same codegen compiled
  // it); otherwise a child may see the path in the list but not have the scope.
  if (auto it = std::ranges::find(*importedModules, canonicalPath); it != importedModules->end()) {
    auto existingIdx = static_cast<size_t>(it - importedModules->begin());
    if (existingIdx >= importedScopes->size() || !importedScopes->at(existingIdx)) {
      throw CodegenError(span, "Circular import detected: {}", filepath);
    }
    SymbolTable* existingScope = importedScopes->at(existingIdx).get();
    if (existingIdx >= importedSpecializationStates->size()) {
      throw CodegenError(span, "Missing specialization metadata for import {}", filepath);
    }
    const ImportedSpecializationState& importedState =
        importedSpecializationStates->at(existingIdx);
    mergeImportedSpecializationState(importedState);
    mergeImportedTraitMetadata(importedState);
    insertImportAlias(moduleAlias, importToScope, canonicalPath);
    exposeImportedSymbols(span, existingScope, importAll, importToScope, importedNames);
    return;
  }

  // Guard against circular import: if this module is already being compiled
  // (path in importedModules but scope not yet in importedScopes), we would
  // fall through and re-compile it → infinite recursion. Detect and error.
  if (compiling.size() >= 32) {
    throw CodegenError(span,
                       "Import recursion depth exceeded (possible circular "
                       "import): {}",
                       filepath);
  }
  compiling.insert(canonicalPath);

  // The program's analysis already parsed and typechecked every module it imports: reuse it, so
  // the file is not processed again and this module's codegen lowers the very types its
  // importers were checked against (separately typechecked copies gave each module its own LLVM
  // struct types for the same Lesma type).
  std::shared_ptr<ImportedModuleAnalysis> analysis;
  if (auto found = importedModuleAnalyses.find(canonicalPath);
      found != importedModuleAnalyses.end() && found->second != nullptr &&
      !found->second->consumedByCodegen && found->second->parser != nullptr &&
      found->second->rootScope != nullptr) {
    analysis = found->second;
    analysis->consumedByCodegen = true;
  }

  std::shared_ptr<llvm::SourceMgr> moduleSourceMgr = sourceManager;
  unsigned fileId = 0;
  if (analysis != nullptr) {
    moduleSourceMgr = analysis->sourceMgr;
    fileId = analysis->mainBufferId;
    // Codegen resolves spans of imported templates (generic specializations) through the
    // importer's SourceMgr. When the analysis kept the file elsewhere, register a non-owning
    // view of it here: spans are pointers into that memory, which the analysis keeps alive.
    if (moduleSourceMgr != sourceManager && moduleSourceMgr != nullptr &&
        sourceManager != nullptr) {
      const llvm::MemoryBuffer* buffer = moduleSourceMgr->getMemoryBuffer(fileId);
      fileId = sourceManager->AddNewSourceBuffer(
          llvm::MemoryBuffer::getMemBuffer(buffer->getMemBufferRef(),
                                           /*RequiresNullTerminator=*/false),
          llvm::SMLoc());
      moduleSourceMgr = sourceManager;
    }
  } else {
    auto buffer = timedFile("Reading", canonicalPath,
                            [&]() -> llvm::ErrorOr<std::unique_ptr<llvm::MemoryBuffer>> {
                              return Stdlib::openFile(canonicalPath);
                            });
    if (std::error_code ec = buffer.getError()) {
      compiling.erase(canonicalPath);
      throw LesmaError(llvm::SMRange(), "Could not read file: {}", canonicalPath);
    }
    fileId = sourceManager->AddNewSourceBuffer(std::move(*buffer), llvm::SMLoc());
  }
  importedModules->push_back(canonicalPath);
  auto importIdx = importedModules->size() - 1U;
  if (importedScopes->size() <= importIdx) {
    importedScopes->resize(importIdx + 1U);
  }
  if (importedSpecializationStates->size() <= importIdx) {
    importedSpecializationStates->resize(importIdx + 1U);
  }

  try {
    std::unique_ptr<Parser> parser;
    std::unique_ptr<SymbolTable> preScope;
    std::vector<std::unique_ptr<lesma::Type>> preTypeCache;
    std::unordered_map<lesma::Type*, std::unordered_map<std::string, lesma::Type*>> preSpecEnv;
    std::unordered_map<lesma::Type*, lesma::Type*> preTemplateOf;
    std::unordered_map<std::string, lesma::Type*> preSpecializedClassTypes;
    std::unordered_map<std::string, std::shared_ptr<ImportedModuleAnalysis>>
        preImportedModuleAnalyses;
    // The modules this one imports (preImportedModuleAnalyses also holds the importer's).
    std::unordered_map<std::string, std::shared_ptr<ImportedModuleAnalysis>> ownImports;
    if (analysis != nullptr) {
      // Types stay owned by the main analysis' type cache (moved there by takeTypeCache).
      parser = std::move(analysis->parser);
      preScope = std::move(analysis->rootScope);
      preSpecEnv = analysis->specializedTypeEnv;
      preTemplateOf = analysis->specializedTypeToTemplate;
      preSpecializedClassTypes = analysis->specializedClassTypes;
      preImportedModuleAnalyses = importedModuleAnalyses;
      ownImports = analysis->importedModules;
      for (const auto& [path, nested] : analysis->importedModules) {
        preImportedModuleAnalyses.try_emplace(path, nested);
      }
    } else {
      auto lexer = std::make_unique<Lexer>(sourceManager);
      timedFile("Lexing", canonicalPath, [&]() -> void { lexer->scanAll(); });
      parser = std::make_unique<Parser>(lexer->getTokens(), nullptr, sourceManager, fileId,
                                        canonicalPath);
      timedFile("Parsing", canonicalPath, [&]() -> void { parser->parse(); });
      if (parser->getAst() == nullptr) {
        throw CodegenError(span, "Unable to parse imported module {}", filepath);
      }
      Typechecker typechecker(canonicalPath, discoverExportedTopLevelNames, nullptr, nullptr, 0,
                              performanceTimer);
      typechecker.setPackageGraph(programState->packageGraph);
      timedFile("Typecheck", canonicalPath, [&]() -> void { typechecker.run(parser->getAst()); });
      preTypeCache = typechecker.takeTypeCache();
      preScope = typechecker.takeRootScope();
      preImportedModuleAnalyses = typechecker.takeImportedModules();
      preSpecEnv = typechecker.takeSpecializedTypeEnv();
      preTemplateOf = typechecker.takeSpecializedTypeToTemplate();
      preSpecializedClassTypes = typechecker.takeSpecializedClassTypes();
      ownImports = preImportedModuleAnalyses;
    }
    if (parser == nullptr || parser->getAst() == nullptr) {
      throw CodegenError(span, "Unable to parse imported module {}", filepath);
    }

    // The prefix of the module's mangled names: the module's own name, not what this file calls
    // it, so every import form builds the same module (and uses the same shipped objects).
    std::string const symbolAlias =
        MangleUtils::getModuleSymbolPrefix(canonicalPath, packageGraph());
    // A stdlib module whose objects were built with the compiler: only its declarations are
    // generated.
    std::optional<std::string> const stdlibObject =
        stdlibObjectPath(canonicalPath, symbolAlias, ownImports);
    std::optional<std::vector<std::unique_ptr<llvm::MemoryBuffer>>> cachedStdlibObjects;
    std::unique_ptr<llvm::Module> stdlibIr;
    if (stdlibObject.has_value()) {
      cachedStdlibObjects = readCachedObjects(*stdlibObject);
      // Optimized programs inline from the stdlib's optimized IR: without it, generate the
      // module from source as before.
      if (cachedStdlibObjects.has_value() &&
          programState->programProfile == BuildProfile::Release &&
          !llvm::sys::fs::exists(stdlibIrPath(*stdlibObject))) {
        cachedStdlibObjects.reset();
      }
    }
    if (analysis != nullptr && analysis->functionBodiesSkipped &&
        !cachedStdlibObjects.has_value()) {
      throw StdlibFunctionBodiesNeeded();
    }
    auto codegen = std::make_unique<Codegen>(
        std::move(parser), moduleSourceMgr, canonicalPath, std::vector<std::string>{}, isJit, false,
        symbolAlias, programState, std::move(preScope), std::move(preTypeCache),
        std::move(preSpecEnv), std::move(preTemplateOf), std::move(preSpecializedClassTypes),
        std::move(preImportedModuleAnalyses), performanceTimer, emitDebugInfo, emitArcDebug,
        emitArcTrace, BuildProfile::Debug);
    codegen->declarationsOnly = cachedStdlibObjects.has_value();
    timedFile("Compiling", canonicalPath, [&]() -> void { codegen->run(); });
    // Read after the module's declarations: the IR's named struct types load into the shared
    // context, and taken first they would push the module's own types to renamed `X.0` structs,
    // whose names reach mangled symbols the shipped object does not define.
    if (cachedStdlibObjects.has_value() && programState->programProfile == BuildProfile::Release) {
      stdlibIr = readStdlibIr(*stdlibObject);
      if (stdlibIr == nullptr) {
        throw CodegenError(span, "Cannot read the stdlib's shipped IR {}",
                           stdlibIrPath(*stdlibObject));
      }
    }
    ImportedSpecializationState importedState = codegen->captureImportedSpecializationState();
    importedSpecializationStates->at(importIdx) = importedState;
    mergeImportedTraitMetadata(importedState);

    // Imports are optimized and code-generated as their own modules once the program is
    // generated (see Codegen::buildObjects).
    codegen->theModule->setModuleIdentifier(filepath);

    insertImportAlias(moduleAlias, importToScope, canonicalPath);
    exposeImportedSymbols(span, codegen->rootScope.get(), importAll, importToScope, importedNames);

    importedScopes->at(importIdx) = std::move(codegen->rootScope);
    codegen->scope = nullptr; // Clear navigation pointer (rootscope now moved)

    for (auto& type : codegen->typeCache) {
      typeCache.push_back(std::move(type));
    }
    mergeImportedSpecializationState(importedState);

    std::string moduleInitSymbol;
    std::string moduleFiniSymbol;
    auto addImportToBackend = [&]() -> void {
      if (codegen->declarationsOnly) {
        // Functions whose bodies were not generated are declarations of the cached object's
        // definitions, which are external (hidden) there; a local declaration is invalid IR.
        for (llvm::Function& fn : *codegen->theModule) {
          if (fn.isDeclaration() && fn.hasLocalLinkage()) {
            fn.setLinkage(llvm::GlobalValue::ExternalLinkage);
            fn.setVisibility(llvm::GlobalValue::HiddenVisibility);
          }
        }
      }
#ifdef LESMA_VERIFY_IR
      if (isJit) {
        codegen->verifyIrModuleOrThrow(fmt::format("import {}", filepath));
      }
#endif
      // Expose the import's initializer, finalizer and private helpers to the importing module.
      // Both backends need this: the JIT resolves them by name, and compiled executables link
      // each import as a separate object file.
      if (llvm::Function* importMain = codegen->theModule->getFunction("main");
          importMain != nullptr && importMain->hasInternalLinkage()) {
        moduleInitSymbol =
            MangleUtils::getImportedModuleInitSymbolName(canonicalPath, packageGraph());
        importMain->setName(moduleInitSymbol);
        importMain->setLinkage(llvm::GlobalValue::ExternalLinkage);
        importMain->setVisibility(llvm::GlobalValue::HiddenVisibility);
      }
      moduleFiniSymbol =
          MangleUtils::getImportedModuleFiniSymbolName(canonicalPath, packageGraph());
      if (llvm::Function* importFini = codegen->theModule->getFunction(moduleFiniSymbol);
          importFini != nullptr) {
        importFini->setLinkage(llvm::GlobalValue::ExternalLinkage);
        importFini->setVisibility(llvm::GlobalValue::HiddenVisibility);
      } else {
        moduleFiniSymbol.clear();
      }
      for (llvm::Function& fn : *codegen->theModule) {
        if (fn.hasPrivateLinkage()) {
          fn.setLinkage(llvm::GlobalValue::ExternalLinkage);
          fn.setVisibility(llvm::GlobalValue::HiddenVisibility);
        }
      }
      // Do not promote private GlobalVariables (string literals, etc.): Mach-O JITLink reports
      // "Unexpected definitions" for anonymous ___unnamed_* symbols when they become external.

      // Hand the import's IR (and that of its own imports, dependencies first) to the importer;
      // the main module links everything into one module so the optimizer sees the whole
      // program and the backend emits one object.
      for (auto& nested : codegen->linkedImports) {
        linkedImports.push_back(std::move(nested));
      }
      codegen->linkedImports.clear();
      linkedImports.push_back(std::move(codegen->theModule));
      codegen->theModule = codegen->initializeModule();
      // A stdlib module without prebuilt objects is linked into the program like any import,
      // unless its objects are being built.
      if (cachedStdlibObjects.has_value() ||
          (stdlibObject.has_value() && programState->writeStdlibObjects)) {
        programState->stdlibObjects[linkedImports.back().get()] = CodegenProgramState::StdlibObject{
            .path = *stdlibObject,
            .objects = cachedStdlibObjects.has_value()
                           ? std::move(*cachedStdlibObjects)
                           : std::vector<std::unique_ptr<llvm::MemoryBuffer>>{},
            .optimizedIr = std::move(stdlibIr)};
      }
      if (!moduleInitSymbol.empty() && pendingModuleInits != nullptr) {
        pendingModuleInits->push_back(moduleInitSymbol);
      }
      if (!moduleFiniSymbol.empty() && pendingModuleFinis != nullptr) {
        pendingModuleFinis->push_back(moduleFiniSymbol);
      }
    };

    timedFile("Compiling", canonicalPath, addImportToBackend);
    // Keep the imported codegen alive so Class* stored in copied symbols stay
    // valid
    importedCodegens.push_back(std::move(codegen));
  } catch (const StdlibFunctionBodiesNeeded&) {
    compiling.erase(canonicalPath); // the program is compiled again
    throw;
  } catch (const LesmaError& err) {
    compiling.erase(canonicalPath);
    if (!err.getSpan().isValid()) {
      lesma::print(LogType::ERROR, "{}", std::string_view(err.what()));
    } else {
      showInline(moduleSourceMgr.get(), fileId, err.getSpan(), canonicalPath, true, err.what());
    }

    throw CodegenError(span, "Unable to import {} due to errors", filepath);
  }
  compiling.erase(canonicalPath);
}
