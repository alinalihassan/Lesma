#include "liblesma/Package/ContentHash.h"

#include <algorithm>
#include <array>
#include <fstream>
#include <utility>
#include <vector>

#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/SHA256.h>

#include "liblesma/Package/PackageError.h"

namespace lesma {

namespace fs = std::filesystem;

auto ContentHash::hashFile(const fs::path& file) -> std::string {
  std::ifstream in(file, std::ios::binary);
  if (!in) {
    throw PackageError(PackageErrorKind::Io, "cannot read " + file.string());
  }
  llvm::SHA256 sha;
  std::array<char, 65536> buffer{};
  while (in) {
    in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
    auto const got = static_cast<std::size_t>(in.gcount());
    if (got > 0) {
      sha.update(llvm::StringRef(buffer.data(), got));
    }
  }
  if (in.bad()) {
    throw PackageError(PackageErrorKind::Io, "cannot read " + file.string());
  }
  return llvm::toHex(sha.final(), /*LowerCase=*/true);
}

auto ContentHash::ofDirectory(const fs::path& directory) -> std::string {
  std::vector<std::pair<std::string, fs::path>> files;
  std::error_code ec;
  fs::recursive_directory_iterator it(directory, fs::directory_options::none, ec);
  if (ec) {
    throw PackageError(PackageErrorKind::Io,
                       "cannot read the directory " + directory.string() + ": " + ec.message());
  }
  for (; it != fs::recursive_directory_iterator(); it.increment(ec)) {
    if (ec) {
      break;
    }
    fs::file_status const status = it->symlink_status(ec);
    if (ec) {
      break;
    }
    if (fs::is_directory(status)) {
      continue;
    }
    std::string const relative = it->path().lexically_relative(directory).generic_string();
    if (!fs::is_regular_file(status)) {
      throw PackageError(PackageErrorKind::Integrity, "cannot hash " + directory.string() + ": '" +
                                                          relative + "' is not a regular file");
    }
    if (relative.contains('\n')) {
      throw PackageError(PackageErrorKind::Integrity,
                         "cannot hash " + directory.string() + ": a file name has a newline");
    }
    files.emplace_back(relative, it->path());
  }
  if (ec) {
    throw PackageError(PackageErrorKind::Io,
                       "cannot read the directory " + directory.string() + ": " + ec.message());
  }
  std::ranges::sort(files, {}, &std::pair<std::string, fs::path>::first);
  llvm::SHA256 summary;
  for (const auto& [relative, path] : files) {
    summary.update(hashFile(path) + "  " + relative + "\n");
  }
  return std::string(PREFIX) + llvm::toHex(summary.final(), /*LowerCase=*/true);
}

auto ContentHash::isWellFormed(std::string_view text) -> bool {
  if (!text.starts_with(PREFIX) || text.size() != PREFIX.size() + 64) {
    return false;
  }
  return std::ranges::all_of(text.substr(PREFIX.size()), [](char c) -> bool {
    return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
  });
}

} // namespace lesma
