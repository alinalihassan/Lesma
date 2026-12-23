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
#include <llvm/Analysis/CGSCCPassManager.h>
#include <llvm/Analysis/LoopAnalysisManager.h>
#include <llvm/Bitcode/BitcodeReader.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/PassManager.h>
#include <llvm/IR/PassTimingInfo.h>
#include <llvm/IR/Verifier.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Passes/OptimizationLevel.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Passes/StandardInstrumentations.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/SmallVectorMemoryBuffer.h>
#include <llvm/Support/TargetSelect.h>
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
#include <llvm/Transforms/IPO/GlobalDCE.h>
#include <llvm/Transforms/InstCombine/InstCombine.h>
#include <llvm/Transforms/Scalar/ADCE.h>
#include <llvm/Transforms/Scalar/DeadStoreElimination.h>
#include <llvm/Transforms/Scalar/GVN.h>
#include <llvm/Transforms/Scalar/IndVarSimplify.h>
#include <llvm/Transforms/Scalar/LoopDeletion.h>
#include <llvm/Transforms/Scalar/LoopPassManager.h>
#include <llvm/Transforms/Scalar/LoopUnrollPass.h>
#include <llvm/Transforms/Scalar/SROA.h>
#include <llvm/Transforms/Scalar/SimplifyCFG.h>
#include <llvm/Transforms/Utils/LCSSA.h>
#include <llvm/Transforms/Utils/LoopSimplify.h>

#include "liblesma/Backend/BackendSupport.h"
#include "liblesma/Backend/CodegenError.h"
#include "liblesma/Backend/LesmaArcOptPass.h"
#include "liblesma/Backend/LesmaLoopBoundsPass.h"
#include "liblesma/Common/LesmaVersion.h"
#include "liblesma/Common/Stdlib.h"
#include "liblesma/Common/Utils.h"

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

namespace lesma::backend {
namespace {
#ifdef __EMSCRIPTEN__
TargetPlatform gTargetPlatform = TargetPlatform::Wasm;
#else
TargetPlatform gTargetPlatform = TargetPlatform::Host;
#endif
bool gBaselineTargetCpu = false;

auto executableBuildId() -> std::string {
#ifdef __APPLE__
  const auto* header = reinterpret_cast<const mach_header_64*>( // NOLINT(*-reinterpret-cast)
      _dyld_get_image_header(0));
  if (header == nullptr || header->magic != MH_MAGIC_64) {
    return {};
  }
  const auto* cmd = reinterpret_cast<const char*>(header + 1); // NOLINT
  for (uint32_t i = 0; i < header->ncmds; ++i) {
    const auto* lc = reinterpret_cast<const load_command*>(cmd); // NOLINT
    if (lc->cmd == LC_UUID) {
      const auto* uuid = reinterpret_cast<const uuid_command*>(lc); // NOLINT
      return llvm::toHex(llvm::ArrayRef<uint8_t>(uuid->uuid), /*LowerCase=*/true);
    }
    cmd += lc->cmdsize; // NOLINT
  }
  return {};
#elifdef __linux__
  std::string id;
  dl_iterate_phdr(
      [](dl_phdr_info* info, size_t /*size*/, void* data) -> int {
        auto& out = *static_cast<std::string*>(data);
        for (ElfW(Half) i = 0; i < info->dlpi_phnum; ++i) {
          const auto& phdr = info->dlpi_phdr[i]; // NOLINT
          if (phdr.p_type != PT_NOTE) {
            continue;
          }
          const auto* p = reinterpret_cast<const char*>(info->dlpi_addr + phdr.p_vaddr); // NOLINT
          const char* end = p + phdr.p_memsz;                                            // NOLINT
          while (p + sizeof(ElfW(Nhdr)) <= end) {                                        // NOLINT
            const auto* note = reinterpret_cast<const ElfW(Nhdr)*>(p);                   // NOLINT
            const char* name = p + sizeof(ElfW(Nhdr));                                   // NOLINT
            const char* desc = name + ((note->n_namesz + 3U) & ~3U);                     // NOLINT
            if (note->n_type == NT_GNU_BUILD_ID && note->n_namesz == 4U &&
                std::memcmp(name, "GNU", 4) == 0) {
              out = llvm::toHex(llvm::StringRef(desc, note->n_descsz), /*LowerCase=*/true);
              return 1;
            }
            p = desc + ((note->n_descsz + 3U) & ~3U); // NOLINT
          }
        }
        return 1;
      },
      &id);
  return id;
#else
  return {};
#endif
}

auto directoryBesideCompiler(const std::filesystem::path& besideExecutable,
                             const std::filesystem::path& installed) -> std::string {
#ifdef __EMSCRIPTEN__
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

auto hostTargetCpuAndFeatures() -> const std::pair<std::string, std::string>& {
  static const std::pair<std::string, std::string> cpuAndFeatures = []() {
    if (targetIsWasm()) {
      return std::pair<std::string, std::string>{"generic", ""};
    }
    if (gBaselineTargetCpu) {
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
} // namespace

auto useTargetPlatform(TargetPlatform platform) -> void { gTargetPlatform = platform; }
auto targetIsWasm() -> bool { return gTargetPlatform == TargetPlatform::Wasm; }
auto targetPlatformNamed(std::string_view name) -> std::optional<TargetPlatform> {
  return name == "wasm" ? std::optional(TargetPlatform::Wasm) : std::nullopt;
}
auto supportsWasmTarget() -> bool {
#ifdef LESMA_WASM_TARGET
  return true;
#else
  return false;
#endif
}
auto useBaselineTargetCpu() -> void { gBaselineTargetCpu = true; }

auto initializeLlvmTargets() -> void {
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

auto macosDeploymentTarget() -> const std::string& {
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

auto targetTriple() -> const llvm::Triple& {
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

auto createHostTargetMachine(llvm::CodeGenOptLevel level)
    -> std::unique_ptr<llvm::TargetMachine> {
  const llvm::Triple& triple = targetTriple();
  std::string error;
  const llvm::Target* target = llvm::TargetRegistry::lookupTarget(triple, error);
  if (target == nullptr) {
    throw CodegenError({}, "Target not available:\n{}", error);
  }
  const auto& [cpu, features] = hostTargetCpuAndFeatures();
  llvm::TargetOptions opt;
  opt.AllowFPOpFusion = llvm::FPOpFusion::Standard;
  if (!triple.isOSDarwin()) {
    opt.FunctionSections = true;
    opt.DataSections = true;
  }
  std::optional<llvm::Reloc::Model> const relocation =
      triple.isOSBinFormatELF() ? std::optional(llvm::Reloc::PIC_) : std::nullopt;
  return std::unique_ptr<llvm::TargetMachine>(target->createTargetMachine(
      triple, cpu, features, opt, relocation, std::nullopt, level));
}

auto compilerBuildIdentity() -> const std::string& {
  static const std::string identity = []() {
    std::string id = fmt::format("{}|{}|", LESMA_VERSION, LLVM_VERSION_STRING);
#ifdef __EMSCRIPTEN__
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

auto prebuiltStdlibObjectDir() -> const std::string& {
  static const std::string dir = directoryBesideCompiler(
      STDLIB_OBJECT_DIR, std::filesystem::path("lesma") / STDLIB_OBJECT_DIR);
  return dir;
}

auto runtimeLibraryDir() -> const std::string& {
  static const std::string dir =
      directoryBesideCompiler("lesma-runtime", std::filesystem::path("lesma") / "runtime");
  return dir;
}

auto objectCacheDir() -> std::optional<std::string> {
  if (const char* off = std::getenv("LESMA_NO_CACHE"); off != nullptr && *off != '\0') {
    return std::nullopt;
  }
  if (const char* dir = std::getenv("LESMA_CACHE_DIR"); dir != nullptr && *dir != '\0') {
    return std::string(dir);
  }
  return (std::filesystem::path(getHomeDir()) / ".lesma" / "cache").string();
}

auto stdlibIrPath(const std::string& objectPath) -> std::string {
  llvm::StringRef base(objectPath);
  base.consume_back(".objs");
  return base.str() + ".bc";
}

auto usesStdlibObjects(bool emitDebug, bool emitArcDebug) -> bool {
  return !emitDebug && !emitArcDebug && !prebuiltStdlibObjectDir().empty();
}

auto hash128Hex(llvm::StringRef data) -> std::string {
  llvm::XXH128_hash_t const hash = llvm::xxh3_128bits(llvm::arrayRefFromStringRef(data));
  return fmt::format("{:016x}{:016x}", hash.high64, hash.low64);
}

auto emitObjectBuffer(llvm::Module& mod, llvm::TargetMachine& tm)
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

} // namespace lesma::backend

namespace {

auto isSharedCodegenConstant(const llvm::GlobalObject& gv) -> bool {
  const auto* var = llvm::dyn_cast<llvm::GlobalVariable>(&gv);
  return var != nullptr && var->hasLocalLinkage() && var->isConstant() &&
         var->hasGlobalUnnamedAddr() && var->hasInitializer();
}

struct CodegenPartitionPlan {
  unsigned count = 1;
  llvm::StringMap<unsigned> owners;
};

auto planCodegenPartitions(llvm::Module& mod, const std::string& moduleTag) -> CodegenPartitionPlan {
  CodegenPartitionPlan plan;
  std::vector<std::pair<size_t, llvm::Function*>> functions;
  size_t instructionCount = 0;
  for (llvm::Function& fn : mod) {
    if (!fn.isDeclaration() && !fn.hasAvailableExternallyLinkage()) {
      functions.emplace_back(fn.getInstructionCount(), &fn);
      instructionCount += functions.back().first;
    }
  }
  constexpr size_t INSTRUCTIONS_PER_PARTITION = 800;
  unsigned const threads = llvm::hardware_concurrency().compute_thread_count();
  unsigned const partitions = static_cast<unsigned>(
      std::clamp<size_t>(instructionCount / INSTRUCTIONS_PER_PARTITION, 1U, threads));
  if (partitions <= 1U || !mod.alias_empty() || !mod.ifunc_empty() ||
      !mod.getComdatSymbolTable().empty()) {
    return plan;
  }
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

auto readCodegenPartition(llvm::ArrayRef<char> bitcode, llvm::LLVMContext& ctx,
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
      var.eraseFromParent();
      continue;
    }
    var.setInitializer(nullptr);
    var.setLinkage(llvm::GlobalValue::ExternalLinkage);
  }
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

auto runInParallel(size_t count, const char* threadName, llvm::function_ref<void(size_t)> task)
    -> std::vector<std::string> {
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

auto codegenPartitions(llvm::ArrayRef<char> bitcode, const CodegenPartitionPlan& plan,
                       llvm::CodeGenOptLevel level)
    -> std::vector<std::unique_ptr<llvm::MemoryBuffer>> {
  std::vector<std::unique_ptr<llvm::MemoryBuffer>> objects(plan.count);
  std::vector<std::string> const errors =
      runInParallel(plan.count, "lesma-codegen", [&](size_t i) -> void {
        llvm::LLVMContext ctx;
        auto part = readCodegenPartition(bitcode, ctx, plan, static_cast<unsigned>(i));
        auto tm = backend::createHostTargetMachine(level);
        objects[i] = backend::emitObjectBuffer(*part, *tm);
      });
  for (const std::string& err : errors) {
    if (!err.empty()) {
      throw CodegenError({}, std::string("Parallel code generation failed: ") + err);
    }
  }
  return objects;
}

auto codegenModule(llvm::Module& mod, llvm::CodeGenOptLevel level, bool allowSplit,
                   const std::string& moduleTag, llvm::TargetMachine* reuseTm = nullptr)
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
    ownTm = backend::createHostTargetMachine(level);
  }
  std::vector<std::unique_ptr<llvm::MemoryBuffer>> objects;
  objects.push_back(backend::emitObjectBuffer(mod, reuseTm != nullptr ? *reuseTm : *ownTm));
  return objects;
}

} // namespace

auto backend::emitObjectBuffers(llvm::Module& mod, llvm::TargetMachine& tm,
                                llvm::CodeGenOptLevel level, bool allowSplit,
                                const std::string& moduleTag)
    -> std::vector<std::unique_ptr<llvm::MemoryBuffer>> {
  return codegenModule(mod, level, allowSplit, moduleTag, &tm);
}

auto backend::runOptimizationPipeline(llvm::Module& mod, llvm::TargetMachine& tm,
                                      BuildProfile profile) -> void {
  bool const debugCoroutines =
      profile == BuildProfile::Debug &&
      llvm::any_of(mod, [](const llvm::Function& fn) -> bool {
        return fn.isPresplitCoroutine() || fn.getName().starts_with("llvm.coro.");
      });
  if (profile == BuildProfile::Debug && !debugCoroutines) {
    return;
  }
  llvm::LoopAnalysisManager lam;
  llvm::FunctionAnalysisManager fam;
  llvm::CGSCCAnalysisManager cgam;
  llvm::ModuleAnalysisManager mam;
  std::optional<llvm::PassInstrumentationCallbacks> pic;
  std::optional<llvm::StandardInstrumentations> instrumentation;
  if (llvm::TimePassesIsEnabled || llvm::timeTraceProfilerEnabled()) {
    pic.emplace();
    instrumentation.emplace(mod.getContext(), /*DebugLogging=*/false);
    instrumentation->registerCallbacks(*pic, &mam);
  }
  llvm::PipelineTuningOptions pto;
  constexpr int INLINE_THRESHOLD = 150;
  pto.InlinerThreshold = INLINE_THRESHOLD;
  llvm::PassBuilder pb(&tm, pto, std::nullopt, pic.has_value() ? &*pic : nullptr);
  pb.registerModuleAnalyses(mam);
  pb.registerCGSCCAnalyses(cgam);
  pb.registerFunctionAnalyses(fam);
  pb.registerLoopAnalyses(lam);
  pb.crossRegisterProxies(lam, fam, cgam, mam);
  if (!debugCoroutines && profile == BuildProfile::Release) {
    pb.registerLateLoopOptimizationsEPCallback(
        [](llvm::LoopPassManager& lpm, llvm::OptimizationLevel /*level*/) {
          lpm.addPass(LesmaLoopBoundsPass());
        });
    pb.registerVectorizerStartEPCallback(
        [](llvm::FunctionPassManager& fpm, llvm::OptimizationLevel /*level*/) {
          fpm.addPass(LesmaClearDeferredUnrollPass());
          fpm.addPass(LesmaSwitchToSelectPass());
        });
    LesmaArcCallOptPass arcCallPass;
    if (!arcCallPass.run(mod, mam).areAllPreserved()) {
      mam.invalidate(mod, llvm::PreservedAnalyses::none());
    }
  }
  llvm::ModulePassManager mpm = debugCoroutines
                                    ? pb.buildO0DefaultPipeline(llvm::OptimizationLevel::O0)
                                    : pb.buildPerModuleDefaultPipeline(llvm::OptimizationLevel::O3);
  mpm.run(mod, mam);

  if (!debugCoroutines && profile == BuildProfile::Release) {
    const llvm::DataLayout& dl = mod.getDataLayout();
    llvm::SmallVector<llvm::Function*, 8> modified;
    for (llvm::Function& fn : mod) {
      if (LesmaArcOptPass::runOnFunction(fn, dl)) {
        modified.push_back(&fn);
      }
    }
    if (!modified.empty()) {
      llvm::FunctionPassManager fpm;
      fpm.addPass(llvm::SimplifyCFGPass());
      fpm.addPass(llvm::SROAPass(llvm::SROAOptions::ModifyCFG));
      fpm.addPass(llvm::InstCombinePass());
      fpm.addPass(llvm::DSEPass());
      fpm.addPass(llvm::LoopSimplifyPass());
      fpm.addPass(llvm::LCSSAPass());
      fpm.addPass(llvm::LoopUnrollPass(
          llvm::LoopUnrollOptions(3).setPartial(true).setRuntime(true).setPeeling(true)));
      fpm.addPass(llvm::SimplifyCFGPass());
      fpm.addPass(llvm::InstCombinePass());
      fpm.addPass(llvm::SROAPass(llvm::SROAOptions::ModifyCFG));
      fpm.addPass(llvm::InstCombinePass());
      fpm.addPass(llvm::GVNPass());
      fpm.addPass(llvm::DSEPass());
      fpm.addPass(llvm::createFunctionToLoopPassAdaptor(llvm::IndVarSimplifyPass()));
      fpm.addPass(llvm::InstCombinePass());
      fpm.addPass(llvm::SimplifyCFGPass());
      fpm.addPass(llvm::DSEPass());
      fpm.addPass(llvm::createFunctionToLoopPassAdaptor(llvm::LoopDeletionPass()));
      fpm.addPass(llvm::ADCEPass());
      fpm.addPass(llvm::SimplifyCFGPass());
      for (llvm::Function* fn : modified) {
        fam.invalidate(*fn, llvm::PreservedAnalyses::none());
        fpm.run(*fn, fam);
      }
      mam.invalidate(mod, llvm::PreservedAnalyses::none());
      llvm::ModulePassManager postMpm;
      postMpm.addPass(llvm::GlobalDCEPass());
      postMpm.run(mod, mam);
    }
  }
}

