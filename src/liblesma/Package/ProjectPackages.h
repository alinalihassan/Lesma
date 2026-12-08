#pragma once

#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "liblesma/Driver/PackageGraph.h"
#include "liblesma/Package/Lockfile.h"
#include "liblesma/Package/PackageId.h"
#include "liblesma/Package/PackageResolver.h"

namespace lesma {

class GitHubSource;
class PackageStore;
struct StoredPackage;

/**
 * A project's packages from GitHub: the bridge between its `les.jsonc` files, its `les.lock`, the
 * package store and the network. Builds (`graphForBuild`), the language server
 * (`graphForEditor`) and the `init` / `add` / `remove` / `update` / `install` commands go through
 * it.
 *
 * The requirements are the GitHub dependencies of the root project (devDependencies included) and
 * of every path package it reaches. A lockfile that satisfies them (Lockfile::differences) is
 * used as it is: only the store is read, and a locked package missing from it is downloaded by
 * its locked commit and checked against its locked hash; nothing lists tags. Otherwise the
 * requirements are resolved (keeping every locked version that still satisfies, the newest for
 * the rest) and the lockfile is written. A project without GitHub dependencies never reads or
 * writes a lockfile and never touches the store.
 */
class ProjectPackages {
public:
  struct Options {
    /** Never change les.lock: one that does not satisfy the manifests is an error. */
    bool frozen = false;
    /** Never use the network: what is not in the store is an error naming it. */
    bool offline = false;
  };
  /** Receives one line of progress for the user (no trailing newline). */
  using Notice = std::function<void(const std::string&)>;

  ProjectPackages(const std::filesystem::path& manifestPath, Options options, Notice notice);
  ProjectPackages(const ProjectPackages&) = delete;
  ProjectPackages(ProjectPackages&&) = delete;
  auto operator=(const ProjectPackages&) -> ProjectPackages& = delete;
  auto operator=(ProjectPackages&&) -> ProjectPackages& = delete;
  ~ProjectPackages();

  /** The graph of the project at \p manifestPath for `lesma run` / `compile`, its GitHub
   *  packages installed (see the class comment). Throws ProjectManifestError, PackageError. */
  [[nodiscard]] static auto graphForBuild(const std::filesystem::path& manifestPath,
                                          const Options& options, const Notice& notice)
      -> std::shared_ptr<const PackageGraph>;
  /** For the language server: the graph of the project \p sourceFile belongs to (null when
   *  none), from the lockfile and the store only. It never downloads, never writes and never
   *  fails over packages: one that is not installed stays unresolved, which the importing file
   *  reports. Throws ProjectManifestError for an invalid les.jsonc. */
  [[nodiscard]] static auto graphForEditor(const std::filesystem::path& sourceFile)
      -> std::shared_ptr<const PackageGraph>;

  /** `lesma init`: writes a les.jsonc and a `main.les` (\p library: `src/lib.les` and "lib")
   *  into \p directory, which may not have them already. Throws ProjectManifestError. */
  static auto init(const std::filesystem::path& directory, bool library, const Notice& notice)
      -> void;
  /** `lesma add owner/repo[@X.Y.Z]`: \p version empty means the newest release. \p key empty
   *  derives one from the repository name (keyForRepository). */
  auto addGitHub(const std::string& spec, const std::string& key, bool dev) -> void;
  /** `lesma add --path <dir>`: \p key empty uses the package's name. */
  auto addPath(const std::filesystem::path& directory, const std::string& key, bool dev) -> void;
  /** `lesma remove <key>`. */
  auto remove(const std::string& key) -> void;
  /** `lesma update [key...]`: every dependency (\p keys empty) or the named ones and what they
   *  force take the newest version on their compatibility line. */
  auto update(const std::vector<std::string>& keys) -> void;
  /** `lesma install`: the store holds exactly what les.lock names, every package's files
   *  checked against their hash (a package changed in the store is downloaded again). */
  auto install() -> void;

  /** The dependency key `lesma add` gives repository \p repo: lowercase, each character that
   *  cannot be in an identifier (`-`, `.`) becomes `_` (`les-toml` -> `les_toml`), and a leading
   *  digit gets a `_`. Nullopt when the result is a keyword. */
  [[nodiscard]] static auto keyForRepository(const std::string& repo) -> std::optional<std::string>;

private:
  /** What a sync did. */
  struct SyncResult {
    std::shared_ptr<const PackageGraph> graph;
    /** The lockfile before (nullopt: there was none) and after; the same when nothing changed. */
    std::optional<Lockfile> before;
    std::optional<Lockfile> after;
  };
  /** The single path from manifests to an installed graph. \p resolveAgain: resolve even if the
   *  lockfile satisfies the manifests (update); \p unlocked: packages whose locked versions are
   *  not kept. */
  auto sync(bool resolveAgain, const std::vector<PackageId>& unlocked) -> SyncResult;
  /** The GitHub requirements of the root project (with its devDependencies) and of every path
   *  package of \p pathGraph, without repeats. */
  [[nodiscard]] static auto requirementsOf(const PackageGraph& pathGraph)
      -> std::vector<Requirement>;
  /** Resolves \p roots, keeping \p previous's versions except those of \p unlocked. */
  auto resolve(const std::vector<Requirement>& roots, const std::optional<Lockfile>& previous,
               const std::vector<PackageId>& unlocked) -> Lockfile;
  /** Makes sure every package of \p lockfile is in the store, downloading it by its locked
   *  commit; offline, reports all that are missing at once. */
  auto installLocked(const Lockfile& lockfile) -> void;
  /** The graph with the GitHub dependencies resolved to \p lockfile's packages in the store. */
  [[nodiscard]] auto graphFrom(const Lockfile& lockfile) const
      -> std::shared_ptr<const PackageGraph>;
  /** A fetched package's requirements, from its les.jsonc (no path dependencies allowed). */
  [[nodiscard]] static auto readRequirements(const PackageId& package, const SemVer& version,
                                             const std::filesystem::path& directory)
      -> std::vector<Requirement>;
  /** Reports a fetch that downloaded (and what it skipped). */
  auto fetched(const StoredPackage& stored) -> void;
  /** Lines describing what changed from \p before to \p after (`alin/http 1.4.0 → 1.5.2`). */
  [[nodiscard]] static auto changes(const std::optional<Lockfile>& before, const Lockfile& after)
      -> std::vector<std::string>;
  /** Notices for what a command's sync changed in les.lock besides \p added. */
  auto reportChanges(const SyncResult& result, const std::optional<PackageId>& added) -> void;
  /** The newest release of \p package on a newer line than \p line, if one is published. */
  [[nodiscard]] auto newerLine(const PackageId& package, const CompatLine& line)
      -> std::optional<SemVer>;
  /** Writes \p text over the les.jsonc (atomically). */
  auto writeManifest(const std::string& text) const -> void;
  [[nodiscard]] auto readManifestText() const -> std::string;
  /** Edits the les.jsonc with \p edit, then syncs; puts the old text back if that fails. */
  auto editAndSync(const std::string& newText) -> SyncResult;
  [[nodiscard]] auto lockfilePath() const -> std::filesystem::path;
  [[nodiscard]] auto github() -> GitHubSource&;
  [[nodiscard]] auto store() -> PackageStore&;
  /** Throws PackageError (Unavailable) in the compiler built for the web. */
  static auto requireNetworkCommands(const char* command) -> void;

  std::filesystem::path manifestPath;
  Options options;
  Notice notice;
  std::unique_ptr<GitHubSource> githubSource;
  std::unique_ptr<PackageStore> packageStore;
};

} // namespace lesma
