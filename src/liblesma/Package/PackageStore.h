#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "liblesma/Package/Archive.h"
#include "liblesma/Package/PackageId.h"
#include "liblesma/Package/SemVer.h"

namespace lesma {

class GitHubSource;

/** A package version in the store. */
struct StoredPackage {
  PackageId package;
  SemVer version;
  /** `<root>/<owner>/<repo>@<version>`: the package's files, read-only. */
  std::filesystem::path directory{};
  /** ContentHash of the directory, as computed when it was extracted. */
  std::string contentHash{};
  /** The commit it was downloaded from; empty if the store does not know it. */
  std::string commit{};
  /** The tag that named the version, when it was found by listing the tags; else empty. */
  std::string tag{};
  /** Whether this call downloaded it. */
  bool downloaded = false;
  /** When downloaded: archive entries that were not extracted (symbolic and hard links, devices),
   *  for a warning; the package's files never include them. */
  std::vector<std::string> skipped{};
};

/** The global package store: every package version any project uses, downloaded once, shared,
 *  never copied into a project.
 *
 *  Layout (owner and repo lowercase, PackageId's normal form; versions canonical, without `v`):
 *
 *      <root>/<owner>/<repo>@<version>/        the package's files (read-only)
 *      <root>/<owner>/<repo>@<version>.info    `hash <content hash>`, `commit <sha>`, `tag <tag>`
 *      <root>/.tmp/                            extractions in progress
 *      <root>/.mismatch/<owner>/<repo>@<version>   a download whose hash did not match, kept for
 *                                              inspection (replaced by the next mismatch)
 *
 *  The root is `$LESMA_PACKAGES_DIR`, else `~/.lesma/packages` (as `$LESMA_CACHE_DIR` and
 *  `~/.lesma/cache` for the object cache).
 *
 *  A version is extracted into a fresh directory under `.tmp` and renamed into place, so a crash
 *  or several `lesma` processes (or threads) fetching the same package at once never leave or
 *  see a half-extracted package: the first rename wins and the others use its result. Files are
 *  made read-only (mode 0444/0555); directories stay writable by their owner so that the store
 *  can be deleted with `rm -rf`. The content hash is computed from the extracted files (never
 *  the archive's bytes) and recorded beside the directory, so later fetches do not rehash;
 *  `verify` rehashes. */
class PackageStore {
public:
  static constexpr std::string_view ROOT_ENV = "LESMA_PACKAGES_DIR";

  struct FetchRequest {
    PackageId package;
    SemVer version;
    /** The commit to download (a lockfile's). Without one the tags are listed to find the
     *  version's commit. Archives are always downloaded by commit, so a tag moved between
     *  listing and downloading cannot change what is extracted. */
    std::string commit{};
    /** The content hash the package must have (a lockfile's); a stored or downloaded package
     *  with another hash is an error (PackageErrorKind::Integrity) that names both hashes. */
    std::optional<std::string> expectedHash{};
    /** Never use the network: a package that is not in the store is an error
     *  (PackageErrorKind::Offline) naming what is missing. */
    bool offline = false;
  };

  /** \p source: where missing packages are downloaded from (not owned; it must outlive the
   *  store), or null for a store that only reads what it has. */
  explicit PackageStore(std::filesystem::path root = defaultRoot(), GitHubSource* source = nullptr,
                        ArchiveLimits limits = {});

  /** `$LESMA_PACKAGES_DIR`, else `~/.lesma/packages`. */
  [[nodiscard]] static auto defaultRoot() -> std::filesystem::path;
  [[nodiscard]] auto root() const -> const std::filesystem::path& { return storeRoot; }
  [[nodiscard]] auto packageDirectory(const PackageId& package, const SemVer& version) const
      -> std::filesystem::path;

  /** The stored package, or nullopt; never downloads. */
  [[nodiscard]] auto find(const PackageId& package, const SemVer& version) const
      -> std::optional<StoredPackage>;
  /** The package's directory, downloading and extracting it first when it is not stored (see
   *  FetchRequest). Throws PackageError. */
  auto fetch(const FetchRequest& request) -> StoredPackage;
  /** The versions of \p package in the store, oldest first. */
  [[nodiscard]] auto installedVersions(const PackageId& package) const -> std::vector<SemVer>;
  /** Deletes a stored package (its files and record); nothing if it is not stored. Throws
   *  PackageError (Io). */
  auto remove(const PackageId& package, const SemVer& version) -> void;
  /** Rehashes a stored package and checks the hash recorded when it was extracted. Returns the
   *  hash; throws PackageError (NotFound, Integrity). */
  [[nodiscard]] auto verify(const PackageId& package, const SemVer& version) const -> std::string;

private:
  struct Info {
    std::string hash;
    std::string commit;
    std::string tag;
  };

  [[nodiscard]] auto infoPath(const PackageId& package, const SemVer& version) const
      -> std::filesystem::path;
  [[nodiscard]] static auto readInfo(const std::filesystem::path& path) -> std::optional<Info>;
  static auto writeInfo(const std::filesystem::path& path, const Info& info) -> void;
  [[nodiscard]] auto download(const FetchRequest& request, const std::string& commit,
                              const std::string& tag) -> StoredPackage;
  static auto checkExpectedHash(const FetchRequest& request, const std::string& actual,
                                const std::filesystem::path& where, bool stored) -> void;
  static auto removeStaleTemporaries(const std::filesystem::path& temporaryRoot) -> void;
  [[nodiscard]] static auto label(const PackageId& package, const SemVer& version) -> std::string;
  [[nodiscard]] static auto isCommitId(std::string_view text) -> bool;

  std::filesystem::path storeRoot;
  GitHubSource* source;
  ArchiveLimits limits;
};

} // namespace lesma
