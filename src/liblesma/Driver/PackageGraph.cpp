#include "liblesma/Driver/PackageGraph.h"

#include <algorithm>
#include <cstddef>
#include <system_error>
#include <utility>

#include "fmt/format.h"
#include "fmt/ranges.h"

#include "liblesma/Common/Stdlib.h"
#include "liblesma/Common/Utils.h"

namespace fs = std::filesystem;

using namespace lesma;

auto Package::findDependency(std::string_view name) const -> const Dependency* {
  for (const Dependency& dependency : dependencies) {
    if (dependency.spec.name == name) {
      return &dependency;
    }
  }
  return nullptr;
}

auto Package::describe() const -> std::string {
  if (registry) {
    return fmt::format("{} {} ({})", manifest.name, registry->version.str(),
                       registry->repository());
  }
  return manifest.name;
}

auto PackageGraph::canonical(const fs::path& path) -> fs::path {
  return {normalizeResolvedFilesystemPath(path.string())};
}

auto PackageGraph::isWithin(const fs::path& path, const fs::path& directory) -> bool {
  auto directoryEnd = directory.end();
  // `/a/b/` has an empty last element.
  if (!directory.has_filename() && directoryEnd != directory.begin()) {
    --directoryEnd;
  }
  auto [inDirectory, inPath] =
      std::mismatch(directory.begin(), directoryEnd, path.begin(), path.end());
  return inDirectory == directoryEnd;
}

auto PackageGraph::addPackage(fs::path root, ProjectManifest manifest,
                              std::optional<RegistryIdentity> registry) -> Package& {
  auto package = std::make_unique<Package>();
  package->root = canonical(fs::absolute(root));
  package->manifest = std::move(manifest);
  package->registry = std::move(registry);
  packages.push_back(std::move(package));
  return *packages.back();
}

auto PackageGraph::addDependency(Package& dependent, DependencySpec spec, const Package* package)
    -> void {
  dependent.dependencies.push_back(
      Package::Dependency{.spec = std::move(spec), .package = package});
}

auto PackageGraph::packageAt(const fs::path& directory) const -> const Package* {
  fs::path const root = canonical(fs::absolute(directory));
  for (const auto& package : packages) {
    if (package->root == root) {
      return package.get();
    }
  }
  return nullptr;
}

auto PackageGraph::packageContaining(const std::string& filePath) const -> const Package* {
  if (filePath.empty() || Stdlib::contains(filePath)) {
    return nullptr;
  }
  fs::path const path = canonical(fs::absolute(filePath));
  const Package* innermost = nullptr;
  for (const auto& package : packages) {
    if (isWithin(path, package->root) &&
        (innermost == nullptr ||
         std::distance(package->root.begin(), package->root.end()) >
             std::distance(innermost->root.begin(), innermost->root.end()))) {
      innermost = package.get();
    }
  }
  return innermost;
}

auto PackageGraph::loadPackage(const fs::path& manifestPath,
                               std::optional<RegistryIdentity> registry, bool isRoot,
                               const GitHubResolver& resolveGitHub) -> Package& {
  ProjectManifest manifest = ProjectManifest::load(manifestPath);
  fs::path const root = canonical(manifest.path.parent_path());
  for (const auto& package : packages) {
    if (package->root == root) {
      return *package; // reached again: a diamond, or a cycle between packages
    }
  }
  Package& package = addPackage(root, std::move(manifest), std::move(registry));
  std::error_code ec;
  for (const DependencySpec& spec : package.manifest.dependencies) {
    if (spec.dev && !isRoot) {
      continue; // a dependency's devDependencies are for building that package alone
    }
    auto fail = [&](const std::string& message) -> ProjectManifestError {
      return ProjectManifestError(fmt::format("{}: dependency \"{}\": {}",
                                              package.manifest.path.string(), spec.name, message));
    };
    if (spec.isPath() && package.registry) {
      throw fail(fmt::format("{} is a package from GitHub, which may not have path dependencies "
                             "(\"{}\" names a directory, which only exists on its author's "
                             "machine)",
                             package.describe(), spec.name));
    }
    if (spec.isPath()) {
      fs::path const& directory = spec.path().directory;
      if (!fs::is_directory(directory, ec)) {
        throw fail(fmt::format("directory not found: {}", directory.string()));
      }
      fs::path const dependencyManifest = directory / ProjectManifest::FILE_NAME;
      if (!fs::is_regular_file(dependencyManifest, ec)) {
        throw fail(fmt::format("no {} in {}", ProjectManifest::FILE_NAME, directory.string()));
      }
      const Package& dependency =
          loadPackage(dependencyManifest, std::nullopt, false, resolveGitHub);
      addDependency(package, spec, &dependency);
      continue;
    }
    const Package* dependency = nullptr;
    if (resolveGitHub) {
      if (std::optional<InstalledPackage> installed = resolveGitHub(spec.github(), package)) {
        dependency = &loadPackage(installed->root / ProjectManifest::FILE_NAME,
                                  std::move(installed->identity), false, resolveGitHub);
      }
    }
    addDependency(package, spec, dependency);
  }
  return package;
}

auto PackageGraph::load(const fs::path& rootManifestPath, const GitHubResolver& resolveGitHub)
    -> std::shared_ptr<const PackageGraph> {
  auto graph = std::make_shared<PackageGraph>();
  (void) graph->loadPackage(rootManifestPath, std::nullopt, true, resolveGitHub);
  return graph;
}

auto PackageGraph::forSourceFile(const fs::path& sourceFile, const GitHubResolver& resolveGitHub)
    -> std::shared_ptr<const PackageGraph> {
  if (sourceFile.empty()) {
    return nullptr;
  }
  std::optional<fs::path> const manifest =
      ProjectManifest::find(fs::absolute(sourceFile).parent_path());
  if (!manifest) {
    return nullptr;
  }
  return load(*manifest, resolveGitHub);
}

auto PackageGraph::resolveNamedImport(const std::string& importingFile,
                                      std::string_view packageName,
                                      std::string_view exportName) const -> NamedImport {
  const Package* importer = packageContaining(importingFile);
  const Package::Dependency* dependency =
      importer != nullptr ? importer->findDependency(packageName) : nullptr;
  if (dependency == nullptr) {
    return NamedImport{};
  }
  auto error = [](std::string message) -> NamedImport {
    return NamedImport{.kind = NamedImport::Kind::Error, .path = {}, .error = std::move(message)};
  };
  if (dependency->package == nullptr) {
    return error(fmt::format("Dependency `{}` ({}) is not installed; run `lesma install`",
                             packageName,
                             dependency->spec.describe()));
  }
  const Package& target = *dependency->package;
  const ProjectManifest& manifest = target.manifest;
  // `utils`, or `utilities 1.0.0 (dependency `utils`)` when the importer calls it otherwise.
  std::string const targetName =
      manifest.name == packageName && !target.registry
          ? fmt::format("`{}`", packageName)
          : fmt::format("`{}` (dependency `{}`)", target.describe(), packageName);
  if (exportName.empty()) {
    if (!manifest.lib) {
      std::string exportsHint;
      if (!manifest.exports.empty()) {
        std::vector<std::string> names;
        for (const auto& [name, _] : manifest.exports) {
          names.push_back(fmt::format("`{}.{}`", packageName, name));
        }
        exportsHint = fmt::format(" (it exports {})", fmt::join(names, ", "));
      }
      return error(fmt::format("Package {} cannot be imported: its les.jsonc has no \"lib\"{}",
                               targetName, exportsHint));
    }
    return NamedImport{
        .kind = NamedImport::Kind::Module, .path = manifest.lib->string(), .error = {}};
  }
  auto found = manifest.exports.find(std::string(exportName));
  if (found == manifest.exports.end()) {
    std::string known = "its les.jsonc declares no \"exports\"";
    if (!manifest.exports.empty()) {
      std::vector<std::string> names;
      for (const auto& [name, _] : manifest.exports) {
        names.push_back(fmt::format("`{}`", name));
      }
      known = fmt::format("it exports {}", fmt::join(names, ", "));
    }
    return error(fmt::format("Package {} has no export `{}`: {}", targetName, exportName, known));
  }
  return NamedImport{
      .kind = NamedImport::Kind::Module, .path = found->second.string(), .error = {}};
}

auto PackageGraph::checkPathImport(const std::string& importingFile, const std::string& targetPath,
                                   std::string_view written) const -> std::string {
  const Package* importer = packageContaining(importingFile);
  if (importer != nullptr && !isWithin(canonical(fs::absolute(targetPath)), importer->root)) {
    return fmt::format("`import \"{}\"` leaves package `{}`: a package's files import only files "
                       "inside its directory ({}); another package is imported by its name in "
                       "\"dependencies\"",
                       written, importer->describe(), importer->root.string());
  }
  const Package* target = packageContaining(targetPath);
  if (target != nullptr && target != importer) {
    return fmt::format("`import \"{}\"` reaches into package `{}`: another package is imported by "
                       "its name in \"dependencies\", which gives its \"lib\" and \"exports\" only",
                       written, target->describe());
  }
  return {};
}

auto PackageGraph::registryModulePath(const std::string& filePath) const
    -> std::optional<std::string> {
  const Package* package = packageContaining(filePath);
  if (package == nullptr || !package->registry) {
    return std::nullopt;
  }
  fs::path const relative = canonical(fs::absolute(filePath)).lexically_relative(package->root);
  return fmt::format("<{}@{}>/{}", package->registry->repository(),
                     package->registry->version.line().str(), relative.generic_string());
}
