#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "liblesma/Driver/ProjectManifest.h"

namespace lesma {

/** Where a package from a registry came from: the GitHub repository and the version that was
 *  resolved. Packages with one are immutable (a version never changes), so their modules get
 *  symbol names that are the same on every machine (MangleUtils::getModuleSymbolPrefix). */
struct RegistryIdentity {
  PackageId package;
  SemVer version;

  /** `owner/repo`. */
  [[nodiscard]] auto repository() const -> std::string { return package.str(); }
};

/** One package of a program: a directory with a les.jsonc. */
struct Package {
  /** What one of the package's dependency names resolved to. */
  struct Dependency {
    DependencySpec spec;
    /** The package it names; null while it is not installed (a GitHub dependency nothing
     *  resolved: importing it is an error). */
    const Package* package = nullptr;
  };

  /** The package's directory (absolute, canonical: symbolic links resolved). */
  std::filesystem::path root;
  ProjectManifest manifest;
  /** Set for a package from a registry (a directory in the package store); nullopt for the
   *  project being built and its path dependencies. */
  std::optional<RegistryIdentity> registry;
  /** The names this package's files may import (`import <name>`): its `dependencies`, and for the
   *  root project its `devDependencies` too. */
  std::vector<Dependency> dependencies;

  /** The dependency this package's files import as \p name; null if it declares none. */
  [[nodiscard]] auto findDependency(std::string_view name) const -> const Dependency*;
  /** `name` (`name 1.2.0 (owner/repo)` for a registry package), for messages. */
  [[nodiscard]] auto describe() const -> std::string;
};

/**
 * Every package of a program: the root project and, transitively, the packages its dependencies
 * name. The compiler consults it to resolve `import <name>` / `import <name>.<export>` (a name
 * is looked up in the dependencies of the package that owns the importing file, then in the
 * standard library), to keep string-path imports inside their package, and to name a registry
 * package's symbols.
 *
 * Built from a les.jsonc by `load`, which follows path dependencies (and GitHub dependencies
 * through a resolver, when one is given). A program without a project has no graph.
 */
class PackageGraph {
public:
  /** A GitHub dependency's package as installed in the package store. */
  struct InstalledPackage {
    /** Its directory (it has a les.jsonc). */
    std::filesystem::path root;
    RegistryIdentity identity;
  };
  /** Finds the installed package that satisfies a GitHub dependency of \p dependent; nullopt
   *  leaves the dependency unresolved ("not installed" when it is imported). */
  using GitHubResolver = std::function<std::optional<InstalledPackage>(
      const Requirement& dependency, const Package& dependent)>;

  /** What `import <name>` / `import <name>.<export>` names in a file of the graph. */
  struct NamedImport {
    enum class Kind : std::uint8_t {
      /** The importing package declares no dependency by that name (the standard library is
       *  next for a plain name). */
      NotADependency,
      /** `path` is the module (absolute, lexically normal). */
      Module,
      /** `error` says why it cannot be imported. */
      Error,
    };
    Kind kind = Kind::NotADependency;
    std::string path;
    std::string error;
  };

  /** The graph of the project whose les.jsonc is \p rootManifestPath. Throws ProjectManifestError
   *  for an invalid les.jsonc, a path dependency whose directory or les.jsonc is missing (the
   *  message names the dependency and the les.jsonc that declares it), or a path dependency of a
   *  registry package (a package from GitHub must be self-contained). */
  [[nodiscard]] static auto load(const std::filesystem::path& rootManifestPath,
                                 const GitHubResolver& resolveGitHub = {})
      -> std::shared_ptr<const PackageGraph>;
  /** The graph of the project that \p sourceFile belongs to: the nearest les.jsonc at or above
   *  its directory; null when there is none. Throws as \c load. */
  [[nodiscard]] static auto forSourceFile(const std::filesystem::path& sourceFile,
                                          const GitHubResolver& resolveGitHub = {})
      -> std::shared_ptr<const PackageGraph>;

  /** An empty graph, filled in with addPackage / addDependency (tests, and the package manager
   *  once it resolves packages itself). The first package added is the root. */
  PackageGraph() = default;
  /** Adds a package; \p root is made absolute and canonical. */
  auto addPackage(const std::filesystem::path& root, ProjectManifest manifest,
                  std::optional<RegistryIdentity> registry = std::nullopt) -> Package&;
  /** Records that \p dependent's dependency \p spec resolved to \p package (null: unresolved). */
  static auto addDependency(Package& dependent, DependencySpec spec, const Package* package)
      -> void;

  /** The project being built. */
  [[nodiscard]] auto root() const -> const Package& { return *packages.front(); }
  [[nodiscard]] auto allPackages() const -> const std::vector<std::unique_ptr<Package>>& {
    return packages;
  }
  /** The package at \p directory (canonicalized); null if none. */
  [[nodiscard]] auto packageAt(const std::filesystem::path& directory) const -> const Package*;
  /** The package whose directory holds \p filePath (the innermost one, if packages nest); null
   *  for a file outside every package and for the standard library's files. */
  [[nodiscard]] auto packageContaining(const std::string& filePath) const -> const Package*;

  /** `import <packageName>` (\p exportName empty) or `import <packageName>.<exportName>` in
   *  \p importingFile. */
  [[nodiscard]] auto resolveNamedImport(const std::string& importingFile,
                                        std::string_view packageName,
                                        std::string_view exportName) const -> NamedImport;
  /** Why `import "<written>"` in \p importingFile, which resolved to \p targetPath, is not
   *  allowed: it leaves the importing file's package, or reaches into another package (whose
   *  files are imported through its `lib` and `exports` only). Empty when it is allowed. */
  [[nodiscard]] auto checkPathImport(const std::string& importingFile,
                                     const std::string& targetPath, std::string_view written) const
      -> std::string;
  /** For a file of a registry package: `<owner/repo@LINE>/<path relative to the package root>`
   *  (LINE: the version's compatibility line, `1` or `0.3`), the same on every machine and
   *  different for the two lines of one package a program may hold. Nullopt for any other
   *  file. */
  [[nodiscard]] auto registryModulePath(const std::string& filePath) const
      -> std::optional<std::string>;

private:
  std::vector<std::unique_ptr<Package>> packages;

  /** Loads the package of \p manifestPath, and then its dependencies (only the root's
   *  devDependencies); returns the package already loaded from that directory if there is one. */
  auto loadPackage(const std::filesystem::path& manifestPath,
                   std::optional<RegistryIdentity> registry, bool isRoot,
                   const GitHubResolver& resolveGitHub) -> Package&;
  [[nodiscard]] static auto canonical(const std::filesystem::path& path) -> std::filesystem::path;
  /** Whether \p path is \p directory or inside it (both canonical). */
  [[nodiscard]] static auto isWithin(const std::filesystem::path& path,
                                     const std::filesystem::path& directory) -> bool;
};

} // namespace lesma
