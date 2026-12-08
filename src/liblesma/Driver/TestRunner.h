#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace lesma {

/** What `lesma test` was asked to do. */
struct TestOptions {
  /** Files and directories to look for tests in; empty: the current directory. */
  std::vector<std::filesystem::path> paths;
  /** Run only the tests whose name contains this (`-t`); empty: all. */
  std::string filter;
  bool release = false;
  /** Test files run at once; 0: one per processor. */
  unsigned jobs = 0;
  /** How long one test may run, in milliseconds; 0: no limit. */
  unsigned timeoutMs = 5000;
  /** The `.les` files Git does not ignore under a directory of a work tree, or nullopt where
   *  there is none (the CLI's, through libgit2). Null: directories are walked. */
  std::function<std::optional<std::vector<std::string>>(const std::string&)> listGitFiles;
};

/**
 * `lesma test`: finds the files with `@test` functions and runs each as a program in test mode
 * (`lesma run --test-mode`, Options::testMode), several at once. The program runs its top-level
 * code, then its tests, writing an event for each (the `test` module's `emit`) into its output.
 * A test that fails or crashes ends the program, so a test's failure never reaches the next one:
 * the runner starts the file again from the test after it (`LESMA_TEST_FROM`), and stops a test
 * that runs over its time the same way.
 */
class TestRunner {
public:
  explicit TestRunner(TestOptions options) : options(std::move(options)) {}

  /** Runs the tests and prints what happened; the exit code (1 if a test failed). */
  auto run() -> int;

  /** True if \p source may have a test: `@test` after a blank (or first in the file) and not
   *  followed by more of a name. Comments and strings are not told apart, so it may be wrong
   *  the other way: such a file just has no tests. */
  [[nodiscard]] static auto mentionsTestDecorator(std::string_view source) -> bool;

private:
  using Clock = std::chrono::steady_clock;

  /** A test file, and what its runs found so far. */
  struct TestFile {
    std::filesystem::path path;
    /** Relative to the current directory when it is under it. */
    std::string shownPath;
    /** What is printed for the file, built as its events arrive. */
    std::string report;
    /** The first test the next run starts from (`LESMA_TEST_FROM`). */
    size_t nextTest = 0;
    /** Tests the file registered (the `plan` event); 0 until a run reaches them. */
    size_t testCount = 0;
    unsigned runs = 0;
    bool finished = false;
    /** It did not compile, or its top-level code failed: no test could run. */
    bool error = false;
    unsigned passed = 0;
    unsigned failed = 0;
    unsigned skipped = 0;
    unsigned todo = 0;
    size_t checks = 0;
    /** The names of its failed tests, for the summary. */
    std::vector<std::string> failedTests;
    /** Its source, read for the line a failure points at. */
    std::optional<std::vector<std::string>> lines;

    [[nodiscard]] auto ranSomething() const -> bool {
      return error || passed + failed + skipped + todo > 0U;
    }
  };

  /** A `fail` event: the test is about to end the program. */
  struct Failure {
    std::string message;
    std::string location;
    size_t checks = 0;
    /** How long the test ran until it failed. */
    double milliseconds = 0.0;
  };

  /** A running program: one run of a test file. */
  struct Child {
    size_t file = 0;
    int pid = -1;
    /** The read end of the pipe its stdout and stderr write to; -1 once closed. */
    int fd = -1;
    /** Bytes read but not yet taken apart (an event may arrive in pieces). */
    std::string pending;
    /** What it printed since the last event. */
    std::string output;
    bool sawPlan = false;
    bool sawDone = false;
    /** Between a `start` event and its `pass` (or the end of the program). */
    bool inTest = false;
    size_t testIndex = 0;
    std::string testName;
    Clock::time_point testStarted;
    std::optional<Failure> failure;
    bool timedOut = false;
    /** waitpid's status once it has exited. */
    std::optional<int> exitStatus;
  };

  /** Set by SIGINT and SIGTERM: run() stops the children and returns. */
  static inline std::atomic<int> stopSignal{0};

  TestOptions options;
  std::vector<TestFile> files;
  std::vector<Child> children;
  bool color = false;
  std::string compilerPath;

  /** Fills \p files; false (with the error printed) if a path is not there. */
  auto discover() -> bool;
  /** The `.les` files under \p directory: Git's list when it has one, else a walk that skips
   *  hidden directories and `node_modules`. */
  auto listDirectory(const std::filesystem::path& directory) -> std::vector<std::filesystem::path>;
  /** Hidden directories (`.git`, `.cache`) and `node_modules` hold no tests to run. */
  [[nodiscard]] static auto isSkippedDirectory(std::string_view name) -> bool;
  [[nodiscard]] static auto shownPath(const std::filesystem::path& path) -> std::string;

  /** Starts a run of files[\p file] from its nextTest; false if it could not be started. */
  auto start(size_t file) -> bool;
  /** Reads what \p child wrote; false at the end of its output. */
  auto readFrom(Child& child) -> bool;
  /** Takes the complete events out of \p child's pending bytes (all of them at \p atEnd). */
  auto parseEvents(Child& child, bool atEnd) -> void;
  auto handleEvent(Child& child, const std::vector<std::string_view>& fields) -> void;
  /** Its program has ended: records how, and starts it again after a test that ended it. */
  auto finish(Child& child) -> void;
  /** Stops \p child's process group (its program and whatever it started). */
  static auto kill(Child& child) -> void;
  /** The milliseconds until the first running test is over its time; -1: none is running. */
  auto pollTimeout() -> int;

  /** Appends the output a test or the top-level code printed to \p file's report. */
  static auto appendOutput(TestFile& file, std::string& output) -> void;
  auto appendFailure(TestFile& file, const Child& child, const std::string& reason) -> void;
  /** "  34 |   expect(x).toBe(5)" for "path:34:3" (empty if the file or line is not there). */
  auto sourceLine(TestFile& file, std::string_view location) -> std::string;
  [[nodiscard]] auto paint(std::string_view code, std::string_view text) const -> std::string;
  [[nodiscard]] static auto formatDuration(double milliseconds) -> std::string;
  [[nodiscard]] static auto describeExit(int status) -> std::string;
  auto printSummary(Clock::time_point started) -> void;
};

} // namespace lesma
