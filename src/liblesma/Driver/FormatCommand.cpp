#include <algorithm>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <unordered_set>
#include <vector>

#include "liblesma/Common/Utils.h"
#include "liblesma/Driver/Driver.h"
#include "liblesma/Formatter/SourceFormatter.h"

namespace fs = std::filesystem;

using namespace lesma;

auto Driver::normalizeNewlines(const std::string& input) -> std::string {
  std::string normalized;
  normalized.reserve(input.size());
  // `\r\n` and a lone `\r` both become `\n`.
  for (size_t i = 0; i < input.size(); ++i) {
    if (input[i] != '\r') {
      normalized.push_back(input[i]);
    } else if (i + 1U == input.size() || input[i + 1U] != '\n') {
      normalized.push_back('\n');
    }
  }
  return normalized;
}

auto Driver::isHiddenDirectory(const fs::path& path) -> bool {
  std::string const name = path.filename().string();
  return !name.empty() && name.starts_with(".");
}

auto Driver::isLesmaFile(const fs::path& path) -> bool {
  return path.has_extension() && path.extension() == ".les";
}

auto Driver::collectFiles(const std::vector<fs::path>& inputPaths, std::vector<fs::path>& files)
    -> bool {
  bool ok = true;
  auto fail = [&ok](const char* problem, const fs::path& path) -> void {
    lesma::print(LogType::ERROR, "{}: {}\n", problem, path.string());
    ok = false;
  };
  for (const fs::path& inputPath : inputPaths) {
    std::error_code errorCode;
    fs::path const path = fs::weakly_canonical(inputPath, errorCode);
    if (errorCode) {
      fail("Path not found", inputPath);
      continue;
    }
    if (fs::is_regular_file(path)) {
      if (isLesmaFile(path)) {
        files.push_back(path);
      } else {
        fail("Not a .les file", path);
      }
      continue;
    }
    if (!fs::is_directory(path)) {
      fail("Unsupported path", path);
      continue;
    }
    fs::recursive_directory_iterator iter(path, fs::directory_options::none, errorCode);
    if (errorCode) {
      fail("Could not read directory", path);
      continue;
    }
    for (; iter != fs::recursive_directory_iterator(); iter.increment(errorCode)) {
      if (errorCode) {
        fail("Could not walk directory", path);
        break;
      }
      fs::path const current = iter->path();
      if (iter->is_symlink()) {
        continue;
      }
      if (iter->is_directory() && isHiddenDirectory(current)) {
        iter.disable_recursion_pending();
        continue;
      }
      if (iter->is_regular_file() && isLesmaFile(current)) {
        files.push_back(fs::weakly_canonical(current));
      }
    }
  }
  return ok;
}

auto Driver::formatPaths(const std::vector<fs::path>& paths, int width) -> int {
  std::vector<fs::path> files;
  bool ok = collectFiles(paths, files);
  std::ranges::sort(files);
  files.erase(std::ranges::unique(files).begin(), files.end());
  bool const bestEffort =
      files.size() > 1U || std::ranges::any_of(paths, [](const fs::path& inputPath) -> bool {
        std::error_code errorCode;
        return fs::is_directory(inputPath, errorCode) && !errorCode;
      });

  for (const fs::path& path : files) {
    auto formatted = formatFile(path, width);
    if (!formatted.has_value()) {
      FormattingError const& error = formatted.error();
      if (error.span.isValid() && error.sourceMgr != nullptr && error.bufferId != 0U) {
        showInline(error.sourceMgr.get(), error.bufferId, error.span, error.filePath, true,
                   error.message);
      } else {
        lesma::print(LogType::ERROR, "{}\n", error.message);
      }
      if (!bestEffort) {
        ok = false;
      }
      continue;
    }

    std::ifstream ifs(path, std::ios::binary);
    std::string current((std::istreambuf_iterator<char>(ifs)), std::istreambuf_iterator<char>());
    if (normalizeNewlines(current) == normalizeNewlines(*formatted)) {
      continue;
    }

    fs::path tmpPath = path;
    tmpPath += ".lesmatmp";
    bool written = false;
    {
      std::ofstream ofs(tmpPath, std::ios::binary | std::ios::trunc);
      written = ofs && (ofs << *formatted);
    }
    std::error_code ec;
    if (!written) {
      lesma::print(LogType::ERROR, "Could not write file: {}\n", tmpPath.string());
    } else if (fs::rename(tmpPath, path, ec); ec) {
      lesma::print(LogType::ERROR, "Could not replace file: {} ({})\n", path.string(),
                   ec.message());
    }
    if (!written || ec) {
      fs::remove(tmpPath, ec);
      ok = false;
      continue;
    }
    lesma::print("{}\n", path.string());
  }

  return ok ? 0 : 1;
}
