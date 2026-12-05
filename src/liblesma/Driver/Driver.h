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
  /** Build AnalysisResult::index (symbol occurrences for the LSP). `run`/`compile` skip it. */
  bool buildIndex = true;
};

class Driver {
private:
  static auto baseCompile(std::unique_ptr<lesma::Options> options, bool jit) -> int;

public:
  static auto run(std::unique_ptr<lesma::Options> options) -> int;
  static auto compile(std::unique_ptr<lesma::Options> options) -> int;
  static auto formatPaths(const std::vector<std::filesystem::path>& paths, int width) -> int;
};
} // namespace lesma
