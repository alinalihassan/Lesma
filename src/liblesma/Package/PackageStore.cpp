#include "liblesma/Package/PackageStore.h"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <utility>

#include <llvm/ADT/SmallString.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/raw_ostream.h>

#include "liblesma/Common/Utils.h"
#include "liblesma/Package/ContentHash.h"
#include "liblesma/Package/GitHubSource.h"
#include "liblesma/Package/PackageError.h"

namespace lesma {

namespace fs = std::filesystem;

PackageStore::PackageStore(fs::path root, GitHubSource* source, ArchiveLimits limits)
    : storeRoot(std::move(root)), source(source), limits(limits) {}

auto PackageStore::defaultRoot() -> fs::path {
  std::string const name(ROOT_ENV);
  if (const char* dir = std::getenv(name.c_str()); dir != nullptr && *dir != '\0') {
    return dir;
  }
  return fs::path(getHomeDir()) / ".lesma" / "packages";
}

auto PackageStore::label(const PackageId& package, const SemVer& version) -> std::string {
  return package.str() + "@" + version.str();
}

auto PackageStore::packageDirectory(const PackageId& package, const SemVer& version) const
    -> fs::path {
  return storeRoot / package.owner() / (package.repo() + "@" + version.str());
}

auto PackageStore::infoPath(const PackageId& package, const SemVer& version) const -> fs::path {
  return storeRoot / package.owner() / (package.repo() + "@" + version.str() + ".info");
}

auto PackageStore::isCommitId(std::string_view text) -> bool {
  return (text.size() == 40 || text.size() == 64) && std::ranges::all_of(text, [](char c) -> bool {
           return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
         });
}

auto PackageStore::readInfo(const fs::path& path) -> std::optional<Info> {
  std::ifstream in(path);
  if (!in) {
    return std::nullopt;
  }
  Info info;
  std::string line;
  while (std::getline(in, line)) {
    std::size_t const space = line.find(' ');
    if (space == std::string::npos) {
      continue;
    }
    std::string const key = line.substr(0, space);
    std::string value = line.substr(space + 1);
    if (key == "hash") {
      info.hash = std::move(value);
    } else if (key == "commit") {
      info.commit = std::move(value);
    } else if (key == "tag") {
      info.tag = std::move(value);
    }
  }
  if (!ContentHash::isWellFormed(info.hash)) {
    return std::nullopt;
  }
  return info;
}

auto PackageStore::writeInfo(const fs::path& path, const Info& info) -> void {
  // Written whole under another name and renamed, so a reader sees the old file or the new one.
  llvm::SmallString<256> temporary;
  int fd = -1;
  if (llvm::sys::fs::createUniqueFile(path.string() + ".tmp-%%%%%%", fd, temporary)) {
    throw PackageError(PackageErrorKind::Io, "cannot write " + path.string());
  }
  {
    llvm::raw_fd_ostream out(fd, /*shouldClose=*/true);
    out << "hash " << info.hash << "\n";
    if (!info.commit.empty()) {
      out << "commit " << info.commit << "\n";
    }
    if (!info.tag.empty()) {
      out << "tag " << info.tag << "\n";
    }
    out.close();
    if (out.has_error()) {
      out.clear_error();
      fs::remove(temporary.str().str());
      throw PackageError(PackageErrorKind::Io, "cannot write " + path.string());
    }
  }
  if (std::rename(temporary.c_str(), path.c_str()) != 0) {
    int const error = errno;
    fs::remove(temporary.str().str());
    throw PackageError(PackageErrorKind::Io,
                       "cannot write " + path.string() + ": " + std::strerror(error));
  }
}

auto PackageStore::find(const PackageId& package, const SemVer& version) const
    -> std::optional<StoredPackage> {
  fs::path const directory = packageDirectory(package, version);
  std::error_code ec;
  if (!fs::is_directory(directory, ec)) {
    return std::nullopt;
  }
  std::optional<Info> info = readInfo(infoPath(package, version));
  if (!info) {
    // Extracted by a process that stopped before recording it, or the record was removed:
    // the directory is complete (it was renamed into place whole), so hash it again.
    info = Info{.hash = ContentHash::ofDirectory(directory), .commit = {}, .tag = {}};
    try {
      writeInfo(infoPath(package, version), *info);
    } catch (const PackageError&) { // NOLINT(bugprone-empty-catch)
      // A read-only store still works; it hashes again next time.
    }
  }
  return StoredPackage{.package = package,
                       .version = version,
                       .directory = directory,
                       .contentHash = info->hash,
                       .commit = info->commit,
                       .tag = info->tag,
                       .downloaded = false,
                       .skipped = {}};
}

auto PackageStore::checkExpectedHash(const FetchRequest& request, const std::string& actual,
                                     const fs::path& where, bool stored) -> void {
  if (!request.expectedHash.has_value() || *request.expectedHash == actual) {
    return;
  }
  std::string message = "content hash mismatch for " + label(request.package, request.version) +
                        "\n  expected: " + *request.expectedHash + "\n  " +
                        (stored ? "stored:   " : "download: ") + actual + "\n";
  if (stored) {
    message += "The copy in the package store (" + where.string() +
               ") is not the one the lockfile recorded. If the lockfile is right, delete that "
               "directory to download the package again.";
  } else {
    message += "The downloaded files are not the ones the lockfile recorded: the tag may have "
               "been moved or the repository's history rewritten. Nothing was installed; the "
               "download is kept in " +
               where.string() + " for inspection.";
  }
  throw PackageError(PackageErrorKind::Integrity, message);
}

auto PackageStore::fetch(const FetchRequest& request) -> StoredPackage {
  if (auto stored = find(request.package, request.version)) {
    checkExpectedHash(request, stored->contentHash, stored->directory, /*stored=*/true);
    return *stored;
  }
  if (request.offline) {
    throw PackageError(PackageErrorKind::Offline,
                       label(request.package, request.version) + " is not in the package store (" +
                           packageDirectory(request.package, request.version).string() +
                           ") and downloads are off (offline)");
  }
  if (source == nullptr) {
    throw PackageError(PackageErrorKind::Unavailable,
                       label(request.package, request.version) +
                           " is not in the package store and this store cannot download");
  }
  std::string commit = request.commit;
  std::string tag;
  if (!commit.empty() && !isCommitId(commit)) {
    throw PackageError(PackageErrorKind::Invalid, "'" + commit + "' is not a commit id (for " +
                                                      label(request.package, request.version) +
                                                      ")");
  }
  if (commit.empty()) {
    std::vector<TaggedVersion> const published = source->versions(request.package);
    auto it = std::ranges::find_if(published, [&](const TaggedVersion& candidate) -> bool {
      return candidate.version == request.version;
    });
    if (it == published.end()) {
      std::string available;
      for (const TaggedVersion& candidate : published) {
        available += (available.empty() ? "" : ", ") + candidate.version.str();
      }
      throw PackageError(PackageErrorKind::NotFound,
                         request.package.str() + " has no version " + request.version.str() +
                             (available.empty() ? " (it has no tags named vX.Y.Z)"
                                                : " (published: " + available + ")"));
    }
    commit = it->commit;
    tag = it->tag;
  }
  return download(request, commit, tag);
}

auto PackageStore::download(const FetchRequest& request, const std::string& commit,
                            const std::string& tag) -> StoredPackage {
  const PackageId& package = request.package;
  std::error_code ec;
  fs::path const temporaryRoot = storeRoot / ".tmp";
  fs::path const ownerDirectory = storeRoot / package.owner();
  fs::create_directories(temporaryRoot, ec);
  if (!ec) {
    fs::create_directories(ownerDirectory, ec);
  }
  if (ec) {
    throw PackageError(PackageErrorKind::Io, "cannot create the package store in " +
                                                 storeRoot.string() + ": " + ec.message());
  }
  removeStaleTemporaries(temporaryRoot);
  llvm::SmallString<256> created;
  std::string const prefix =
      (temporaryRoot / (package.owner() + "-" + package.repo() + "@" + request.version.str()))
          .string();
  if (auto error = llvm::sys::fs::createUniqueDirectory(prefix, created)) {
    throw PackageError(PackageErrorKind::Io, "cannot create a directory in " +
                                                 temporaryRoot.string() + ": " + error.message());
  }
  fs::path const extracted(created.str().str());
  std::string hash;
  ExtractionResult extraction;
  try {
    TarExtractor tar(extracted, /*stripTopDirectory=*/true, limits);
    GzipDecoder gzip([&tar](std::string_view piece) -> void { tar.write(piece); },
                     limits.maxStreamBytes());
    source->downloadArchive(package, commit, [&gzip](std::string_view piece) -> bool {
      gzip.write(piece);
      return true;
    });
    gzip.finish();
    extraction = tar.finish();
    hash = ContentHash::ofDirectory(extracted);
    // Created private (0700) by createUniqueDirectory; the package's own directories are 0755.
    fs::permissions(extracted, fs::perms::owner_all | fs::perms::group_read |
                                   fs::perms::group_exec | fs::perms::others_read |
                                   fs::perms::others_exec);
  } catch (...) {
    fs::remove_all(extracted, ec);
    throw;
  }

  if (request.expectedHash.has_value() && *request.expectedHash != hash) {
    fs::path const kept =
        storeRoot / ".mismatch" / package.owner() / (package.repo() + "@" + request.version.str());
    fs::remove_all(kept, ec);
    fs::create_directories(kept.parent_path(), ec);
    fs::rename(extracted, kept, ec);
    checkExpectedHash(request, hash, ec ? extracted : kept, /*stored=*/false);
  }

  writeInfo(infoPath(package, request.version), Info{.hash = hash, .commit = commit, .tag = tag});
  fs::path const directory = packageDirectory(package, request.version);
  if (std::rename(extracted.c_str(), directory.c_str()) != 0) {
    int const error = errno;
    fs::remove_all(extracted, ec);
    if (error != EEXIST && error != ENOTEMPTY) {
      throw PackageError(PackageErrorKind::Io, "cannot move " + label(package, request.version) +
                                                   " into the package store (" +
                                                   directory.string() +
                                                   "): " + std::strerror(error));
    }
    // Another process or thread installed it first: use theirs.
    auto stored = find(package, request.version);
    if (!stored) {
      throw PackageError(PackageErrorKind::Io, "cannot move " + label(package, request.version) +
                                                   " into the package store (" +
                                                   directory.string() + ")");
    }
    checkExpectedHash(request, stored->contentHash, stored->directory, /*stored=*/true);
    return *stored;
  }
  return StoredPackage{.package = package,
                       .version = request.version,
                       .directory = directory,
                       .contentHash = hash,
                       .commit = commit,
                       .tag = tag,
                       .downloaded = true,
                       .skipped = std::move(extraction.skipped)};
}

auto PackageStore::removeStaleTemporaries(const fs::path& temporaryRoot) -> void {
  // What a process that crashed or was killed while extracting left behind; a day is far longer
  // than any extraction takes, so nothing in progress is removed.
  auto const cutoff = fs::file_time_type::clock::now() - std::chrono::hours(24);
  std::error_code ec;
  for (const auto& entry : fs::directory_iterator(temporaryRoot, ec)) {
    std::error_code entryError;
    if (entry.last_write_time(entryError) < cutoff && !entryError) {
      fs::remove_all(entry.path(), entryError);
    }
  }
}

auto PackageStore::installedVersions(const PackageId& package) const -> std::vector<SemVer> {
  std::vector<SemVer> versions;
  std::error_code ec;
  std::string const prefix = package.repo() + "@";
  for (const auto& entry : fs::directory_iterator(storeRoot / package.owner(), ec)) {
    std::string const name = entry.path().filename().string();
    if (!name.starts_with(prefix) || !entry.is_directory(ec)) {
      continue;
    }
    if (auto version = SemVer::parse(std::string_view(name).substr(prefix.size()))) {
      versions.push_back(*version);
    }
  }
  std::ranges::sort(versions);
  return versions;
}

auto PackageStore::remove(const PackageId& package, const SemVer& version) -> void {
  std::error_code ec;
  // The record first: a directory without one is rehashed, never trusted on a stale record.
  fs::remove(infoPath(package, version), ec);
  fs::remove_all(packageDirectory(package, version), ec);
  if (ec) {
    throw PackageError(PackageErrorKind::Io, "cannot remove " + label(package, version) +
                                                 " from the package store (" +
                                                 packageDirectory(package, version).string() +
                                                 "): " + ec.message());
  }
}

auto PackageStore::verify(const PackageId& package, const SemVer& version) const -> std::string {
  fs::path const directory = packageDirectory(package, version);
  std::error_code ec;
  if (!fs::is_directory(directory, ec)) {
    throw PackageError(PackageErrorKind::NotFound,
                       label(package, version) + " is not in the package store");
  }
  std::string const actual = ContentHash::ofDirectory(directory);
  std::optional<Info> const info = readInfo(infoPath(package, version));
  if (info && info->hash != actual) {
    throw PackageError(PackageErrorKind::Integrity,
                       "the stored files of " + label(package, version) + " (" +
                           directory.string() + ") were changed after they were downloaded\n" +
                           "  recorded: " + info->hash + "\n  now:      " + actual);
  }
  return actual;
}

} // namespace lesma
