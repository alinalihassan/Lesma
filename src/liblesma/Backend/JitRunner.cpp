#include "liblesma/Backend/BackendSupport.h"

#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <llvm/ADT/DenseSet.h>
#include <llvm/ExecutionEngine/JITLink/JITLink.h>
#include <llvm/ExecutionEngine/Orc/ExecutionUtils.h>
#include <llvm/ExecutionEngine/Orc/JITTargetMachineBuilder.h>
#include <llvm/ExecutionEngine/Orc/LLJIT.h>
#include <llvm/ExecutionEngine/Orc/MapperJITLinkMemoryManager.h>
#include <llvm/ExecutionEngine/Orc/MemoryMapper.h>
#include <llvm/ExecutionEngine/Orc/ObjectFileInterface.h>
#include <llvm/ExecutionEngine/Orc/ObjectLinkingLayer.h>
#include <llvm/ExecutionEngine/Orc/ObjectTransformLayer.h>
#include <llvm/Object/ObjectFile.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/Error.h>

#include "liblesma/Backend/CodegenError.h"
#if !defined(__EMSCRIPTEN__)
#include "runtime/LesmaRuntime.h"
#endif

namespace lesma::backend {

namespace {

void (*jitExitHook)() = nullptr;

[[noreturn]] auto exitFromJitProgram(int64_t code) -> void {
  std::fflush(nullptr);
  if (jitExitHook != nullptr) {
    jitExitHook();
  }
  std::fflush(nullptr);
  std::_Exit(static_cast<int>(code));
}

auto llvmErrorToString(llvm::Error err) -> std::string {
  std::string msg;
  llvm::handleAllErrors(std::move(err), [&](const llvm::ErrorInfoBase& ei) { msg = ei.message(); });
  return msg.empty() ? "unknown error" : msg;
}

class JitUnreferencedSymbolPruner : public llvm::orc::ObjectLinkingLayer::Plugin {
public:
  void modifyPassConfig(llvm::orc::MaterializationResponsibility& mr,
                        llvm::jitlink::LinkGraph& /*graph*/,
                        llvm::jitlink::PassConfiguration& config) override {
    config.PrePrunePasses.insert(config.PrePrunePasses.begin(),
                                 [&mr](llvm::jitlink::LinkGraph& graph) -> llvm::Error {
                                   const llvm::orc::SymbolFlagsMap& wanted = mr.getSymbols();
                                   for (llvm::jitlink::Symbol* sym : graph.defined_symbols()) {
                                     if (sym->getScope() != llvm::jitlink::Scope::Local &&
                                         sym->hasName() && !wanted.contains(sym->getName())) {
                                       sym->setScope(llvm::jitlink::Scope::Local);
                                       sym->setLinkage(llvm::jitlink::Linkage::Strong);
                                     }
                                   }
                                   return llvm::Error::success();
                                 });
  }
  auto notifyFailed(llvm::orc::MaterializationResponsibility& /*mr*/) -> llvm::Error override {
    return llvm::Error::success();
  }
  auto notifyRemovingResources(llvm::orc::JITDylib& /*jd*/, llvm::orc::ResourceKey /*key*/)
      -> llvm::Error override {
    return llvm::Error::success();
  }
  void notifyTransferringResources(llvm::orc::JITDylib& /*jd*/, llvm::orc::ResourceKey /*dst*/,
                                   llvm::orc::ResourceKey /*src*/) override {}
};

class ExternLibraryGenerator : public llvm::orc::DefinitionGenerator {
public:
  ExternLibraryGenerator(std::unordered_map<std::string, std::string> libraryOfSymbol,
                         char globalPrefix)
      : libraryOfSymbol(std::move(libraryOfSymbol)), globalPrefix(globalPrefix) {}

  auto tryToGenerate(llvm::orc::LookupState& state, llvm::orc::LookupKind kind,
                     llvm::orc::JITDylib& jd, llvm::orc::JITDylibLookupFlags flags,
                     const llvm::orc::SymbolLookupSet& symbols) -> llvm::Error override {
    std::unordered_map<std::string, llvm::orc::SymbolLookupSet> byLibrary;
    for (const auto& [name, lookupFlags] : symbols) {
      if (auto it = libraryOfSymbol.find((*name).str()); it != libraryOfSymbol.end()) {
        byLibrary[it->second].add(name, lookupFlags);
      }
    }
    for (auto& [library, wanted] : byLibrary) {
      auto& generator = loaded[library];
      if (generator == nullptr) {
        std::string const path = findExternLibrary(library);
        if (path.empty()) {
          return llvm::make_error<llvm::StringError>("Could not find the C library '" + library +
                                                         "' on this system",
                                                     llvm::inconvertibleErrorCode());
        }
        auto created = llvm::orc::DynamicLibrarySearchGenerator::Load(path.c_str(), globalPrefix);
        if (!created) {
          return created.takeError();
        }
        generator = std::move(*created);
      }
      if (llvm::Error err = generator->tryToGenerate(state, kind, jd, flags, wanted)) {
        return err;
      }
    }
    return llvm::Error::success();
  }

private:
  std::unordered_map<std::string, std::string> libraryOfSymbol;
  std::unordered_map<std::string, std::unique_ptr<llvm::orc::DynamicLibrarySearchGenerator>> loaded;
  char globalPrefix;
};

// Address space all of a program's objects are linked into. They refer to each other's hidden
// symbols with 32-bit offsets (a large program is several objects), and mapped one by one two of
// them may lie on either side of the runtime's 64 GiB of pages (LesmaAlloc.h). Only the pages used
// take memory.
constexpr size_t JIT_RESERVATION_BYTES = size_t{256U} << 20U;

auto createJit(const llvm::DataLayout& dataLayout, const llvm::Triple& triple)
    -> std::unique_ptr<llvm::orc::LLJIT> {
  llvm::orc::LLJITBuilder jitBuilder{};
  jitBuilder.setDataLayout(dataLayout);
  jitBuilder.setJITTargetMachineBuilder(llvm::orc::JITTargetMachineBuilder(triple));
  jitBuilder.setMemoryManagerCreator([](llvm::orc::ExecutionSession& /*session*/) {
    return llvm::orc::MapperJITLinkMemoryManager::CreateWithMapper<
        llvm::orc::InProcessMemoryMapper>(JIT_RESERVATION_BYTES);
  });
  auto jitOrErr = jitBuilder.create();
  if (!jitOrErr) {
    throw CodegenError({}, std::string("Couldn't initialize JIT:\n") +
                               llvm::toString(jitOrErr.takeError()));
  }
  auto jit = std::move(*jitOrErr);
  if (auto* linkingLayer =
          llvm::dyn_cast<llvm::orc::ObjectLinkingLayer>(&jit->getObjLinkingLayer())) {
    linkingLayer->addPlugin(std::make_shared<JitUnreferencedSymbolPruner>());
  }
  auto& mainJd = jit->getMainJITDylib();
  auto generatorOrErr = llvm::orc::DynamicLibrarySearchGenerator::GetForCurrentProcess(
      jit->getDataLayout().getGlobalPrefix());
  if (!generatorOrErr) {
    throw CodegenError({}, std::string("Couldn't create dynamic library search generator:\n") +
                               llvm::toString(generatorOrErr.takeError()));
  }
  mainJd.addGenerator(std::move(*generatorOrErr));

  auto& session = jit->getExecutionSession();
  llvm::orc::SymbolMap runtimeSymbols;
  auto registerSym = [&](const char* name, auto* fnPtr) {
    runtimeSymbols[session.intern(jit->mangle(name))] = {
        llvm::orc::ExecutorAddr::fromPtr(fnPtr),
        llvm::JITSymbolFlags::Exported | llvm::JITSymbolFlags::Callable};
  };
  registerSym("exit", &exitFromJitProgram);
#if !defined(__EMSCRIPTEN__)
#define LESMA_REGISTER_JIT_RT(name, effect) registerSym(#name, &(name));
  LESMA_RUNTIME_SYMBOLS(LESMA_REGISTER_JIT_RT)
#undef LESMA_REGISTER_JIT_RT
  runtimeSymbols[session.intern(jit->mangle("__lesma_rt_only_error_slot"))] = {
      llvm::orc::ExecutorAddr::fromPtr(&__lesma_rt_only_error_slot[0]),
      llvm::JITSymbolFlags::Exported};
  runtimeSymbols[session.intern(jit->mangle("__lesma_rt_byte_strings"))] = {
      llvm::orc::ExecutorAddr::fromPtr(&__lesma_rt_byte_strings[0]),
      llvm::JITSymbolFlags::Exported};
#endif
  if (llvm::Error err = mainJd.define(llvm::orc::absoluteSymbols(std::move(runtimeSymbols)))) {
    throw CodegenError({}, "Couldn't define the JIT's runtime symbols:\n" +
                               llvm::toString(std::move(err)));
  }
  return jit;
}

} // namespace

auto JitRunner::setExitHook(void (*hook)()) -> void { jitExitHook = hook; }

auto JitRunner::prepare(
    const llvm::DataLayout& dataLayout, const llvm::Triple& triple, llvm::StringRef entrySymbol,
    std::vector<std::unique_ptr<llvm::MemoryBuffer>> objects,
    const std::vector<std::string>& externLibraries,
    const std::unordered_map<std::string, std::vector<std::string>>& externLibrarySymbols) -> void {
  if (jit == nullptr) {
    jit = createJit(dataLayout, triple);
  }
  llvm::orc::ExecutionSession& session = jit->getExecutionSession();
  llvm::DenseSet<llvm::orc::SymbolStringPtr> referenced;
  referenced.insert(session.intern(jit->mangle(entrySymbol)));
  std::vector<llvm::orc::MaterializationUnit::Interface> interfaces;
  interfaces.reserve(objects.size());
  for (const auto& obj : objects) {
    auto interfaceOrErr = llvm::orc::getObjectFileInterface(session, obj->getMemBufferRef());
    if (!interfaceOrErr) {
      throw CodegenError({}, std::string("JIT could not read an object file: ") +
                                 llvmErrorToString(interfaceOrErr.takeError()));
    }
    auto fileOrErr = llvm::object::ObjectFile::createObjectFile(obj->getMemBufferRef());
    if (!fileOrErr) {
      throw CodegenError({}, std::string("JIT could not read an object file: ") +
                                 llvmErrorToString(fileOrErr.takeError()));
    }
    forEachObjectSymbol(**fileOrErr, [&](llvm::StringRef name, bool undefined) {
      if (undefined) {
        referenced.insert(session.intern(name));
      }
    });
    interfaces.push_back(std::move(*interfaceOrErr));
  }
  llvm::orc::JITDylib& mainJd = jit->getMainJITDylib();
  if (!externLibraries.empty()) {
    std::unordered_map<std::string, std::string> libraryOfSymbol;
    for (const auto& [library, names] : externLibrarySymbols) {
      for (const std::string& name : names) {
        libraryOfSymbol.emplace(jit->mangle(name), library);
      }
    }
    mainJd.addGenerator(std::make_unique<ExternLibraryGenerator>(
        std::move(libraryOfSymbol), jit->getDataLayout().getGlobalPrefix()));
  }
  for (size_t i = 0; i < objects.size(); ++i) {
    llvm::orc::MaterializationUnit::Interface& interface = interfaces[i];
    llvm::orc::SymbolFlagsMap kept;
    for (const auto& [name, flags] : interface.SymbolFlags) {
      if (referenced.contains(name) || name == interface.InitSymbol) {
        kept[name] = flags;
      }
    }
    interface.SymbolFlags = std::move(kept);
    if (llvm::Error addErr = jit->getObjTransformLayer().add(mainJd, std::move(objects[i]),
                                                             std::move(interface))) {
      throw CodegenError({}, std::string("JIT addObjectFile failed: ") +
                                 llvmErrorToString(std::move(addErr)));
    }
  }
  auto mainFuncOrErr = jit->lookup(entrySymbol);
  if (!mainFuncOrErr) {
    throw CodegenError({}, std::string("Couldn't find top-level function '") + entrySymbol.str() +
                               "': " + llvmErrorToString(mainFuncOrErr.takeError()));
  }
  entryAddress = mainFuncOrErr->toPtr<MainFnTy>();
}

auto JitRunner::execute(const std::string& defaultArg0, const std::vector<std::string>& args)
    -> int {
  if (entryAddress == nullptr) {
    throw CodegenError({}, "Main function address not found, did you prepare JIT?\n");
  }
  std::vector<std::string> storage = args.empty() ? std::vector<std::string>{defaultArg0} : args;
  std::vector<char*> argv;
  argv.reserve(storage.size() + 1U);
  for (auto& arg : storage) {
    argv.push_back(arg.data());
  }
  argv.push_back(nullptr);
  return entryAddress(static_cast<int>(storage.size()), argv.data());
}

} // namespace lesma::backend
