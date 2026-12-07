// The WebAssembly target: programs compiled to a standalone module with a 64-bit memory (see
// Codegen::TargetPlatform), which a browser or Node runs with a small WASI host
// (tools/wasm/runtime.mjs).

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include <llvm/ADT/StringMap.h>
#include <llvm/BinaryFormat/Wasm.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Module.h>
#include <llvm/Object/Archive.h>
#include <llvm/Object/Wasm.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/TargetSelect.h>

#include "Codegen.h"

#include "liblesma/Backend/CodegenError.h"

#ifdef LESMA_WASM_TARGET
// NOLINTBEGIN(readability-identifier-naming): LLVM's per-target initializers.
extern "C" {
void LLVMInitializeWebAssemblyTargetInfo();
void LLVMInitializeWebAssemblyTarget();
void LLVMInitializeWebAssemblyTargetMC();
void LLVMInitializeWebAssemblyAsmPrinter();
void LLVMInitializeWebAssemblyAsmParser();
}
// NOLINTEND(readability-identifier-naming)
#endif

using namespace lesma;

auto Codegen::supportsWasmTarget() -> bool {
#ifdef LESMA_WASM_TARGET
  return true;
#else
  return false;
#endif
}

auto Codegen::targetPlatformNamed(std::string_view name) -> std::optional<TargetPlatform> {
  if (name == "wasm") {
    return TargetPlatform::Wasm;
  }
  return std::nullopt;
}

auto Codegen::initializeLlvmTargets() -> void {
  static const bool initialized = []() -> bool {
#ifndef __EMSCRIPTEN__
    llvm::InitializeNativeTarget();
    llvm::InitializeNativeTargetAsmPrinter();
    llvm::InitializeNativeTargetAsmParser();
#endif
#ifdef LESMA_WASM_TARGET
    LLVMInitializeWebAssemblyTargetInfo();
    LLVMInitializeWebAssemblyTarget();
    LLVMInitializeWebAssemblyTargetMC();
    LLVMInitializeWebAssemblyAsmPrinter();
    LLVMInitializeWebAssemblyAsmParser();
#endif
    return true;
  }();
  (void) initialized;
}

auto Codegen::wasmRuntimeDir() -> std::string {
  if (runtimeLibraryDir().empty()) {
    return {};
  }
  std::filesystem::path const dir = std::filesystem::path(runtimeLibraryDir()) / "wasm";
  std::error_code ec;
  return std::filesystem::exists(dir / "crt1.o", ec) ? dir.string() : std::string{};
}

/// The libraries a WebAssembly program links, in link order (see linkWasmExecutable): the
/// `crypto` module's C code first, since it calls the C library.
static constexpr const char* WASM_RUNTIME_LIBRARIES[] = {
    "lesma_crypto", "standalonewasm-nocatch-memgrow", "stubs", "c", "dlmalloc", "clang_rt.builtins"};

/// The runtime archives, opened once, and the signatures looked up in them so far.
class Codegen::WasmRuntimeLibraries {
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
        // Without it calls would keep the declared signatures and fail to link, far from here.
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

auto Codegen::wasmLibrarySignature(llvm::StringRef name) -> const llvm::wasm::WasmSignature* {
  static WasmRuntimeLibraries libraries;
  return libraries.signature(name);
}

auto Codegen::adaptExternsToWasmLibraries(llvm::Module& mod) -> void {
  std::vector<llvm::Function*> declarations;
  for (llvm::Function& fn : mod) {
    if (fn.isDeclaration() && !fn.isIntrinsic() && !fn.use_empty()) {
      declarations.push_back(&fn);
    }
  }
  llvm::LLVMContext& ctx = mod.getContext();
  for (llvm::Function* declared : declarations) {
    const llvm::wasm::WasmSignature* signature = wasmLibrarySignature(declared->getName());
    llvm::FunctionType* declaredType = declared->getFunctionType();
    // A variadic function takes its variable arguments as one more (pointer) parameter.
    if (signature == nullptr || signature->Returns.size() > 1U ||
        signature->Params.size() !=
            declaredType->getNumParams() + (declaredType->isVarArg() ? 1U : 0U)) {
      continue; // not a C library function, or one whose mismatch the linker reports
    }
    // The C function's type: its wasm types, as pointers where the declaration has pointers.
    auto cType = [&ctx](llvm::wasm::ValType wasmType, llvm::Type* declaredAs) -> llvm::Type* {
      switch (wasmType) {
      case llvm::wasm::ValType::I32:
        return llvm::Type::getInt32Ty(ctx);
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
    auto convertible = [](llvm::Type* from, llvm::Type* to) -> bool {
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
      // The variable arguments cannot be forwarded by a wrapper: convert at every call instead
      // (the function's address is never taken; if it is, leave the declaration alone).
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
      llvm::Function* cFunction =
          llvm::Function::Create(llvm::FunctionType::get(returns, params, true),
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
    llvm::Function* cFunction =
        llvm::Function::Create(llvm::FunctionType::get(returns, params, false),
                               llvm::GlobalValue::ExternalLinkage, name, mod);
    // One per module that calls the function; inlined into its callers.
    llvm::Function* wrapper = llvm::Function::Create(
        declaredType, llvm::GlobalValue::LinkOnceODRLinkage, "__lesma_c." + name, mod);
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

auto Codegen::linkWasmExecutable(const std::string& output,
                                 const std::vector<std::unique_ptr<llvm::MemoryBuffer>>& objects)
    -> void {
  std::string const runtime = wasmRuntimeDir();
  if (runtime.empty()) {
    throw CodegenError({},
                       "The WebAssembly runtime libraries (lesma-runtime/wasm) were not "
                       "found beside the compiler; build them with scripts/build-wasm-runtime.sh");
  }
  // LLD reads its inputs from files.
  for (const auto& object : objects) {
    objectFiles.push_back(
        writeTemporaryFile("lesma-wasm", "o", "object file", object->getBuffer()));
  }
  std::string const crt1 = (std::filesystem::path(runtime) / "crt1.o").string();
  // Lesma's file calls (tools/wasm/syscalls.c) replace the C library's weak ones.
  std::string const syscalls = (std::filesystem::path(runtime) / "lesma-syscalls.o").string();
  std::string const libraryPath = "-L" + runtime;
  // The one import that is not WASI's: the C library reports that the memory has grown.
  std::string const hostImports =
      "--allow-undefined-file=" + (std::filesystem::path(runtime) / "host-imports.txt").string();
  // As emcc links a standalone module (-sSTANDALONE_WASM -sMEMORY64 -sALLOW_MEMORY_GROWTH): its
  // libc reaches the host only through WASI imports. The stack sits below the data, so running
  // out of it traps instead of overwriting globals; 8 MB as on the native targets. Unused code
  // is dropped (--gc-sections is LLD's default for wasm).
  std::vector<const char*> args{"wasm-ld",
                                "-mwasm64",
                                "-o",
                                output.c_str(),
                                "--fatal-warnings",
                                "-z",
                                "stack-size=8388608",
                                "--stack-first",
                                "--initial-memory=33554432",
                                "--max-memory=17179869184",
                                crt1.c_str()};
  if (!emitDebugInfo) {
    args.push_back("--strip-debug");
  }
  for (const auto& object : objectFiles) {
    args.push_back(object.c_str());
  }
  args.push_back(syscalls.c_str());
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
  for (const auto& object : objectFiles) {
    std::ignore = llvm::sys::fs::remove(object);
  }
  objectFiles.clear();
  if (retCode != 0) {
    throw CodegenError({}, "Linking Failed");
  }
}
