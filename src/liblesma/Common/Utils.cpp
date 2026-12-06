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

#include "liblesma/AST/AST.h"
#include "liblesma/Common/Stdlib.h"
#include "liblesma/Driver/AnalysisDiagnostic.h"
#include "liblesma/Driver/AnalysisResult.h"
#include "liblesma/Symbol/Value.h"
#if !defined(_WIN32) && !defined(_WIN64)
#include <pwd.h>
#include <unistd.h>
#endif

namespace lesma {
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
  auto color = isError ? fg(fmt::color::red) : fg(fmt::color::yellow);
  auto accent = fg(static_cast<fmt::color>(0x008EEA)); // 008EEA

  print(isError ? LogType::ERROR : LogType::WARNING, "");
  fmt::print(fmt::emphasis::bold, "{}\n", reason);

  auto startLoc = srcMgr->getLineAndColumn(span.Start, bufferId);
  auto endLoc = srcMgr->getLineAndColumn(span.End, bufferId);
  // Blank as wide as the line number, for the gutter of the lines without one.
  std::string const gutter(int(log10(startLoc.first) + 1), ' ');
  fmt::print(accent, "{}--> ", gutter);
  fmt::print("{}:{}:{}\n", displayFile, startLoc.first, startLoc.second);

  for (std::string line; std::getline(ifs, line);) {
    if (lineNum == startLoc.first) {
      // First line
      fmt::print(accent, "{} |\n", gutter);

      // Second line
      fmt::print(accent, "{} | ", lineNum);
      fmt::print("{}\n", line);

      // Third line: caret width guarded to avoid underflow and huge allocations
      // when end is on a different line or end column < start column
      unsigned int caretWidth = 1;
      if (startLoc.first == endLoc.first && endLoc.second > startLoc.second) {
        caretWidth = endLoc.second - startLoc.second;
      }
      fmt::print(accent, "{} |", gutter);
      fmt::print(color | fmt::emphasis::bold, "{}{}\n", std::string(startLoc.second, ' '),
                 std::string(caretWidth, '^'));

      // TODO: Support multiline
      break;
    }
    lineNum++;
  }
}

auto getHomeDir() -> std::string {
#if defined(_WIN32) || defined(_WIN64)
  if (const char* env = getenv("USERPROFILE"); env != nullptr) {
    return env;
  }
  const char* drive = getenv("HOMEDRIVE");
  const char* path = getenv("HOMEPATH");
  if (drive != nullptr && path != nullptr) {
    return std::string(drive) + path;
  }
#else
  if (const char* home = getenv("HOME"); home != nullptr) {
    return home;
  }
  if (struct passwd* pw = getpwuid(getuid()); pw != nullptr && pw->pw_dir != nullptr) {
    return pw->pw_dir;
  }
#endif
  fmt::print(fg(fmt::color::yellow),
             "Warning: Could not determine home directory, using current directory\n");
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