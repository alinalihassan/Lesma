#include "SuiteWallClock.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <llvm/Support/FormatVariadic.h>
#include <llvm/Support/JSON.h>
#include <llvm/Support/Program.h>

#include "CLI/CLI.hpp"
#include "fmt/format.h"

namespace fs = std::filesystem;
namespace json = llvm::json;

namespace lesma {
namespace {

enum class ExpectExit : std::uint8_t { Zero, NonZero };

/** How one `lesma run` went: its wall time and exit code, or why there is none. */
struct RunOutcome {
  double milliseconds = 0.0;
  int exitCode = 0;
  std::string error; // "timeout", or the reason the process could not be run
};

[[nodiscard]] auto roundDigits(double x, int digits) -> double {
  const double m = std::pow(10.0, static_cast<double>(digits));
  return std::round(x * m) / m;
}

/** Appends the `.les` files of \p dir, sorted by path. */
void appendTests(fs::path const& dir, ExpectExit expect,
                 std::vector<std::pair<fs::path, ExpectExit>>& tests) {
  if (!fs::exists(dir)) {
    return;
  }
  auto const first = static_cast<std::ptrdiff_t>(tests.size());
  for (auto const& e : fs::directory_iterator(dir)) {
    if (e.is_regular_file() && e.path().extension() == ".les") {
      tests.emplace_back(e.path(), expect);
    }
  }
  std::sort(tests.begin() + first, tests.end());
}

/** Writes \p root pretty-printed, creating the directory; reports a failure on stderr. */
[[nodiscard]] auto writeJson(fs::path const& path, json::Value const& root) -> bool {
  fs::path const outPath = fs::absolute(path);
  fs::create_directories(outPath.parent_path());
  std::ofstream f(outPath);
  f << llvm::formatv("{0:2}", root).str();
  if (!f) {
    fmt::print(stderr, "error: could not write {}\n", outPath.string());
  }
  return static_cast<bool>(f);
}

/** A bar per test that ran, labelled with the file's stem. */
[[nodiscard]] auto buildVegaLiteSpec(std::string const& suite, double totalMs,
                                     std::optional<double> meanMs, json::Array const& testRows)
    -> json::Object {
  json::Array values;
  for (json::Value const& el : testRows) {
    json::Object const& row = *el.getAsObject();
    if (!row.getNumber("milliseconds").has_value()) {
      continue;
    }
    json::Object value = row;
    value["file"] = fs::path(row.getString("file")->str()).stem().string();
    values.push_back(std::move(value));
  }

  std::string const mean = meanMs ? fmt::format("{} ms/test", *meanMs) : "n/a";
  return json::Object{
      {"$schema", "https://vega.github.io/schema/vega-lite/v5.json"},
      {"title", suite == "success" ? "Lesma run() wall time per success test (ms)"
                                   : fmt::format("Lesma run() wall time ({} suite, ms)", suite)},
      {"description", fmt::format("suite total: {} ms, mean: {}", totalMs, mean)},
      {"data", json::Object{{"values", std::move(values)}}},
      {"mark", json::Object{{"type", "bar"}, {"tooltip", true}}},
      {"encoding",
       json::Object{
           {"x", json::Object{{"field", "milliseconds"},
                              {"type", "quantitative"},
                              {"title", "Wall time (ms)"}}},
           {"y",
            json::Object{
                {"field", "file"}, {"type", "nominal"}, {"sort", "-x"}, {"title", nullptr}}},
           {"tooltip",
            json::Array{json::Object{{"field", "file"}, {"type", "nominal"}, {"title", "test"}},
                        json::Object{{"field", "milliseconds"},
                                     {"type", "quantitative"},
                                     {"title", "ms"},
                                     {"format", ".2f"}}}},
       }},
      {"width", 640},
      {"height", json::Object{{"step", 12}}},
  };
}

/** Runs `lesma run --no-warnings <lesmaArgs> <testArg>` from \p repoRoot, output discarded. */
[[nodiscard]] auto runLesmaOnTest(fs::path const& lesmaExe, fs::path const& repoRoot,
                                  std::string const& testArg,
                                  std::vector<std::string> const& lesmaArgs, double timeoutSec)
    -> RunOutcome {
  std::error_code ec;
  fs::path const prevCwd = fs::current_path(ec);
  if (ec) {
    return {.error = "getcwd_failed"};
  }
  fs::current_path(repoRoot, ec);
  if (ec) {
    return {.error = "chdir_failed"};
  }

  std::string const exe = lesmaExe.generic_string();
  std::vector<llvm::StringRef> args = {exe, "run", "--no-warnings"};
  args.insert(args.end(), lesmaArgs.begin(), lesmaArgs.end());
  args.emplace_back(testArg);
  std::array<std::optional<llvm::StringRef>, 3> const redirects = {
      std::nullopt, llvm::StringRef(""), llvm::StringRef("")};

  auto const t0 = std::chrono::steady_clock::now();
  unsigned const wait = timeoutSec > 0.0 ? static_cast<unsigned>(std::ceil(timeoutSec)) : 0U;
  std::string errMsg;
  int const ret = llvm::sys::ExecuteAndWait(exe, args, std::nullopt, redirects, wait, 0, &errMsg);
  std::chrono::duration<double, std::milli> const elapsed = std::chrono::steady_clock::now() - t0;
  fs::current_path(prevCwd, ec);

  RunOutcome outcome{.milliseconds = elapsed.count(), .exitCode = ret};
  if (ret == -1) {
    outcome.error = errMsg.empty() ? "spawn_failed" : errMsg;
  } else if (ret == -2) {
    outcome.error = "timeout";
  }
  return outcome;
}

} // namespace

auto runSuiteWallClock(int argc, char** argv) -> int {
  CLI::App app{"Lesma benchmark: integration wall-clock suite"};
  std::string lesmaStr;
  std::string repoRootStr;
  std::string suite = "success";
  double timeoutSec = 120.0;
  std::string profile = "release";
  bool legacyOptFlags = false;
  std::string jsonOut;
  std::string vegaLiteOut;
  std::string ghaOut;
  bool quiet = false;

  app.add_option("lesma", lesmaStr)->required()->description("Path to lesma executable");
  app.add_option("--repo-root", repoRootStr)->description("Repository root (default: cwd)");
  app.add_option("--suite", suite)->check(CLI::IsMember({"success", "failure", "both"}));
  app.add_option("--timeout", timeoutSec);
  app.add_option("--profile", profile, "Build profile for `lesma run` (default: release)")
      ->check(CLI::IsMember({"release", "debug"}));
  app.add_flag("--legacy-opt-flags", legacyOptFlags,
               "Pass -O3 / -O0 instead (compilers from before --release)");
  app.add_option("--json-out", jsonOut)
      ->description("Write full results JSON (includes embedded vegaLite for convenience)");
  app.add_option("--vega-lite-out", vegaLiteOut)
      ->description(
          "Write a standalone Vega-Lite v5 spec ($schema included). SVG (no native canvas): "
          "npx -p vega-lite vl2svg -o chart.svg spec.vl.json. PNG: use Rust "
          "vl-convert (cargo install vl-convert; vl-convert vl2png -i spec.vl.json -o chart.png) "
          "— Node vl2png/vg2png need node-canvas/Cairo and often fail under npx alone.");
  app.add_option("--gha-benchmark-json", ghaOut)->description("Write github-action-benchmark JSON");
  app.add_flag("--quiet", quiet, "Suppress per-test stderr lines");

  try {
    // argv is `benchmark suite <args>`: parse it without the subcommand word.
    // NOLINTBEGIN(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    argv[1] = argv[0];
    app.parse(argc - 1, argv + 1);
    // NOLINTEND(cppcoreguidelines-pro-bounds-pointer-arithmetic)
  } catch (CLI::ParseError const& e) {
    return app.exit(e);
  }

  fs::path repoRoot = repoRootStr.empty() ? fs::current_path() : fs::absolute(repoRootStr);
  fs::path lesmaPath = fs::absolute(lesmaStr);
  std::vector<std::string> lesmaArgs;
  if (legacyOptFlags) {
    lesmaArgs.emplace_back(profile == "release" ? "-O3" : "-O0");
  } else if (profile == "release") {
    lesmaArgs.emplace_back("--release");
  }
  if (!fs::is_regular_file(lesmaPath)) {
    fmt::print(stderr, "error: lesma binary not found: {}\n", lesmaPath.string());
    return 2;
  }

  std::vector<std::pair<fs::path, ExpectExit>> tests;
  if (suite != "failure") {
    appendTests(repoRoot / "tests" / "lesma" / "success", ExpectExit::Zero, tests);
  }
  if (suite != "success") {
    appendTests(repoRoot / "tests" / "lesma" / "failure", ExpectExit::NonZero, tests);
  }

  json::Array testRows;
  int failures = 0;
  int okCount = 0;
  double okMs = 0.0; // sum of the rounded times of the tests that exited as expected
  double totalMs = 0.0;

  for (auto const& [path, expect] : tests) {
    std::error_code ec;
    auto const rel = fs::relative(path, repoRoot, ec);
    std::string const relStr = ec ? path.generic_string() : rel.generic_string();

    RunOutcome const run = runLesmaOnTest(lesmaPath, repoRoot, relStr, lesmaArgs, timeoutSec);
    if (!run.error.empty()) {
      ++failures;
      if (!quiet && run.error == "timeout") {
        fmt::print(stderr, "TIMEOUT {}\n", relStr);
      } else if (!quiet) {
        fmt::print(stderr, "ERROR {} ({})\n", relStr, run.error);
      }
      testRows.push_back(json::Object{{"file", relStr},
                                      {"milliseconds", nullptr},
                                      {"exit_code", nullptr},
                                      {"error", run.error}});
      continue;
    }

    totalMs += run.milliseconds;
    double const ms = roundDigits(run.milliseconds, 3);
    bool const bad = (run.exitCode == 0) != (expect == ExpectExit::Zero);
    testRows.push_back(json::Object{
        {"file", relStr}, {"milliseconds", ms}, {"exit_code", run.exitCode}, {"unexpected", bad}});
    if (!bad) {
      ++okCount;
      okMs += ms;
      continue;
    }
    ++failures;
    if (!quiet) {
      fmt::print(stderr, "UNEXPECTED exit {} (want {}) {}\n", run.exitCode,
                 expect == ExpectExit::Zero ? "0" : "non-zero", relStr);
    }
  }

  totalMs = roundDigits(totalMs, 2);
  std::optional<double> const meanMs =
      okCount == 0 ? std::nullopt : std::optional<double>(roundDigits(okMs / okCount, 3));

  if (!vegaLiteOut.empty() &&
      !writeJson(vegaLiteOut, buildVegaLiteSpec(suite, totalMs, meanMs, testRows))) {
    return 2;
  }

  if (!jsonOut.empty()) {
    json::Object vega = buildVegaLiteSpec(suite, totalMs, meanMs, testRows);
    json::Object payload{
        {"lesma", lesmaPath.generic_string()},
        {"repo_root", repoRoot.generic_string()},
        {"suite", suite},
        {"profile", profile},
        {"aggregate",
         json::Object{
             {"count", static_cast<int64_t>(tests.size())},
             {"ok_count", okCount},
             {"failures", failures},
             {"total_wall_milliseconds", totalMs},
             {"mean_milliseconds_per_test", meanMs ? json::Value(*meanMs) : json::Value(nullptr)},
         }},
        {"tests", std::move(testRows)},
        {"vegaLite", std::move(vega)},
    };
    if (!writeJson(jsonOut, std::move(payload))) {
      return 2;
    }
  }

  if (!ghaOut.empty()) {
    auto bench = [&suite](const char* metric, double value) -> json::Object {
      return json::Object{{"name", fmt::format("lesma_suite_{}_{}", suite, metric)},
                          {"unit", "millisecond"},
                          {"value", value}};
    };
    json::Object gha{
        {"tool", "customSmallerIsBetter"},
        {"output_file", fs::path(ghaOut).filename().string()},
        {"benches",
         json::Array{bench("wall_total_ms", totalMs), bench("mean_run_ms", meanMs.value_or(0.0))}},
    };
    if (!writeJson(ghaOut, std::move(gha))) {
      return 2;
    }
  }

  fmt::print("Lesma benchmark ({}): {}/{} ok, total wall {} ms, mean {}\n", suite, okCount,
             static_cast<int>(tests.size()), totalMs,
             meanMs ? fmt::format("{} ms/test", *meanMs) : "None");
  if (failures != 0 && !quiet) {
    fmt::print(stderr, "({} test(s) failed or timed out)\n", failures);
  }

  return failures != 0 ? 1 : 0;
}

} // namespace lesma
