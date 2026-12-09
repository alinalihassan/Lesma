#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <llvm/ADT/StringRef.h>

#include "liblesma/Common/BuildProfile.h"

namespace lesma {
enum class SourceType : std::uint8_t {
  FILE,
  STRING,
};

enum class Debug : std::uint8_t {
  NONE = 0x00,  // 00000000
  LEXER = 0x01, // 00000001
  AST = 0x02,   // 00000010
  IR = 0x04,    // 00000100
  ALL = LEXER | AST | IR,
};

// Bitwise operators for Debug flags
inline auto operator|(Debug a, Debug b) -> Debug {
  return static_cast<Debug>(static_cast<int>(a) | static_cast<int>(b));
}

inline auto operator&(Debug a, Debug b) -> Debug {
  return static_cast<Debug>(static_cast<int>(a) & static_cast<int>(b));
}

inline auto operator|=(Debug& a, Debug b) -> Debug& { return a = a | b; }

class PackageGraph;

struct Options {
  SourceType sourceType;
  std::string source;
  Debug debug = Debug::NONE;
  std::string outputFilename = "output";
  bool timer = false;
  /** When sourceType is STRING, used as the logical file path (imports, diagnostics). LSP sets
   *  this to the open document's filesystem path. */
  std::string implicitFilePath{};
  /** Debug (unoptimized, the CLI's default) or release (`--release`, optimized). */
  BuildProfile profile = BuildProfile::Debug;
  /** Emit DWARF debug info in object files (compile subcommand). */
  bool emitDebugInfo = false;
  /** When true, Driver does not print warnings to stderr (diagnostics still collected). */
  bool suppressWarnings = false;
  /** Print warnings in the files of packages other than the root one too (`--dependency-warnings`).
   *  Otherwise, with a package graph, those are hidden: a dependency's warnings are its author's
   *  business (as Cargo caps lints for dependencies). Errors are always shown. */
  bool dependencyWarnings = false;
  /** Emit debug-only ARC live-object diagnostics in generated code. */
  bool arcDebug = false;
  /** Emit verbose ARC retain/release/alloc/free trace lines in generated code. */
  bool arcTrace = false;
  /** Print LLVM's per-pass timing report to stderr. */
  bool timePasses = false;
  /** Write a Chrome trace (chrome://tracing, ui.perfetto.dev) of the compile here; empty: off. */
  std::string timeTraceFile{};
  /** Build AnalysisResult::index (symbol occurrences for the LSP). `run`/`compile` skip it. */
  bool buildIndex = true;
  /** `lesma build-stdlib-objects`: compile the stdlib modules the program imports into this
   *  directory instead of running or linking the program. */
  std::string writeStdlibObjectsTo{};
  /** With writeStdlibObjectsTo, for the LesmaIR backend: the file of the one stdlib module
   *  whose object this compile writes. */
  std::string stdlibObjectModule{};
  /** JIT runs: arguments after the source file, passed to the program's `main` (its argv[0] is
   *  the source file). */
  std::vector<std::string> programArgs{};
  /** `--target`: empty for the host, or a name backend::targetPlatformNamed knows (`wasm`). */
  std::string target{};
  /** Which imported modules leave their non-generic function bodies unchecked, since an object
   *  supplies their code (Typechecker::skipBodiesOf). compileProgram sets it when such objects
   *  are used, and clears allowSkippingBodies if it has to start over. */
  std::function<bool(const std::string& path, llvm::StringRef source)> skipFunctionBodiesOf{};
  bool allowSkippingBodies = true;
  /** Run the main file's `@test` functions after its top-level code (Parser::setTestMode): what
   *  `lesma test` runs each test file as. */
  bool testMode = false;
  /** The program's packages, when it is part of a project (see PackageGraph); null otherwise. */
  std::shared_ptr<const PackageGraph> packages{};
};

class Timer;
struct AnalysisResult;
struct AnalysisDiagnostic;

class Driver {
private:
  static auto baseCompile(std::unique_ptr<lesma::Options> options, bool jit) -> int;
  /** Analyze, generate and run or link one program (baseCompile without the LLVM shutdown). */
  static auto compileProgram(std::unique_ptr<lesma::Options> options, bool jit, Timer& timer)
      -> int;
  /** Run \p fn, timed as \p phase of \p fileLabel when \p timerPtr is set (Driver.cpp). */
  template <typename F>
  static void maybeTimedFile(Timer* timerPtr, const std::string& phase,
                             const std::string& fileLabel, F&& fn);
  static void displayWarnings(const AnalysisResult& result);
  /** What `-t`, `--time-trace` and `--time-passes` report once the program is compiled (and run,
   *  for `lesma run`). */
  static auto reportCompilation(Timer& timer, const std::string& timeTraceFile) -> void;
  /** A JIT-run program that calls `exit` ends the process inside compileProgram: this
   *  JitRunner exit hook reports for it (see pendingExitReport). */
  static void reportAtExit();
  struct ExitReport {
    Timer* timer;
    std::string timeTraceFile;
  };
  /** Set while a program that something must be reported for runs in the JIT. */
  static inline std::optional<ExitReport> pendingExitReport;
  /** Whether \p d is a warning in a file of a package other than the root one (hidden unless
   *  `--dependency-warnings`). */
  [[nodiscard]] static auto isDependencyWarning(const AnalysisResult& result,
                                                const AnalysisDiagnostic& d) -> bool;
  // `lesma fmt` (FormatCommand.cpp)
  [[nodiscard]] static auto normalizeNewlines(const std::string& input) -> std::string;
  [[nodiscard]] static auto isHiddenDirectory(const std::filesystem::path& path) -> bool;
  [[nodiscard]] static auto isLesmaFile(const std::filesystem::path& path) -> bool;
  static auto collectFiles(const std::vector<std::filesystem::path>& inputPaths,
                           std::vector<std::filesystem::path>& files) -> bool;

  friend auto analyze(std::unique_ptr<Options> options, Timer* phaseTimer) -> AnalysisResult;

public:
  static auto run(std::unique_ptr<lesma::Options> options) -> int;
  static auto compile(std::unique_ptr<lesma::Options> options) -> int;
  static auto formatPaths(const std::vector<std::filesystem::path>& paths, int width) -> int;
  /** Compile the stdlib's objects into \p dir (run when the compiler is built; see
   *  backend::prebuiltStdlibObjectDir). */
  static auto buildStdlibObjects(const std::string& dir, const std::string& target = "") -> int;
  /** Select the platform programs are compiled for (see Options::target); false, with the error
   *  printed, when this compiler cannot build for it. */
  static auto selectTarget(const std::string& target) -> bool;
};
} // namespace lesma
