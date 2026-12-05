#include "Driver.h"

#include <algorithm>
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
#include <llvm/Passes/OptimizationLevel.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/ManagedStatic.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/SMLoc.h>
#include <llvm/Support/TimeProfiler.h>

#include <fmt/format.h>

#include "liblesma/AST/AST.h"
#include "liblesma/Backend/Codegen.h"
#include "liblesma/Common/ExportDiscovery.h"
#include "liblesma/Common/LesmaError.h"
#include "liblesma/Common/Stdlib.h"
#include "liblesma/Common/Utils.h"
#include "liblesma/Driver/AnalysisDiagnostic.h"
#include "liblesma/Driver/AnalysisResult.h"
#include "liblesma/Frontend/Lexer.h"
#include "liblesma/Frontend/Parser.h"
#include "liblesma/Typecheck/Typechecker.h"

using namespace lesma;

template <typename F>
void lesma::Driver::maybeTimed(Timer* timerPtr, const std::string& label, F&& fn) {
  if (timerPtr != nullptr) {
    timerPtr->measure(label, std::forward<F>(fn));
  } else {
    llvm::TimeTraceScope const traceScope(label);
    std::forward<F>(fn)();
  }
}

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
    if (d.severity != lesma::AnalysisDiagnosticSeverity::Warning) {
      continue;
    }
    lesma::showAnalysisDiagnostic(result, d, false);
  }
}

auto lesma::analyze(std::unique_ptr<Options> options, Timer* phaseTimer) -> AnalysisResult {
  AnalysisResult result;
  result.suppressWarnings = options->suppressWarnings;
  bool const buildIndex = options->buildIndex;
  if (options->sourceType == SourceType::FILE) {
    result.mainFilePath = options->source;
  } else {
    result.mainFilePath = options->implicitFilePath;
  }

  auto srcMgr = std::make_shared<llvm::SourceMgr>();
  unsigned mainBufferId = 0;

  try {
    bool readFailed = false;
    Driver::maybeTimedFile(phaseTimer, "Reading", result.mainFilePath, [&]() -> void {
      if (options->sourceType == SourceType::FILE) {
        auto buffer = llvm::MemoryBuffer::getFileAsStream(options->source);
        if (!buffer) {
          result.diagnostics.push_back(AnalysisDiagnostic{
              .message = "Could not read file: " + options->source,
              .span = llvm::SMRange(),
              .severity = AnalysisDiagnosticSeverity::Error,
          });
          readFailed = true;
          return;
        }
        mainBufferId = srcMgr->AddNewSourceBuffer(std::move(*buffer), llvm::SMLoc());
      } else {
        auto buffer = llvm::MemoryBuffer::getMemBufferCopy(options->source);
        mainBufferId = srcMgr->AddNewSourceBuffer(std::move(buffer), llvm::SMLoc());
      }
    });
    if (readFailed) {
      result.sourceMgr = std::move(srcMgr);
      result.mainBufferId = mainBufferId;
      return result;
    }
  } catch (const LesmaError& err) {
    result.diagnostics.push_back(AnalysisDiagnostic{
        .message = err.what(),
        .span = err.getSpan().isValid() ? err.getSpan() : llvm::SMRange(),
        .severity = AnalysisDiagnosticSeverity::Error,
        .spanSourceMgr = mainBufferId != 0U ? srcMgr : nullptr,
        .spanBufferId = mainBufferId,
        .spanDisplayPath = result.mainFilePath,
    });
    result.sourceMgr = std::move(srcMgr);
    result.mainBufferId = mainBufferId;
    return result;
  }

  std::unique_ptr<Lexer> lexer;
  try {
    Driver::maybeTimedFile(phaseTimer, "Lexing", result.mainFilePath, [&]() -> void {
      lexer = std::make_unique<Lexer>(srcMgr, &result.diagnostics, result.mainFilePath);
      lexer->scanAll();
      if ((options->debug & Debug::LEXER) != Debug::NONE) {
        lesma::print(LogType::DEBUG, "Lexer tokens:\n");
        for (Token* tok : lexer->getTokens()) {
          if (tok != nullptr) {
            lesma::print(LogType::CLEAR, "  {}\n", tok->dump(srcMgr));
          }
        }
        // stdout is often fully buffered when not a TTY; LLVM's IR print can flush earlier.
        std::fflush(stdout);
      }
    });
  } catch (const LesmaError& err) {
    result.diagnostics.push_back(AnalysisDiagnostic{
        .message = err.what(),
        .span = err.getSpan().isValid() ? err.getSpan() : llvm::SMRange(),
        .severity = AnalysisDiagnosticSeverity::Error,
        .spanSourceMgr = srcMgr,
        .spanBufferId = mainBufferId,
        .spanDisplayPath = result.mainFilePath,
    });
    result.sourceMgr = std::move(srcMgr);
    result.mainBufferId = mainBufferId;
    return result;
  }

  std::unique_ptr<Parser> parser;
  try {
    Driver::maybeTimedFile(phaseTimer, "Parsing", result.mainFilePath, [&]() -> void {
      parser = std::make_unique<Parser>(lexer->getTokens(), &result.diagnostics, srcMgr,
                                        mainBufferId, result.mainFilePath);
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
    result.diagnostics.push_back(AnalysisDiagnostic{
        .message = err.what(),
        .span = err.getSpan().isValid() ? err.getSpan() : llvm::SMRange(),
        .severity = AnalysisDiagnosticSeverity::Error,
        .spanSourceMgr = srcMgr,
        .spanBufferId = mainBufferId,
        .spanDisplayPath = result.mainFilePath,
    });
    result.sourceMgr = std::move(srcMgr);
    result.mainBufferId = mainBufferId;
    return result;
  }

  Typechecker typechecker(
      result.mainFilePath,
      [&](const std::string& path, bool isStd, const std::string& main) {
        return discoverExportedTopLevelNames(path, isStd, main);
      },
      &result.diagnostics, srcMgr, mainBufferId, phaseTimer);
  typechecker.setBuildImportIndexes(buildIndex);
  try {
    Driver::maybeTimedFile(phaseTimer, "Typecheck", result.mainFilePath,
                           [&]() -> void { typechecker.run(parser->getAst()); });
    result.sourceMgr = std::move(srcMgr);
    result.mainBufferId = mainBufferId;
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
    if (buildIndex) {
      result.index =
          buildAnalysisIndex(result.parser != nullptr ? result.parser->getAst() : nullptr,
                             result.sourceMgr.get(), result.mainBufferId, result.mainFilePath);
    }
    return result;
  } catch (const LesmaError& err) {
    result.diagnostics.push_back(AnalysisDiagnostic{
        .message = err.what(),
        .span = err.getSpan().isValid() ? err.getSpan() : llvm::SMRange(),
        .severity = AnalysisDiagnosticSeverity::Error,
        .spanSourceMgr = srcMgr,
        .spanBufferId = mainBufferId,
        .spanDisplayPath = result.mainFilePath,
    });
    result.sourceMgr = std::move(srcMgr);
    result.mainBufferId = mainBufferId;
    result.parser = std::move(parser);
    // Capture partial rootScope even if typecheck failed partway through
    result.typeCache = typechecker.takeTypeCache();
    result.rootScope = typechecker.takeRootScope();
    result.specializedTypeEnv = typechecker.takeSpecializedTypeEnv();
    result.specializedTypeToTemplate = typechecker.takeSpecializedTypeToTemplate();
    result.specializedClassTypes = typechecker.takeSpecializedClassTypes();
    result.importAliasToPath = typechecker.takeImportAliasToPath();
    result.importedNameToSource = typechecker.takeImportedNameToSource();
    result.importedModules = typechecker.takeImportedModules();
    result.programImports = typechecker.takeProgramImports();
    if (buildIndex) {
      result.index =
          buildAnalysisIndex(result.parser != nullptr ? result.parser->getAst() : nullptr,
                             result.sourceMgr.get(), result.mainBufferId, result.mainFilePath);
    }
    return result;
  }
}

auto Driver::baseCompile(std::unique_ptr<lesma::Options> options, bool jit) -> int {
  Timer timer(options->timer);
  std::string const timeTraceFile = options->timeTraceFile;
  if (options->timePasses) {
    llvm::TimePassesIsEnabled = true;
  }
  if (!timeTraceFile.empty()) {
    llvm::timeTraceProfilerInitialize(TIME_TRACE_GRANULARITY_US, "lesma");
  }
  int const exitCode = compileProgram(std::move(options), jit, timer);
  if (!timeTraceFile.empty()) {
    if (llvm::Error err = llvm::timeTraceProfilerWrite(timeTraceFile, timeTraceFile)) {
      lesma::print(LogType::ERROR, "Could not write the time trace: {}\n",
                   llvm::toString(std::move(err)));
    }
    llvm::timeTraceProfilerCleanup();
  }
  if (llvm::TimePassesIsEnabled) {
    llvm::reportAndResetTimings(); // code generation (legacy pass manager) timers
  }
  llvm::llvm_shutdown();
  timer.printReport();
  return exitCode;
}

auto Driver::compileProgram(std::unique_ptr<lesma::Options> options, bool jit, Timer& timer)
    -> int {
  std::string outputFilename = options->outputFilename;
  Debug debugFlags = options->debug;
  llvm::OptimizationLevel const optLevel = options->optimizationLevel;
  bool const emitDebugInfo = options->emitDebugInfo;
  bool const emitArcDebug = options->arcDebug || options->arcTrace;
  bool const emitArcTrace = options->arcTrace;
  bool const timerEnabled = options->timer;
  std::string const stdlibObjectDir = options->writeStdlibObjectsTo;
  options->buildIndex = false;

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

  displayWarnings(result);

  try {
    int exitCode = 0;
    llvm::OptimizationLevel const effectiveOptLevel =
        (emitArcDebug || emitArcTrace) ? llvm::OptimizationLevel::O0 : optLevel;
    auto codegen = timer.measureFile(
        "Compiling", result.mainFilePath, [&]() -> std::unique_ptr<lesma::Codegen> {
          std::vector<std::string> const modules;
          auto cg = std::make_unique<Codegen>(
              std::move(result.parser), result.sourceMgr,
              result.mainFilePath.empty() ? "" : result.mainFilePath, modules, jit, true, "",
              nullptr, std::move(result.rootScope), std::move(result.typeCache),
              std::move(result.specializedTypeEnv), std::move(result.specializedTypeToTemplate),
              std::move(result.specializedClassTypes),
              result.programImports != nullptr ? std::move(*result.programImports)
                                               : ProgramImportRegistry{},
              &timer, emitDebugInfo, emitArcDebug, emitArcTrace, effectiveOptLevel);
          if ((debugFlags & Debug::IR) != Debug::NONE) {
            cg->disableStdlibObjectReuse(); // print every module's IR, stdlib included
            cg->keepValueNames();
          }
          if (!stdlibObjectDir.empty()) {
            cg->writeStdlibObjectsTo(stdlibObjectDir);
          }
          cg->run();
          return cg;
        });

    auto objects =
        codegen->buildObjects(effectiveOptLevel, (debugFlags & Debug::IR) != Debug::NONE);

    if (!stdlibObjectDir.empty()) {
      // Only the stdlib's objects (written by buildObjects) were wanted.
    } else if (!jit) {
      codegen->writeAndLinkExecutable(outputFilename, std::move(objects));
    } else {
      timer.measure("JIT", [&]() -> void { codegen->prepareJit(std::move(objects)); });
      exitCode = timer.measure("Execution", [&]() -> int { return codegen->executeJit(); });
    }
    return exitCode;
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

auto Driver::buildStdlibObjects(const std::string& dir) -> int {
  // The objects ship with the compiler, so they must run on any CPU of the target.
  Codegen::useBaselineTargetCpu();
  // Objects of earlier builds of the compiler are never used again.
  std::error_code ec;
  std::filesystem::remove_all(dir, ec);
  std::filesystem::create_directories(dir, ec);
  if (ec) {
    lesma::print(LogType::ERROR, "Cannot create {}: {}\n", dir, ec.message());
    return 1;
  }
  // A stdlib module's symbols are prefixed with the alias it is imported under, so each module
  // is built for the two common forms: `import m` (prefix `m`) and `from m import ...` (none;
  // which names are imported does not change the module). `import m as other` compiles the
  // module from source. Every program imports the prelude.
  std::vector<std::string> const preludeNames = getExportedTopLevelNamesFromFile(
      Stdlib::preludePath(), /*isStd=*/true, Stdlib::preludePath());
  std::vector<std::string> programs;
  for (const Stdlib::EmbeddedFile& file : Stdlib::embeddedFiles()) {
    if (file.name == Stdlib::PRELUDE_FILE) {
      continue;
    }
    std::string_view const module = file.name.substr(0, file.name.rfind(".les"));
    programs.push_back(fmt::format("import {}\n", module));
    std::string const path = Stdlib::modulePath(file.name);
    for (const std::string& name : getExportedTopLevelNamesFromFile(path, true, path)) {
      // `from m import *` would clash with the prelude's names that m also defines (`abs`).
      if (std::ranges::find(preludeNames, name) == preludeNames.end()) {
        programs.push_back(fmt::format("from {} import {}\n", module, name));
        break;
      }
    }
  }
  int exitCode = 0;
  for (llvm::OptimizationLevel const opt :
       {llvm::OptimizationLevel::O0, llvm::OptimizationLevel::O1, llvm::OptimizationLevel::O2,
        llvm::OptimizationLevel::O3}) {
    for (const std::string& program : programs) {
      Timer timer(false);
      auto options = std::make_unique<Options>();
      options->sourceType = SourceType::STRING;
      options->source = program;
      options->optimizationLevel = opt;
      options->suppressWarnings = true;
      options->writeStdlibObjectsTo = dir;
      exitCode = compileProgram(std::move(options), /*jit=*/true, timer);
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
