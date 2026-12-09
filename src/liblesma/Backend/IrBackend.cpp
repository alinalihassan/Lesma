#include "liblesma/Backend/IrBackend.h"

#include <cstdlib>
#include <functional>
#include <map>
#include <tuple>
#include <unordered_map>

#include <fmt/format.h>

#include <llvm/ADT/STLExtras.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/IR/DebugInfo.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/raw_ostream.h>

#include "liblesma/Backend/BackendSupport.h"
#include "liblesma/Backend/CodegenError.h"
#include "liblesma/Backend/LlvmEmitter.h"
#include "liblesma/Backend/MangleUtils.h"
#include "liblesma/Backend/ShippedIr.h"
#include "liblesma/Common/Stdlib.h"
#include "liblesma/Common/Utils.h"
#include "liblesma/IR/ArcLower.h"
#include "liblesma/IR/Effects.h"
#include "liblesma/IR/Lower.h"

namespace lesma::backend {

auto IrBackend::factsPath(const std::string& objectPath) -> std::string {
  return objectPath + ".fx";
}

auto IrBackend::readFacts(const std::vector<std::string>& objectPaths) -> ir::ShippedFacts {
  ir::ShippedFacts effects;
  for (const std::string& objectPath : objectPaths) {
    // Without the file nothing is known of the object's functions, which is always right.
    if (auto file = llvm::MemoryBuffer::getFile(factsPath(objectPath))) {
      effects.parse((*file)->getBuffer());
    }
  }
  return effects;
}

auto IrBackend::writeFacts(const std::string& objectPath, const ir::ShippedFacts& effects)
    -> void {
  if (!ObjectCache::writeFile(factsPath(objectPath), effects.str())) {
    throw CodegenError({}, "Cannot write {}", factsPath(objectPath));
  }
}

auto IrBackend::stdlibObjectPath(const std::string& dir, const std::string& modulePath,
                                 const AnalysisResult& analysis,
                                 const llvm::TargetMachine& machine, BuildProfile profile)
    -> std::string {
  std::map<std::string, std::uint64_t> sources;
  auto addSource = [&sources](const std::string& path) -> bool {
    return sources.emplace(llvm::sys::path::filename(path).str(), Stdlib::sourceHash(path)).second;
  };
  addSource(modulePath);
  addSource(Stdlib::preludePath());
  // Every module it imports, however deep: its object was compiled against their signatures.
  std::vector<const ImportedModuleAnalysis*> pending;
  if (analysis.programImports != nullptr) {
    if (auto found = analysis.programImports->find(modulePath);
        found != analysis.programImports->end() && found->second != nullptr) {
      pending.push_back(found->second.get());
    }
  }
  while (!pending.empty()) {
    const ImportedModuleAnalysis* const module = pending.back();
    pending.pop_back();
    for (const auto& [path, nested] : module->importedModules) {
      if (addSource(path) && nested != nullptr) {
        pending.push_back(nested.get());
      }
    }
  }
  std::string identity;
  for (const auto& [name, hash] : sources) {
    identity += fmt::format("{}:{:016x};", name, hash);
  }
  const llvm::Triple& triple = machine.getTargetTriple();
  std::string const config = fmt::format(
      "lesma-ir-stdlib-objects-v1|{}|{}|{}|{}-{}-{}-{}|{}", compilerBuildIdentity(), identity,
      Stdlib::portablePath(modulePath), triple.getArchName(), triple.getVendorName(),
      llvm::Triple::getOSTypeName(triple.getOS()), triple.getEnvironmentName(),
      profile == BuildProfile::Release ? "release" : "debug");
  return fmt::format("{}/{}.objs", dir, hash128Hex(config));
}

auto IrBackend::moduleObjectPath(const std::string& dir, const std::string& modulePath,
                                 const AnalysisResult& analysis,
                                 const llvm::TargetMachine& machine, BuildProfile profile)
    -> std::string {
  // By full path: a module's symbols are named after it (two `util.les` of two directories are
  // two modules), and so are those of the modules it imports, which its object calls.
  std::map<std::string, std::uint64_t> sources{{modulePath, Stdlib::sourceHash(modulePath)}};
  std::vector<const ImportedModuleAnalysis*> pending{analysis.programImports->at(modulePath).get()};
  while (!pending.empty()) {
    const ImportedModuleAnalysis* const module = pending.back();
    pending.pop_back();
    for (const auto& [path, nested] : module->importedModules) {
      if (sources.emplace(path, Stdlib::sourceHash(path)).second && nested != nullptr) {
        pending.push_back(nested.get());
      }
    }
  }
  std::string identity;
  for (const auto& [path, hash] : sources) {
    identity += fmt::format("{}:{:016x};", path, hash);
  }
  const llvm::Triple& triple = machine.getTargetTriple();
  std::string const config = fmt::format(
      "lesma-module-object-v1|{}|{}|{}|{}|{}-{}-{}-{}|{}", compilerBuildIdentity(), identity,
      modulePath, MangleUtils::getModuleSymbolPrefix(modulePath, analysis.packages.get()),
      triple.getArchName(), triple.getVendorName(), llvm::Triple::getOSTypeName(triple.getOS()),
      triple.getEnvironmentName(), profile == BuildProfile::Release ? "release" : "debug");
  return fmt::format("{}/modules/{}.objs", dir, hash128Hex(config));
}

auto IrBackend::ownModulesInOrder(const AnalysisResult& analysis)
    -> std::optional<std::vector<std::string>> {
  std::vector<std::string> order;
  std::unordered_map<std::string, bool> done; // false while its imports are being visited
  bool acyclic = true;
  auto visit = [&](auto&& self, const std::string& path) -> void {
    if (auto seen = done.find(path); seen != done.end()) {
      acyclic = acyclic && seen->second;
      return;
    }
    if (path == analysis.mainFilePath) {
      acyclic = false; // the program's own file, imported back: it is not an object of its own
      return;
    }
    done[path] = false;
    auto found = analysis.programImports->find(path);
    if (found != analysis.programImports->end() && found->second != nullptr) {
      for (const auto& [imported, nested] : found->second->importedModules) {
        if (!Stdlib::contains(imported)) {
          self(self, imported);
        }
      }
    }
    done[path] = true;
    order.push_back(path);
  };
  // In one order every run.
  for (const auto& [path, module] : std::map<std::string, std::shared_ptr<ImportedModuleAnalysis>>(
           analysis.programImports->begin(), analysis.programImports->end())) {
    if (module != nullptr && !Stdlib::contains(path)) {
      visit(visit, path);
    }
  }
  if (!acyclic) {
    return std::nullopt;
  }
  return order;
}

auto IrBackend::addOwnModuleObjects(const AnalysisResult& analysis,
                                    const llvm::TargetMachine& machine, BuildProfile profile,
                                    std::map<std::string, ShippedModule>& objects) -> void {
  auto const cacheDir = objectCacheDir();
  if (!cacheDir.has_value()) {
    return;
  }
  auto const order = ownModulesInOrder(analysis);
  if (!order.has_value()) {
    return; // modules that import each other: one object, as without the cache
  }
  for (const std::string& modulePath : *order) {
    std::string objectPath = moduleObjectPath(*cacheDir, modulePath, analysis, machine, profile);
    auto cached = ObjectCache::read(objectPath);
    if (!cached) {
      // Its imports are objects already: everything before it in the order.
      std::vector<std::string> dependencies;
      for (const auto& [path, built] : objects) {
        dependencies.push_back(built.path);
      }
      cached = buildModuleObject(
          analysis, modulePath, dependencies,
          [&objects](const std::string& path) { return objects.contains(path); }, objectPath,
          profile);
    }
    objects.emplace(modulePath,
                    ShippedModule{.path = std::move(objectPath), .objects = std::move(*cached)});
  }
}

auto IrBackend::shippedObjects(const AnalysisResult& analysis, const llvm::TargetMachine& machine,
                               const IrCompileOptions& options)
    -> std::optional<std::map<std::string, ShippedModule>> {
  // `-g` and `--arc-debug` need the stdlib compiled their way, `-d ir` shows all of it.
  if (options.dumpIr || analysis.programImports == nullptr ||
      !usesStdlibObjects(options.emitDebugInfo, options.emitArcDebug || options.emitArcTrace)) {
    return std::nullopt;
  }
  std::map<std::string, ShippedModule> shipped; // in one order every run
  bool bodiesSkipped = false;
  bool complete = true;
  for (const auto& [path, module] : *analysis.programImports) {
    if (module == nullptr) {
      continue;
    }
    bodiesSkipped = bodiesSkipped || module->functionBodiesSkipped;
    if (!Stdlib::contains(path)) {
      continue;
    }
    std::string objectPath =
        stdlibObjectPath(prebuiltStdlibObjectDir(), path, analysis, machine, options.buildProfile);
    auto objects = ObjectCache::read(objectPath);
    if (!objects) {
      complete = false;
      continue;
    }
    shipped.emplace(path, ShippedModule{.path = std::move(objectPath),
                                        .objects = std::move(*objects)});
  }
  if (complete) {
    return shipped;
  }
  if (bodiesSkipped) {
    // The stdlib was analyzed for its shipped objects, which are not there for these sources:
    // the program is analyzed again with every body.
    throw StdlibFunctionBodiesNeeded();
  }
  return std::nullopt;
}

auto IrBackend::importShippedDefinitions(llvm::Module& module,
                                         const std::vector<std::string>& shippedPaths) -> void {
  for (llvm::Function& fn : llvm::make_early_inc_range(module)) {
    if (fn.isDeclaration() && fn.use_empty()) {
      fn.eraseFromParent();
    }
  }
  bool const needsShippedIr = llvm::any_of(module, [](const llvm::Function& fn) {
    if (fn.isIntrinsic()) {
      return false;
    }
    if (fn.isDeclaration()) {
      return !fn.use_empty();
    }
    llvm::StringRef const name = fn.getName();
    if (name == "__lesma_arc_retain" || name == "__lesma_arc_release") {
      return false;
    }
    return fn.isWeakForLinker() || name.starts_with("__lesma_arc_") || name.contains('|') ||
           (name.starts_with("&") && name.contains('<'));
  }) || llvm::any_of(module.globals(), [](const llvm::GlobalVariable& gv) {
    return !gv.isDeclaration() && (gv.hasLinkOnceODRLinkage() || gv.hasWeakODRLinkage());
  });
  if (!needsShippedIr) {
    return;
  }
  std::vector<std::unique_ptr<llvm::Module>> shippedIr;
  std::vector<llvm::Module*> sources;
  for (const std::string& path : shippedPaths) {
    if (auto ir = ShippedIr::read(path, module.getContext())) {
      sources.push_back(ir.get());
      shippedIr.push_back(std::move(ir));
    }
  }
  if (sources.empty()) {
    return;
  }
  ShippedIr::dropOdrDefinitions(module, sources);
  ShippedIr::importSmallDefinitions(module, sources);
  ShippedIr::annotateDeclarations(module, sources);
  // Cloning across modules adds an empty `!llvm.dbg.cu`, which reads back from bitcode as
  // malformed debug info (version 0) when partitioning; shipped objects are never used with `-g`.
  llvm::StripDebugInfo(module);
}

auto IrBackend::emitVerified(const ir::Program& program, llvm::LLVMContext& context,
                             const llvm::TargetMachine& machine, const EmitOptions& options)
    -> std::unique_ptr<llvm::Module> {
  auto module = emitProgram(program, context, machine.createDataLayout(),
                            machine.getTargetTriple(), options);
#ifdef LESMA_VERIFY_IR
  if (llvm::verifyModule(*module, &llvm::errs())) {
    throw CodegenError({}, "LLVM IR verification failed in LesmaIR backend");
  }
#endif
  return module;
}

auto IrBackend::compileProgram(const AnalysisResult& analysis, const IrCompileOptions& options)
    -> int {
  initializeLlvmTargets();
  auto optLevel = options.buildProfile == BuildProfile::Release ? llvm::CodeGenOptLevel::Aggressive
                                                                : llvm::CodeGenOptLevel::None;
  auto tm = createHostTargetMachine(optLevel);
  const llvm::DataLayout dl = tm->createDataLayout();
  const llvm::Triple triple = targetTriple();

  // The phases a `-t` report lists (the timer always exists; it prints only when asked).
  Timer scratch(/*enabled=*/false);
  Timer& timer = options.timer != nullptr ? *options.timer : scratch;

  auto shipped = shippedObjects(analysis, *tm, options);
  if (shipped) {
    // The program's own imports are objects of their own too, kept in the object cache: editing
    // the program compiles only its file again.
    timer.measure("Modules",
                  [&] { addOwnModuleObjects(analysis, *tm, options.buildProfile, *shipped); });
  }
  ir::LowerOptions lowering;
  ir::ShippedFacts shippedFacts;
  if (shipped) {
    lowering.isPrebuilt = [&shipped](const std::string& path) { return shipped->contains(path); };
    std::vector<std::string> shippedPaths;
    for (const auto& [path, module] : *shipped) {
      shippedPaths.push_back(module.path);
    }
    shippedFacts = readFacts(shippedPaths);
    lowering.shippedInstantiations = &shippedFacts.instantiations;
  }
  ir::Program prog = timer.measureFile("Lowering", analysis.mainFilePath, [&] {
    ir::Program lowered = ir::lowerProgram(analysis, lowering);
    ir::findQuietFunctions(lowered, shippedFacts);
    ir::lowerArcProgram(lowered);
    return lowered;
  });

  llvm::LLVMContext ctx;
  auto mainMod = timer.measure("LLVM IR", [&] {
    return emitVerified(
        prog, ctx, *tm,
        EmitOptions{.arcDebug = options.emitArcDebug,
                    .arcTrace = options.emitArcTrace,
                    .debugSources = options.emitDebugInfo ? analysis.sourceMgr.get() : nullptr,
                    .optimized = options.buildProfile == BuildProfile::Release});
  });
  if (targetIsWasm()) {
    adaptExternsToWasmLibraries(*mainMod);
  }
  if (shipped && options.buildProfile == BuildProfile::Release) {
    std::vector<std::string> paths;
    for (const auto& [path, module] : *shipped) {
      paths.push_back(module.path);
    }
    timer.measure("Importing", [&] { importShippedDefinitions(*mainMod, paths); });
  }
  // `LESMA_IR_DUMP=1` prints the module as emitted, `LESMA_IR_DUMP=optimized` after the
  // optimizer (below).
  const char* const dumpEnv = std::getenv("LESMA_IR_DUMP");
  bool const dumpOptimized = dumpEnv != nullptr && std::string_view(dumpEnv) == "optimized";
  if (options.dumpIr || (dumpEnv != nullptr && !dumpOptimized)) {
    mainMod->print(llvm::outs(), nullptr);
  }

  // The object of a module whose IR was compiled before comes from the cache (not when the IR
  // was asked for: `-d ir` shows what is compiled, and not when caching is disabled).
  std::optional<std::string> cachePath;
  ObjectCache::Objects objects;
  if (!options.dumpIr && objectCacheDir().has_value()) {
    timer.measure("Hashing", [&] {
      llvm::SmallVector<char, 0> bitcode;
      llvm::raw_svector_ostream out(bitcode);
      llvm::WriteBitcodeToFile(*mainMod, out);
      cachePath = ObjectCache::pathFor(llvm::StringRef(bitcode.data(), bitcode.size()), *tm,
                                       options.buildProfile, options.emitArcDebug,
                                       options.emitArcTrace);
      if (cachePath.has_value()) {
        if (auto cached = ObjectCache::read(*cachePath)) {
          objects = std::move(*cached);
        }
      }
    });
  }
  if (objects.empty()) {
    timer.measure("Optimization",
                  [&] { runOptimizationPipeline(*mainMod, *tm, options.buildProfile); });
    if (dumpOptimized) {
      mainMod->print(llvm::outs(), nullptr);
    }
    timer.measure("Code generation", [&] {
      objects = emitObjectBuffers(*mainMod, *tm, optLevel, /*allowSplit=*/true,
                                  analysis.mainFilePath);
    });
    if (cachePath.has_value()) {
      std::ignore = ObjectCache::write(*cachePath, objects);
    }
  }
  if (shipped) {
    for (auto& [path, module] : *shipped) {
      for (auto& object : module.objects) {
        objects.push_back(std::move(object));
      }
    }
  }

  std::vector<std::string> externLibs;
  std::unordered_map<std::string, std::vector<std::string>> externLibSyms;
  // By the name the program gives each library: the JIT and the linker find its file.
  for (const auto& [library, symbols] : prog.libraries) {
    externLibs.push_back(library);
    externLibSyms[library] = symbols;
  }

  if (options.jit) {
    // The process exits when the program has run, and a task nobody waited for may still be
    // running its code then: the JIT and its memory stay (kept reachable, so leak checkers do
    // not report it).
    static JitRunner* finishedRun = nullptr;
    finishedRun = new JitRunner();
    timer.measure("JIT", [&] {
      finishedRun->prepare(dl, triple, "main", std::move(objects), externLibs, externLibSyms);
    });
    return timer.measure("Execution", [&] {
      return finishedRun->execute(analysis.mainFilePath, options.programArgs);
    });
  }

  timer.measure("Linking", [&] {
    linkExecutable(LinkRequest{
        .output = options.output,
        .triple = triple,
        .objects = objects,
        .externLibraries = externLibs,
        .externLibrarySymbols = externLibSyms,
        .emitDebugInfo = options.emitDebugInfo,
        .timer = options.timer,
    });
  });
  return 0;
}

auto IrBackend::buildStdlibObject(const AnalysisResult& analysis, const std::string& modulePath,
                                  const std::string& dir, BuildProfile profile) -> void {
  initializeLlvmTargets();
  auto tm = createHostTargetMachine(profile == BuildProfile::Release
                                        ? llvm::CodeGenOptLevel::Aggressive
                                        : llvm::CodeGenOptLevel::None);
  // Every other stdlib module has an object of its own.
  std::vector<std::string> otherStdlibPaths;
  if (analysis.programImports != nullptr) {
    for (const auto& [path, imported] :
         std::map<std::string, std::shared_ptr<ImportedModuleAnalysis>>(
             analysis.programImports->begin(), analysis.programImports->end())) {
      if (path != modulePath && Stdlib::contains(path)) {
        otherStdlibPaths.push_back(stdlibObjectPath(dir, path, analysis, *tm, profile));
      }
    }
  }
  std::ignore = buildModuleObject(
      analysis, modulePath, otherStdlibPaths,
      [](const std::string& path) { return Stdlib::contains(path); },
      stdlibObjectPath(dir, modulePath, analysis, *tm, profile), profile);
}

auto IrBackend::buildModuleObject(const AnalysisResult& analysis, const std::string& modulePath,
                                  const std::vector<std::string>& dependencies,
                                  const std::function<bool(const std::string&)>& isPrebuilt,
                                  const std::string& objectPath, BuildProfile profile)
    -> ObjectCache::Objects {
  // For the baseline CPU when it ships, as the program's own objects are for this one.
  auto tm = createHostTargetMachine(profile == BuildProfile::Release
                                        ? llvm::CodeGenOptLevel::Aggressive
                                        : llvm::CodeGenOptLevel::None);
  ir::LowerOptions lowering;
  lowering.isPrebuilt = isPrebuilt;
  lowering.module = modulePath;
  ir::ShippedFacts const dependencyFacts = readFacts(dependencies);
  lowering.shippedInstantiations = &dependencyFacts.instantiations;
  ir::Program program = ir::lowerProgram(analysis, lowering);
  ir::findQuietFunctions(program, dependencyFacts);
  ir::lowerArcProgram(program);

  llvm::LLVMContext context;
  auto module = emitVerified(program, context, *tm, EmitOptions{});
  if (targetIsWasm()) {
    adaptExternsToWasmLibraries(*module);
  }
  if (profile == BuildProfile::Release && !dependencies.empty()) {
    importShippedDefinitions(*module, dependencies);
  }
  runOptimizationPipeline(*module, *tm, profile);
  ir::ShippedFacts facts = ir::shippedFactsOf(program);
  // An instantiation every use of which was inlined is not in the object any more: only the
  // ones the optimizer kept are there for programs to call.
  for (const ir::Function& fn : program.functions) {
    const llvm::Function* const emitted = module->getFunction(fn.mangledName);
    if (fn.linkage == ir::Linkage::LinkOnce && fn.hasBody() && emitted != nullptr &&
        !emitted->isDeclaration() && !emitted->hasAvailableExternallyLinkage()) {
      facts.instantiations.insert(fn.mangledName);
    }
  }
  // What goes beside the object first: whoever finds the object finds them whole.
  writeFacts(objectPath, facts);
  if (profile == BuildProfile::Release) {
    // What programs read small functions from, to inline them.
    llvm::SmallVector<char, 0> bitcode;
    llvm::raw_svector_ostream out(bitcode);
    llvm::WriteBitcodeToFile(*module, out);
    if (!ObjectCache::writeFile(stdlibIrPath(objectPath),
                                llvm::StringRef(bitcode.data(), bitcode.size()))) {
      throw CodegenError({}, "Cannot write {}", stdlibIrPath(objectPath));
    }
  }
  ObjectCache::Objects objects;
  objects.push_back(emitObjectBuffer(*module, *tm));
  if (!ObjectCache::write(objectPath, objects)) {
    throw CodegenError({}, "Cannot write {}", objectPath);
  }
  return objects;
}

} // namespace lesma::backend
