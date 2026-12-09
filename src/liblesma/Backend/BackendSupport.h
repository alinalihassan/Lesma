#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <llvm/ADT/ArrayRef.h>
#include <llvm/ADT/STLFunctionalExtras.h>
#include <llvm/ADT/StringRef.h>
#include <llvm/ExecutionEngine/Orc/LLJIT.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/Module.h>
#include <llvm/Object/ObjectFile.h>
#include <llvm/Support/CodeGen.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/TargetParser/Triple.h>

#include "liblesma/Common/BuildProfile.h"

namespace lesma {

using MainFnTy = int(int, char**);

class Timer;

namespace backend {

enum class TargetPlatform : std::uint8_t { Host, Wasm };

static constexpr const char* WASM_TARGET_TRIPLE = "wasm64-unknown-emscripten";
static constexpr std::string_view STDLIB_OBJECT_DIR = "stdlib-objects";

// Target & build environment
auto useTargetPlatform(TargetPlatform platform) -> void;
[[nodiscard]] auto targetIsWasm() -> bool;
[[nodiscard]] auto targetPlatformNamed(std::string_view name) -> std::optional<TargetPlatform>;
[[nodiscard]] auto supportsWasmTarget() -> bool;
auto useBaselineTargetCpu() -> void;
auto initializeLlvmTargets() -> void;
[[nodiscard]] auto macosDeploymentTarget() -> const std::string&;
[[nodiscard]] auto targetTriple() -> const llvm::Triple&;
[[nodiscard]] auto createHostTargetMachine(llvm::CodeGenOptLevel level)
    -> std::unique_ptr<llvm::TargetMachine>;
[[nodiscard]] auto compilerBuildIdentity() -> const std::string&;
[[nodiscard]] auto prebuiltStdlibObjectDir() -> const std::string&;
[[nodiscard]] auto runtimeLibraryDir() -> const std::string&;
[[nodiscard]] auto wasmRuntimeDir() -> std::string;
[[nodiscard]] auto objectCacheDir() -> std::optional<std::string>;
[[nodiscard]] auto stdlibIrPath(const std::string& objectPath) -> std::string;
[[nodiscard]] auto usesStdlibObjects(bool emitDebug, bool emitArcDebug) -> bool;
[[nodiscard]] auto hash128Hex(llvm::StringRef data) -> std::string;
[[nodiscard]] auto emitObjectBuffer(llvm::Module& mod, llvm::TargetMachine& tm)
    -> std::unique_ptr<llvm::MemoryBuffer>;
[[nodiscard]] auto emitObjectBuffers(llvm::Module& mod, llvm::TargetMachine& tm,
                                     llvm::CodeGenOptLevel level, bool allowSplit,
                                     const std::string& moduleTag)
    -> std::vector<std::unique_ptr<llvm::MemoryBuffer>>;
auto runOptimizationPipeline(llvm::Module& mod, llvm::TargetMachine& tm, BuildProfile profile)
    -> void;

// Linking (Mach-O, ELF, Wasm)
[[nodiscard]] auto findExternLibrary(const std::string& library) -> std::string;
auto forEachObjectSymbol(const llvm::object::ObjectFile& object,
                         llvm::function_ref<void(llvm::StringRef, bool)> fn) -> void;
auto adaptExternsToWasmLibraries(llvm::Module& mod) -> void;

struct LinkRequest {
  std::string output;
  const llvm::Triple& triple;
  const std::vector<std::unique_ptr<llvm::MemoryBuffer>>& objects;
  const std::vector<std::string>& externLibraries;
  const std::unordered_map<std::string, std::vector<std::string>>& externLibrarySymbols;
  bool emitDebugInfo = false;
  Timer* timer = nullptr;
};
auto linkExecutable(const LinkRequest& req) -> void;

// ORC LLJIT runner
class JitRunner {
public:
  static auto setExitHook(void (*hook)()) -> void;
  auto prepare(const llvm::DataLayout& dataLayout, const llvm::Triple& triple,
               llvm::StringRef entrySymbol,
               std::vector<std::unique_ptr<llvm::MemoryBuffer>> objects,
               const std::vector<std::string>& externLibraries,
               const std::unordered_map<std::string, std::vector<std::string>>&
                   externLibrarySymbols) -> void;
  auto execute(const std::string& defaultArg0, const std::vector<std::string>& args = {}) -> int;

private:
  std::unique_ptr<llvm::orc::LLJIT> jit;
  MainFnTy* entryAddress = nullptr;
};

} // namespace backend
} // namespace lesma
