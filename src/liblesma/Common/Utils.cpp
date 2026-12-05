#include "Utils.h"

#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <sstream>
#include <string>
#include <vector>

#include <llvm/Support/FileSystem.h>
#include <llvm/Support/SMLoc.h>
#include <llvm/Support/SourceMgr.h>

#include <fmt/base.h>
#include <fmt/color.h>
#include <fmt/format.h>

#include "liblesma/AST/AST.h"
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
  fmt::print(accent, "{}--> ", std::string(int(log10(startLoc.first) + 1), ' '));
  fmt::print("{}:{}:{}\n", displayFile, startLoc.first, startLoc.second);

  for (std::string line; std::getline(ifs, line);) {
    if (lineNum == startLoc.first) {
      // First line
      fmt::print(accent, "{} |\n", std::string(int(log10(startLoc.first) + 1), ' '));

      // Second line
      fmt::print(accent, "{} | ", lineNum);
      fmt::print("{}\n", line);

      // Third line: caret width guarded to avoid underflow and huge allocations
      // when end is on a different line or end column < start column
      unsigned int caretWidth = 1;
      if (startLoc.first == endLoc.first && endLoc.second > startLoc.second) {
        caretWidth = endLoc.second - startLoc.second;
      }
      fmt::print(accent, "{} |", std::string(int(log10(startLoc.first) + 1), ' '));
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

auto getStdDir() -> std::string {
  // Like GOROOT or ZIG_LIB_DIR: an explicit override first, then the toolchain's own copy.
  static std::string const stdDir = []() -> std::string {
    if (const char* env = getenv("LESMA_STDLIB"); env != nullptr && *env != '\0') {
      return (std::filesystem::absolute(env) / "").string();
    }
    std::vector<std::filesystem::path> candidates;
    // Next to the compiler, as release archives and installs lay it out: <prefix>/bin/lesma with
    // <prefix>/stdlib (~/.lesma/bin/lesma and ~/.lesma/stdlib from get-lesma.sh).
    std::string const exe = llvm::sys::fs::getMainExecutable(
        nullptr, reinterpret_cast<void*>(&getStdDir)); // NOLINT(*-reinterpret-cast)
    if (!exe.empty()) {
      std::filesystem::path const prefix = std::filesystem::path(exe).parent_path().parent_path();
      candidates.push_back(prefix / "stdlib");
      candidates.push_back(prefix / "share" / "lesma" / "stdlib");
    }
#ifdef LESMA_SOURCE_STDLIB_DIR
    // A compiler run from its build tree reads the stdlib straight from the source tree it was
    // built from: edits apply without a rebuild, and each checkout uses its own stdlib.
    candidates.emplace_back(LESMA_SOURCE_STDLIB_DIR);
#endif
    std::error_code ec;
    for (const auto& dir : candidates) {
      if (std::filesystem::is_regular_file(dir / "base.les", ec)) {
        return (dir.lexically_normal() / "").string();
      }
    }
    fmt::print(fg(fmt::color::yellow),
               "Warning: Lesma standard library not found next to the compiler; set "
               "LESMA_STDLIB to its directory\n");
    return "stdlib/";
  }();
  return stdDir;
}

auto isStdlibSourcePath(const std::string& path) -> bool {
  if (path.empty()) {
    return false;
  }
  std::error_code ec;
  const std::filesystem::path absPath =
      std::filesystem::weakly_canonical(std::filesystem::absolute(path), ec);
  if (ec) {
    return false;
  }
  const std::filesystem::path stdRoot =
      std::filesystem::weakly_canonical(std::filesystem::absolute(getStdDir()), ec);
  if (ec) {
    return false;
  }
  if (absPath == stdRoot) {
    return true;
  }
  std::filesystem::path rel = std::filesystem::relative(absPath, stdRoot, ec);
  if (ec || rel.empty()) {
    return false;
  }
  const std::string relStr = rel.generic_string();
  return relStr.rfind("..", 0) != 0;
}

auto normalizeResolvedFilesystemPath(const std::string& path) -> std::string {
  const std::filesystem::path abs = std::filesystem::absolute(std::filesystem::path(path));
  std::error_code ec;
  std::filesystem::path norm = std::filesystem::weakly_canonical(abs, ec);
  if (ec) {
    norm = abs.lexically_normal();
  }
  return norm.string();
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
  const std::string baseLesExpected =
      std::filesystem::absolute(std::filesystem::path(getStdDir()) / "base.les")
          .lexically_normal()
          .string();
  return normalizeResolvedFilesystemPath(declPath) ==
         normalizeResolvedFilesystemPath(baseLesExpected);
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