#include "liblesma/Driver/TestRunner.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include <llvm/Support/FileSystem.h>
#include <llvm/Support/MemoryBuffer.h>

#include <fcntl.h>
#include <fmt/format.h>
#include <poll.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

#include "liblesma/Common/Utils.h"

// The environment the children start from.
extern char** environ; // NOLINT(readability-redundant-declaration)

namespace fs = std::filesystem;

using namespace lesma;

auto TestRunner::shownPath(const fs::path& path) -> std::string {
  std::error_code ec;
  fs::path const relative = path.lexically_relative(fs::current_path(ec));
  if (!ec && !relative.empty() && !relative.string().starts_with("..")) {
    return relative.string();
  }
  return path.string();
}

auto TestRunner::mentionsTestDecorator(std::string_view source) -> bool {
  constexpr std::string_view DECORATOR = "@test";
  for (size_t at = source.find(DECORATOR); at != std::string_view::npos;
       at = source.find(DECORATOR, at + 1U)) {
    char const before = at == 0U ? '\n' : source[at - 1U];
    size_t const after = at + DECORATOR.size();
    char const next = after < source.size() ? source[after] : '\n';
    bool const continuesName = (std::isalnum(static_cast<unsigned char>(next)) != 0) || next == '_';
    if ((before == '\n' || before == ' ' || before == '\t' || before == '\r') && !continuesName) {
      return true;
    }
  }
  return false;
}

#ifdef __EMSCRIPTEN__

auto TestRunner::run() -> int {
  lesma::print(LogType::ERROR, "lesma test starts processes, which a browser cannot\n");
  return 1;
}

#else

auto TestRunner::isSkippedDirectory(std::string_view name) -> bool {
  return (name.starts_with(".") && name != "." && name != "..") || name == "node_modules";
}

auto TestRunner::listDirectory(const fs::path& directory) -> std::vector<fs::path> {
  std::vector<fs::path> found;
  if (options.listGitFiles) {
    if (auto listed = options.listGitFiles(directory.string())) {
      for (const std::string& file : *listed) {
        fs::path const path(file);
        fs::path const relative = path.lexically_relative(directory);
        if (std::ranges::none_of(relative.parent_path(), [](const fs::path& part) {
              return isSkippedDirectory(part.string());
            })) {
          found.push_back(path);
        }
      }
      return found;
    }
  }
  std::error_code ec;
  fs::recursive_directory_iterator iter(directory, fs::directory_options::none, ec);
  for (; !ec && iter != fs::recursive_directory_iterator(); iter.increment(ec)) {
    std::string const name = iter->path().filename().string();
    if (iter->is_directory(ec)) {
      if (isSkippedDirectory(name)) {
        iter.disable_recursion_pending();
      }
      continue;
    }
    if (iter->path().extension() == ".les" && iter->is_regular_file(ec)) {
      found.push_back(iter->path());
    }
  }
  return found;
}

auto TestRunner::discover() -> bool {
  std::vector<fs::path> paths = options.paths;
  if (paths.empty()) {
    paths.push_back(fs::current_path());
  }
  std::vector<fs::path> testFiles;
  for (const fs::path& given : paths) {
    std::error_code ec;
    fs::path const path = fs::weakly_canonical(fs::absolute(given), ec);
    if (ec || !fs::exists(path, ec)) {
      lesma::print(LogType::ERROR, "{}: no such file or directory\n", given.string());
      return false;
    }
    if (!fs::is_directory(path, ec)) {
      // A file named on the command line is run whatever it holds.
      testFiles.push_back(path);
      continue;
    }
    for (const fs::path& candidate : listDirectory(path)) {
      auto buffer = llvm::MemoryBuffer::getFile(candidate.string(), /*IsText=*/false,
                                                /*RequiresNullTerminator=*/false);
      if (buffer && mentionsTestDecorator((*buffer)->getBuffer())) {
        testFiles.push_back(candidate.lexically_normal());
      }
    }
  }
  std::ranges::sort(testFiles);
  auto [first, last] = std::ranges::unique(testFiles);
  testFiles.erase(first, last);
  for (fs::path& path : testFiles) {
    TestFile file;
    file.shownPath = shownPath(path);
    file.path = std::move(path);
    files.push_back(std::move(file));
  }
  return true;
}

auto TestRunner::start(size_t file) -> bool {
  TestFile& testFile = files[file];
  ++testFile.runs;
  std::array<int, 2> pipeEnds{};
  if (pipe(pipeEnds.data()) != 0) {
    lesma::print(LogType::ERROR, "cannot start {}: {}\n", testFile.shownPath, std::strerror(errno));
    return false;
  }
  // Neither end may leak into the other children: each one's output ends when it does.
  for (int const end : pipeEnds) {
    fcntl(end, F_SETFD, FD_CLOEXEC);
  }
  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_addopen(&actions, STDIN_FILENO, "/dev/null", O_RDONLY, 0);
  posix_spawn_file_actions_adddup2(&actions, pipeEnds[1], STDOUT_FILENO);
  posix_spawn_file_actions_adddup2(&actions, pipeEnds[1], STDERR_FILENO);
  posix_spawnattr_t attributes;
  posix_spawnattr_init(&attributes);
  // A group of its own: a test that runs over its time is stopped with what it started.
  posix_spawnattr_setflags(&attributes, POSIX_SPAWN_SETPGROUP);
  posix_spawnattr_setpgroup(&attributes, 0);

  std::vector<std::string> arguments{compilerPath, "run", "--test-mode"};
  if (options.release) {
    arguments.emplace_back("--release");
  }
  arguments.push_back(testFile.path.string());
  std::vector<std::string> environment;
  for (char** variable = environ; variable != nullptr && *variable != nullptr; ++variable) {
    std::string_view const entry(*variable);
    if (!entry.starts_with("LESMA_TEST_FROM=") && !entry.starts_with("LESMA_TEST_FILTER=")) {
      environment.emplace_back(entry);
    }
  }
  environment.push_back(fmt::format("LESMA_TEST_FROM={}", testFile.nextTest));
  if (!options.filter.empty()) {
    environment.push_back("LESMA_TEST_FILTER=" + options.filter);
  }
  auto pointers = [](std::vector<std::string>& strings) {
    std::vector<char*> out;
    out.reserve(strings.size() + 1U);
    for (std::string& text : strings) {
      out.push_back(text.data());
    }
    out.push_back(nullptr);
    return out;
  };
  std::vector<char*> argv = pointers(arguments);
  std::vector<char*> envp = pointers(environment);
  pid_t pid = -1;
  int const spawned =
      posix_spawn(&pid, compilerPath.c_str(), &actions, &attributes, argv.data(), envp.data());
  posix_spawn_file_actions_destroy(&actions);
  posix_spawnattr_destroy(&attributes);
  close(pipeEnds[1]);
  if (spawned != 0) {
    close(pipeEnds[0]);
    lesma::print(LogType::ERROR, "cannot start {}: {}\n", compilerPath, std::strerror(spawned));
    return false;
  }
  Child child;
  child.file = file;
  child.pid = pid;
  child.fd = pipeEnds[0];
  children.push_back(std::move(child));
  return true;
}

auto TestRunner::readFrom(Child& child) -> bool {
  std::array<char, 65536> buffer{};
  ssize_t const count = read(child.fd, buffer.data(), buffer.size());
  if (count < 0 && (errno == EINTR || errno == EAGAIN)) {
    return true;
  }
  if (count <= 0) {
    parseEvents(child, true);
    close(child.fd);
    child.fd = -1;
    return false;
  }
  child.pending.append(buffer.data(), static_cast<size_t>(count));
  parseEvents(child, false);
  return true;
}

auto TestRunner::parseEvents(Child& child, bool atEnd) -> void {
  // SOH "lesma-test" (US field)* RS; see the `test` module's emit().
  constexpr std::string_view EVENT_START = "\x01lesma-test";
  std::string& pending = child.pending;
  size_t at = 0;
  while (at < pending.size()) {
    size_t const start = pending.find('\x01', at);
    if (start == std::string::npos) {
      child.output.append(pending, at);
      at = pending.size();
      break;
    }
    child.output.append(pending, at, start - at);
    std::string_view const rest = std::string_view(pending).substr(start);
    if (rest.size() < EVENT_START.size() && EVENT_START.starts_with(rest) && !atEnd) {
      at = start; // the start of an event: wait for the rest
      break;
    }
    if (!rest.starts_with(EVENT_START)) {
      child.output.push_back('\x01');
      at = start + 1U;
      continue;
    }
    size_t const end = pending.find('\x1e', start);
    if (end == std::string::npos) {
      if (atEnd) {
        child.output.append(pending, start);
        at = pending.size();
      } else {
        at = start;
      }
      break;
    }
    std::vector<std::string_view> fields;
    std::string_view body = std::string_view(pending).substr(start + EVENT_START.size(),
                                                             end - start - EVENT_START.size());
    while (body.starts_with('\x1f')) {
      body.remove_prefix(1U);
      size_t const next = body.find('\x1f');
      fields.push_back(body.substr(0, next));
      body.remove_prefix(next == std::string_view::npos ? body.size() : next);
    }
    if (!fields.empty()) {
      handleEvent(child, fields);
    }
    at = end + 1U;
  }
  pending.erase(0, at);
}

auto TestRunner::handleEvent(Child& child, const std::vector<std::string_view>& fields) -> void {
  TestFile& file = files[child.file];
  std::string_view const kind = fields[0];
  auto number = [&](size_t index) -> size_t {
    return index < fields.size() ? std::strtoull(std::string(fields[index]).c_str(), nullptr, 10)
                                 : 0U;
  };
  auto field = [&](size_t index) -> std::string {
    return index < fields.size() ? std::string(fields[index]) : std::string{};
  };
  if (kind == "plan") {
    child.sawPlan = true;
    file.testCount = number(1);
    // The top-level code's output (and the compiler's warnings), once: a run that starts again
    // after a failed test prints them again.
    if (file.runs == 1U) {
      appendOutput(file, child.output);
    }
    child.output.clear();
  } else if (kind == "start") {
    appendOutput(file, child.output);
    child.inTest = true;
    child.testIndex = number(1);
    child.testName = field(2);
    child.testStarted = Clock::now();
    child.failure.reset();
  } else if (kind == "pass") {
    appendOutput(file, child.output);
    double const milliseconds = static_cast<double>(number(2)) / 1e6;
    file.report += fmt::format("{} {} {}\n", paint("32", "✓"), child.testName,
                               paint("2", "[" + formatDuration(milliseconds) + "]"));
    ++file.passed;
    file.checks += number(3);
    file.nextTest = child.testIndex + 1U;
    child.inTest = false;
  } else if (kind == "fail") {
    child.failure = Failure{.message = field(1),
                            .location = field(2),
                            .checks = number(3),
                            .milliseconds = static_cast<double>(number(4)) / 1e6};
  } else if (kind == "skip" || kind == "todo") {
    appendOutput(file, child.output);
    bool const skip = kind == "skip";
    file.report += fmt::format("{} {}\n", paint(skip ? "33" : "35", skip ? "»" : "✎"),
                               paint("2", field(2) + (skip ? " (skip)" : " (todo)")));
    ++(skip ? file.skipped : file.todo);
    file.nextTest = number(1) + 1U;
  } else if (kind == "done") {
    appendOutput(file, child.output);
    child.sawDone = true;
    file.nextTest = file.testCount;
  }
}

auto TestRunner::appendOutput(TestFile& file, std::string& output) -> void {
  if (output.empty()) {
    return;
  }
  file.report += output;
  if (!output.ends_with('\n')) {
    file.report += '\n';
  }
  output.clear();
}

auto TestRunner::sourceLine(TestFile& file, std::string_view location) -> std::string {
  // "path:line:column"; the path may hold ':' itself.
  size_t const columnColon = location.rfind(':');
  size_t const lineColon =
      columnColon == std::string_view::npos ? columnColon : location.rfind(':', columnColon - 1U);
  if (lineColon == std::string_view::npos) {
    return {};
  }
  std::string const path(location.substr(0, lineColon));
  size_t const line = std::strtoull(
      std::string(location.substr(lineColon + 1U, columnColon - lineColon - 1U)).c_str(), nullptr,
      10);
  std::error_code ec;
  if (line == 0U || !fs::equivalent(path, file.path, ec)) {
    return {};
  }
  if (!file.lines.has_value()) {
    file.lines.emplace();
    if (auto buffer = llvm::MemoryBuffer::getFile(file.path.string())) {
      std::string_view text = (*buffer)->getBuffer();
      while (!text.empty()) {
        size_t const end = text.find('\n');
        file.lines->emplace_back(text.substr(0, end));
        text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1U);
      }
    }
  }
  if (line > file.lines->size()) {
    return {};
  }
  return fmt::format("  {} {}", paint("2", fmt::format("{} |", line)), (*file.lines)[line - 1U]);
}

auto TestRunner::appendFailure(TestFile& file, const Child& child, const std::string& reason)
    -> void {
  double const milliseconds =
      child.failure.has_value()
          ? child.failure->milliseconds
          : std::chrono::duration<double, std::milli>(Clock::now() - child.testStarted).count();
  file.report += fmt::format("{} {} {}\n", paint("31", "✗"), paint("31", child.testName),
                             paint("2", "[" + formatDuration(milliseconds) + "]"));
  ++file.failed;
  file.failedTests.push_back(child.testName);
  auto indented = [&](std::string_view text) {
    while (!text.empty()) {
      size_t const end = text.find('\n');
      std::string_view const line = text.substr(0, end);
      file.report += line.empty() ? "\n" : fmt::format("  {}\n", line);
      text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1U);
    }
  };
  if (child.failure.has_value()) {
    file.checks += child.failure->checks;
    indented(child.failure->message);
    file.report += '\n';
    std::string location = child.failure->location;
    if (size_t const lineColon = location.rfind(':', location.rfind(':') - 1U);
        lineColon != std::string::npos) {
      location = shownPath(location.substr(0, lineColon)) + location.substr(lineColon);
    }
    file.report += fmt::format("  {} {}\n", paint("2", "at"), location);
    if (std::string const source = sourceLine(file, child.failure->location); !source.empty()) {
      file.report += "  " + source + "\n";
    }
  } else {
    indented(reason);
  }
  file.report += '\n';
}

auto TestRunner::kill(Child& child) -> void {
  if (child.pid > 0) {
    ::kill(-child.pid, SIGKILL);
  }
}

auto TestRunner::describeExit(int status) -> std::string {
  if (WIFSIGNALED(status)) {
    int const signal = WTERMSIG(status);
    char const* name = strsignal(signal);
    return fmt::format("signal {}: {}", signal, name != nullptr ? name : "unknown");
  }
  return fmt::format("exit code {}", WEXITSTATUS(status));
}

auto TestRunner::finish(Child& child) -> void {
  TestFile& file = files[child.file];
  // Not const: macOS's wait macros cast `&status` to `int *` (-Wcast-qual on a const one).
  int status = child.exitStatus.value_or(0);
  appendOutput(file, child.output);
  if (child.inTest) {
    std::string const reason =
        child.timedOut ? fmt::format("timed out after {} ms (--timeout)", options.timeoutMs)
        : WIFSIGNALED(status)
            ? fmt::format("the test crashed ({})", describeExit(status))
            : fmt::format("the test ended the program ({})", describeExit(status));
    appendFailure(file, child, reason);
    file.nextTest = child.testIndex + 1U;
  } else if (!child.sawPlan) {
    file.error = true;
    file.finished = true;
    file.report += fmt::format("{} {} stopped before its tests ran ({})\n", paint("31", "error:"),
                               file.shownPath, describeExit(status));
    return;
  } else if (!child.sawDone || status != 0) {
    file.error = true;
    file.finished = true;
    file.report += fmt::format("{} {} stopped outside its tests ({})\n", paint("31", "error:"),
                               file.shownPath, describeExit(status));
    return;
  }
  if (child.sawDone || file.nextTest >= file.testCount) {
    file.finished = true;
    return;
  }
  // The test ended the program: the rest of the file's tests run in a new one.
  if (!start(child.file)) {
    file.error = true;
    file.finished = true;
  }
}

auto TestRunner::pollTimeout() -> int {
  int timeout = -1;
  if (options.timeoutMs == 0U) {
    return timeout;
  }
  auto const now = Clock::now();
  for (const Child& child : children) {
    if (!child.inTest || child.timedOut) {
      continue;
    }
    auto const deadline = child.testStarted + std::chrono::milliseconds(options.timeoutMs);
    auto const left = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
    int const wait = static_cast<int>(std::max<int64_t>(0, left.count()) + 1);
    timeout = timeout < 0 ? wait : std::min(timeout, wait);
  }
  return timeout;
}

auto TestRunner::paint(std::string_view code, std::string_view text) const -> std::string {
  if (!color) {
    return std::string(text);
  }
  return fmt::format("\x1b[{}m{}\x1b[0m", code, text);
}

auto TestRunner::formatDuration(double milliseconds) -> std::string {
  if (milliseconds >= 1000.0) {
    return fmt::format("{:.2f}s", milliseconds / 1000.0);
  }
  return fmt::format("{:.2f}ms", milliseconds);
}

auto TestRunner::printSummary(Clock::time_point started) -> void {
  unsigned passed = 0;
  unsigned failed = 0;
  unsigned skipped = 0;
  unsigned todo = 0;
  unsigned errors = 0;
  size_t checks = 0;
  for (const TestFile& file : files) {
    passed += file.passed;
    failed += file.failed;
    skipped += file.skipped;
    todo += file.todo;
    errors += file.error ? 1U : 0U;
    checks += file.checks;
  }
  // Failures again at the end, where a long run is read from.
  if (failed + errors > 0U && files.size() > 1U) {
    std::string list;
    for (const TestFile& file : files) {
      for (const std::string& name : file.failedTests) {
        list +=
            fmt::format("{} {} {} {}\n", paint("31", "✗"), file.shownPath, paint("2", ">"), name);
      }
      if (file.error) {
        list += fmt::format("{} {} {}\n", paint("31", "✗"), file.shownPath, paint("2", "(error)"));
      }
    }
    std::fputs(("\n" + list).c_str(), stdout);
  }
  std::string summary = "\n";
  summary += fmt::format(" {} pass\n", paint(passed > 0U ? "32" : "2", std::to_string(passed)));
  if (skipped > 0U) {
    summary += fmt::format(" {} skip\n", paint("33", std::to_string(skipped)));
  }
  if (todo > 0U) {
    summary += fmt::format(" {} todo\n", paint("35", std::to_string(todo)));
  }
  summary += fmt::format(" {} fail\n", paint(failed > 0U ? "31" : "2", std::to_string(failed)));
  if (errors > 0U) {
    summary +=
        fmt::format(" {} error{}\n", paint("31", std::to_string(errors)), errors == 1U ? "" : "s");
  }
  summary += fmt::format(" {} check{}\n", checks, checks == 1U ? "" : "s");
  unsigned const tests = passed + failed + skipped + todo;
  size_t const ranFiles = static_cast<size_t>(
      std::ranges::count_if(files, [](const TestFile& file) { return file.ranSomething(); }));
  double const milliseconds =
      std::chrono::duration<double, std::milli>(Clock::now() - started).count();
  summary +=
      fmt::format("Ran {} test{} across {} file{}. {}\n", tests, tests == 1U ? "" : "s", ranFiles,
                  ranFiles == 1U ? "" : "s", paint("2", "[" + formatDuration(milliseconds) + "]"));
  std::fputs(summary.c_str(), stdout);
}

auto TestRunner::run() -> int {
  auto const started = Clock::now();
  char const* noColor = std::getenv("NO_COLOR");
  color = isatty(STDOUT_FILENO) != 0 && (noColor == nullptr || noColor[0] == '\0');
  compilerPath = llvm::sys::fs::getMainExecutable(nullptr, nullptr);
  if (!discover()) {
    return 1;
  }
  if (files.empty()) {
    lesma::print(LogType::ERROR, "No tests found: a test is a function marked @test, in a .les "
                                 "file under the current directory or a path given\n");
    return 1;
  }
  unsigned const processors = std::max(1U, std::thread::hardware_concurrency());
  size_t const jobs =
      std::min<size_t>(files.size(), options.jobs == 0U ? processors : options.jobs);

  // Ctrl-C: the children are in groups of their own, so they are stopped here.
  struct sigaction stop{};
  stop.sa_handler = [](int signal) { stopSignal = signal; };
  sigemptyset(&stop.sa_mask);
  sigaction(SIGINT, &stop, nullptr);
  sigaction(SIGTERM, &stop, nullptr);

  size_t nextFile = 0;
  size_t nextReport = 0;
  while (nextReport < files.size()) {
    while (children.size() < jobs && nextFile < files.size()) {
      if (!start(nextFile)) {
        files[nextFile].error = true;
        files[nextFile].finished = true;
      }
      ++nextFile;
    }
    // Whatever finished, in the order of the files.
    while (nextReport < files.size() && files[nextReport].finished) {
      TestFile& file = files[nextReport++];
      if (!file.ranSomething()) {
        continue; // `@test` only in a comment or a string, or no test matched the filter
      }
      std::string_view report = file.report;
      while (report.ends_with("\n\n")) {
        report.remove_suffix(1U);
      }
      std::fputs(fmt::format("\n{}:\n{}", paint("1", file.shownPath), report).c_str(), stdout);
      std::fflush(stdout);
    }
    if (children.empty()) {
      continue;
    }

    std::vector<pollfd> watched;
    watched.reserve(children.size());
    for (const Child& child : children) {
      watched.push_back(pollfd{.fd = child.fd, .events = POLLIN, .revents = 0});
    }
    // A program whose output has ended is waited for (waitpid below) a few milliseconds at a
    // time, and one that has exited while something it started holds its output open is
    // noticed within a fifth of a second.
    bool const exiting = std::ranges::any_of(
        children, [](const Child& child) { return child.fd < 0 && !child.exitStatus; });
    int const timeout = pollTimeout();
    int const ready = poll(watched.data(), watched.size(),
                           std::min(timeout < 0 ? 200 : timeout, exiting ? 2 : 200));
    if (stopSignal != 0) {
      for (Child& child : children) {
        kill(child);
      }
      std::fputs("\n", stdout);
      return 128 + stopSignal;
    }
    if (ready < 0 && errno != EINTR) {
      lesma::print(LogType::ERROR, "poll: {}\n", std::strerror(errno));
      return 1;
    }
    for (size_t i = 0; i < children.size(); ++i) {
      Child& child = children[i];
      if (child.fd >= 0 && (watched[i].revents & (POLLIN | POLLHUP | POLLERR)) != 0) {
        readFrom(child);
      }
      if (!child.exitStatus.has_value()) {
        int status = 0;
        if (waitpid(child.pid, &status, WNOHANG) == child.pid) {
          child.exitStatus = status;
        }
      }
      if (child.exitStatus.has_value() && child.fd >= 0) {
        // It has exited, but its output is still open (something it started holds it): take
        // what is there without waiting, and stop the rest.
        while (child.fd >= 0) {
          pollfd probe{.fd = child.fd, .events = POLLIN, .revents = 0};
          if (poll(&probe, 1, 0) <= 0 || !readFrom(child)) {
            break;
          }
        }
        kill(child);
        if (child.fd >= 0) {
          close(child.fd);
          child.fd = -1;
        }
      }
    }
    // Tests over their time.
    if (options.timeoutMs != 0U) {
      auto const now = Clock::now();
      for (Child& child : children) {
        if (child.inTest && !child.timedOut &&
            now - child.testStarted >= std::chrono::milliseconds(options.timeoutMs)) {
          child.timedOut = true;
          kill(child);
        }
      }
    }
    // Finished runs (finish may start the next run of the file, which is added at the end).
    std::vector<Child> ended;
    for (auto it = children.begin(); it != children.end();) {
      if (it->fd < 0 && it->exitStatus.has_value()) {
        ended.push_back(std::move(*it));
        it = children.erase(it);
      } else {
        ++it;
      }
    }
    for (Child& child : ended) {
      finish(child);
    }
  }
  if (!options.filter.empty() &&
      std::ranges::none_of(files, [](const TestFile& file) { return file.ranSomething(); })) {
    lesma::print(LogType::ERROR, "No test name contains \"{}\" (-t)\n", options.filter);
    return 1;
  }
  printSummary(started);
  bool const failed = std::ranges::any_of(
      files, [](const TestFile& file) { return file.failed > 0U || file.error; });
  return failed ? 1 : 0;
}

#endif // __EMSCRIPTEN__
