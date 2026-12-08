#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#include "llvm/Support/SourceMgr.h"
#include <llvm/ADT/StringRef.h>
#include <llvm/Support/SMLoc.h>
#include <llvm/Support/TimeProfiler.h>

#include "fmt/color.h"
#include "fmt/core.h"

namespace lesma {
struct AnalysisDiagnostic;
struct AnalysisResult;
class Expression;
class FuncCall;
// CLEAR = no log prefix (plain output); use for version, help, etc.
enum class LogType : std::uint8_t { ERROR, WARNING, DEBUG, SUCCESS, CLEAR };
enum class CliCommand : std::uint8_t { Run, Compile, Fmt, BuildStdlibObjects, Lsp, Test };

class PackageGraph;

struct CLIOptions {
  CliCommand command = CliCommand::Run;
  std::string file;
  std::string output;
  std::vector<std::filesystem::path> fmtPaths;
  std::vector<std::string> debug;
  bool timer;
  bool jit;
  int formatWidth = 100;
  /** `--release`: optimized (-O3); otherwise a debug build (-O0). */
  bool release = false;
  /** Emit DWARF when compiling (compile subcommand -g). */
  bool emitDebugInfo = false;
  /** When true, do not print compiler warnings to stderr. */
  bool suppressWarnings = false;
  /** `--dependency-warnings`: also print warnings in other packages' files. */
  bool dependencyWarnings = false;
  /** Emit debug-only ARC live-object diagnostics in generated code. */
  bool arcDebug = false;
  /** Emit verbose ARC retain/release/alloc/free trace lines in generated code. */
  bool arcTrace = false;
  /** Print LLVM's per-pass timing report (`--time-passes`). */
  bool timePasses = false;
  /** Write a Chrome trace of the compile to this file (`--time-trace`); empty: off. */
  std::string timeTraceFile;
  /** `lesma run file.les a b` or `lesma run -- a b`: the program's own arguments (`a`, `b`). */
  std::vector<std::string> programArgs;
  /** `--target wasm`: build for WebAssembly instead of the host; empty: the host. */
  std::string target;
  /** `run --test-mode` (hidden): run the file's `@test` functions too (what `lesma test` starts).
   */
  bool testMode = false;
  /** `lesma test`: where to look for tests (`fmtPaths` is `fmt`'s), `-t`, `-j` and `--timeout`. */
  std::vector<std::filesystem::path> testPaths;
  std::string testFilter;
  unsigned testJobs = 0;
  unsigned testTimeoutMs = 5000;
  /** `run`/`compile` in a project (or of a file inside one): its packages. */
  std::shared_ptr<const PackageGraph> packages;
};

/** Smallest event (microseconds) a `--time-trace` keeps; Lesma's programs compile in
 *  milliseconds, so this is far finer than clang's 500us default. */
constexpr unsigned TIME_TRACE_GRANULARITY_US = 20U;

/** Records a worker thread's `--time-trace` events: the profiler is per thread, so a task run on
 *  a thread pool starts its own and hands it back to the process-wide trace when done. */
class ThreadTimeTrace {
private:
  bool active;

public:
  ThreadTimeTrace(bool enable, llvm::StringRef threadName) : active(enable) {
    if (active) {
      llvm::timeTraceProfilerInitialize(TIME_TRACE_GRANULARITY_US, threadName);
    }
  }
  ThreadTimeTrace(const ThreadTimeTrace&) = delete;
  ThreadTimeTrace(ThreadTimeTrace&&) = delete;
  auto operator=(const ThreadTimeTrace&) -> ThreadTimeTrace& = delete;
  auto operator=(ThreadTimeTrace&&) -> ThreadTimeTrace& = delete;
  ~ThreadTimeTrace() {
    if (active) {
      llvm::timeTraceProfilerFinishThread();
    }
  }
};

/** `--color`: whether the compiler's output (diagnostics, log prefixes) is colored. */
enum class ColorChoice : std::uint8_t { Auto, Always, Never };

/**
 * Whether the compiler colors what it prints to a stream (stdout or stderr). `Auto` (the default)
 * colors only when that stream is a terminal, unless `NO_COLOR` is set (any non-empty value: no
 * color) or `CLICOLOR_FORCE` / `FORCE_COLOR` are (non-empty and not `0`: color). `--color`
 * overrides all of them. The compiler built for the web (`__EMSCRIPTEN__`) has no terminal, and
 * the playground turns its escapes into colors, so there `Auto` colors unless `NO_COLOR` is set.
 */
class TerminalColor {
public:
  /** Set by `--color` before anything is printed. */
  static auto choose(ColorChoice choice) -> void;
  /** `auto`, `always` or `never`; nullopt for anything else. */
  [[nodiscard]] static auto parseChoice(std::string_view text) -> std::optional<ColorChoice>;
  /** Whether what goes to \p stream (stdout or stderr) is colored. */
  [[nodiscard]] static auto enabled(std::FILE* stream) -> bool;
  /** \p style when \p stream is colored, else the empty style (which prints no escape codes). */
  [[nodiscard]] static auto style(std::FILE* stream, fmt::text_style style) -> fmt::text_style {
    return enabled(stream) ? style : fmt::text_style{};
  }

private:
  /** Per stream (stdout, stderr): -1 until decided, then 0 or 1. */
  static inline std::array<std::atomic<int>, 2> decisions{-1, -1};
  static inline std::atomic<ColorChoice> choice{ColorChoice::Auto};
  [[nodiscard]] static auto decide(int fd) -> bool;
  /** An environment variable that is set to something other than empty or `0`. */
  [[nodiscard]] static auto envFlagSet(const char* name) -> bool;
};

/** Where a message of kind \p typ goes: errors and warnings (diagnostics) to stderr, as C, Rust
 *  and Swift compilers do, so a `lesma run` program's stdout is its own; the rest (`-d`, `-t`,
 *  help) to stdout. */
[[nodiscard]] inline auto streamFor(LogType typ) -> std::FILE* {
  return typ == LogType::ERROR || typ == LogType::WARNING ? stderr : stdout;
}

// Format strings are checked at compile time; pass dynamic text as an argument ("{}", text).
template <typename... Args>
void print(LogType typ, fmt::format_string<const Args&...> formatStr, const Args&... args) {
  std::FILE* out = streamFor(typ);
  auto bold = [out](fmt::color color) -> fmt::text_style {
    return TerminalColor::style(out, fg(color) | fmt::emphasis::bold);
  };
  switch (typ) {
  case LogType::ERROR:
    fmt::print(out, bold(fmt::color::red), "[-] Error: ");
    break;
  case LogType::WARNING:
    fmt::print(out, bold(fmt::color::yellow), "[!] Warning: ");
    break;
  case LogType::DEBUG:
    fmt::print(out, bold(fmt::color::medium_purple), "[?] Debug: ");
    break;
  case LogType::SUCCESS:
    fmt::print(out, bold(fmt::color::forest_green), "[+] Success: ");
    break;
  case LogType::CLEAR:
    /* no prefix */
    break;
  }
  fmt::print(out, formatStr, args...);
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
    std::string phase;
    std::optional<std::string> detailLabel;
    std::chrono::steady_clock::time_point start;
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

  /** Record the time since \p start, minus that of the measurements nested in it. */
  auto finishMeasurement(const std::string& phase, const std::string* detailLabel,
                         std::chrono::steady_clock::time_point start) -> void {
    auto elapsedMs =
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    double nestedElapsedMs = activeScopes.back().nestedElapsedMs;
    activeScopes.pop_back();
    if (!activeScopes.empty()) {
      activeScopes.back().nestedElapsedMs += elapsedMs;
    }
    double exclusiveElapsedMs = std::max(0.0, elapsedMs - nestedElapsedMs);
    total += exclusiveElapsedMs;
    recordPhaseMeasurement(phase, detailLabel, exclusiveElapsedMs);
  }

  template <typename F>
  auto measureImpl(const std::string& phase, const std::string* detailLabel, F&& func)
      -> decltype(auto) {
    llvm::TimeTraceScope const traceScope(phase, detailLabel != nullptr ? *detailLabel : "");
    auto start = std::chrono::steady_clock::now();
    activeScopes.push_back(ActiveScope{
        .nestedElapsedMs = 0,
        .phase = phase,
        .detailLabel = detailLabel != nullptr ? std::optional(*detailLabel) : std::nullopt,
        .start = start,
    });
    if constexpr (std::is_void_v<std::invoke_result_t<F>>) {
      std::forward<F>(func)();
      finishMeasurement(phase, detailLabel, start);
    } else {
      decltype(auto) result = std::forward<F>(func)();
      finishMeasurement(phase, detailLabel, start);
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

  /** Ends the measurements still running, as if each returned now, innermost first: the process
   *  is exiting inside them (a program run by the JIT called `exit`). Their `--time-trace` events
   *  end too. */
  auto finishOpenMeasurements() -> void {
    while (!activeScopes.empty()) {
      ActiveScope const scope = activeScopes.back();
      finishMeasurement(scope.phase, scope.detailLabel ? &*scope.detailLabel : nullptr,
                        scope.start);
      llvm::timeTraceProfilerEnd(); // no-op without a profiler on this thread
    }
  }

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