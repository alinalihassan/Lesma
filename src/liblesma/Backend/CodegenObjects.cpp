// Object code for the linked program module: content-addressed cache plus parallel codegen.
//
// `lesma run` and `lesma compile` both end here. The pre-optimization IR (bitcode) plus everything
// else that decides the machine code (compiler build, target, optimization and codegen levels)
// is hashed into a cache key, so running an unchanged program skips LLVM optimization and code
// generation entirely. On a miss the module is optimized once, split into partitions and each
// partition is code-generated on its own thread and LLVMContext.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <llvm/ADT/SmallString.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Bitcode/BitcodeReader.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Support/CachePruning.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/SmallVectorMemoryBuffer.h>
#include <llvm/Support/ThreadPool.h>
#include <llvm/Support/Threading.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Support/xxhash.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/TargetParser/SubtargetFeature.h>
#include <llvm/Transforms/Utils/SplitModule.h>

#include "Codegen.h"

#include "liblesma/Backend/CodegenError.h"
#include "liblesma/Common/LesmaVersion.h"
#include "liblesma/Common/Utils.h"

using namespace lesma;

// Cache entry layout: this magic, u64 count, count x u64 sizes, then the objects back to back.
static constexpr char OBJECT_CACHE_MAGIC[8] = {'L', 'S', 'O', 'B', 'J', '1', '\0', '\0'};

auto Codegen::codegenOptLevelFor(llvm::OptimizationLevel opt, bool arcDebug)
    -> llvm::CodeGenOptLevel {
  if (arcDebug || opt == llvm::OptimizationLevel::O0) {
    return llvm::CodeGenOptLevel::None;
  }
  if (opt == llvm::OptimizationLevel::O1) {
    return llvm::CodeGenOptLevel::Less;
  }
  if (opt == llvm::OptimizationLevel::O2) {
    return llvm::CodeGenOptLevel::Default;
  }
  return llvm::CodeGenOptLevel::Aggressive;
}

auto Codegen::hostTargetCpuAndFeatures() -> const std::pair<std::string, std::string>& {
  static const std::pair<std::string, std::string> cpuAndFeatures = []() {
    std::string cpu(llvm::sys::getHostCPUName());
    if (cpu.empty()) {
      cpu = "generic";
    }
    std::string features;
    if (cpu != "generic") {
      llvm::SubtargetFeatures feat;
      for (const auto& entry : llvm::sys::getHostCPUFeatures()) {
        feat.AddFeature(entry.getKey(), entry.getValue());
      }
      features = feat.getString();
    }
    return std::pair{cpu, features};
  }();
  return cpuAndFeatures;
}

auto Codegen::createHostTargetMachine(llvm::CodeGenOptLevel level)
    -> std::unique_ptr<llvm::TargetMachine> {
  auto targetTriple = llvm::Triple(llvm::sys::getDefaultTargetTriple());
  std::string error;
  const llvm::Target* target = llvm::TargetRegistry::lookupTarget(targetTriple, error);
  if (target == nullptr) {
    throw CodegenError({}, "Target not available:\n{}", error);
  }
  const auto& [cpu, features] = hostTargetCpuAndFeatures();
  llvm::TargetOptions const opt;
  return std::unique_ptr<llvm::TargetMachine>(target->createTargetMachine(
      targetTriple, cpu, features, opt, llvm::Reloc::Model(), std::nullopt, level));
}

auto Codegen::objectCacheDir() -> std::optional<std::string> {
  if (const char* off = std::getenv("LESMA_NO_CACHE"); off != nullptr && *off != '\0') {
    return std::nullopt;
  }
  if (const char* dir = std::getenv("LESMA_CACHE_DIR"); dir != nullptr && *dir != '\0') {
    return std::string(dir);
  }
  // getStdDir() is `<home>/.lesma/stdlib/`.
  return (std::filesystem::path(getStdDir()).parent_path().parent_path() / "cache").string();
}

auto Codegen::compilerBuildIdentity() -> const std::string& {
  // The pass pipeline and backend setup live in the compiler binary, so any rebuild of it must
  // invalidate cached objects. Size + mtime of the executable identifies a build cheaply.
  static const std::string identity = []() {
    std::string const exe = llvm::sys::fs::getMainExecutable(nullptr, nullptr);
    llvm::sys::fs::file_status status;
    std::string id = fmt::format("{}|{}|{}", LESMA_VERSION, LLVM_VERSION_STRING, exe);
    if (!llvm::sys::fs::status(exe, status)) {
      id += fmt::format("|{}|{}", status.getSize(),
                        status.getLastModificationTime().time_since_epoch().count());
    }
    return id;
  }();
  return identity;
}

auto Codegen::objectCacheKey(llvm::ArrayRef<char> bitcode, llvm::OptimizationLevel opt) const
    -> std::string {
  const auto& [cpu, features] = hostTargetCpuAndFeatures();
  std::string const config =
      fmt::format("lesma-objects-v1|{}|{}|{}|{}|O{}|cg{}|arc{}{}", compilerBuildIdentity(),
                  targetMachine->getTargetTriple().str(), cpu, features, static_cast<int>(opt),
                  static_cast<int>(codegenOptLevelFor(opt, emitArcDebug)), emitArcDebug ? 1 : 0,
                  emitArcTrace ? 1 : 0);
  llvm::XXH128_hash_t const configHash =
      llvm::xxh3_128bits(reinterpret_cast<const uint8_t*>(config.data()), config.size());
  llvm::XXH128_hash_t const irHash =
      llvm::xxh3_128bits(reinterpret_cast<const uint8_t*>(bitcode.data()), bitcode.size());
  return fmt::format("{:016x}{:016x}{:016x}{:016x}", configHash.high64, configHash.low64,
                     irHash.high64, irHash.low64);
}

auto Codegen::readCachedObjects(const std::string& path)
    -> std::optional<std::vector<std::unique_ptr<llvm::MemoryBuffer>>> {
  auto fileOrErr = llvm::MemoryBuffer::getFile(path, /*IsText=*/false,
                                               /*RequiresNullTerminator=*/false);
  if (!fileOrErr) {
    return std::nullopt;
  }
  llvm::StringRef data = (*fileOrErr)->getBuffer();
  llvm::StringRef const magic(OBJECT_CACHE_MAGIC, sizeof(OBJECT_CACHE_MAGIC));
  auto readU64 = [&data](uint64_t& out) -> bool {
    if (data.size() < sizeof(uint64_t)) {
      return false;
    }
    std::memcpy(&out, data.data(), sizeof(uint64_t));
    data = data.drop_front(sizeof(uint64_t));
    return true;
  };
  if (!data.consume_front(magic)) {
    return std::nullopt;
  }
  uint64_t count = 0;
  if (!readU64(count) || count == 0U || count > 4096U) {
    return std::nullopt;
  }
  std::vector<uint64_t> sizes(count);
  for (uint64_t& size : sizes) {
    if (!readU64(size)) {
      return std::nullopt;
    }
  }
  std::vector<std::unique_ptr<llvm::MemoryBuffer>> objects;
  for (uint64_t const size : sizes) {
    if (data.size() < size) {
      return std::nullopt;
    }
    objects.push_back(llvm::MemoryBuffer::getMemBufferCopy(data.take_front(size), "lesma-object"));
    data = data.drop_front(size);
  }
  if (!data.empty()) {
    return std::nullopt;
  }
  // Touch the entry so cache pruning keeps recently used objects.
  std::ignore =
      llvm::sys::fs::setLastAccessAndModificationTime(path, std::chrono::system_clock::now());
  return objects;
}

auto Codegen::writeCachedObjects(const std::string& dir, const std::string& path,
                                 const std::vector<std::unique_ptr<llvm::MemoryBuffer>>& objects)
    -> void {
  // Best effort: a cache that cannot be written only costs the next run a recompile.
  if (llvm::sys::fs::create_directories(dir)) {
    return;
  }
  int fd = -1;
  llvm::SmallString<256> tempPath;
  if (llvm::sys::fs::createUniqueFile(dir + "/tmp-%%%%%%%%%%%%", fd, tempPath)) {
    return;
  }
  {
    llvm::raw_fd_ostream out(fd, /*shouldClose=*/true);
    auto writeU64 = [&out](uint64_t value) -> void {
      out.write(reinterpret_cast<const char*>(&value), sizeof(value));
    };
    out.write(OBJECT_CACHE_MAGIC, sizeof(OBJECT_CACHE_MAGIC));
    writeU64(objects.size());
    for (const auto& obj : objects) {
      writeU64(obj->getBufferSize());
    }
    for (const auto& obj : objects) {
      out << obj->getBuffer();
    }
    if (out.has_error()) {
      out.clear_error();
      std::ignore = llvm::sys::fs::remove(tempPath);
      return;
    }
  }
  // Atomic publish: concurrent runs either see the whole entry or none of it.
  if (llvm::sys::fs::rename(tempPath, path)) {
    std::ignore = llvm::sys::fs::remove(tempPath);
    return;
  }
  // Keep the cache bounded (checked at most every 20 minutes; LLVM's ThinLTO cache pruner only
  // looks at `llvmcache-*` entries).
  auto policy = llvm::parseCachePruningPolicy(
      "prune_interval=1200s:prune_after=1209600s:cache_size=10%:cache_size_bytes=1g");
  if (policy) {
    std::ignore = llvm::pruneCache(dir, *policy);
  } else {
    llvm::consumeError(policy.takeError());
  }
}

auto Codegen::emitObjectBuffer(llvm::Module& mod, llvm::TargetMachine& tm)
    -> std::unique_ptr<llvm::MemoryBuffer> {
  llvm::SmallVector<char, 0> objBuffer;
  {
    llvm::raw_svector_ostream out(objBuffer);
    llvm::legacy::PassManager passManager;
    if (tm.addPassesToEmitFile(passManager, out, nullptr, llvm::CodeGenFileType::ObjectFile)) {
      throw CodegenError({}, "Target Machine can't emit an object file");
    }
    passManager.run(mod);
  }
  return std::make_unique<llvm::SmallVectorMemoryBuffer>(std::move(objBuffer), "lesma-object",
                                                         /*RequiresNullTerminator=*/false);
}

auto Codegen::codegenPartitions(llvm::CodeGenOptLevel level, bool allowSplit)
    -> std::vector<std::unique_ptr<llvm::MemoryBuffer>> {
  size_t instructionCount = 0;
  for (const llvm::Function& fn : *theModule) {
    instructionCount += fn.getInstructionCount();
  }
  // Below a few thousand instructions, splitting and the bitcode round trip into per-thread
  // contexts cost more than they save.
  constexpr size_t INSTRUCTIONS_PER_PARTITION = 800;
  unsigned const threads = llvm::hardware_concurrency().compute_thread_count();
  unsigned const partitions = static_cast<unsigned>(
      std::clamp<size_t>(instructionCount / INSTRUCTIONS_PER_PARTITION, 1U, threads));

  std::vector<std::unique_ptr<llvm::MemoryBuffer>> objects;
  if (partitions <= 1U || !allowSplit) {
    targetMachine->setOptLevel(level);
    objects.push_back(emitObjectBuffer(*theModule, *targetMachine));
    return objects;
  }

  // LLVMContext is not thread-safe: hand each partition to its worker as bitcode.
  std::vector<llvm::SmallVector<char, 0>> partBitcode;
  llvm::SplitModule(
      *theModule, partitions,
      [&partBitcode](std::unique_ptr<llvm::Module> part) -> void {
        llvm::SmallVector<char, 0>& buffer = partBitcode.emplace_back();
        llvm::raw_svector_ostream out(buffer);
        llvm::WriteBitcodeToFile(*part, out);
      },
      /*PreserveLocals=*/false);

  objects.resize(partBitcode.size());
  std::vector<std::string> errors(partBitcode.size());
  {
    llvm::DefaultThreadPool pool(llvm::hardware_concurrency(partitions));
    for (size_t i = 0; i < partBitcode.size(); ++i) {
      pool.async([&, i]() -> void {
        try {
          llvm::LLVMContext ctx;
          llvm::MemoryBufferRef const ref(
              llvm::StringRef(partBitcode[i].data(), partBitcode[i].size()), "lesma-partition");
          auto modOrErr = llvm::parseBitcodeFile(ref, ctx);
          if (!modOrErr) {
            errors[i] = llvm::toString(modOrErr.takeError());
            return;
          }
          auto tm = createHostTargetMachine(level);
          objects[i] = emitObjectBuffer(**modOrErr, *tm);
        } catch (const LesmaError& err) {
          errors[i] = err.what();
        }
      });
    }
    pool.wait();
  }
  for (const std::string& err : errors) {
    if (!err.empty()) {
      throw CodegenError({}, std::string("Parallel code generation failed: ") + err);
    }
  }
  return objects;
}

auto Codegen::buildObjects(llvm::OptimizationLevel opt, bool dumpIr)
    -> std::vector<std::unique_ptr<llvm::MemoryBuffer>> {
  auto timed = [this](const char* phase, auto&& fn) -> decltype(auto) {
    return performanceTimer != nullptr ? performanceTimer->measure(phase, fn) : fn();
  };

  std::optional<std::string> const cacheDir = dumpIr ? std::nullopt : objectCacheDir();
  std::string cachePath;
  if (cacheDir.has_value()) {
    std::string const key = timed("Hashing", [&]() -> std::string {
      llvm::SmallVector<char, 0> bitcode;
      llvm::raw_svector_ostream out(bitcode);
      llvm::WriteBitcodeToFile(*theModule, out);
      return objectCacheKey(bitcode, opt);
    });
    cachePath = *cacheDir + "/llvmcache-" + key;
    auto cached = timed("Object Cache",
                        [&]() -> std::optional<std::vector<std::unique_ptr<llvm::MemoryBuffer>>> {
                          return readCachedObjects(cachePath);
                        });
    if (cached.has_value()) {
      return std::move(*cached);
    }
  }

  // Splitting the module for parallel codegen round-trips it through bitcode, which rejects
  // invalid IR. Debug builds treat that as the compiler bug it is; release builds code-generate
  // such a module whole, which (like before) tolerates layout-compatible type mismatches.
  bool const validIr =
      timed("Verifying", [&]() -> bool { return !llvm::verifyModule(*theModule, nullptr); });
#ifdef LESMA_VERIFY_IR
  if (!validIr) {
    verifyIrModuleOrThrow("program");
  }
#endif
  timed("Optimizing", [&]() -> void { optimize(opt); });
  if (dumpIr) {
    lesma::print(LogType::DEBUG, "LLVM IR (after optimization):\n");
    std::fflush(stdout);
    dump();
  }
  auto objects =
      timed("Code Generation", [&]() -> std::vector<std::unique_ptr<llvm::MemoryBuffer>> {
        return codegenPartitions(codegenOptLevelFor(opt, emitArcDebug), /*allowSplit=*/validIr);
      });
  if (cacheDir.has_value()) {
    writeCachedObjects(*cacheDir, cachePath, objects);
  }
  return objects;
}
