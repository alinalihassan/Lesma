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
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#ifdef __APPLE__
#include <mach-o/dyld.h>
#include <mach-o/loader.h>
#elifdef __linux__
#include <elf.h>
#include <link.h>
#endif

#include <llvm/ADT/STLExtras.h>
#include <llvm/ADT/SmallString.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/ADT/StringMap.h>
#include <llvm/Bitcode/BitcodeReader.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Verifier.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Object/Archive.h>
#include <llvm/Object/ObjectFile.h>
#include <llvm/Support/CachePruning.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/SmallVectorMemoryBuffer.h>
#include <llvm/Support/ThreadPool.h>
#include <llvm/Support/Threading.h>
#include <llvm/Support/TimeProfiler.h>
#include <llvm/Support/VersionTuple.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Support/xxhash.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/TargetParser/SubtargetFeature.h>
#include <llvm/TargetParser/Triple.h>

#include "Codegen.h"

#include "liblesma/Backend/CodegenError.h"
#include "liblesma/Common/EmbeddedRuntime.h"
#include "liblesma/Common/LesmaVersion.h"
#include "liblesma/Common/Stdlib.h"
#include "liblesma/Common/Utils.h"

using namespace lesma;

// Cache entry layout: this magic, u64 count, count x u64 sizes, then the objects back to back.
static constexpr char OBJECT_CACHE_MAGIC[8] = {'L', 'S', 'O', 'B', 'J', '1', '\0', '\0'};

auto Codegen::codegenOptLevelFor(BuildProfile profile, bool arcDebug) -> llvm::CodeGenOptLevel {
  if (arcDebug || profile == BuildProfile::Debug) {
    return llvm::CodeGenOptLevel::None;
  }
  return llvm::CodeGenOptLevel::Aggressive;
}

auto Codegen::macosDeploymentTarget() -> const std::string& {
  static const std::string version = []() -> std::string {
    llvm::VersionTuple parsed;
    if (const char* env = std::getenv("MACOSX_DEPLOYMENT_TARGET");
        env != nullptr && *env != '\0' && !parsed.tryParse(env)) {
      return parsed.getAsString();
    }
    return LESMA_MACOS_DEPLOYMENT_TARGET;
  }();
  return version;
}

auto Codegen::targetTriple() -> const llvm::Triple& {
  static const llvm::Triple triple = []() -> llvm::Triple {
    if (targetIsWasm()) {
      return llvm::Triple(WASM_TARGET_TRIPLE);
    }
    llvm::Triple host(llvm::sys::getDefaultTargetTriple());
    if (host.isOSDarwin()) {
      host.setOSName("macosx" + macosDeploymentTarget());
    }
    return host;
  }();
  return triple;
}

auto Codegen::hostTargetCpuAndFeatures() -> const std::pair<std::string, std::string>& {
  static const std::pair<std::string, std::string> cpuAndFeatures = []() {
    if (targetIsWasm()) {
      // What every engine with 64-bit memories implements (LLVM's `generic` CPU: bulk memory,
      // multivalue, mutable globals, non-trapping conversions, reference types, sign extension).
      return std::pair<std::string, std::string>{"generic", ""};
    }
    if (baselineTargetCpu) {
      // Every Apple silicon Mac has at least an M1 (clang's default CPU for the target).
      llvm::Triple const triple(llvm::sys::getDefaultTargetTriple());
      if (triple.isOSDarwin() && triple.isAArch64()) {
        return std::pair<std::string, std::string>{"apple-m1", ""};
      }
      return std::pair<std::string, std::string>{"generic", ""};
    }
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
  const llvm::Triple& triple = targetTriple();
  std::string error;
  const llvm::Target* target = llvm::TargetRegistry::lookupTarget(triple, error);
  if (target == nullptr) {
    throw CodegenError({}, "Target not available:\n{}", error);
  }
  const auto& [cpu, features] = hostTargetCpuAndFeatures();
  llvm::TargetOptions opt;
  // Lets the ELF and wasm linkers' --gc-sections drop unused functions (Mach-O already splits
  // per symbol).
  if (!triple.isOSDarwin()) {
    opt.FunctionSections = true;
    opt.DataSections = true;
  }
  // ELF objects are position-independent. The JIT maps code and data anywhere in the address
  // space, far above the 2 GB that x86-64's default (static) model addresses with 32-bit
  // absolute relocations ("out of range of Pointer32Signed fixup"); PIC reaches globals
  // RIP-relative or through a GOT the JIT builds per object. The same objects link into
  // executables. Mach-O on arm64 is always PIC.
  std::optional<llvm::Reloc::Model> const relocation =
      triple.isOSBinFormatELF() ? std::optional(llvm::Reloc::PIC_) : std::nullopt;
  return std::unique_ptr<llvm::TargetMachine>(target->createTargetMachine(
      triple, cpu, features, opt, relocation, std::nullopt, level));
}

auto Codegen::objectCacheDir() -> std::optional<std::string> {
  if (const char* off = std::getenv("LESMA_NO_CACHE"); off != nullptr && *off != '\0') {
    return std::nullopt;
  }
  if (const char* dir = std::getenv("LESMA_CACHE_DIR"); dir != nullptr && *dir != '\0') {
    return std::string(dir);
  }
  return (std::filesystem::path(getHomeDir()) / ".lesma" / "cache").string();
}

auto Codegen::executableBuildId() -> std::string {
#ifdef __APPLE__
  // The linker derives LC_UUID from the output's contents.
  const auto* header = reinterpret_cast<const mach_header_64*>( // NOLINT(*-reinterpret-cast)
      _dyld_get_image_header(0));
  if (header == nullptr || header->magic != MH_MAGIC_64) {
    return {};
  }
  const auto* cmd = reinterpret_cast<const char*>( // NOLINT(*-reinterpret-cast)
      header + 1);                                 // NOLINT(*-pointer-arithmetic)
  for (uint32_t i = 0; i < header->ncmds; ++i) {
    const auto* lc = reinterpret_cast<const load_command*>(cmd); // NOLINT(*-reinterpret-cast)
    if (lc->cmd == LC_UUID) {
      const auto* uuid = reinterpret_cast<const uuid_command*>(lc); // NOLINT(*-reinterpret-cast)
      return llvm::toHex(llvm::ArrayRef<uint8_t>(uuid->uuid), /*LowerCase=*/true);
    }
    cmd += lc->cmdsize; // NOLINT(*-pointer-arithmetic)
  }
  return {};
#elifdef __linux__
  // The NT_GNU_BUILD_ID note (the executables link with --build-id).
  std::string id;
  dl_iterate_phdr(
      [](dl_phdr_info* info, size_t /*size*/, void* data) -> int {
        auto& out = *static_cast<std::string*>(data);
        for (ElfW(Half) i = 0; i < info->dlpi_phnum; ++i) {
          const auto& phdr = info->dlpi_phdr[i]; // NOLINT(*-pointer-arithmetic)
          if (phdr.p_type != PT_NOTE) {
            continue;
          }
          const auto* p = reinterpret_cast<const char*>( // NOLINT(*-reinterpret-cast,*-int-to-ptr)
              info->dlpi_addr + phdr.p_vaddr);
          const char* end = p + phdr.p_memsz;     // NOLINT(*-pointer-arithmetic)
          while (p + sizeof(ElfW(Nhdr)) <= end) { // NOLINT(*-pointer-arithmetic)
            const auto* note = reinterpret_cast<const ElfW(Nhdr)*>(p); // NOLINT(*-reinterpret-cast)
            const char* name = p + sizeof(ElfW(Nhdr));               // NOLINT(*-pointer-arithmetic)
            const char* desc = name + ((note->n_namesz + 3U) & ~3U); // NOLINT(*-pointer-arithmetic)
            if (note->n_type == NT_GNU_BUILD_ID && note->n_namesz == 4U &&
                std::memcmp(name, "GNU", 4) == 0) {
              out = llvm::toHex(llvm::StringRef(desc, note->n_descsz), /*LowerCase=*/true);
              return 1;
            }
            p = desc + ((note->n_descsz + 3U) & ~3U); // NOLINT(*-pointer-arithmetic)
          }
        }
        return 1; // the first object reported is the executable
      },
      &id);
  return id;
#else
  return {};
#endif
}

auto Codegen::compilerBuildIdentity() -> const std::string& {
  // The pass pipeline and backend setup live in the compiler binary, so any rebuild of it must
  // invalidate cached objects. Its build ID changes with every relink and survives install
  // (copying, rpath edits, code signing); size + mtime is the fallback for binaries without one.
  static const std::string identity = []() {
    std::string id = fmt::format("{}|{}|", LESMA_VERSION, LLVM_VERSION_STRING);
#ifdef __EMSCRIPTEN__
    // One build per distribution: scripts/build-web.sh makes the stdlib's objects with the very
    // module it ships them with.
    return id + "web";
#endif
    if (std::string const buildId = executableBuildId(); !buildId.empty()) {
      return id + buildId;
    }
    std::string const exe = llvm::sys::fs::getMainExecutable(nullptr, nullptr);
    llvm::sys::fs::file_status status;
    id += exe;
    if (!llvm::sys::fs::status(exe, status)) {
      id += fmt::format("|{}|{}", status.getSize(),
                        status.getLastModificationTime().time_since_epoch().count());
    }
    return id;
  }();
  return identity;
}

auto Codegen::directoryBesideCompiler(const std::filesystem::path& besideExecutable,
                                      const std::filesystem::path& installed) -> std::string {
#ifdef __EMSCRIPTEN__
  // The compiler as WebAssembly has no executable on its virtual disk: whoever runs it puts
  // these directories under /lesma (tools/wasm/compiler.mjs).
  std::filesystem::path const exeDir = "/lesma";
#else
  std::string const exe = llvm::sys::fs::getMainExecutable(nullptr, nullptr);
  if (exe.empty()) {
    return {};
  }
  std::filesystem::path const exeDir = std::filesystem::path(exe).parent_path();
#endif
  std::error_code ec;
  for (const auto& candidate : {exeDir / besideExecutable, exeDir / ".." / "lib" / installed}) {
    if (std::filesystem::is_directory(candidate, ec)) {
      return candidate.lexically_normal().string();
    }
  }
  return {};
}

auto Codegen::prebuiltStdlibObjectDir() -> const std::string& {
  static const std::string dir = directoryBesideCompiler(
      STDLIB_OBJECT_DIR, std::filesystem::path("lesma") / STDLIB_OBJECT_DIR);
  return dir;
}

auto Codegen::runtimeLibraryDir() -> const std::string& {
  static const std::string dir =
      directoryBesideCompiler("lesma-runtime", std::filesystem::path("lesma") / "runtime");
  return dir;
}

auto Codegen::cryptoRuntimeBuffer() -> std::unique_ptr<llvm::MemoryBuffer> {
  std::string_view const archive = EmbeddedRuntime::cryptoArchive();
  if (archive.empty()) {
    throw CodegenError({}, "This compiler was built without the crypto runtime, which programs "
                           "that import `crypto` need");
  }
  return llvm::MemoryBuffer::getMemBuffer(llvm::StringRef(archive.data(), archive.size()),
                                          "liblesma_crypto.a", false);
}

auto Codegen::objectsCallCryptoRuntime(
    const std::vector<std::unique_ptr<llvm::MemoryBuffer>>& objects) -> bool {
  bool calls = false;
  for (const auto& object : objects) {
    auto fileOrErr = llvm::object::ObjectFile::createObjectFile(object->getMemBufferRef());
    if (!fileOrErr) {
      llvm::consumeError(fileOrErr.takeError());
      continue;
    }
    forEachObjectSymbol(**fileOrErr, [&calls](llvm::StringRef name, bool undefined) -> void {
      calls = calls || (undefined && name.contains("lesma_crypto_"));
    });
    if (calls) {
      return true;
    }
  }
  return false;
}

auto Codegen::cryptoRuntimeArchiveSymbols() -> const ArchiveSymbols& {
  static const ArchiveSymbols symbols = []() -> ArchiveSymbols {
    ArchiveSymbols out;
    std::string_view const bytes = EmbeddedRuntime::cryptoArchive();
    if (bytes.empty()) {
      return out;
    }
    auto archive = llvm::object::Archive::create(llvm::MemoryBufferRef(
        llvm::StringRef(bytes.data(), bytes.size()), "liblesma_crypto.a"));
    if (!archive) {
      llvm::consumeError(archive.takeError());
      return out;
    }
    llvm::Error err = llvm::Error::success();
    for (const llvm::object::Archive::Child& child : (*archive)->children(err)) {
      auto binary = child.getAsBinary();
      if (!binary) {
        llvm::consumeError(binary.takeError());
        continue;
      }
      if (const auto* object = llvm::dyn_cast<llvm::object::ObjectFile>(binary->get())) {
        forEachObjectSymbol(*object, [&out](llvm::StringRef name, bool undefined) -> void {
          if (undefined) {
            out.undefined.insert(name.str());
          } else {
            out.defined.insert(name);
          }
        });
      }
    }
    llvm::consumeError(std::move(err));
    // A member's call into another member is not the C library's.
    std::erase_if(out.undefined,
                  [&out](const std::string& name) -> bool { return out.defined.contains(name); });
    return out;
  }();
  return symbols;
}

auto Codegen::hash128Hex(llvm::StringRef data) -> std::string {
  llvm::XXH128_hash_t const hash = llvm::xxh3_128bits(llvm::arrayRefFromStringRef(data));
  return fmt::format("{:016x}{:016x}", hash.high64, hash.low64);
}

auto Codegen::usesStdlibObjects(bool emitDebug, bool emitArcDebug) -> bool {
  return !emitDebug && !emitArcDebug && !prebuiltStdlibObjectDir().empty();
}

auto Codegen::objectCacheKey(llvm::ArrayRef<char> bitcode, BuildProfile profile) const
    -> std::string {
  const auto& [cpu, features] = hostTargetCpuAndFeatures();
  std::string const config =
      fmt::format("lesma-objects-v2|{}|{}|{}|{}|{}|arc{}{}", compilerBuildIdentity(),
                  targetMachine->getTargetTriple().str(), cpu, features, buildProfileName(profile),
                  emitArcDebug ? 1 : 0, emitArcTrace ? 1 : 0);
  return hash128Hex(config) + hash128Hex(llvm::StringRef(bitcode.data(), bitcode.size()));
}

auto Codegen::stdlibObjectPath(
    const std::string& canonicalPath, const std::string& alias,
    const std::unordered_map<std::string, std::shared_ptr<ImportedModuleAnalysis>>& imports) const
    -> std::optional<std::string> {
  if (programState->stdlibObjectDir.empty() || !Stdlib::contains(canonicalPath)) {
    return std::nullopt;
  }
  // The sources the module is built from: its own, the prelude's and those of the modules it
  // imports, directly or not (stdlib modules only import stdlib modules). By file name, so the
  // built-in copy and an identical copy on disk name the same objects.
  std::map<std::string, uint64_t> sources;
  auto addSource = [&sources](const std::string& path) -> bool {
    return sources.emplace(llvm::sys::path::filename(path).str(), Stdlib::sourceHash(path)).second;
  };
  addSource(canonicalPath);
  addSource(Stdlib::preludePath());
  std::vector<const std::unordered_map<std::string, std::shared_ptr<ImportedModuleAnalysis>>*>
      pending{&imports};
  while (!pending.empty()) {
    const auto* modules = pending.back();
    pending.pop_back();
    for (const auto& [path, nested] : *modules) {
      if (addSource(path) && nested != nullptr) {
        pending.push_back(&nested->importedModules);
      }
    }
  }
  std::string sourceIdentity;
  for (const auto& [name, hash] : sources) {
    sourceIdentity += fmt::format("{}:{:016x};", name, hash);
  }
  // A module's objects depend on the stdlib's sources (the module and those it imports), its
  // path (module symbols are named after it; portable, so the stdlib's location does not
  // matter), the alias it is imported under (a prefix of its mangled names), the compiler build,
  // the target and the build profile. They are built for the target's baseline CPU, and the
  // target's OS version is left out: objects built on one macOS release serve the others.
  const llvm::Triple& triple = targetMachine->getTargetTriple();
  std::string const config =
      fmt::format("lesma-stdlib-objects-v4|{}|{}|{}|{}|{}-{}-{}-{}|{}", compilerBuildIdentity(),
                  sourceIdentity, Stdlib::portablePath(canonicalPath), alias, triple.getArchName(),
                  triple.getVendorName(), llvm::Triple::getOSTypeName(triple.getOS()),
                  triple.getEnvironmentName(), buildProfileName(programState->programProfile));
  return fmt::format("{}/{}.objs", programState->stdlibObjectDir, hash128Hex(config));
}

auto Codegen::stdlibIrPath(const std::string& objectPath) -> std::string {
  llvm::StringRef base(objectPath);
  base.consume_back(".objs");
  return base.str() + ".bc";
}

auto Codegen::readStdlibIr(const std::string& objectPath) -> std::unique_ptr<llvm::Module> {
  auto fileOrErr = llvm::MemoryBuffer::getFile(stdlibIrPath(objectPath), /*IsText=*/false,
                                               /*RequiresNullTerminator=*/false);
  if (!fileOrErr) {
    return nullptr;
  }
  return theContext->withContextDo(
      [&fileOrErr](llvm::LLVMContext* ctx) -> std::unique_ptr<llvm::Module> {
        auto modOrErr = llvm::getOwningLazyBitcodeModule(std::move(*fileOrErr), *ctx);
        if (!modOrErr) {
          llvm::consumeError(modOrErr.takeError());
          return nullptr;
        }
        return std::move(*modOrErr);
      });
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

auto Codegen::writeCachedObjects(const std::string& path,
                                 const std::vector<std::unique_ptr<llvm::MemoryBuffer>>& objects)
    -> bool {
  // Best effort: a cache that cannot be written only costs the next run a recompile.
  std::string const dir = llvm::sys::path::parent_path(path).str();
  if (llvm::sys::fs::create_directories(dir)) {
    return false;
  }
  int fd = -1;
  llvm::SmallString<256> tempPath;
  if (llvm::sys::fs::createUniqueFile(dir + "/tmp-%%%%%%%%%%%%", fd, tempPath)) {
    return false;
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
      return false;
    }
  }
  // Atomic publish: concurrent runs either see the whole entry or none of it.
  if (llvm::sys::fs::rename(tempPath, path)) {
    std::ignore = llvm::sys::fs::remove(tempPath);
    return false;
  }
  return true;
}

auto Codegen::pruneObjectCache(const std::string& dir) -> void {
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

auto Codegen::planCodegenPartitions(llvm::Module& mod, const std::string& moduleTag)
    -> CodegenPartitionPlan {
  CodegenPartitionPlan plan;
  std::vector<std::pair<size_t, llvm::Function*>> functions;
  size_t instructionCount = 0;
  for (llvm::Function& fn : mod) {
    if (!fn.isDeclaration() && !fn.hasAvailableExternallyLinkage()) {
      functions.emplace_back(fn.getInstructionCount(), &fn);
      instructionCount += functions.back().first;
    }
  }
  // Below this, a thread's setup (its own context, target machine and read of the module) costs
  // more than the code it compiles: measured flat from 800 to 1600, slower on either side.
  constexpr size_t INSTRUCTIONS_PER_PARTITION = 800;
  unsigned const threads = llvm::hardware_concurrency().compute_thread_count();
  unsigned const partitions = static_cast<unsigned>(
      std::clamp<size_t>(instructionCount / INSTRUCTIONS_PER_PARTITION, 1U, threads));
  // Members of a comdat must stay together and an alias needs its aliasee beside it: Lesma emits
  // neither, so a module that has them is simply not split.
  if (partitions <= 1U || !mod.alias_empty() || !mod.ifunc_empty() ||
      !mod.getComdatSymbolTable().empty()) {
    return plan;
  }
  // Partitions reference each other's local symbols, so those become hidden externals. Every
  // module of the program is split on its own: the names get a module-unique prefix, or two
  // modules' objects would define the same ones (a helper both have privately). (\p moduleTag,
  // not the module's identifier: modules read back from bitcode all have the same one.)
  llvm::XXH128_hash_t const tagHash =
      llvm::xxh3_128bits(reinterpret_cast<const uint8_t*>(moduleTag.data()), moduleTag.size());
  std::string const prefix = fmt::format("__lesma_m{:016x}.", tagHash.low64);
  for (llvm::GlobalObject& gv : mod.global_objects()) {
    if (!gv.hasLocalLinkage() || isSharedCodegenConstant(gv)) {
      continue;
    }
    gv.setName(prefix + (gv.hasName() ? gv.getName().str() : "unnamed"));
    gv.setLinkage(llvm::GlobalValue::ExternalLinkage);
    gv.setVisibility(llvm::GlobalValue::HiddenVisibility);
  }

  // Largest function first, each to the partition with the least code so far: a few huge
  // functions (a program's top level is one) do not end up sharing a thread. Equal sizes go by
  // name (unique in the module), so the plan does not depend on the sort. Not stable_sort:
  // libstdc++ 12's (Debian bookworm, the Linux builds) uses the deprecated get_temporary_buffer.
  std::ranges::sort(functions, [](const auto& a, const auto& b) -> bool {
    return a.first != b.first ? a.first > b.first : a.second->getName() < b.second->getName();
  });
  std::vector<size_t> load(partitions, 0);
  for (const auto& [size, fn] : functions) {
    auto lightest = static_cast<unsigned>(std::ranges::min_element(load) - load.begin());
    load[lightest] += size;
    plan.owners[fn->getName()] = lightest;
  }
  plan.count = partitions;
  return plan;
}

auto Codegen::isSharedCodegenConstant(const llvm::GlobalObject& gv) -> bool {
  // String literals and the like: nothing depends on their address, so every partition that
  // uses one keeps a private copy instead of reaching another object's through a symbol.
  const auto* var = llvm::dyn_cast<llvm::GlobalVariable>(&gv);
  return var != nullptr && var->hasLocalLinkage() && var->isConstant() &&
         var->hasGlobalUnnamedAddr() && var->hasInitializer();
}

auto Codegen::readCodegenPartition(llvm::ArrayRef<char> bitcode, llvm::LLVMContext& ctx,
                                   const CodegenPartitionPlan& plan, unsigned partition)
    -> std::unique_ptr<llvm::Module> {
  llvm::TimeTraceScope const scope("Read Partition");
  llvm::MemoryBufferRef const ref(llvm::StringRef(bitcode.data(), bitcode.size()),
                                  "lesma-partition");
  auto modOrErr = llvm::getLazyBitcodeModule(ref, ctx);
  if (!modOrErr) {
    throw CodegenError({}, std::string("Could not read module bitcode: ") +
                               llvm::toString(modOrErr.takeError()));
  }
  std::unique_ptr<llvm::Module> mod = std::move(*modOrErr);
  // Functions of other partitions (and available_externally ones, which were only there to be
  // inlined) become declarations before their bodies are read.
  for (llvm::Function& fn : *mod) {
    if (fn.isDeclaration()) {
      continue;
    }
    if (auto owner = plan.owners.find(fn.getName());
        owner == plan.owners.end() || owner->second != partition) {
      fn.deleteBody();
    }
  }
  if (llvm::Error err = mod->materializeAll()) {
    throw CodegenError({}, std::string("Could not read module bitcode: ") +
                               llvm::toString(std::move(err)));
  }
  // Variables live in the first partition; shared constants wherever they are used.
  for (llvm::GlobalVariable& var : llvm::make_early_inc_range(mod->globals())) {
    if (var.isDeclaration()) {
      continue;
    }
    if (isSharedCodegenConstant(var)) {
      var.removeDeadConstantUsers();
      continue;
    }
    if (partition == 0U) {
      continue;
    }
    if (var.hasAppendingLinkage()) {
      var.eraseFromParent(); // llvm.used and friends cannot be declarations
      continue;
    }
    var.setInitializer(nullptr);
    var.setLinkage(llvm::GlobalValue::ExternalLinkage);
  }
  // A shared constant may only be used by another one: drop the unused until none is left.
  for (bool erased = true; erased;) {
    erased = false;
    for (llvm::GlobalVariable& var : llvm::make_early_inc_range(mod->globals())) {
      if (isSharedCodegenConstant(var) && var.use_empty()) {
        var.eraseFromParent();
        erased = true;
      }
    }
  }
  return mod;
}

auto Codegen::runInParallel(size_t count, const char* threadName,
                            llvm::function_ref<void(size_t)> task) -> std::vector<std::string> {
  std::vector<std::string> errors(count);
  llvm::DefaultThreadPool pool(llvm::hardware_concurrency(count));
  bool const trace = llvm::timeTraceProfilerEnabled();
  for (size_t i = 0; i < count; ++i) {
    pool.async([&, i]() -> void {
      ThreadTimeTrace const threadTrace(trace, threadName);
      try {
        task(i);
      } catch (const LesmaError& err) {
        errors[i] = err.what();
      }
    });
  }
  pool.wait();
  return errors;
}

auto Codegen::codegenPartitions(llvm::ArrayRef<char> bitcode, const CodegenPartitionPlan& plan,
                                llvm::CodeGenOptLevel level)
    -> std::vector<std::unique_ptr<llvm::MemoryBuffer>> {
  std::vector<std::unique_ptr<llvm::MemoryBuffer>> objects(plan.count);
  std::vector<std::string> const errors =
      runInParallel(plan.count, "lesma-codegen", [&](size_t i) -> void {
        // LLVMContext is not thread-safe: every worker reads the module into its own.
        llvm::LLVMContext ctx;
        auto part = readCodegenPartition(bitcode, ctx, plan, static_cast<unsigned>(i));
        auto tm = createHostTargetMachine(level);
        objects[i] = emitObjectBuffer(*part, *tm);
      });
  for (const std::string& err : errors) {
    if (!err.empty()) {
      throw CodegenError({}, std::string("Parallel code generation failed: ") + err);
    }
  }
  return objects;
}

auto Codegen::codegenModule(llvm::Module& mod, llvm::CodeGenOptLevel level, bool allowSplit,
                            const std::string& moduleTag, llvm::TargetMachine* reuseTm)
    -> std::vector<std::unique_ptr<llvm::MemoryBuffer>> {
  if (allowSplit) {
    if (CodegenPartitionPlan const plan = planCodegenPartitions(mod, moduleTag); plan.count > 1U) {
      llvm::SmallVector<char, 0> bitcode;
      {
        llvm::TimeTraceScope const scope("Write Bitcode");
        llvm::raw_svector_ostream out(bitcode);
        llvm::WriteBitcodeToFile(mod, out);
      }
      return codegenPartitions(bitcode, plan, level);
    }
  }
  std::unique_ptr<llvm::TargetMachine> ownTm;
  if (reuseTm != nullptr) {
    reuseTm->setOptLevel(level);
  } else {
    ownTm = createHostTargetMachine(level);
  }
  std::vector<std::unique_ptr<llvm::MemoryBuffer>> objects;
  objects.push_back(emitObjectBuffer(mod, reuseTm != nullptr ? *reuseTm : *ownTm));
  return objects;
}

auto Codegen::optimizeAndCodegenBitcode(llvm::ArrayRef<char> bitcode, BuildProfile profile,
                                        llvm::CodeGenOptLevel level, const std::string& moduleTag,
                                        bool allowSplit)
    -> std::vector<std::unique_ptr<llvm::MemoryBuffer>> {
  llvm::LLVMContext ctx;
  llvm::MemoryBufferRef const ref(llvm::StringRef(bitcode.data(), bitcode.size()), "lesma-module");
  auto modOrErr = llvm::parseBitcodeFile(ref, ctx);
  if (!modOrErr) {
    throw CodegenError({}, std::string("Could not read module bitcode: ") +
                               llvm::toString(modOrErr.takeError()));
  }
  auto tm = createHostTargetMachine(level);
  runOptimizationPipeline(**modOrErr, *tm, profile);
  return codegenModule(**modOrErr, level, allowSplit, moduleTag);
}

auto Codegen::buildObjects(BuildProfile profile, bool dumpIr)
    -> std::vector<std::unique_ptr<llvm::MemoryBuffer>> {
  auto timed = [this](const char* phase, auto&& fn) -> decltype(auto) {
    if (performanceTimer != nullptr) {
      return performanceTimer->measure(phase, fn);
    }
    llvm::TimeTraceScope const scope(phase);
    return fn();
  };
  llvm::CodeGenOptLevel const level = codegenOptLevelFor(profile, emitArcDebug);

  // One object set per module: the program, then each import (stdlib included). Imports do not
  // depend on the program, so their objects come from the cache for every program after the
  // first; only the program module is optimized and code-generated again.
  struct ModuleJob {
    llvm::Module* mod = nullptr;
    std::string label;
    bool validIr = true;
    llvm::SmallVector<char, 0> bitcode{};
    std::string cachePath{};
    /// `lesma build-stdlib-objects`, release: write the optimized IR here too.
    std::string optimizedIrPath{};
    std::vector<std::unique_ptr<llvm::MemoryBuffer>> objects{};
    bool fromCache = false;
    /// Debug builds: how \c bitcode is code-generated as several objects (nothing changes the
    /// module after it is hashed, so the bitcode written for the cache key is the workers' too).
    CodegenPartitionPlan plan{};
    /** Code-generate on several threads. Not the stdlib's shipped objects: they are built once,
     *  and every object a program links costs the JIT a link of its own. */
    bool split = true;
  };
  std::deque<ModuleJob> jobs; // never relocates (ModuleJob is not cheaply movable)
  jobs.push_back(ModuleJob{.mod = theModule.get(), .label = "program"});
  for (auto& imported : linkedImports) {
    jobs.push_back(ModuleJob{.mod = imported.get(), .label = imported->getModuleIdentifier()});
  }

  // -d ir prints the optimized IR: compile in place and skip the cache.
  if (dumpIr) {
    std::vector<std::unique_ptr<llvm::MemoryBuffer>> objects;
    for (ModuleJob& job : jobs) {
      runOptimizationPipeline(*job.mod, *targetMachine, profile);
      lesma::print(LogType::DEBUG, "LLVM IR (after optimization) of {}:\n", job.label);
      std::fflush(stdout);
      job.mod->print(llvm::outs(), nullptr);
      llvm::outs().flush();
      for (auto& obj :
           codegenModule(*job.mod, level, /*allowSplit=*/false, job.label, targetMachine.get())) {
        objects.push_back(std::move(obj));
      }
    }
    return objects;
  }

  std::optional<std::string> const cacheDir = objectCacheDir();
  // The cache key is a hash of each module's bitcode. Modules compiled on worker threads also
  // travel as bitcode (LLVMContext is not thread-safe); invalid IR does not survive that round
  // trip: debug builds reject it as the compiler bug it is, release builds compile it in place.
  auto writeBitcode = [](ModuleJob& job) -> void {
    if (job.bitcode.empty()) {
      llvm::raw_svector_ostream out(job.bitcode);
      llvm::WriteBitcodeToFile(*job.mod, out);
    }
  };
  timed("Hashing", [&]() -> void {
    for (ModuleJob& job : jobs) {
      job.validIr = !llvm::verifyModule(*job.mod, nullptr);
#ifdef LESMA_VERIFY_IR
      if (!job.validIr) {
        std::string err;
        llvm::raw_string_ostream os(err);
        llvm::verifyModule(*job.mod, &os);
        throw CodegenError({}, std::string("Invalid LLVM IR (") + job.label + "):\n" + err);
      }
#endif
      if (auto stdlib = programState->stdlibObjects.find(job.mod);
          stdlib != programState->stdlibObjects.end()) {
        // Named after the stdlib's sources, not its IR (which, when prebuilt, is declarations
        // only); written when missing only by `lesma build-stdlib-objects`.
        job.cachePath = stdlib->second.path;
        job.split = false;
        job.objects = std::move(stdlib->second.objects);
        job.fromCache = !job.objects.empty();
        if (!job.fromCache && profile == BuildProfile::Release) {
          job.optimizedIrPath = stdlibIrPath(job.cachePath);
        }
        continue;
      }
      // The debug pipeline adds functions to a module with coroutines after it is planned.
      if (profile == BuildProfile::Debug && job.validIr && !moduleHasCoroutines(*job.mod)) {
        job.plan = planCodegenPartitions(*job.mod, job.label);
      }
      if (cacheDir.has_value()) {
        writeBitcode(job);
        job.cachePath = *cacheDir + "/llvmcache-" + objectCacheKey(job.bitcode, profile);
      }
    }
  });
  timed("Object Cache", [&]() -> void {
    for (ModuleJob& job : jobs) {
      if (!job.cachePath.empty() && !job.fromCache) {
        if (auto cached = readCachedObjects(job.cachePath)) {
          job.objects = std::move(*cached);
          job.fromCache = true;
        }
      }
    }
  });

  timed("Optimizing + Code Generation", [&]() -> void {
    std::vector<ModuleJob*> misses;
    for (ModuleJob& job : jobs) {
      if (job.objects.empty()) {
        misses.push_back(&job);
      }
    }
    // One module to build (the usual case: the program, its imports cached or linked in):
    // compile it in place, no bitcode round trip; its codegen still splits across threads.
    auto compileInPlace = [&](ModuleJob& job) -> void {
      timed("Optimizing",
            [&]() -> void { runOptimizationPipeline(*job.mod, *targetMachine, profile); });
      if (!job.optimizedIrPath.empty()) {
        std::error_code ec;
        llvm::raw_fd_ostream out(job.optimizedIrPath, ec);
        if (ec) {
          throw CodegenError({}, "Cannot write {}: {}", job.optimizedIrPath, ec.message());
        }
        llvm::WriteBitcodeToFile(*job.mod, out);
      }
      job.objects =
          timed("Code Generation", [&]() -> std::vector<std::unique_ptr<llvm::MemoryBuffer>> {
            if (job.plan.count > 1U) {
              writeBitcode(job);
              return codegenPartitions(job.bitcode, job.plan, level);
            }
            return codegenModule(*job.mod, level,
                                 /*allowSplit=*/job.validIr && job.split &&
                                     profile != BuildProfile::Debug,
                                 job.label, targetMachine.get());
          });
    };
    std::vector<ModuleJob*> parallel;
    for (ModuleJob* job : misses) {
      if (misses.size() == 1U || !job->validIr || !job->optimizedIrPath.empty()) {
        compileInPlace(*job);
      } else {
        writeBitcode(*job);
        parallel.push_back(job);
      }
    }
    std::vector<std::string> const errors =
        runInParallel(parallel.size(), "lesma-module", [&](size_t i) -> void {
          ModuleJob* job = parallel[i];
          llvm::TimeTraceScope const scope("Module", job->label);
          job->objects =
              job->plan.count > 1U
                  ? codegenPartitions(job->bitcode, job->plan, level)
                  : optimizeAndCodegenBitcode(job->bitcode, profile, level, job->label,
                                              job->split && profile != BuildProfile::Debug);
        });
    for (size_t i = 0; i < parallel.size(); ++i) {
      if (!errors[i].empty()) {
        throw CodegenError({}, std::string("Code generation failed for ") + parallel[i]->label +
                                   ": " + errors[i]);
      }
    }
  });

  std::vector<std::unique_ptr<llvm::MemoryBuffer>> objects;
  bool wrote = false;
  for (ModuleJob& job : jobs) {
    if (!job.cachePath.empty() && !job.fromCache && !job.objects.empty()) {
      wrote = writeCachedObjects(job.cachePath, job.objects) || wrote;
    }
    for (auto& obj : job.objects) {
      objects.push_back(std::move(obj));
    }
  }
  if (wrote && cacheDir.has_value()) {
    pruneObjectCache(*cacheDir);
  }
  return objects;
}
