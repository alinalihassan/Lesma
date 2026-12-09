#include "Driver.h"

#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "llvm/Support/SourceMgr.h"
#include <llvm/IR/PassTimingInfo.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/ManagedStatic.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/SMLoc.h>
#include <llvm/Support/TimeProfiler.h>
#include <llvm/Support/Timer.h>
#include <llvm/Support/raw_ostream.h>

#include <fmt/format.h>

#include "liblesma/AST/AST.h"
#include "liblesma/Backend/BackendSupport.h"
#include "liblesma/Backend/CodegenError.h"
#include "liblesma/Backend/IrBackend.h"
#include "liblesma/Common/ExportDiscovery.h"
#include "liblesma/Common/LesmaError.h"
#include "liblesma/Common/Stdlib.h"
#include "liblesma/Common/Utils.h"
#include "liblesma/Driver/AnalysisDiagnostic.h"
#include "liblesma/Driver/AnalysisResult.h"
#include "liblesma/Driver/PackageGraph.h"
#include "liblesma/Frontend/Lexer.h"
#include "liblesma/Frontend/Parser.h"
#include "liblesma/Typecheck/Typechecker.h"

using namespace lesma;

template <typename F>
void lesma::Driver::maybeTimedFile(Timer* timerPtr, const std::string& phase,
                                   const std::string& fileLabel, F&& fn) {
  if (timerPtr != nullptr) {
    timerPtr->measureFile(phase, fileLabel, std::forward<F>(fn));
  } else {
    llvm::TimeTraceScope const traceScope(phase, fileLabel);
    std::forward<F>(fn)();
  }
}

void lesma::Driver::displayWarnings(const lesma::AnalysisResult& result) {
  if (result.suppressWarnings) {
    return;
  }
  for (const auto& d : result.diagnostics) {
    if (d.severity != lesma::AnalysisDiagnosticSeverity::Warning ||
        isDependencyWarning(result, d)) {
      continue;
    }
    lesma::showAnalysisDiagnostic(result, d, false);
  }
}

auto lesma::Driver::isDependencyWarning(const lesma::AnalysisResult& result,
                                        const lesma::AnalysisDiagnostic& d) -> bool {
  // Only a program built in a project has packages; loose files pay nothing here.
  if (result.packages == nullptr || result.dependencyWarnings) {
    return false;
  }
  llvm::SourceMgr* mgr = nullptr;
  unsigned bufferId = 0;
  std::string path;
  resolveAnalysisDiagnosticSource(result, d, mgr, bufferId, path);
  // The span decides the file (showInline shows it against the buffer that holds it).
  if (mgr != nullptr && d.span.Start.isValid()) {
    unsigned const owner = mgr->FindBufferContainingLoc(d.span.Start);
    if (owner != 0U) {
      path = mgr->getMemoryBuffer(owner)->getBufferIdentifier().str();
    }
  }
  const Package* package = result.packages->packageContaining(path);
  return package != nullptr && package != &result.packages->root();
}

auto lesma::analyze(std::unique_ptr<Options> options, Timer* phaseTimer) -> AnalysisResult {
  AnalysisResult result;
  result.suppressWarnings = options->suppressWarnings;
  result.dependencyWarnings = options->dependencyWarnings;
  result.packages = options->packages;
  bool const buildIndex = options->buildIndex;
  result.mainFilePath =
      options->sourceType == SourceType::FILE ? options->source : options->implicitFilePath;

  auto srcMgr = std::make_shared<llvm::SourceMgr>();
  unsigned mainBufferId = 0;
  // Whichever stage stops the analysis, the result keeps the sources read so far.
  auto keepSources = [&]() -> void {
    result.sourceMgr = std::move(srcMgr);
    result.mainBufferId = mainBufferId;
  };
  auto addError = [&](const LesmaError& err) -> void {
    result.diagnostics.push_back(AnalysisDiagnostic{
        .message = err.what(),
        .span = err.getSpan().isValid() ? err.getSpan() : llvm::SMRange(),
        .severity = AnalysisDiagnosticSeverity::Error,
        .spanSourceMgr = mainBufferId != 0U ? srcMgr : nullptr,
        .spanBufferId = mainBufferId,
        .spanDisplayPath = result.mainFilePath,
    });
  };

  std::unique_ptr<Lexer> lexer;
  std::unique_ptr<Parser> parser;
  try {
    bool readFailed = false;
    Driver::maybeTimedFile(phaseTimer, "Reading", result.mainFilePath, [&]() -> void {
      std::unique_ptr<llvm::MemoryBuffer> buffer;
      if (options->sourceType == SourceType::FILE) {
        auto file = llvm::MemoryBuffer::getFileAsStream(options->source);
        if (!file) {
          result.diagnostics.push_back(AnalysisDiagnostic{
              .message = "Could not read file: " + options->source,
              .span = llvm::SMRange(),
              .severity = AnalysisDiagnosticSeverity::Error,
          });
          readFailed = true;
          return;
        }
        buffer = std::move(*file);
      } else {
        buffer = llvm::MemoryBuffer::getMemBufferCopy(options->source);
      }
      mainBufferId = srcMgr->AddNewSourceBuffer(std::move(buffer), llvm::SMLoc());
    });
    if (readFailed) {
      keepSources();
      return result;
    }
    const bool dumpLexer = (options->debug & Debug::LEXER) != Debug::NONE;
    Driver::maybeTimedFile(phaseTimer, "Lexing", result.mainFilePath, [&]() -> void {
      lexer = std::make_unique<Lexer>(srcMgr, &result.diagnostics, result.mainFilePath);
      lexer->setSkipComments(!dumpLexer);
      lexer->scanAll();
      if (dumpLexer) {
        lesma::print(LogType::DEBUG, "Lexer tokens:\n");
        for (const Token& tok : lexer->tokensView()) {
          lesma::print(LogType::CLEAR, "  {}\n", tok.dump(srcMgr));
        }
        // stdout is often fully buffered when not a TTY; LLVM's IR print can flush earlier.
        std::fflush(stdout);
      }
    });
    Driver::maybeTimedFile(phaseTimer, "Parsing", result.mainFilePath, [&]() -> void {
      parser = std::make_unique<Parser>(lexer->tokensView(), !dumpLexer, &result.diagnostics,
                                        srcMgr, mainBufferId, result.mainFilePath);
      parser->setTestMode(options->testMode);
      parser->parse();
      if ((options->debug & Debug::AST) != Debug::NONE) {
        Compound* ast = parser->getAst();
        if (ast != nullptr) {
          lesma::print(LogType::DEBUG, "AST:\n{}\n", ast->toString(srcMgr.get(), "", true));
        }
        std::fflush(stdout);
      }
    });
  } catch (const LesmaError& err) {
    addError(err);
    keepSources();
    return result;
  }

  auto checker = std::make_shared<Typechecker>(
      result.mainFilePath,
      [](const std::string& path) { return discoverExportedTopLevelNames(path); },
      &result.diagnostics, srcMgr, mainBufferId, phaseTimer);
  Typechecker& typechecker = *checker;
  typechecker.setBuildImportIndexes(buildIndex);
  typechecker.setSkipBodiesOf(options->skipFunctionBodiesOf);
  typechecker.setPackageGraph(options->packages);
  try {
    Driver::maybeTimedFile(phaseTimer, "Typecheck", result.mainFilePath,
                           [&]() -> void { typechecker.run(parser->getAst()); });
  } catch (const LesmaError& err) {
    addError(err); // what was checked before the error is still taken below
  }
  keepSources();
  result.parser = std::move(parser);
  result.typeCache = typechecker.takeTypeCache();
  result.rootScope = typechecker.takeRootScope();
  result.specializedTypeEnv = typechecker.takeSpecializedTypeEnv();
  result.specializedTypeToTemplate = typechecker.takeSpecializedTypeToTemplate();
  result.specializedClassTypes = typechecker.takeSpecializedClassTypes();
  result.importAliasToPath = typechecker.takeImportAliasToPath();
  result.importedNameToSource = typechecker.takeImportedNameToSource();
  result.importedModules = typechecker.takeImportedModules();
  result.programImports = typechecker.takeProgramImports();
  typechecker.detachFromAnalysis();
  result.checker = std::move(checker);
  if (buildIndex) {
    result.index =
        buildAnalysisIndex(result.parser != nullptr ? result.parser->getAst() : nullptr,
                           result.sourceMgr.get(), result.mainBufferId, result.mainFilePath);
  }
  return result;
}

auto Driver::selectTarget(const std::string& target) -> bool {
  if (target.empty()) {
    return true;
  }
  auto platform = backend::targetPlatformNamed(target);
  if (!platform) {
    lesma::print(LogType::ERROR, "Unknown target '{}' (supported: wasm)\n", target);
    return false;
  }
  if (!backend::supportsWasmTarget()) {
    lesma::print(LogType::ERROR, "This compiler was built without the WebAssembly target\n");
    return false;
  }
  backend::useTargetPlatform(*platform);
  return true;
}

auto Driver::baseCompile(std::unique_ptr<lesma::Options> options, bool jit) -> int {
  if (!selectTarget(options->target)) {
    return 1;
  }
  if (jit && backend::targetIsWasm()) {
    lesma::print(LogType::ERROR,
                 "A WebAssembly program cannot be run by the compiler: build it with `lesma "
                 "compile --target wasm` and run the module (tools/wasm/run.mjs)\n");
    return 1;
  }
  Timer timer(options->timer);
  std::string const timeTraceFile = options->timeTraceFile;
  if (options->timePasses) {
    llvm::TimePassesIsEnabled = true;
  }
  if (!timeTraceFile.empty()) {
    llvm::timeTraceProfilerInitialize(TIME_TRACE_GRANULARITY_US, "lesma");
  }
  // A program run by the JIT runs in this process: if it calls `exit`, compileProgram never
  // returns, so what was asked for is reported from the JIT's `exit` instead
  // (JitRunner). Not earlier, before the program starts: the run's own time
  // ("Execution", its trace event) belongs in the report.
  bool const reportsSomething = options->timer || !timeTraceFile.empty() || options->timePasses;
  if (jit && reportsSomething) {
    pendingExitReport = ExitReport{.timer = &timer, .timeTraceFile = timeTraceFile};
    backend::JitRunner::setExitHook(reportAtExit);
  }
  int const exitCode = compileProgram(std::move(options), jit, timer);
  pendingExitReport.reset();
  reportCompilation(timer, timeTraceFile);
  llvm::llvm_shutdown();
  return exitCode;
}

auto Driver::reportCompilation(Timer& timer, const std::string& timeTraceFile) -> void {
  if (!timeTraceFile.empty() && llvm::timeTraceProfilerEnabled()) {
    if (llvm::Error err = llvm::timeTraceProfilerWrite(timeTraceFile, timeTraceFile)) {
      lesma::print(LogType::ERROR, "Could not write the time trace: {}\n",
                   llvm::toString(std::move(err)));
    }
    llvm::timeTraceProfilerCleanup();
  }
  if (llvm::TimePassesIsEnabled) {
    llvm::reportAndResetTimings(); // code generation (legacy pass manager) timers
  }
  timer.printReport();
}

void Driver::reportAtExit() {
  if (!pendingExitReport) {
    return;
  }
  ExitReport const report = *pendingExitReport;
  pendingExitReport.reset();
  // The program's `exit` ends "Execution" (and its trace event) here. The trace is per thread:
  // an `exit` called on one of the program's worker threads cannot write it.
  report.timer->finishOpenMeasurements();
  if (!report.timeTraceFile.empty() && !llvm::timeTraceProfilerEnabled()) {
    lesma::print(LogType::ERROR, "Could not write the time trace: the program exited from a "
                                 "thread of its own\n");
  }
  reportCompilation(*report.timer, report.timeTraceFile);
  if (llvm::TimePassesIsEnabled) {
    // The optimizer's timers, which llvm_shutdown would print (the process is exiting: shutting
    // LLVM down here would run its destructors twice).
    llvm::TimerGroup::printAll(llvm::errs());
  }
  std::fflush(stdout);
}

auto Driver::compileProgram(std::unique_ptr<lesma::Options> options, bool jit, Timer& timer)
    -> int {
  std::string outputFilename = options->outputFilename;
  // The program's argv for a JIT run (argv[0] is the source file).
  std::vector<std::string> argv{options->source};
  argv.insert(argv.end(), options->programArgs.begin(), options->programArgs.end());
  Debug debugFlags = options->debug;
  BuildProfile const requestedProfile = options->profile;
  bool const emitDebugInfo = options->emitDebugInfo;
  bool const emitArcDebug = options->arcDebug || options->arcTrace;
  bool const emitArcTrace = options->arcTrace;
  bool const timerEnabled = options->timer;
  std::string const stdlibObjectDir = options->writeStdlibObjectsTo;
  std::string const stdlibObjectModule = options->stdlibObjectModule;
  options->buildIndex = false;
  BuildProfile const buildProfile =
      (emitArcDebug || emitArcTrace) ? BuildProfile::Debug : requestedProfile;
  // Objects supply the code of the stdlib (its shipped objects) and of the program's own imports
  // compiled before (their cached objects): the bodies of their non-generic functions are not
  // checked. If a module has to be compiled from source after all (an edited stdlib, a module
  // whose import changed), the program is analyzed again with every body checked.
  std::unique_ptr<Options> retryWithBodies;
  if (options->allowSkippingBodies && stdlibObjectDir.empty() &&
      (debugFlags & Debug::IR) == Debug::NONE &&
      backend::usesStdlibObjects(emitDebugInfo, emitArcDebug)) {
    retryWithBodies = std::make_unique<Options>(*options);
    retryWithBodies->allowSkippingBodies = false;
    options->skipFunctionBodiesOf = [buildProfile](const std::string& path,
                                                   llvm::StringRef source) {
      return Stdlib::contains(path) ||
             backend::IrBackend::mayHaveModuleObject(path, source, buildProfile);
    };
  }

  auto result = analyze(std::move(options), timerEnabled ? &timer : nullptr);

  if (result.hasErrors()) {
    for (const auto& d : result.diagnostics) {
      if (d.severity != AnalysisDiagnosticSeverity::Error) {
        continue;
      }
      showAnalysisDiagnostic(result, d, true);
    }
    displayWarnings(result);
    return 1;
  }

  backend::IrCompileOptions const compileOptions{
      .buildProfile = buildProfile,
      .jit = jit,
      .dumpIr = (debugFlags & Debug::IR) != Debug::NONE,
      .emitDebugInfo = emitDebugInfo,
      .emitArcDebug = emitArcDebug,
      .emitArcTrace = emitArcTrace,
      .output = outputFilename,
      .programArgs = argv,
      .timer = &timer,
  };
  auto startOver = [&]() -> int {
    if (retryWithBodies == nullptr) {
      lesma::print(LogType::ERROR, "Internal error: function bodies were not checked\n");
      return 1;
    }
    return compileProgram(std::move(retryWithBodies), jit, timer);
  };
  // Which objects there are is known before the warnings are shown: a module whose bodies were
  // not checked shows the warnings saved with its object.
  std::optional<backend::IrBackend::PrebuiltObjects> prebuilt;
  if (stdlibObjectDir.empty()) {
    try {
      prebuilt = backend::IrBackend::findPrebuiltObjects(result, compileOptions);
    } catch (const FunctionBodiesNeeded&) {
      return startOver();
    }
    if (prebuilt) {
      backend::IrBackend::replayModuleWarnings(result, *prebuilt);
    }
  }
  displayWarnings(result);

  try {
    if (!stdlibObjectDir.empty()) {
      backend::IrBackend::buildStdlibObject(result, stdlibObjectModule, stdlibObjectDir,
                                            buildProfile);
      return 0;
    }
    return backend::IrBackend::compileProgram(result, compileOptions, std::move(prebuilt));
  } catch (const FunctionBodiesNeeded&) {
    return startOver();
  } catch (const LesmaError& err) {
    if (!err.getSpan().isValid()) {
      lesma::print(LogType::ERROR, "{}", std::string_view(err.what()));
    } else {
      showInline(result.sourceMgr.get(), result.mainBufferId, err.getSpan(), result.mainFilePath,
                 true, err.what());
    }
    return err.getExitCode();
  }
}

auto Driver::buildStdlibObjects(const std::string& dir, const std::string& target) -> int {
  if (!selectTarget(target)) {
    return 1;
  }
  // The objects ship with the compiler, so they must run on any CPU of the target.
  backend::useBaselineTargetCpu();
  // Objects of earlier builds of the compiler are never used again. (The build makes the host's
  // first; another target's are added to them.)
  std::error_code ec;
  if (target.empty()) {
    std::filesystem::remove_all(dir, ec);
  }
  std::filesystem::create_directories(dir, ec);
  if (ec) {
    lesma::print(LogType::ERROR, "Cannot create {}: {}\n", dir, ec.message());
    return 1;
  }
  // A module's symbols are named after the module, not after what the importer calls it, so one
  // build serves every import form (`import m`, `import m as x`, `from m import ...`). Every
  // program imports the prelude.
  std::vector<std::pair<std::string, std::string>> programs;
  programs.emplace_back("", normalizeResolvedFilesystemPath(Stdlib::preludePath()));
  for (const Stdlib::EmbeddedFile& file : Stdlib::embeddedFiles()) {
    if (file.name == Stdlib::PRELUDE_FILE) {
      continue;
    }
    std::string_view const module = file.name.substr(0, file.name.rfind(".les"));
    programs.emplace_back(fmt::format("import {}\n", module),
                          normalizeResolvedFilesystemPath(Stdlib::modulePath(std::string(file.name))));
  }
  int exitCode = 0;
  for (BuildProfile const buildProfile : {BuildProfile::Debug, BuildProfile::Release}) {
    for (const auto& [program, modulePath] : programs) {
      Timer timer(false);
      auto options = std::make_unique<Options>();
      options->sourceType = SourceType::STRING;
      options->source = program;
      options->profile = buildProfile;
      options->suppressWarnings = true;
      options->writeStdlibObjectsTo = dir;
      options->stdlibObjectModule = modulePath;
      exitCode = compileProgram(std::move(options), /*jit=*/!backend::targetIsWasm(), timer);
      if (exitCode != 0) {
        break;
      }
    }
  }
  llvm::llvm_shutdown();
  return exitCode;
}

auto Driver::run(std::unique_ptr<lesma::Options> options) -> int {
  return baseCompile(std::move(options), true);
}

auto Driver::compile(std::unique_ptr<lesma::Options> options) -> int {
  return baseCompile(std::move(options), false);
}
