#include "liblesma/Backend/BackendSupport.h"

#include <algorithm>
#include <filesystem>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <dlfcn.h>
#if defined(__linux__)
#include <link.h>
#endif

#ifndef LESMA_LLD_SHIM
#include <lld/Common/Driver.h>
#if defined(__APPLE__)
LLD_HAS_DRIVER(macho)
#elif !defined(__EMSCRIPTEN__)
LLD_HAS_DRIVER(elf)
#endif
#ifdef LESMA_WASM_TARGET
LLD_HAS_DRIVER(wasm)
#endif
#endif

#include <fmt/format.h>
#include <llvm/ADT/SmallString.h>
#include <llvm/ADT/StringMap.h>
#include <llvm/ADT/StringSet.h>
#include <llvm/BinaryFormat/Wasm.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/Object/Archive.h>
#include <llvm/Object/ObjectFile.h>
#include <llvm/Object/Wasm.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/Transforms/Utils/ModuleUtils.h>

#include "liblesma/Backend/CodegenError.h"
#include "liblesma/Common/Utils.h"

namespace lesma::backend {

namespace {

constexpr const char* WASM_RUNTIME_LIBRARIES[] = {"standalonewasm-nocatch-memgrow", "stubs", "c",
                                                  "dlmalloc", "clang_rt.builtins"};

auto writeFile(const std::string& path, llvm::StringRef contents) -> void {
  std::error_code err;
  llvm::raw_fd_ostream out(path, err);
  if (err) {
    throw CodegenError({}, "Error opening file {} for writing: {}", path, err.message());
  }
  out << contents;
}

auto writeTemporaryFile(const llvm::Twine& prefix, llvm::StringRef suffix, const char* what,
                        llvm::StringRef contents) -> std::string {
  llvm::SmallString<128> path;
  if (std::error_code const ec = llvm::sys::fs::createTemporaryFile(prefix, suffix, path)) {
    throw CodegenError({}, "Could not create temporary {}: {}", what, ec.message());
  }
  writeFile(path.str().str(), contents);
  return path.str().str();
}

auto runLld(const std::vector<const char*>& args) -> int {
#ifdef LESMA_LLD_SHIM
  using LinkFn = int(int, const char* const*);
  static LinkFn* linkFn = []() -> LinkFn* {
    std::string const exe = llvm::sys::fs::getMainExecutable(nullptr, nullptr);
    std::filesystem::path const exeDir = std::filesystem::path(exe).parent_path();
    std::string errors;
    for (const auto& candidate :
         {exeDir / LESMA_LLD_SHIM_FILE, exeDir / ".." / "lib" / LESMA_LLD_SHIM_FILE}) {
      void* handle = dlopen(candidate.c_str(), RTLD_NOW | RTLD_LOCAL);
      if (handle == nullptr) {
        errors += fmt::format("\n  {}: {}", candidate.string(), dlerror());
        continue;
      }
      if (void* sym = dlsym(handle, "lesmaLldLink"); sym != nullptr) {
        return reinterpret_cast<LinkFn*>(sym); // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
      }
      errors += fmt::format("\n  {}: missing lesmaLldLink", candidate.string());
    }
    throw CodegenError({}, "Could not load the LLD linker module:{}", errors);
  }();
  return linkFn(static_cast<int>(args.size()), args.data());
#else
  lld::Result const result = lld::lldMain(args, llvm::outs(), llvm::errs(),
                                          {
#if defined(__APPLE__)
                                              {.f = lld::Darwin, .d = &lld::macho::link},
#elif !defined(__EMSCRIPTEN__)
                                              {.f = lld::Gnu, .d = &lld::elf::link},
#endif
#ifdef LESMA_WASM_TARGET
                                              {.f = lld::Wasm, .d = &lld::wasm::link},
#endif
                                          });
  return result.retCode;
#endif
}

auto darwinTbdStub(const llvm::Triple& triple, const std::string& installName, int version,
                   const std::vector<std::string>& symbols) -> std::string {
  auto quote = [](const std::string& text) -> std::string {
    std::string out = "'";
    for (char c : text) {
      out += c == '\'' ? std::string("''") : std::string(1, c);
    }
    return out + "'";
  };
  std::string const target = triple.getArchName().str() + "-macos";
  std::string stub = fmt::format("--- !tapi-tbd\ntbd-version: 4\ntargets: [ {} ]\n"
                                 "install-name: {}\n"
                                 "current-version: {}\ncompatibility-version: {}\n"
                                 "exports:\n  - targets: [ {} ]\n    symbols: [ ",
                                 target, quote(installName), version, version, target);
  for (size_t i = 0; i < symbols.size(); ++i) {
    stub += (i == 0 ? "" : ", ") + quote(symbols[i]);
  }
  return stub + " ]\n...\n";
}

auto darwinLibraryStub(const std::string& library, const std::vector<std::string>& symbols,
                       const llvm::Triple& triple) -> std::string {
  std::string const found = findExternLibrary(library);
  if (found.empty()) {
    throw CodegenError({}, "Could not find the C library '{}' to link against", library);
  }
  std::string installName = found;
  if (void* handle = dlopen(found.c_str(), RTLD_LAZY | RTLD_LOCAL); handle != nullptr) {
    for (const std::string& symbol : symbols) {
      Dl_info info{};
      if (void* address = dlsym(handle, symbol.c_str());
          address != nullptr && dladdr(address, &info) != 0 && info.dli_fname != nullptr) {
        installName = info.dli_fname;
        break;
      }
    }
    dlclose(handle);
  }
  std::vector<std::string> exported;
  exported.reserve(symbols.size());
  for (const std::string& symbol : symbols) {
    exported.push_back("_" + symbol);
  }
  return darwinTbdStub(triple, installName, 0, exported);
}

auto darwinUnusedLibraryStubs(
    const std::string& executable, const std::vector<std::string>& libraryStubFiles,
    const std::vector<std::string>& externLibraries,
    const std::unordered_map<std::string, std::vector<std::string>>& externLibrarySymbols)
    -> std::vector<std::string> {
  auto fileOrErr = llvm::object::ObjectFile::createObjectFile(executable);
  if (!fileOrErr) {
    llvm::consumeError(fileOrErr.takeError());
    return {};
  }
  llvm::StringSet<> imported;
  forEachObjectSymbol(*fileOrErr->getBinary(), [&imported](llvm::StringRef name, bool undefined) {
    if (undefined) {
      imported.insert(name);
    }
  });
  std::vector<std::string> unused;
  for (size_t i = 0; i < libraryStubFiles.size() && i < externLibraries.size(); ++i) {
    auto it = externLibrarySymbols.find(externLibraries[i]);
    if (it == externLibrarySymbols.end() ||
        std::ranges::none_of(it->second, [&imported](const std::string& symbol) -> bool {
          return imported.contains("_" + symbol);
        })) {
      unused.push_back(libraryStubFiles[i]);
    }
  }
  return unused;
}

auto darwinSystemStub(const std::vector<std::unique_ptr<llvm::MemoryBuffer>>& objects,
                      const llvm::Triple& triple, const llvm::StringSet<>& otherLibrarySymbols)
    -> std::string {
  llvm::StringSet<> defined;
  std::set<std::string> undefined;
  for (const auto& object : objects) {
    auto fileOrErr = llvm::object::ObjectFile::createObjectFile(object->getMemBufferRef());
    if (!fileOrErr) {
      throw CodegenError({}, "Cannot read an object file to link: {}",
                         llvm::toString(fileOrErr.takeError()));
    }
    forEachObjectSymbol(**fileOrErr, [&](llvm::StringRef name, bool isUndefined) {
      if (isUndefined) {
        undefined.insert(name.str());
      } else {
        defined.insert(name);
      }
    });
  }
  undefined.insert("dyld_stub_binder");
  bool const usesLesmaRt = std::ranges::any_of(undefined, [](const std::string& name) {
    return name.starts_with("___lesma_rt_") || name.starts_with("__lesma_rt_");
  });
  if (usesLesmaRt) {
    std::filesystem::path const rtPath = std::filesystem::path(runtimeLibraryDir()) / "liblesma_rt.a";
    auto buffer = llvm::MemoryBuffer::getFile(rtPath.string());
    if (!buffer) {
      throw CodegenError({}, "Cannot read {}: {}", rtPath.string(), buffer.getError().message());
    }
    auto archive = llvm::object::Archive::create((*buffer)->getMemBufferRef());
    if (!archive) {
      throw CodegenError({}, "Cannot read {}: {}", rtPath.string(),
                         llvm::toString(archive.takeError()));
    }
    llvm::Error err = llvm::Error::success();
    for (const llvm::object::Archive::Child& child : (*archive)->children(err)) {
      auto binary = child.getAsBinary();
      if (!binary) {
        llvm::consumeError(binary.takeError());
        continue;
      }
      if (auto* member = llvm::dyn_cast<llvm::object::ObjectFile>(binary->get())) {
        forEachObjectSymbol(*member, [&](llvm::StringRef name, bool isUndefined) {
          if (isUndefined) {
            undefined.insert(name.str());
          } else {
            defined.insert(name);
          }
        });
      }
    }
    if (err) {
      throw CodegenError({}, "Cannot read {}: {}", rtPath.string(), llvm::toString(std::move(err)));
    }
  }
  std::vector<std::string> exported;
  for (const std::string& name : undefined) {
    if (!defined.contains(name) && !otherLibrarySymbols.contains(name) &&
        !name.starts_with("___lesma_rt_") && !name.starts_with("__lesma_rt_")) {
      exported.push_back(name);
    }
  }
  return darwinTbdStub(triple, "/usr/lib/libSystem.B.dylib", 1, exported);
}

auto loadedLibraryPath(const char* soname) -> std::string {
#if defined(__linux__)
  void* handle = dlopen(soname, RTLD_LAZY | RTLD_NOLOAD);
  if (handle == nullptr) {
    handle = dlopen(soname, RTLD_LAZY);
  }
  if (handle == nullptr) {
    return {};
  }
  struct link_map* map = nullptr;
  std::string path;
  if (dlinfo(handle, RTLD_DI_LINKMAP, static_cast<void*>(&map)) == 0 && map != nullptr &&
      map->l_name != nullptr) {
    path = map->l_name;
  }
  dlclose(handle);
  return path;
#else
  (void) soname;
  return {};
#endif
}

auto ownProgramInterpreter() -> std::string {
#if defined(__linux__)
  std::string interp;
  dl_iterate_phdr(
      [](struct dl_phdr_info* info, size_t /*size*/, void* data) -> int {
        for (ElfW(Half) i = 0; i < info->dlpi_phnum; ++i) {
          if (info->dlpi_phdr[i].p_type == PT_INTERP) {
            *static_cast<std::string*>(data) = reinterpret_cast<const char*>( // NOLINT
                info->dlpi_addr + info->dlpi_phdr[i].p_vaddr);
          }
        }
        return 1;
      },
      &interp);
  return interp;
#else
  return {};
#endif
}

struct ElfStartupLinkArgs {
  std::vector<std::string> before;
  std::vector<std::string> after;
};

auto elfStartupLinkArgs(const llvm::Triple& triple) -> ElfStartupLinkArgs {
  std::string interp = ownProgramInterpreter();
  if (interp.empty()) {
    interp = triple.getArch() == llvm::Triple::x86_64 ? "/lib64/ld-linux-x86-64.so.2"
                                                      : "/lib/ld-linux-aarch64.so.1";
  }
  std::string const libc = loadedLibraryPath("libc.so.6");
  std::string const libm = loadedLibraryPath("libm.so.6");
  if (libc.empty()) {
    throw CodegenError({}, "Could not find the C library (libc.so.6) to link against");
  }
  ElfStartupLinkArgs out;
  out.before = {"-dynamic-linker", interp, "--eh-frame-hdr"};
  out.after = {libc, "--as-needed"};
  if (!libm.empty()) {
    out.after.push_back(libm);
  }
  out.after.insert(out.after.end(), {interp, "--no-as-needed"});
  if (!runtimeLibraryDir().empty()) {
    std::filesystem::path const builtins =
        std::filesystem::path(runtimeLibraryDir()) /
        ("libclang_rt.builtins-" + triple.getArchName().str() + ".a");
    std::error_code ec;
    if (std::filesystem::is_regular_file(builtins, ec)) {
      out.after.push_back(builtins.string());
    }
  }
  return out;
}

auto elfStartObject(const llvm::Triple& triple) -> std::unique_ptr<llvm::MemoryBuffer> {
  llvm::LLVMContext ctx;
  llvm::Module mod("lesma-start", ctx);
  auto tm = createHostTargetMachine(llvm::CodeGenOptLevel::Default);
  mod.setTargetTriple(triple);
  mod.setDataLayout(tm->createDataLayout());
  if (triple.getArch() == llvm::Triple::x86_64) {
    mod.setModuleInlineAsm(llvm::StringRef(
        ".text\n.globl _start\n.type _start,@function\n_start:\n"
        "  xorl %ebp, %ebp\n  movq %rdx, %r9\n  popq %rsi\n  movq %rsp, %rdx\n"
        "  andq $-16, %rsp\n  pushq %rax\n  pushq %rsp\n  xorl %r8d, %r8d\n"
        "  leaq __lesma_init(%rip), %rcx\n  leaq main(%rip), %rdi\n"
        "  callq *__libc_start_main@GOTPCREL(%rip)\n  hlt\n"));
  } else if (triple.getArch() == llvm::Triple::aarch64) {
    mod.setModuleInlineAsm(llvm::StringRef(
        ".text\n.globl _start\n.type _start,%function\n_start:\n"
        "  mov x29, #0\n  mov x30, #0\n  mov x5, x0\n  ldr x1, [sp]\n"
        "  add x2, sp, #8\n  mov x6, sp\n  adrp x0, main\n"
        "  add x0, x0, :lo12:main\n  adrp x3, __lesma_init\n"
        "  add x3, x3, :lo12:__lesma_init\n  mov x4, #0\n"
        "  bl __libc_start_main\n  brk #0\n"));
  } else {
    throw CodegenError({}, "Linking executables for {} is not supported", triple.getArchName());
  }
  llvm::IRBuilder<> b(ctx);
  auto* ptrTy = b.getPtrTy();
  auto* initFnTy = llvm::FunctionType::get(b.getVoidTy(), {b.getInt32Ty(), ptrTy, ptrTy}, false);
  auto* init =
      llvm::Function::Create(initFnTy, llvm::GlobalValue::InternalLinkage, "__lesma_init", mod);
  llvm::appendToUsed(mod, {init});
  auto arrayBound = [&](const char* name) {
    auto* gv = new llvm::GlobalVariable(mod, ptrTy, true, llvm::GlobalValue::ExternalLinkage,
                                        nullptr, name);
    gv->setVisibility(llvm::GlobalValue::HiddenVisibility);
    return gv;
  };
  auto* first = arrayBound("__init_array_start");
  auto* last = arrayBound("__init_array_end");
  auto* entry = llvm::BasicBlock::Create(ctx, "entry", init);
  auto* loop = llvm::BasicBlock::Create(ctx, "loop", init);
  auto* body = llvm::BasicBlock::Create(ctx, "body", init);
  auto* done = llvm::BasicBlock::Create(ctx, "done", init);
  b.SetInsertPoint(entry);
  b.CreateBr(loop);
  b.SetInsertPoint(loop);
  llvm::PHINode* cur = b.CreatePHI(ptrTy, 2);
  cur->addIncoming(first, entry);
  b.CreateCondBr(b.CreateICmpEQ(cur, last), done, body);
  b.SetInsertPoint(body);
  b.CreateCall(initFnTy, b.CreateLoad(ptrTy, cur), {init->getArg(0), init->getArg(1), init->getArg(2)});
  cur->addIncoming(b.CreateConstGEP1_64(ptrTy, cur, 1), body);
  b.CreateBr(loop);
  b.SetInsertPoint(done);
  b.CreateRetVoid();
  return emitObjectBuffer(mod, *tm);
}

class WasmRuntimeLibraries {
public:
  WasmRuntimeLibraries() {
    std::string const dir = wasmRuntimeDir();
    if (dir.empty()) {
      return;
    }
    for (const char* library : WASM_RUNTIME_LIBRARIES) {
      auto buffer = llvm::MemoryBuffer::getFile(
          (std::filesystem::path(dir) / (std::string("lib") + library + ".a")).string());
      if (!buffer) {
        throw CodegenError({},
                           "The WebAssembly runtime is incomplete: lib{}.a is missing from {} "
                           "(run scripts/build-wasm-runtime.sh)",
                           library, dir);
      }
      auto archive = llvm::object::Archive::create((*buffer)->getMemBufferRef());
      if (!archive) {
        llvm::consumeError(archive.takeError());
        continue;
      }
      buffers.push_back(std::move(*buffer));
      archives.push_back(std::move(*archive));
    }
  }

  auto signature(llvm::StringRef name) -> const llvm::wasm::WasmSignature* {
    auto [entry, isNew] = signatures.try_emplace(name);
    if (isNew) {
      entry->second = find(name);
    }
    return entry->second ? &*entry->second : nullptr;
  }

private:
  auto find(llvm::StringRef name) -> std::optional<llvm::wasm::WasmSignature> {
    for (const auto& archive : archives) {
      auto child = archive->findSym(name);
      if (!child) {
        llvm::consumeError(child.takeError());
        continue;
      }
      if (!*child) {
        continue;
      }
      auto binary = (*child)->getAsBinary();
      if (!binary) {
        llvm::consumeError(binary.takeError());
        continue;
      }
      const auto* object = llvm::dyn_cast<llvm::object::WasmObjectFile>(binary->get());
      if (object == nullptr) {
        continue;
      }
      for (const llvm::object::SymbolRef& symbol : object->symbols()) {
        const llvm::object::WasmSymbol& wasmSymbol = object->getWasmSymbol(symbol);
        if (wasmSymbol.isTypeFunction() && wasmSymbol.isDefined() && wasmSymbol.Info.Name == name &&
            wasmSymbol.Signature != nullptr) {
          return *wasmSymbol.Signature;
        }
      }
    }
    return std::nullopt;
  }

  std::vector<std::unique_ptr<llvm::MemoryBuffer>> buffers;
  std::vector<std::unique_ptr<llvm::object::Archive>> archives;
  llvm::StringMap<std::optional<llvm::wasm::WasmSignature>> signatures;
};

auto linkWasmExecutable(const LinkRequest& req) -> void {
  std::string const runtime = wasmRuntimeDir();
  if (runtime.empty()) {
    throw CodegenError({},
                       "The WebAssembly runtime libraries (lesma-runtime/wasm) were not "
                       "found beside the compiler; build them with scripts/build-wasm-runtime.sh");
  }
  std::vector<std::string> tempObjects;
  for (const auto& object : req.objects) {
    tempObjects.push_back(writeTemporaryFile("lesma-wasm", "o", "object file", object->getBuffer()));
  }
  std::string const crt1 = (std::filesystem::path(runtime) / "crt1.o").string();
  std::string const syscalls = (std::filesystem::path(runtime) / "lesma-syscalls.o").string();
  std::string const kernels = (std::filesystem::path(runtime) / "lesma-kernels.o").string();
  std::string const libraryPath = "-L" + runtime;
  std::string const hostImports =
      "--allow-undefined-file=" + (std::filesystem::path(runtime) / "host-imports.txt").string();
  // A 32-bit memory grows to its 4 GiB limit.
  std::vector<const char*> args{"wasm-ld",           "-mwasm32",
                                "-o",                req.output.c_str(),
                                "--fatal-warnings",  "-z",
                                "stack-size=8388608", "--stack-first",
                                "--initial-memory=33554432", "--max-memory=4294967296",
                                crt1.c_str()};
  if (!req.emitDebugInfo) {
    args.push_back("--strip-debug");
  }
  for (const auto& object : tempObjects) {
    args.push_back(object.c_str());
  }
  args.push_back(syscalls.c_str());
  args.push_back(kernels.c_str());
  args.push_back(hostImports.c_str());
  args.push_back(libraryPath.c_str());
  std::vector<std::string> libraries;
  for (const char* library : WASM_RUNTIME_LIBRARIES) {
    libraries.push_back(std::string("-l") + library);
  }
  for (const std::string& library : libraries) {
    args.push_back(library.c_str());
  }
  int const retCode = runLld(args);
  for (const auto& object : tempObjects) {
    std::ignore = llvm::sys::fs::remove(object);
  }
  if (retCode != 0) {
    throw CodegenError({}, "Linking Failed");
  }
}

} // namespace

auto wasmRuntimeDir() -> std::string {
  if (runtimeLibraryDir().empty()) {
    return {};
  }
  std::filesystem::path const dir = std::filesystem::path(runtimeLibraryDir()) / "wasm";
  std::error_code ec;
  return std::filesystem::exists(dir / "crt1.o", ec) ? dir.string() : std::string{};
}

auto forEachObjectSymbol(const llvm::object::ObjectFile& object,
                         llvm::function_ref<void(llvm::StringRef, bool)> fn) -> void {
  for (const llvm::object::SymbolRef& sym : object.symbols()) {
    llvm::Expected<uint32_t> flags = sym.getFlags();
    llvm::Expected<llvm::StringRef> name = sym.getName();
    if (!flags || !name) {
      llvm::consumeError(flags.takeError());
      llvm::consumeError(name.takeError());
      continue;
    }
    fn(*name, (*flags & llvm::object::SymbolRef::SF_Undefined) != 0U);
  }
}

auto findExternLibrary(const std::string& library) -> std::string {
  namespace fs = std::filesystem;
  if (library.find('/') != std::string::npos) {
    return library;
  }
#ifdef __APPLE__
  for (const std::string& candidate :
       {"lib" + library + ".dylib", "/opt/homebrew/lib/lib" + library + ".dylib",
        "/usr/local/lib/lib" + library + ".dylib"}) {
    if (void* handle = dlopen(candidate.c_str(), RTLD_LAZY | RTLD_LOCAL); handle != nullptr) {
      dlclose(handle);
      return candidate;
    }
  }
  return {};
#else
  std::string const machine = llvm::Triple(llvm::sys::getProcessTriple()).getArchName().str();
  std::string const multiarch = machine + "-linux-gnu";
  std::string const unversioned = "lib" + library + ".so";
  std::error_code ec;
  for (const fs::path& dir :
       {fs::path("/usr/local/lib"), fs::path("/usr/lib") / multiarch, fs::path("/lib") / multiarch,
        fs::path("/usr/lib64"), fs::path("/lib64"), fs::path("/usr/lib"), fs::path("/lib")}) {
    if (fs::exists(dir / unversioned, ec)) {
      return (dir / unversioned).string();
    }
    std::string best;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
      std::string const name = entry.path().filename().string();
      if (name.starts_with(unversioned + ".") && (best.empty() || name.size() < best.size())) {
        best = name;
      }
    }
    if (!best.empty()) {
      return (dir / best).string();
    }
  }
  return {};
#endif
}

auto adaptExternsToWasmLibraries(llvm::Module& mod) -> void {
  static WasmRuntimeLibraries libraries;
  std::vector<llvm::Function*> declarations;
  for (llvm::Function& fn : mod) {
    if (fn.isDeclaration() && !fn.isIntrinsic() && !fn.use_empty()) {
      declarations.push_back(&fn);
    }
  }
  llvm::LLVMContext& ctx = mod.getContext();
  for (llvm::Function* declared : declarations) {
    const llvm::wasm::WasmSignature* signature = libraries.signature(declared->getName());
    llvm::FunctionType* declaredType = declared->getFunctionType();
    if (signature == nullptr || signature->Returns.size() > 1U ||
        signature->Params.size() !=
            declaredType->getNumParams() + (declaredType->isVarArg() ? 1U : 0U)) {
      continue;
    }
    // A pointer is a pointer whatever the width of the memory: only integers are converted.
    auto cType = [&ctx](llvm::wasm::ValType wasmType, llvm::Type* declaredAs) -> llvm::Type* {
      switch (wasmType) {
      case llvm::wasm::ValType::I32:
        return declaredAs->isPointerTy() ? declaredAs : llvm::Type::getInt32Ty(ctx);
      case llvm::wasm::ValType::I64:
        return declaredAs->isPointerTy() ? declaredAs : llvm::Type::getInt64Ty(ctx);
      case llvm::wasm::ValType::F32:
        return llvm::Type::getFloatTy(ctx);
      case llvm::wasm::ValType::F64:
        return llvm::Type::getDoubleTy(ctx);
      default:
        return nullptr;
      }
    };
    auto convertible = [](llvm::Type* from, llvm::Type* to) {
      return from == to || (from->isIntegerTy() && to->isIntegerTy()) ||
             (from->isFloatingPointTy() && to->isFloatingPointTy());
    };
    std::vector<llvm::Type*> params;
    bool adaptable = true;
    bool differs = false;
    for (unsigned i = 0; i < declaredType->getNumParams() && adaptable; ++i) {
      llvm::Type* param = cType(signature->Params[i], declaredType->getParamType(i));
      adaptable = param != nullptr && convertible(declaredType->getParamType(i), param);
      differs |= param != declaredType->getParamType(i);
      params.push_back(param);
    }
    llvm::Type* declaredReturn = declaredType->getReturnType();
    llvm::Type* returns = signature->Returns.empty()
                              ? llvm::Type::getVoidTy(ctx)
                              : cType(signature->Returns.front(), declaredReturn);
    adaptable =
        adaptable && returns != nullptr &&
        (returns->isVoidTy() || declaredReturn->isVoidTy() || convertible(returns, declaredReturn));
    differs |= returns != declaredReturn;
    if (!adaptable || !differs) {
      continue;
    }
    auto convert = [](llvm::IRBuilder<>& at, llvm::Value* value, llvm::Type* to) -> llvm::Value* {
      if (to->isIntegerTy()) {
        return at.CreateSExtOrTrunc(value, to);
      }
      return to->isFloatingPointTy() ? at.CreateFPCast(value, to) : value;
    };
    if (declaredType->isVarArg()) {
      std::vector<llvm::CallInst*> calls;
      bool onlyCalled = true;
      for (llvm::User* user : declared->users()) {
        auto* call = llvm::dyn_cast<llvm::CallInst>(user);
        onlyCalled = onlyCalled && call != nullptr && call->getCalledOperand() == declared;
        calls.push_back(call);
      }
      if (!onlyCalled) {
        continue;
      }
      std::string const name = declared->getName().str();
      declared->setName("");
      auto* cFunction = llvm::Function::Create(llvm::FunctionType::get(returns, params, true),
                                               llvm::GlobalValue::ExternalLinkage, name, mod);
      for (llvm::CallInst* call : calls) {
        llvm::IRBuilder<> at(call);
        std::vector<llvm::Value*> args;
        for (unsigned i = 0; i < call->arg_size(); ++i) {
          llvm::Value* arg = call->getArgOperand(i);
          args.push_back(i < params.size() ? convert(at, arg, params[i]) : arg);
        }
        llvm::Value* result = at.CreateCall(cFunction, args);
        if (!declaredReturn->isVoidTy()) {
          call->replaceAllUsesWith(returns->isVoidTy()
                                       ? llvm::Constant::getNullValue(declaredReturn)
                                       : convert(at, result, declaredReturn));
        }
        call->eraseFromParent();
      }
      declared->eraseFromParent();
      continue;
    }
    std::string const name = declared->getName().str();
    declared->setName("");
    auto* cFunction = llvm::Function::Create(llvm::FunctionType::get(returns, params, false),
                                             llvm::GlobalValue::ExternalLinkage, name, mod);
    // One wrapper per declared signature: modules may declare a C function differently
    // (`memcmp` returning `int` in one, `int32` in another), and every wrapper is linkonce_odr.
    std::string wrapperName = "__lesma_c." + name;
    llvm::raw_string_ostream signatureText(wrapperName);
    declaredType->print(signatureText);
    auto* wrapper = llvm::Function::Create(declaredType, llvm::GlobalValue::LinkOnceODRLinkage,
                                           wrapperName, mod);
    wrapper->setVisibility(llvm::GlobalValue::HiddenVisibility);
    wrapper->addFnAttr(llvm::Attribute::AlwaysInline);
    llvm::IRBuilder<> body(llvm::BasicBlock::Create(ctx, "entry", wrapper));
    std::vector<llvm::Value*> args;
    for (unsigned i = 0; i < params.size(); ++i) {
      args.push_back(convert(body, wrapper->getArg(i), params[i]));
    }
    llvm::Value* result = body.CreateCall(cFunction, args);
    if (declaredReturn->isVoidTy()) {
      body.CreateRetVoid();
    } else if (returns->isVoidTy()) {
      body.CreateRet(llvm::Constant::getNullValue(declaredReturn));
    } else {
      body.CreateRet(convert(body, result, declaredReturn));
    }
    declared->replaceAllUsesWith(wrapper);
    declared->eraseFromParent();
  }
}

auto linkExecutable(const LinkRequest& req) -> void {
  auto timed = [&](auto&& fn) -> void {
    if (req.timer != nullptr) {
      req.timer->measure("Linking", fn);
    } else {
      fn();
    }
  };
  if (req.triple.isWasm()) {
    timed([&]() { linkWasmExecutable(req); });
    return;
  }
  std::string const mainObject = req.output + ".o";
  writeFile(mainObject, req.objects.front()->getBuffer());
  std::vector<std::string> tempObjects;
  for (size_t i = 1; i < req.objects.size(); ++i) {
    tempObjects.push_back(
        writeTemporaryFile("lesma-part", "o", "object file", req.objects[i]->getBuffer()));
  }
  if (req.triple.isOSLinux()) {
    tempObjects.push_back(
        writeTemporaryFile("lesma-start", "o", "object file", elfStartObject(req.triple)->getBuffer()));
  }
  std::string systemStubFile;
  std::vector<std::string> libraryStubFiles;
  if (req.triple.isOSDarwin()) {
    llvm::StringSet<> librarySymbols;
    for (const std::string& library : req.externLibraries) {
      static const std::vector<std::string> empty;
      auto it = req.externLibrarySymbols.find(library);
      const std::vector<std::string>& symbols = it != req.externLibrarySymbols.end() ? it->second : empty;
      for (const std::string& symbol : symbols) {
        librarySymbols.insert("_" + symbol);
      }
      libraryStubFiles.push_back(writeTemporaryFile("lesma-lib" + library, "tbd", "file",
                                                    darwinLibraryStub(library, symbols, req.triple)));
    }
    systemStubFile = writeTemporaryFile("lesma-libSystem", "tbd", "file",
                                        darwinSystemStub(req.objects, req.triple, librarySymbols));
  }
  timed([&]() -> void {
#ifdef __APPLE__
    constexpr bool DARWIN = true;
#else
    constexpr bool DARWIN = false;
#endif
    std::vector<const char*> args{DARWIN ? "ld64.lld" : "ld.lld", "-w"};
    if (DARWIN) {
      args.insert(args.end(), {"-dead_strip", "-dead_strip_dylibs"});
    } else {
      args.push_back("--gc-sections");
    }
    ElfStartupLinkArgs const startup = DARWIN ? ElfStartupLinkArgs{} : elfStartupLinkArgs(req.triple);
    for (const auto& arg : startup.before) {
      args.push_back(arg.c_str());
    }
    args.insert(args.end(), {"-o", req.output.c_str(), mainObject.c_str()});
    for (const auto& obj : tempObjects) {
      args.push_back(obj.c_str());
    }
    std::string lesmaRtArchive;
    if (!runtimeLibraryDir().empty()) {
      std::filesystem::path const rtPath = std::filesystem::path(runtimeLibraryDir()) / "liblesma_rt.a";
      std::error_code ec;
      if (std::filesystem::is_regular_file(rtPath, ec)) {
        lesmaRtArchive = rtPath.string();
        args.push_back(lesmaRtArchive.c_str());
      }
    }
    std::vector<std::string> libraryArgs;
    if (DARWIN) {
      libraryArgs = libraryStubFiles;
    } else {
      for (const std::string& library : req.externLibraries) {
        std::string path = findExternLibrary(library);
        if (path.empty()) {
          throw CodegenError({}, "Could not find the C library '{}' to link against", library);
        }
        libraryArgs.push_back(std::move(path));
      }
    }
    std::string const arch = req.triple.getArchName().str();
    if (DARWIN) {
      args.insert(args.end(), {"-arch", arch.c_str(), "-platform_version", "macos",
                               macosDeploymentTarget().c_str(), macosDeploymentTarget().c_str(),
                               systemStubFile.c_str()});
    } else if (!libraryArgs.empty()) {
      args.push_back("--as-needed");
    }
    for (const auto& arg : libraryArgs) {
      args.push_back(arg.c_str());
    }
    if (!DARWIN && !libraryArgs.empty()) {
      args.push_back("--no-as-needed");
    }
    for (const auto& arg : startup.after) {
      args.push_back(arg.c_str());
    }
    int retCode = runLld(args);
    if (retCode == 0 && !libraryStubFiles.empty()) {
      std::vector<std::string> const unused = darwinUnusedLibraryStubs(
          req.output, libraryStubFiles, req.externLibraries, req.externLibrarySymbols);
      if (!unused.empty()) {
        std::erase_if(args, [&unused](const char* arg) {
          return std::ranges::find(unused, arg) != unused.end();
        });
        retCode = runLld(args);
      }
    }
    if (!systemStubFile.empty()) {
      std::ignore = llvm::sys::fs::remove(systemStubFile);
    }
    for (const std::string& stub : libraryStubFiles) {
      std::ignore = llvm::sys::fs::remove(stub);
    }
    if (!req.emitDebugInfo) {
      std::ignore = llvm::sys::fs::remove(mainObject);
      for (const auto& obj : tempObjects) {
        std::ignore = llvm::sys::fs::remove(obj);
      }
    }
    if (retCode != 0) {
      throw CodegenError({}, "Linking Failed");
    }
  });
}

} // namespace lesma::backend
