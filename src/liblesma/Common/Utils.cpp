#include "Utils.h"

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <mutex>
#include <sstream>
#include <string>
#include <unordered_map>
#include <vector>

#include <llvm/Support/FileSystem.h>
#include <llvm/Support/SMLoc.h>
#include <llvm/Support/SourceMgr.h>

#include <fmt/base.h>
#include <fmt/color.h>
#include <fmt/format.h>
#include <pwd.h>
#include <unistd.h>

#include "liblesma/AST/AST.h"
#include "liblesma/Common/Stdlib.h"
#include "liblesma/Driver/AnalysisDiagnostic.h"
#include "liblesma/Driver/AnalysisResult.h"
#include "liblesma/Symbol/Value.h"

namespace lesma {
auto TerminalColor::choose(ColorChoice newChoice) -> void {
  choice.store(newChoice);
  for (std::atomic<int>& decision : decisions) {
    decision.store(-1);
  }
}

auto TerminalColor::parseChoice(std::string_view text) -> std::optional<ColorChoice> {
  if (text == "auto") {
    return ColorChoice::Auto;
  }
  if (text == "always") {
    return ColorChoice::Always;
  }
  if (text == "never") {
    return ColorChoice::Never;
  }
  return std::nullopt;
}

auto TerminalColor::enabled(std::FILE* stream) -> bool {
  bool const isStderr = stream == stderr;
  std::atomic<int>& decision = decisions.at(isStderr ? 1 : 0);
  int known = decision.load(std::memory_order_relaxed);
  if (known < 0) {
    known = decide(isStderr ? STDERR_FILENO : STDOUT_FILENO) ? 1 : 0;
    decision.store(known, std::memory_order_relaxed);
  }
  return known == 1;
}

auto TerminalColor::envFlagSet(const char* name) -> bool {
  const char* value = std::getenv(name); // NOLINT(concurrency-mt-unsafe): read-only use
  return value != nullptr && *value != '\0' && std::string_view(value) != "0";
}

auto TerminalColor::decide([[maybe_unused]] int fd) -> bool {
  switch (choice.load()) {
  case ColorChoice::Always:
    return true;
  case ColorChoice::Never:
    return false;
  case ColorChoice::Auto:
    break;
  }
  // https://no-color.org: any non-empty value turns color off.
  const char* noColor = std::getenv("NO_COLOR"); // NOLINT(concurrency-mt-unsafe)
  if (noColor != nullptr && *noColor != '\0') {
    return false;
  }
  if (envFlagSet("CLICOLOR_FORCE") || envFlagSet("FORCE_COLOR")) {
    return true;
  }
#ifdef __EMSCRIPTEN__
  return true; // the playground shows the escapes as colors
#else
  return isatty(fd) != 0;
#endif
}

auto getBasename(const std::string& filePath) -> std::string {
  if (filePath.empty()) {
    return "";
  }
  auto const sep = filePath.find_last_of("/\\");
  auto const filename = (sep == std::string::npos) ? filePath : filePath.substr(sep + 1);
  auto const dot = filename.find_last_of('.');
  return (dot == std::string::npos) ? filename : filename.substr(0, dot);
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
auto showInline(llvm::SourceMgr* srcMgr, unsigned int bufferId, llvm::SMRange span,
                const std::string& file, bool isError, const std::string& reason) -> void {
  // The SourceMgr holds every file of the program: a span from an imported module must be shown
  // against that module's buffer and path, not the one the caller assumed.
  std::string displayFile = file;
  if (span.Start.isValid()) {
    unsigned const owner = srcMgr->FindBufferContainingLoc(span.Start);
    if (owner != 0U && owner != bufferId) {
      bufferId = owner;
      displayFile = srcMgr->getMemoryBuffer(owner)->getBufferIdentifier().str();
    }
  }
  std::istringstream ifs(srcMgr->getMemoryBuffer(bufferId)->getBuffer().str());
  unsigned int lineNum = 1;
  auto color = TerminalColor::style(stderr, isError ? fg(fmt::color::red) : fg(fmt::color::yellow));
  auto accent = TerminalColor::style(stderr, fg(static_cast<fmt::color>(0x008EEA))); // 008EEA
  auto bold = TerminalColor::style(stderr, fmt::text_style(fmt::emphasis::bold));

  print(isError ? LogType::ERROR : LogType::WARNING, "");
  fmt::print(stderr, bold, "{}\n", reason);

  auto startLoc = srcMgr->getLineAndColumn(span.Start, bufferId);
  auto endLoc = srcMgr->getLineAndColumn(span.End, bufferId);
  // Blank as wide as the line number, for the gutter of the lines without one.
  std::string const gutter(int(log10(startLoc.first) + 1), ' ');
  fmt::print(stderr, accent, "{}--> ", gutter);
  fmt::print(stderr, "{}:{}:{}\n", displayFile, startLoc.first, startLoc.second);

  for (std::string line; std::getline(ifs, line);) {
    if (lineNum == startLoc.first) {
      // First line
      fmt::print(stderr, accent, "{} |\n", gutter);

      // Second line
      fmt::print(stderr, accent, "{} | ", lineNum);
      fmt::print(stderr, "{}\n", line);

      // Third line: caret width guarded to avoid underflow and huge allocations
      // when end is on a different line or end column < start column
      unsigned int caretWidth = 1;
      if (startLoc.first == endLoc.first && endLoc.second > startLoc.second) {
        caretWidth = endLoc.second - startLoc.second;
      }
      fmt::print(stderr, accent, "{} |", gutter);
      fmt::print(stderr, color | bold, "{}{}\n", std::string(startLoc.second, ' '),
                 std::string(caretWidth, '^'));

      // TODO: Support multiline
      break;
    }
    lineNum++;
  }
}

auto getHomeDir() -> std::string {
  if (const char* home = getenv("HOME"); home != nullptr) {
    return home;
  }
  if (struct passwd* pw = getpwuid(getuid()); pw != nullptr && pw->pw_dir != nullptr) {
    return pw->pw_dir;
  }
  print(LogType::WARNING, "Could not determine home directory, using current directory\n");
  return ".";
}

auto normalizeResolvedFilesystemPath(const std::string& path) -> std::string {
  // Every module, symbol declaration and stdlib check asks for the same few paths, and each
  // weakly_canonical is a realpath (a syscall per component). Absolute paths are remembered;
  // relative ones depend on the working directory.
  static std::mutex mutex;
  static std::unordered_map<std::string, std::string> normalized;
  bool const absolute = !path.empty() && path.front() == '/';
  if (absolute) {
    std::lock_guard<std::mutex> const lock(mutex);
    if (auto it = normalized.find(path); it != normalized.end()) {
      return it->second;
    }
  }
  const std::filesystem::path abs = std::filesystem::absolute(std::filesystem::path(path));
  std::error_code ec;
  std::filesystem::path norm = std::filesystem::weakly_canonical(abs, ec);
  if (ec) {
    norm = abs.lexically_normal();
  }
  std::string result = norm.string();
  if (absolute) {
    std::lock_guard<std::mutex> const lock(mutex);
    normalized.emplace(path, result);
  }
  return result;
}

auto normalizeModuleImportPath(const std::string& mainModulePath, const std::string& importPath)
    -> std::string {
  std::filesystem::path filePath(importPath);
  const std::filesystem::path resolved =
      filePath.is_absolute()
          ? filePath
          : (std::filesystem::absolute(std::filesystem::path(mainModulePath)).parent_path() /
             filePath);
  std::error_code ec;
  std::filesystem::path norm = std::filesystem::weakly_canonical(resolved, ec);
  if (ec) {
    norm = std::filesystem::absolute(resolved).lexically_normal();
  }
  return norm.string();
}

auto resolvedFuncCallIsStdlibBaseLesExit(const FuncCall* call) -> bool {
  if (call == nullptr) {
    return false;
  }
  Value* sym = call->getResolvedSymbol();
  if (sym == nullptr || sym->getName() != "exit" ||
      sym->getDeclarationKind() != ValueDeclarationKind::FUNCTION) {
    return false;
  }
  const std::string& declPath = sym->getDeclarationFilePath();
  if (declPath.empty()) {
    return false;
  }
  return Stdlib::isPrelude(declPath);
}

auto expressionCallsStdlibBaseLesExit(Expression* expr) -> bool {
  if (expr == nullptr) {
    return false;
  }
  const FuncCall* call = nullptr;
  if (auto* fc = llvm::dyn_cast_if_present<FuncCall>(expr)) {
    call = fc;
  } else if (auto* dot = llvm::dyn_cast_if_present<DotOp>(expr)) {
    call = llvm::dyn_cast_if_present<FuncCall>(dot->getRight());
  }
  return resolvedFuncCallIsStdlibBaseLesExit(call);
}

auto resolveAnalysisDiagnosticSource(const AnalysisResult& result, const AnalysisDiagnostic& d,
                                     llvm::SourceMgr*& outMgr, unsigned& outBufferId,
                                     std::string& outDisplayPath) -> void {
  if (d.spanSourceMgr != nullptr) {
    outMgr = d.spanSourceMgr.get();
    outBufferId = d.spanBufferId;
    outDisplayPath = d.spanDisplayPath;
    return;
  }
  outMgr = result.sourceMgr.get();
  outBufferId = result.mainBufferId;
  outDisplayPath = result.mainFilePath;
}

auto showAnalysisDiagnostic(const AnalysisResult& result, const AnalysisDiagnostic& d, bool isError)
    -> void {
  llvm::SourceMgr* mgr = nullptr;
  unsigned bufId = 0;
  std::string displayPath;
  resolveAnalysisDiagnosticSource(result, d, mgr, bufId, displayPath);
  if (d.span.isValid() && mgr != nullptr && bufId != 0U) {
    showInline(mgr, bufId, d.span, displayPath, isError, d.message);
  } else {
    print(isError ? LogType::ERROR : LogType::WARNING, "{}\n", std::string_view(d.message));
  }
}
} // namespace lesma