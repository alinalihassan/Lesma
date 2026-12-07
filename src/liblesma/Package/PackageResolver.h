#pragma once

#include <cstddef>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "liblesma/Package/PackageId.h"
#include "liblesma/Package/SemVer.h"

namespace lesma {

class GitHubSource;
class PackageStore;
struct StoredPackage;

/** What the resolver needs to know about packages. */
class PackageSource {
public:
  PackageSource() = default;
  PackageSource(const PackageSource&) = delete;
  PackageSource(PackageSource&&) = delete;
  auto operator=(const PackageSource&) -> PackageSource& = delete;
  auto operator=(PackageSource&&) -> PackageSource& = delete;
  virtual ~PackageSource() = default;

  /** Every published version of \p package, in any order. Throws PackageError. */
  virtual auto versions(const PackageId& package) -> std::vector<SemVer> = 0;
  /** The requirements \p package declares at \p version. Throws PackageError. */
  virtual auto requirements(const PackageId& package, const SemVer& version)
      -> std::vector<Requirement> = 0;
};

/** A package and line: the unit the resolver picks one version for. */
struct PackageLine {
  PackageId package;
  CompatLine line;

  auto operator<=>(const PackageLine&) const = default;
  auto operator==(const PackageLine&) const -> bool = default;
  /** `owner/repo@1` or `owner/repo@0.3`. */
  [[nodiscard]] auto str() const -> std::string { return package.str() + "@" + line.str(); }
};

/** A requirement and the version chosen for it. */
struct ResolvedDependency {
  Requirement requirement;
  SemVer version;
};

/** One chosen package version and what it depends on. */
struct ResolvedPackage {
  PackageId package;
  SemVer version;
  /** Its own requirements, each with the version chosen for it (the graph's edges). */
  std::vector<ResolvedDependency> dependencies;
};

/** The result of a resolution. */
struct Resolution {
  /** The root's requirements and the versions chosen for them. */
  std::vector<ResolvedDependency> roots;
  /** Every package version the program uses, sorted by package then version: at most one per
   *  PackageLine. */
  std::vector<ResolvedPackage> packages;

  /** The version chosen for \p line, if the program uses that line. */
  [[nodiscard]] auto find(const PackageLine& line) const -> const ResolvedPackage*;
};

/** Picks a version for every (package, compatibility line) a program uses.
 *
 *  Requirements are minimums, so this needs no solver (as Go's minimal version selection, but
 *  picking the newest version rather than the minimum): for every PackageLine, take the highest
 *  minimum required of it, pick a version at or above it, read that version's requirements, and
 *  repeat until nothing changes. Only lines reachable from the root count, so a requirement of a
 *  version that is no longer chosen stops counting.
 *
 *  - **Fresh** (no locked versions; `lesma add`/`update`): the newest published version of the
 *    line that satisfies the minimums.
 *  - **Locked** (`locked` holds earlier choices, e.g. a lockfile's; ordinary builds): a locked
 *    version is kept as long as it satisfies every minimum on its line; a package that is new or
 *    whose locked version no longer satisfies gets the newest. Locked versions of lines nothing
 *    requires any more are dropped. Keeping a lock asks the source for nothing, so a fully
 *    locked graph resolves without listing any versions.
 *
 *  A chosen version only ever changes when it stops satisfying, and then to the newest
 *  acceptable one, so resolution terminates; dependency cycles are fine.
 *
 *  Prereleases are never picked unless a requirement on the line names that exact prerelease as
 *  its minimum; then it satisfies every requirement on the line it is at or above.
 *
 *  Errors are PackageError (Resolution) listing who requires what of the line, and which
 *  versions exist; errors of the source pass through. */
class PackageResolver {
public:
  /** Previously chosen versions, one per line at most (a version's line is its own). */
  using Locks = std::vector<std::pair<PackageId, SemVer>>;

  explicit PackageResolver(PackageSource& source);

  auto resolve(const std::vector<Requirement>& roots, const Locks& locked = {}) -> Resolution;

  /** Bounds the rounds of choosing (each round changes at least one choice). */
  static constexpr std::size_t MAX_ROUNDS = 10000;

private:
  /** Who requires a line, for error messages: nullopt is the root. */
  struct Demand {
    std::optional<std::pair<PackageId, SemVer>> requiredBy;
    Requirement requirement;
  };

  auto versionsOf(const PackageId& package) -> const std::vector<SemVer>&;
  auto requirementsOf(const PackageId& package, const SemVer& version)
      -> const std::vector<Requirement>&;
  [[nodiscard]] static auto isAcceptable(const SemVer& version, const std::vector<Demand>& demands)
      -> bool;
  [[nodiscard]] auto pickNewest(const PackageLine& line, const std::vector<Demand>& demands)
      -> SemVer;
  [[nodiscard]] auto unsatisfiable(const PackageLine& line, const std::vector<Demand>& demands)
      -> std::string;

  PackageSource& source;
  std::map<PackageId, std::vector<SemVer>> versionCache;
  std::map<std::pair<PackageId, SemVer>, std::vector<Requirement>> requirementCache;
};

/** The PackageSource for real packages: versions from GitHub (or a mirror) through a
 *  GitHubSource, requirements from the package's own manifest, read from its directory in the
 *  store (downloading it when needed).
 *
 *  Reading a manifest is not this library's job: \p readRequirements is given the extracted
 *  package's directory and returns what its `les.jsonc` requires (the manifest parser supplies
 *  it). Offline, versions are those in the store. A version with a pin (a lockfile's commit and
 *  content hash) is downloaded by that commit and must have that hash. */
class StorePackageSource : public PackageSource {
public:
  using ManifestReader = std::function<std::vector<Requirement>(
      const PackageId& package, const SemVer& version, const std::filesystem::path& directory)>;

  struct Pin {
    std::string commit;
    std::string contentHash;
  };
  using Pins = std::map<std::pair<PackageId, SemVer>, Pin>;

  /** \p github may be null when \p offline. Neither is owned. */
  StorePackageSource(PackageStore& store, GitHubSource* github, ManifestReader readRequirements,
                     bool offline, Pins pins = {});

  auto versions(const PackageId& package) -> std::vector<SemVer> override;
  auto requirements(const PackageId& package, const SemVer& version)
      -> std::vector<Requirement> override;
  /** Calls \p observer with every package fetched from the store (StoredPackage::downloaded says
   *  whether it was downloaded), for progress messages. */
  auto observeFetches(std::function<void(const StoredPackage&)> observer) -> void {
    fetchObserver = std::move(observer);
  }

private:
  PackageStore& store;
  GitHubSource* github;
  ManifestReader readRequirements;
  bool offline;
  Pins pins;
  std::function<void(const StoredPackage&)> fetchObserver;
};

} // namespace lesma
