#pragma once

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "llvm/Support/SourceMgr.h"
#include <llvm/Support/SMLoc.h>

#include "fmt/color.h"
#include "fmt/core.h"

namespace lesma {
struct AnalysisDiagnostic;
struct AnalysisResult;
class Expression;
class FuncCall;
// CLEAR = no log prefix (plain output); use for version, help, etc.
enum class LogType : std::uint8_t { ERROR, WARNING, DEBUG, SUCCESS, CLEAR };
enum class CliCommand : std::uint8_t { Run, Compile, Fmt };

struct CLIOptions {
  CliCommand command = CliCommand::Run;
  std::string file;
  std::string output;
  std::vector<std::filesystem::path> fmtPaths;
  std::vector<std::string> debug;
  bool timer;
  bool jit;
  int formatWidth = 100;
  /** Optimization level 0–3 for compile and run. */
  int optimizationLevel = 3;
  /** Emit DWARF when compiling (compile subcommand -g). */
  bool emitDebugInfo = false;
  /** When true, do not print compiler warnings to stderr. */
  bool suppressWarnings = false;
  /** Emit debug-only ARC live-object diagnostics in generated code. */
  bool arcDebug = false;
  /** Emit verbose ARC retain/release/alloc/free trace lines in generated code. */
  bool arcTrace = false;
};

// Format strings are checked at compile time; pass dynamic text as an argument ("{}", text).
template <typename... Args>
void print(LogType typ, fmt::format_string<const Args&...> formatStr, const Args&... args) {
  switch (typ) {
  case LogType::ERROR:
    fmt::print(fg(fmt::color::red) | fmt::emphasis::bold, "[-] Error: ");
    break;
  case LogType::WARNING:
    fmt::print(fg(fmt::color::yellow) | fmt::emphasis::bold, "[!] Warning: ");
    break;
  case LogType::DEBUG:
    fmt::print(fg(fmt::color::medium_purple) | fmt::emphasis::bold, "[?] Debug: ");
    break;
  case LogType::SUCCESS:
    fmt::print(fg(fmt::color::forest_green) | fmt::emphasis::bold, "[+] Success: ");
    break;
  case LogType::CLEAR:
    /* no prefix */
    break;
  }
  fmt::print(formatStr, args...);
}

template <typename... Args>
void print(fmt::format_string<const Args&...> formatStr, const Args&... args) {
  print(LogType::CLEAR, formatStr, args...);
}

// Timer class for measuring execution time of code blocks
class Timer {
private:
  struct PhaseDetail {
    std::string label;
    double elapsedMs = 0;
  };

  struct PhaseAggregate {
    double elapsedMs = 0;
    std::vector<PhaseDetail> details;
    std::unordered_map<std::string, std::size_t> detailIndexes;
  };

  struct ActiveScope {
    double nestedElapsedMs = 0;
  };

  double total = 0;
  bool enabled;
  std::vector<std::string> phaseOrder;
  std::unordered_map<std::string, PhaseAggregate> phaseAggregates;
  std::vector<ActiveScope> activeScopes;

  auto recordPhaseMeasurement(const std::string& phase, const std::string* detailLabel,
                              double elapsedMs) -> void {
    if (elapsedMs <= 0) {
      return;
    }
    if (!phaseAggregates.contains(phase)) {
      phaseOrder.push_back(phase);
    }
    auto& aggregate = phaseAggregates[phase];
    aggregate.elapsedMs += elapsedMs;
    if (detailLabel == nullptr || detailLabel->empty()) {
      return;
    }
    auto it = aggregate.detailIndexes.find(*detailLabel);
    if (it == aggregate.detailIndexes.end()) {
      aggregate.detailIndexes[*detailLabel] = aggregate.details.size();
      aggregate.details.push_back(PhaseDetail{.label = *detailLabel, .elapsedMs = elapsedMs});
      return;
    }
    aggregate.details[it->second].elapsedMs += elapsedMs;
  }

  template <typename F>
  auto measureImpl(const std::string& phase, const std::string* detailLabel, F&& func)
      -> decltype(auto) {
    auto start = std::chrono::steady_clock::now();
    activeScopes.push_back(ActiveScope{});
    if constexpr (std::is_void_v<std::invoke_result_t<F>>) {
      std::forward<F>(func)();
      auto elapsedMs =
          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
              .count();
      double nestedElapsedMs = activeScopes.back().nestedElapsedMs;
      activeScopes.pop_back();
      if (!activeScopes.empty()) {
        activeScopes.back().nestedElapsedMs += elapsedMs;
      }
      double exclusiveElapsedMs = std::max(0.0, elapsedMs - nestedElapsedMs);
      total += exclusiveElapsedMs;
      recordPhaseMeasurement(phase, detailLabel, exclusiveElapsedMs);
    } else {
      decltype(auto) result = std::forward<F>(func)();
      auto elapsedMs =
          std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start)
              .count();
      double nestedElapsedMs = activeScopes.back().nestedElapsedMs;
      activeScopes.pop_back();
      if (!activeScopes.empty()) {
        activeScopes.back().nestedElapsedMs += elapsedMs;
      }
      double exclusiveElapsedMs = std::max(0.0, elapsedMs - nestedElapsedMs);
      total += exclusiveElapsedMs;
      recordPhaseMeasurement(phase, detailLabel, exclusiveElapsedMs);
      return result;
    }
  }

public:
  explicit Timer(bool enabled) : enabled(enabled) {}

  // Measure execution time of a callable, works with both void and non-void
  // return types
  template <typename F>
  auto measure(const std::string& phase, F&& func) -> decltype(auto) {
    return measureImpl(phase, nullptr, std::forward<F>(func));
  }

  template <typename F>
  auto measureFile(const std::string& phase, const std::string& fileLabel, F&& func)
      -> decltype(auto) {
    return measureImpl(phase, &fileLabel, std::forward<F>(func));
  }

  [[nodiscard]] auto getTotal() const -> double { return total; }

  auto printReport() const -> void {
    if (enabled) {
      for (const std::string& phase : phaseOrder) {
        auto it = phaseAggregates.find(phase);
        if (it == phaseAggregates.end()) {
          continue;
        }
        print(LogType::DEBUG, "{} -> {:.2f} ms\n", phase, it->second.elapsedMs);
        for (const PhaseDetail& detail : it->second.details) {
          print(LogType::DEBUG, "  {} -> {:.2f} ms\n", detail.label, detail.elapsedMs);
        }
      }
      print(LogType::DEBUG, "Total -> {:.2f} ms\n", total);
    }
  }
};

auto showInline(llvm::SourceMgr* srcMgr, unsigned int bufferId, llvm::SMRange span,
                const std::string& file, bool isError, const std::string& reason) -> void;
/** Resolve which \c SourceMgr and buffer own \p d.span; fills \p outDisplayPath for labels. */
auto resolveAnalysisDiagnosticSource(const AnalysisResult& result, const AnalysisDiagnostic& d,
                                     llvm::SourceMgr*& outMgr, unsigned& outBufferId,
                                     std::string& outDisplayPath) -> void;
/** Print one analysis diagnostic (CLI), using the correct source buffer when set on \p d. */
auto showAnalysisDiagnostic(const AnalysisResult& result, const AnalysisDiagnostic& d, bool isError)
    -> void;
auto getBasename(const std::string& filePath) -> std::string;
/** Home directory (HOME, or the passwd entry; USERPROFILE on Windows). */
auto getHomeDir() -> std::string;
/** Standard library root, with a trailing separator: $LESMA_STDLIB, else <prefix>/stdlib (or
 *  <prefix>/share/lesma/stdlib) beside the compiler's bin/, else the source tree the compiler was
 *  built from. */
auto getStdDir() -> std::string;
/** True if \p path resolves under the stdlib root directory ([getStdDir]()). */
[[nodiscard]] auto isStdlibSourcePath(const std::string& path) -> bool;
/** Canonical absolute path for identity (matches import cache / weakly_canonical). */
[[nodiscard]] auto normalizeResolvedFilesystemPath(const std::string& path) -> std::string;
/** Resolved absolute path for an import relative to \p mainModulePath's directory. */
[[nodiscard]] auto normalizeModuleImportPath(const std::string& mainModulePath,
                                             const std::string& importPath) -> std::string;

/** True if \p call resolves to stdlib `extern exit` in base.les (declaration name + file path). */
[[nodiscard]] auto resolvedFuncCallIsStdlibBaseLesExit(const FuncCall* call) -> bool;
/** Expression is a call (possibly `mod.exit(...)`) to that stdlib exit. */
[[nodiscard]] auto expressionCallsStdlibBaseLesExit(Expression* expr) -> bool;
} // namespace lesma