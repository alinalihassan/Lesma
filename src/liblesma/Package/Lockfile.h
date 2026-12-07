#pragma once

#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "liblesma/Package/PackageId.h"
#include "liblesma/Package/SemVer.h"

namespace lesma {

/** One package version a lockfile records. */
struct LockedPackage {
  PackageId package;
  SemVer version;
  /** The tag that published the version (`v1.4.0`); may be empty when it is not known. */
  std::string tag;
  /** The commit the version was downloaded from: later installs download exactly it. */
  std::string commit;
  /** ContentHash of the package's files (`sha256-<hex>`). */
  std::string contentHash;
  /** The package's own requirements, each with the version chosen for it. */
  struct Dependency {
    Requirement requirement;
    SemVer version;
    auto operator==(const Dependency&) const -> bool = default;
  };
  std::vector<Dependency> dependencies;

  auto operator==(const LockedPackage&) const -> bool = default;
};

/**
 * `les.lock`, beside a project's `les.jsonc`: the exact version, commit and content hash of every
 * package from GitHub the project uses, so every build and every machine uses the same files
 * without asking the network which versions exist. Meant to be committed.
 *
 *     {
 *       "lockfileVersion": 1,
 *       "packages": {
 *         "alin/http@1.5.2": {
 *           "tag": "v1.5.2",
 *           "commit": "0f3c...",
 *           "hash": "sha256-9b1e...",
 *           "dependencies": {
 *             "alin/url@0.3.0": "0.3.4"
 *           }
 *         },
 *         "alin/url@0.3.4": { ... }
 *       }
 *     }
 *
 * Plain JSON, written by `str()` in one fixed layout (packages sorted by name then version,
 * dependencies by requirement, two-space indentation, `\n` line ends), so a change of one package
 * changes only its lines. Path dependencies are not recorded: they are read where they are.
 */
class Lockfile {
public:
  static constexpr std::string_view FILE_NAME = "les.lock";
  /** The format this compiler writes and reads. */
  static constexpr int FORMAT_VERSION = 1;

  /** Sorted by package, then version (str() sorts too). */
  std::vector<LockedPackage> packages;

  /** \p text as a lockfile. Throws PackageError (Invalid) naming \p path: malformed JSON, a
   *  missing or unknown `lockfileVersion`, a malformed entry. */
  [[nodiscard]] static auto parse(std::string_view text, const std::filesystem::path& path)
      -> Lockfile;
  /** The lockfile at \p path; nullopt when there is none. Throws as parse(), or PackageError (Io)
   *  for a file that exists but cannot be read. */
  [[nodiscard]] static auto read(const std::filesystem::path& path) -> std::optional<Lockfile>;
  /** The text of the file. */
  [[nodiscard]] auto str() const -> std::string;
  /** Writes str() to \p path atomically (a temporary file renamed over it), so a concurrent
   *  reader sees the old lockfile or the new one, never a mix. Throws PackageError (Io). */
  auto write(const std::filesystem::path& path) const -> void;

  /** The locked version on \p requirement's line; null when the lockfile has none. */
  [[nodiscard]] auto find(const PackageId& package, const CompatLine& line) const
      -> const LockedPackage*;

  /** Why this lockfile cannot be used as it is for a project that requires \p roots (the
   *  GitHub requirements of the project and its path dependencies), one line per difference;
   *  empty when it can. It can when every requirement, and every locked package's own
   *  dependency, has a locked version on its line that satisfies it, and every locked package is
   *  reachable from \p roots. */
  [[nodiscard]] auto differences(const std::vector<Requirement>& roots) const
      -> std::vector<std::string>;

  /** Whether \p version may be chosen for \p requirement, given every requirement \p onLine of its
   *  line: at or above the minimum and on its line, and a prerelease only when one of them names
   *  it exactly (PackageResolver's rule). */
  [[nodiscard]] static auto accepts(const SemVer& version, const Requirement& requirement,
                                    const std::vector<Requirement>& onLine) -> bool;

private:
  [[nodiscard]] static auto quote(std::string_view text) -> std::string;
  auto sort() -> void;
};

} // namespace lesma
