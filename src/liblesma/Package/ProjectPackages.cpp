#include "liblesma/Package/ProjectPackages.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iterator>
#include <map>
#include <system_error>
#include <utility>

#include <llvm/ADT/SmallString.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/raw_ostream.h>

#include "fmt/format.h"

#include "liblesma/Common/Stdlib.h"
#include "liblesma/Driver/ManifestEditor.h"
#include "liblesma/Driver/ProjectManifest.h"
#include "liblesma/Package/GitHubSource.h"
#include "liblesma/Package/PackageError.h"
#include "liblesma/Package/PackageStore.h"

namespace lesma {

namespace fs = std::filesystem;

ProjectPackages::ProjectPackages(fs::path manifestPath, Options options, Notice notice)
    : manifestPath(fs::absolute(manifestPath).lexically_normal()), options(options),
      notice(notice ? std::move(notice) : [](const std::string&) -> void {}) {}

ProjectPackages::~ProjectPackages() = default;

auto ProjectPackages::lockfilePath() const -> fs::path {
  return manifestPath.parent_path() / Lockfile::FILE_NAME;
}

auto ProjectPackages::github() -> GitHubSource& {
  if (!githubSource) {
    githubSource = std::make_unique<GitHubSource>();
  }
  return *githubSource;
}

auto ProjectPackages::store() -> PackageStore& {
  if (!packageStore) {
    packageStore = std::make_unique<PackageStore>(PackageStore::defaultRoot(),
                                                  options.offline ? nullptr : &github());
  }
  return *packageStore;
}

auto ProjectPackages::requireNetworkCommands([[maybe_unused]] const char* command) -> void {
#ifdef __EMSCRIPTEN__
  throw PackageError(PackageErrorKind::Unavailable,
                     fmt::format("lesma {} is not available in the compiler for the web: it needs "
                                 "the network and a package store",
                                 command));
#endif
}

auto ProjectPackages::requirementsOf(const PackageGraph& pathGraph) -> std::vector<Requirement> {
  std::vector<Requirement> roots;
  for (const auto& package : pathGraph.allPackages()) {
    for (const Package::Dependency& dependency : package->dependencies) {
      if (!dependency.spec.isPath() &&
          std::ranges::find(roots, dependency.spec.github()) == roots.end()) {
        roots.push_back(dependency.spec.github());
      }
    }
  }
  return roots;
}

auto ProjectPackages::readRequirements(const PackageId& package, const SemVer& version,
                                       const fs::path& directory) -> std::vector<Requirement> {
  std::string const label = package.str() + " " + version.str();
  fs::path const path = directory / ProjectManifest::FILE_NAME;
  std::error_code ec;
  if (!fs::is_regular_file(path, ec)) {
    throw PackageError(PackageErrorKind::Invalid,
                       fmt::format("{} has no {}: it is not a Lesma package ({})", label,
                                   ProjectManifest::FILE_NAME, directory.string()));
  }
  ProjectManifest manifest;
  try {
    manifest = ProjectManifest::load(path);
  } catch (const ProjectManifestError& e) {
    throw PackageError(PackageErrorKind::Invalid, fmt::format("{}: {}", label, e.what()));
  }
  std::vector<Requirement> requirements;
  for (const DependencySpec& spec : manifest.dependencies) {
    if (spec.dev) {
      continue; // for building that package alone
    }
    if (spec.isPath()) {
      throw PackageError(PackageErrorKind::Invalid,
                         fmt::format("{} is a package from GitHub, which may not have path "
                                     "dependencies (\"{}\" names a directory, which only exists "
                                     "on its author's machine)",
                                     label, spec.name));
    }
    requirements.push_back(spec.github());
  }
  return requirements;
}

auto ProjectPackages::fetched(const StoredPackage& stored) -> void {
  if (!stored.downloaded) {
    return;
  }
  notice(fmt::format("Downloaded {} {}", stored.package.str(), stored.version.str()));
  if (!stored.skipped.empty()) {
    std::string list;
    for (const std::string& entry : stored.skipped) {
      list += (list.empty() ? "" : ", ") + entry;
    }
    notice(fmt::format("warning: {} {}: {} archive entries were not extracted (links and special "
                       "files are skipped): {}",
                       stored.package.str(), stored.version.str(), stored.skipped.size(), list));
  }
}

auto ProjectPackages::resolve(const std::vector<Requirement>& roots,
                              const std::optional<Lockfile>& previous,
                              const std::vector<PackageId>& unlocked) -> Lockfile {
  PackageResolver::Locks locks;
  StorePackageSource::Pins pins;
  if (previous) {
    for (const LockedPackage& locked : previous->packages) {
      pins[{locked.package, locked.version}] =
          StorePackageSource::Pin{.commit = locked.commit, .contentHash = locked.contentHash};
      if (std::ranges::find(unlocked, locked.package) == unlocked.end()) {
        locks.emplace_back(locked.package, locked.version);
      }
    }
  }
  GitHubSource* source = options.offline ? nullptr : &github();
  StorePackageSource packages(store(), source, &ProjectPackages::readRequirements, options.offline,
                              pins);
  packages.observeFetches([this](const StoredPackage& stored) -> void { fetched(stored); });
  Resolution resolution;
  try {
    resolution = PackageResolver(packages).resolve(roots, locks);
  } catch (const PackageError& e) {
    if (!options.offline || e.kind() != PackageErrorKind::Resolution) {
      throw;
    }
    throw PackageError(PackageErrorKind::Offline,
                       fmt::format("{}\n(--offline: only the versions in the package store, {}, "
                                   "were considered; run `lesma install` online to download "
                                   "them)",
                                   e.what(), store().root().string()));
  }

  Lockfile lockfile;
  for (const ResolvedPackage& resolved : resolution.packages) {
    std::optional<StoredPackage> const stored = store().find(resolved.package, resolved.version);
    if (!stored) {
      throw PackageError(PackageErrorKind::Io, fmt::format("{} {} vanished from the package store",
                                                           resolved.package.str(),
                                                           resolved.version.str()));
    }
    LockedPackage locked{.package = resolved.package,
                         .version = resolved.version,
                         .tag = stored->tag,
                         .commit = stored->commit,
                         .contentHash = stored->contentHash,
                         .dependencies = {}};
    // Downloaded by a locked commit, the store does not know the tag: the old lockfile does.
    const LockedPackage* old =
        previous ? previous->find(resolved.package, resolved.version.line()) : nullptr;
    if (old != nullptr && old->version == resolved.version) {
      locked.tag = locked.tag.empty() ? old->tag : locked.tag;
      locked.commit = locked.commit.empty() ? old->commit : locked.commit;
    }
    if ((locked.tag.empty() || locked.commit.empty()) && source != nullptr) {
      for (const TaggedVersion& tagged : source->versions(resolved.package)) {
        if (tagged.version == resolved.version) {
          locked.tag = locked.tag.empty() ? tagged.tag : locked.tag;
          locked.commit = locked.commit.empty() ? tagged.commit : locked.commit;
        }
      }
    }
    for (const ResolvedDependency& dependency : resolved.dependencies) {
      locked.dependencies.push_back(LockedPackage::Dependency{
          .requirement = dependency.requirement, .version = dependency.version});
    }
    lockfile.packages.push_back(std::move(locked));
  }
  return lockfile;
}

auto ProjectPackages::installLocked(const Lockfile& lockfile) -> void {
  std::vector<std::string> missing;
  for (const LockedPackage& locked : lockfile.packages) {
    PackageStore::FetchRequest request{.package = locked.package,
                                       .version = locked.version,
                                       .commit = locked.commit,
                                       .expectedHash = locked.contentHash,
                                       .offline = options.offline};
    try {
      fetched(store().fetch(request));
    } catch (const PackageError& e) {
      if (e.kind() != PackageErrorKind::Offline) {
        throw;
      }
      missing.push_back(locked.package.str() + " " + locked.version.str());
    }
  }
  if (!missing.empty()) {
    std::string list;
    for (const std::string& package : missing) {
      list += "\n  " + package;
    }
    throw PackageError(PackageErrorKind::Offline,
                       fmt::format("{} package{} of {} not in the package store ({}), and "
                                   "--offline does not download:{}\nRun `lesma install` online "
                                   "first.",
                                   missing.size(), missing.size() == 1 ? " is" : "s are",
                                   Lockfile::FILE_NAME, store().root().string(), list));
  }
}

auto ProjectPackages::graphFrom(const Lockfile& lockfile) const
    -> std::shared_ptr<const PackageGraph> {
  const PackageStore& packages = *packageStore;
  return PackageGraph::load(
      manifestPath,
      [&](const Requirement& requirement,
          const Package&) -> std::optional<PackageGraph::InstalledPackage> {
        const LockedPackage* locked =
            lockfile.find(requirement.package, requirement.minimum.line());
        if (locked == nullptr) {
          return std::nullopt;
        }
        return PackageGraph::InstalledPackage{
            .root = packages.packageDirectory(locked->package, locked->version),
            .identity = RegistryIdentity{.package = locked->package, .version = locked->version}};
      });
}

auto ProjectPackages::sync(bool resolveAgain, const std::vector<PackageId>& unlocked)
    -> SyncResult {
  SyncResult result;
  std::shared_ptr<const PackageGraph> pathGraph = PackageGraph::load(manifestPath);
  std::vector<Requirement> const roots = requirementsOf(*pathGraph);
  if (roots.empty()) {
    result.graph = std::move(pathGraph); // nothing from GitHub: no lockfile, no store
    return result;
  }
  result.before = Lockfile::read(lockfilePath());
  std::vector<std::string> const differences =
      result.before ? result.before->differences(roots) : std::vector<std::string>{};
  Lockfile lockfile;
  if (result.before && differences.empty() && !resolveAgain) {
    lockfile = *result.before;
    (void) store();
    installLocked(lockfile);
  } else {
    if (options.frozen) {
      std::string message;
      if (!result.before) {
        message = fmt::format("there is no {} and --frozen does not write one; run `lesma "
                              "install` and commit {}",
                              Lockfile::FILE_NAME, Lockfile::FILE_NAME);
      } else if (resolveAgain) {
        message = fmt::format("--frozen does not change {}", Lockfile::FILE_NAME);
      } else {
        message = fmt::format("{} does not match {}, and --frozen does not change it:",
                              Lockfile::FILE_NAME, ProjectManifest::FILE_NAME);
        for (const std::string& difference : differences) {
          message += "\n  " + difference;
        }
        message += "\nRun `lesma install` and commit " + std::string(Lockfile::FILE_NAME) + ".";
      }
      throw PackageError(PackageErrorKind::Resolution, message);
    }
    lockfile = resolve(roots, result.before, unlocked);
    installLocked(lockfile);
    if (!result.before || lockfile.str() != result.before->str()) {
      lockfile.write(lockfilePath());
      notice(fmt::format("{} {} ({} package{})", result.before ? "Updated" : "Wrote",
                         Lockfile::FILE_NAME, lockfile.packages.size(),
                         lockfile.packages.size() == 1 ? "" : "s"));
    }
  }
  result.graph = graphFrom(lockfile);
  result.after = std::move(lockfile);
  return result;
}

auto ProjectPackages::graphForBuild(const fs::path& manifestPath, const Options& options,
                                    const Notice& notice) -> std::shared_ptr<const PackageGraph> {
  ProjectPackages packages(manifestPath, options, notice);
  return packages.sync(false, {}).graph;
}

auto ProjectPackages::graphForEditor(const fs::path& sourceFile)
    -> std::shared_ptr<const PackageGraph> {
  std::shared_ptr<const PackageGraph> pathGraph = PackageGraph::forSourceFile(sourceFile);
  if (pathGraph == nullptr || requirementsOf(*pathGraph).empty()) {
    return pathGraph;
  }
  fs::path const manifestPath = pathGraph->root().manifest.path;
  std::optional<Lockfile> lockfile;
  try {
    lockfile = Lockfile::read(manifestPath.parent_path() / Lockfile::FILE_NAME);
  } catch (const PackageError&) { // NOLINT(bugprone-empty-catch)
    // An unreadable lockfile: the newest installed versions stand in, as without one.
  }
  PackageStore const store(PackageStore::defaultRoot());
  return PackageGraph::load(
      manifestPath,
      [&](const Requirement& requirement,
          const Package&) -> std::optional<PackageGraph::InstalledPackage> {
        auto installed = [&](const SemVer& version) -> std::optional<PackageGraph::InstalledPackage> {
          std::error_code ec;
          fs::path directory = store.packageDirectory(requirement.package, version);
          if (!fs::is_directory(directory, ec)) {
            return std::nullopt;
          }
          return PackageGraph::InstalledPackage{
              .root = std::move(directory),
              .identity = RegistryIdentity{.package = requirement.package, .version = version}};
        };
        const LockedPackage* locked =
            lockfile ? lockfile->find(requirement.package, requirement.minimum.line()) : nullptr;
        if (locked != nullptr && Lockfile::accepts(locked->version, requirement, {requirement})) {
          if (auto package = installed(locked->version)) {
            return package;
          }
        }
        std::vector<SemVer> versions = store.installedVersions(requirement.package);
        for (auto it = versions.rbegin(); it != versions.rend(); ++it) {
          if (it->satisfiesMinimum(requirement.minimum)) {
            return installed(*it);
          }
        }
        return std::nullopt;
      });
}

auto ProjectPackages::keyForRepository(const std::string& repo) -> std::optional<std::string> {
  std::string key;
  for (char const c : repo) {
    auto const u = static_cast<unsigned char>(c);
    key += std::isalnum(u) != 0 ? static_cast<char>(std::tolower(u)) : '_';
  }
  if (!key.empty() && std::isdigit(static_cast<unsigned char>(key.front())) != 0) {
    key.insert(key.begin(), '_');
  }
  if (!ProjectManifest::isValidDependencyKey(key)) {
    return std::nullopt;
  }
  return key;
}

auto ProjectPackages::readManifestText() const -> std::string {
  std::ifstream file(manifestPath, std::ios::binary);
  if (!file) {
    throw ProjectManifestError(fmt::format("{}: cannot read the file", manifestPath.string()));
  }
  return {(std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>()};
}

auto ProjectPackages::writeManifest(const std::string& text) const -> void {
  llvm::SmallString<256> temporary;
  int fd = -1;
  auto fail = [this]() -> ProjectManifestError {
    return ProjectManifestError(fmt::format("{}: cannot write the file", manifestPath.string()));
  };
  if (llvm::sys::fs::createUniqueFile(manifestPath.string() + ".tmp-%%%%%%", fd, temporary)) {
    throw fail();
  }
  {
    llvm::raw_fd_ostream out(fd, /*shouldClose=*/true);
    out << text;
    out.close();
    if (out.has_error()) {
      out.clear_error();
      std::error_code ec;
      fs::remove(temporary.str().str(), ec);
      throw fail();
    }
  }
  std::error_code ec;
  // Keep the file's permissions (createUniqueFile makes it 0600).
  fs::permissions(temporary.str().str(), fs::status(manifestPath, ec).permissions(), ec);
  if (std::rename(temporary.c_str(), manifestPath.c_str()) != 0) {
    fs::remove(temporary.str().str(), ec);
    throw fail();
  }
}

auto ProjectPackages::editAndSync(const std::string& newText) -> SyncResult {
  // Whatever the edit breaks is reported before anything is written.
  (void) ProjectManifest::parse(newText, manifestPath);
  std::string const original = readManifestText();
  std::optional<std::string> originalLock;
  if (std::ifstream lock(lockfilePath(), std::ios::binary); lock) {
    originalLock = std::string((std::istreambuf_iterator<char>(lock)),
                               std::istreambuf_iterator<char>());
  }
  writeManifest(newText);
  try {
    SyncResult result = sync(false, {});
    if (!result.after && originalLock) {
      // No GitHub dependencies are left: neither is a lockfile.
      std::error_code ec;
      fs::remove(lockfilePath(), ec);
      notice(fmt::format("Removed {} (no GitHub dependencies are left)", Lockfile::FILE_NAME));
    }
    return result;
  } catch (...) {
    writeManifest(original);
    if (originalLock) {
      if (std::ofstream lock(lockfilePath(), std::ios::binary | std::ios::trunc); lock) {
        lock << *originalLock;
      }
    }
    throw;
  }
}

auto ProjectPackages::init(const fs::path& directory, bool library, const Notice& notice) -> void {
  fs::path const root = fs::absolute(directory).lexically_normal();
  std::error_code ec;
  fs::create_directories(root, ec);
  if (ec) {
    throw ProjectManifestError(fmt::format("cannot create {}: {}", root.string(), ec.message()));
  }
  fs::path const manifestPath = root / ProjectManifest::FILE_NAME;
  fs::path const sourcePath = library ? root / "src" / "lib.les" : root / "main.les";
  for (const fs::path& path : {manifestPath, sourcePath}) {
    if (fs::exists(path, ec)) {
      throw ProjectManifestError(
          fmt::format("{} already exists; lesma init does not overwrite files", path.string()));
    }
  }
  // The directory's name, as a package name: letters, digits, `-` and `_`.
  std::string name;
  std::string const directoryName =
      (root.has_filename() ? root.filename() : root.parent_path().filename()).string();
  for (char const c : directoryName) {
    auto const u = static_cast<unsigned char>(c);
    if (std::isalnum(u) != 0 || c == '_' || c == '-') {
      name += c;
    } else if (!name.empty()) {
      name += '-';
    }
  }
  while (!name.empty() && std::isalnum(static_cast<unsigned char>(name.front())) == 0) {
    name.erase(name.begin());
  }
  if (name.empty()) {
    name = "app";
  }
  std::string manifest = "{\n  \"name\": \"" + name + "\",\n  \"version\": \"0.1.0\",\n";
  if (library) {
    manifest += "  \"lib\": \"src/lib.les\",\n";
  }
  manifest += "  \"dependencies\": {}\n}\n";
  std::string const source =
      library ? "// What `import " + name +
                    "` gives a project that depends on this package.\n"
                    "export func greet(name: str) -> str {\n  return \"Hello, ${name}!\"\n}\n"
              : std::string("print(\"Hello, world!\")\n");
  fs::create_directories(sourcePath.parent_path(), ec);
  for (const auto& [path, text] : {std::pair{manifestPath, manifest}, {sourcePath, source}}) {
    std::ofstream out(path, std::ios::binary);
    out << text;
    if (!out) {
      throw ProjectManifestError(fmt::format("cannot write {}", path.string()));
    }
  }
  notice(fmt::format("Created {} in {}: {} and {}", name, root.string(),
                     ProjectManifest::FILE_NAME,
                     sourcePath.lexically_relative(root).generic_string()));
}

auto ProjectPackages::addGitHub(const std::string& spec, const std::string& key, bool dev)
    -> void {
  requireNetworkCommands("add");
  std::size_t const at = spec.rfind('@');
  PackageId const package =
      PackageId::parseOrThrow(at == std::string::npos ? spec : spec.substr(0, at));
  SemVer minimum;
  if (at != std::string::npos) {
    try {
      minimum = SemVer::parseOrThrow(spec.substr(at + 1));
    } catch (const PackageError&) {
      throw PackageError(PackageErrorKind::Invalid,
                         fmt::format("'{}': the version is a minimum, written X.Y.Z (such as {}@1.4.0, "
                                     "which means 1.4.0 or any later 1.x version)",
                                     spec, package.str()));
    }
  } else {
    std::vector<SemVer> releases;
    if (options.offline) {
      releases = store().installedVersions(package);
    } else {
      for (const TaggedVersion& tagged : github().versions(package)) {
        releases.push_back(tagged.version);
      }
    }
    std::erase_if(releases, [](const SemVer& version) -> bool { return version.isPrerelease(); });
    if (releases.empty()) {
      throw PackageError(
          PackageErrorKind::NotFound,
          fmt::format("{} has no released versions{} (tags named vX.Y.Z); add a prerelease by "
                      "naming it: lesma add {}@X.Y.Z-rc.1",
                      package.str(), options.offline ? " in the package store" : "",
                      package.str()));
    }
    minimum = *std::ranges::max_element(releases);
  }

  std::string name = key;
  if (name.empty()) {
    std::optional<std::string> derived = keyForRepository(package.repo());
    if (!derived) {
      throw PackageError(PackageErrorKind::Invalid,
                         fmt::format("cannot name the dependency after the repository \"{}\"; "
                                     "choose a name with --as <name>",
                                     package.repo()));
    }
    name = *derived;
  }
  ProjectManifest const manifest = ProjectManifest::load(manifestPath);
  if (const DependencySpec* existing = manifest.findDependency(name, true)) {
    bool const samePackage =
        !existing->isPath() && existing->github().package == package && existing->dev == dev;
    if (!samePackage) {
      throw PackageError(PackageErrorKind::Invalid,
                         fmt::format("{} already has a {} `{}` ({}); choose another name with "
                                     "--as <name>",
                                     ProjectManifest::FILE_NAME,
                                     existing->dev ? "devDependency" : "dependency", name,
                                     existing->describe()));
    }
  }
  Requirement const requirement{.package = package, .minimum = minimum};
  std::string text;
  try {
    text = ManifestEditor::setDependency(readManifestText(),
                                         dev ? "devDependencies" : "dependencies", name,
                                         "\"" + requirement.str() + "\"");
    (void) ProjectManifest::parse(text, manifestPath);
  } catch (const ProjectManifestError& e) {
    // A name the manifest rejects (a keyword, a stdlib module): say so in `add`'s terms.
    throw PackageError(PackageErrorKind::Invalid,
                       fmt::format("{}{}", e.what(),
                                   key.empty() ? "; choose a name with --as <name>" : ""));
  }
  SyncResult const result = editAndSync(text);
  reportChanges(result, package);
  const LockedPackage* locked =
      result.after ? result.after->find(package, minimum.line()) : nullptr;
  notice(fmt::format("Added {}{}: {}{}", name, dev ? " (dev)" : "", requirement.str(),
                     locked != nullptr ? fmt::format(" (locked {})", locked->version.str())
                                       : std::string{}));
}

auto ProjectPackages::addPath(const fs::path& directory, const std::string& key, bool dev)
    -> void {
  requireNetworkCommands("add");
  fs::path const dependencyRoot = fs::absolute(directory).lexically_normal();
  fs::path const dependencyManifest = dependencyRoot / ProjectManifest::FILE_NAME;
  std::error_code ec;
  if (!fs::is_regular_file(dependencyManifest, ec)) {
    throw ProjectManifestError(
        fmt::format("no {} in {}", ProjectManifest::FILE_NAME, dependencyRoot.string()));
  }
  ProjectManifest const dependency = ProjectManifest::load(dependencyManifest);
  std::string name = key;
  if (name.empty()) {
    std::optional<std::string> derived = keyForRepository(dependency.name);
    if (!derived) {
      throw PackageError(PackageErrorKind::Invalid,
                         fmt::format("cannot name the dependency after the package \"{}\"; "
                                     "choose a name with --as <name>",
                                     dependency.name));
    }
    name = *derived;
  }
  fs::path relative = dependencyRoot.lexically_relative(manifestPath.parent_path());
  std::string const written = relative.empty() ? dependencyRoot.generic_string()
                                               : relative.generic_string();
  ProjectManifest const manifest = ProjectManifest::load(manifestPath);
  if (const DependencySpec* existing = manifest.findDependency(name, true)) {
    throw PackageError(PackageErrorKind::Invalid,
                       fmt::format("{} already has a {} `{}` ({}); choose another name with "
                                   "--as <name>",
                                   ProjectManifest::FILE_NAME,
                                   existing->dev ? "devDependency" : "dependency", name,
                                   existing->describe()));
  }
  std::string text;
  try {
    std::string value = "{ \"path\": \"";
    for (char const c : written) {
      value += c == '"' || c == '\\' ? std::string("\\") + c : std::string(1, c);
    }
    value += "\" }";
    text = ManifestEditor::setDependency(readManifestText(),
                                         dev ? "devDependencies" : "dependencies", name, value);
    (void) ProjectManifest::parse(text, manifestPath);
  } catch (const ProjectManifestError& e) {
    throw PackageError(PackageErrorKind::Invalid,
                       fmt::format("{}{}", e.what(),
                                   key.empty() ? "; choose a name with --as <name>" : ""));
  }
  reportChanges(editAndSync(text), std::nullopt);
  notice(fmt::format("Added {}{}: {}", name, dev ? " (dev)" : "", written));
}

auto ProjectPackages::remove(const std::string& key) -> void {
  requireNetworkCommands("remove");
  ProjectManifest const manifest = ProjectManifest::load(manifestPath);
  const DependencySpec* spec = manifest.findDependency(key, true);
  if (spec == nullptr) {
    std::string names;
    for (const DependencySpec& dependency : manifest.dependencies) {
      names += (names.empty() ? "" : ", ") + dependency.name;
    }
    throw PackageError(PackageErrorKind::NotFound,
                       fmt::format("{} has no dependency `{}`{}", manifestPath.string(), key,
                                   names.empty() ? "" : " (it has " + names + ")"));
  }
  std::string const description = spec->isPath()
                                       ? spec->path().directory.lexically_relative(
                                                                    manifestPath.parent_path())
                                             .generic_string()
                                       : spec->describe();
  std::optional<std::string> text = ManifestEditor::removeDependency(
      readManifestText(), spec->dev ? "devDependencies" : "dependencies", key);
  if (!text) {
    throw PackageError(PackageErrorKind::NotFound,
                       fmt::format("{}: cannot find `{}` in the file", manifestPath.string(), key));
  }
  reportChanges(editAndSync(*text), std::nullopt);
  notice(fmt::format("Removed {} ({})", key, description));
}

auto ProjectPackages::changes(const std::optional<Lockfile>& before, const Lockfile& after)
    -> std::vector<std::string> {
  std::vector<std::string> lines;
  std::map<std::pair<PackageId, CompatLine>, SemVer> old;
  if (before) {
    for (const LockedPackage& locked : before->packages) {
      old.emplace(std::pair{locked.package, locked.version.line()}, locked.version);
    }
  }
  for (const LockedPackage& locked : after.packages) {
    auto it = old.find({locked.package, locked.version.line()});
    if (it == old.end()) {
      lines.push_back(fmt::format("{} {} (new)", locked.package.str(), locked.version.str()));
      continue;
    }
    if (it->second != locked.version) {
      lines.push_back(fmt::format("{} {} → {}", locked.package.str(), it->second.str(),
                                  locked.version.str()));
    }
    old.erase(it);
  }
  for (const auto& [line, version] : old) {
    lines.push_back(fmt::format("{} {} (removed)", line.first.str(), version.str()));
  }
  return lines;
}

auto ProjectPackages::reportChanges(const SyncResult& result,
                                    const std::optional<PackageId>& added) -> void {
  if (!result.after || !result.before) {
    return; // the first lockfile: `Added` says what matters
  }
  for (const std::string& line : changes(result.before, *result.after)) {
    // The added package has a line of its own.
    if (!added || !line.starts_with(added->str() + " ") || !line.ends_with("(new)")) {
      notice(line);
    }
  }
}

auto ProjectPackages::newerLine(const PackageId& package, const CompatLine& line)
    -> std::optional<SemVer> {
  std::optional<SemVer> newest;
  for (const TaggedVersion& tagged : github().versions(package)) {
    if (!tagged.version.isPrerelease() && tagged.version.line() > line &&
        (!newest || *newest < tagged.version)) {
      newest = tagged.version;
    }
  }
  return newest;
}

auto ProjectPackages::update(const std::vector<std::string>& keys) -> void {
  requireNetworkCommands("update");
  ProjectManifest const manifest = ProjectManifest::load(manifestPath);
  std::vector<Requirement> named;
  for (const std::string& key : keys) {
    const DependencySpec* spec = manifest.findDependency(key, true);
    if (spec == nullptr) {
      throw PackageError(PackageErrorKind::NotFound, fmt::format("{} has no dependency `{}`",
                                                                 manifestPath.string(), key));
    }
    if (spec->isPath()) {
      throw PackageError(PackageErrorKind::Invalid,
                         fmt::format("`{}` is a path dependency: it is read from its directory, "
                                     "so there is no version to update",
                                     key));
    }
    named.push_back(spec->github());
  }
  std::vector<PackageId> unlocked;
  if (keys.empty()) {
    for (const DependencySpec& spec : manifest.dependencies) {
      if (!spec.isPath()) {
        named.push_back(spec.github());
      }
    }
    // Every locked version may change, not only the project's own dependencies'.
    if (std::optional<Lockfile> lockfile = Lockfile::read(lockfilePath())) {
      for (const LockedPackage& locked : lockfile->packages) {
        unlocked.push_back(locked.package);
      }
    }
  }
  for (const Requirement& requirement : named) {
    unlocked.push_back(requirement.package);
  }
  SyncResult const result = sync(true, unlocked);
  if (!result.after) {
    notice("Nothing to update: the project has no GitHub dependencies");
    return;
  }
  for (const std::string& line : changes(result.before, *result.after)) {
    notice(line);
  }
  if (options.offline) {
    return;
  }
  for (const Requirement& requirement : named) {
    if (std::optional<SemVer> newer = newerLine(requirement.package, requirement.minimum.line())) {
      notice(fmt::format("{} {} available: lesma add {}@{}", requirement.package.str(),
                         newer->str(), requirement.package.str(), newer->str()));
    }
  }
}

auto ProjectPackages::install() -> void {
  requireNetworkCommands("install");
  SyncResult const result = sync(false, {});
  if (!result.after) {
    return;
  }
  for (const LockedPackage& locked : result.after->packages) {
    std::string actual;
    try {
      actual = store().verify(locked.package, locked.version);
    } catch (const PackageError& e) {
      if (e.kind() != PackageErrorKind::Integrity) {
        throw;
      }
    }
    if (actual == locked.contentHash) {
      continue;
    }
    std::string const label = locked.package.str() + " " + locked.version.str();
    fs::path const directory = store().packageDirectory(locked.package, locked.version);
    if (options.offline) {
      throw PackageError(PackageErrorKind::Integrity,
                         fmt::format("{} was changed in the package store ({}), and --offline "
                                     "cannot download it again",
                                     label, directory.string()));
    }
    notice(fmt::format("warning: {} was changed in the package store ({}); downloading it again",
                       label, directory.string()));
    store().remove(locked.package, locked.version);
    fetched(store().fetch(PackageStore::FetchRequest{.package = locked.package,
                                                     .version = locked.version,
                                                     .commit = locked.commit,
                                                     .expectedHash = locked.contentHash,
                                                     .offline = false}));
  }
}

} // namespace lesma
