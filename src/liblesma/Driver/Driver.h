#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <vector>

#include <llvm/Passes/OptimizationLevel.h>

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

struct Options {
  SourceType sourceType;
  std::string source;
  Debug debug = Debug::NONE;
  std::string outputFilename = "output";
  bool timer = false;
  /** When sourceType is STRING, used as the logical file path (imports, diagnostics). LSP sets
   *  this to the open document's filesystem path. */
  std::string implicitFilePath;
  /** IR optimization for codegen (compile and JIT run). Defaults to O3. */
  llvm::OptimizationLevel optimizationLevel = llvm::OptimizationLevel::O3;
  /** Emit DWARF debug info in object files (compile subcommand). */
  bool emitDebugInfo = false;
  /** When true, Driver does not print warnings to stderr (diagnostics still collected). */
  bool suppressWarnings = false;
  /** Emit debug-only ARC live-object diagnostics in generated code. */
  bool arcDebug = false;
  /** Emit verbose ARC retain/release/alloc/free trace lines in generated code. */
  bool arcTrace = false;
  /** Print LLVM's per-pass timing report to stderr. */
  bool timePasses = false;
  /** Write a Chrome trace (chrome://tracing, ui.perfetto.dev) of the compile here; empty: off. */
  std::string timeTraceFile;
  /** Build AnalysisResult::index (symbol occurrences for the LSP). `run`/`compile` skip it. */
  bool buildIndex = true;
  /** `lesma build-stdlib-objects`: compile the stdlib modules the program imports into this
   *  directory instead of running or linking the program. */
  std::string writeStdlibObjectsTo;
};

class Timer;
struct AnalysisResult;

class Driver {
private:
  static auto baseCompile(std::unique_ptr<lesma::Options> options, bool jit) -> int;
  /** Analyze, generate and run or link one program (baseCompile without the LLVM shutdown). */
  static auto compileProgram(std::unique_ptr<lesma::Options> options, bool jit, Timer& timer)
      -> int;
  /** Run \p fn, timed under \p label when \p timerPtr is set (defined in Driver.cpp). */
  template <typename F>
  static void maybeTimed(Timer* timerPtr, const std::string& label, F&& fn);
  template <typename F>
  static void maybeTimedFile(Timer* timerPtr, const std::string& phase,
                             const std::string& fileLabel, F&& fn);
  static void displayWarnings(const AnalysisResult& result);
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
   *  Codegen::prebuiltStdlibObjectDir). */
  static auto buildStdlibObjects(const std::string& dir) -> int;
};
} // namespace lesma
