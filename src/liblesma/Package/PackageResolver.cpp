#include "liblesma/Package/PackageResolver.h"

#include <algorithm>
#include <deque>
#include <ranges>
#include <set>

#include "liblesma/Package/GitHubSource.h"
#include "liblesma/Package/PackageError.h"
#include "liblesma/Package/PackageStore.h"

namespace lesma {

auto Resolution::find(const PackageLine& line) const -> const ResolvedPackage* {
  auto it = std::ranges::find_if(packages, [&line](const ResolvedPackage& resolved) -> bool {
    return resolved.package == line.package && resolved.version.line() == line.line;
  });
  return it == packages.end() ? nullptr : &*it;
}

PackageResolver::PackageResolver(PackageSource& source) : source(source) {}

auto PackageResolver::versionsOf(const PackageId& package) -> const std::vector<SemVer>& {
  auto it = versionCache.find(package);
  if (it == versionCache.end()) {
    std::vector<SemVer> versions = source.versions(package);
    std::ranges::sort(versions);
    it = versionCache.emplace(package, std::move(versions)).first;
  }
  return it->second;
}

auto PackageResolver::requirementsOf(const PackageId& package, const SemVer& version)
    -> const std::vector<Requirement>& {
  auto key = std::make_pair(package, version);
  auto it = requirementCache.find(key);
  if (it == requirementCache.end()) {
    it = requirementCache.emplace(key, source.requirements(package, version)).first;
  }
  return it->second;
}

auto PackageResolver::isAcceptable(const SemVer& version, const std::vector<Demand>& demands)
    -> bool {
  bool named = false;
  for (const Demand& demand : demands) {
    const SemVer& minimum = demand.requirement.minimum;
    if (version.line() != minimum.line() || SemVer::comparePrecedence(version, minimum) < 0) {
      return false;
    }
    named = named || version.samePrecedence(minimum);
  }
  return !version.isPrerelease() || named;
}

auto PackageResolver::pickNewest(const PackageLine& line, const std::vector<Demand>& demands)
    -> SemVer {
  const std::vector<SemVer>& versions = versionsOf(line.package);
  for (const SemVer& version : std::ranges::reverse_view(versions)) {
    if (version.line() == line.line && isAcceptable(version, demands)) {
      return version;
    }
  }
  throw PackageError(PackageErrorKind::Resolution, unsatisfiable(line, demands));
}

auto PackageResolver::unsatisfiable(const PackageLine& line, const std::vector<Demand>& demands)
    -> std::string {
  std::string const lineName = line.line.str() + ".x";
  std::string message = "no version of " + line.package.str() +
                        " satisfies every requirement on its " + lineName + " line:\n";
  std::set<std::string> lines;
  for (const Demand& demand : demands) {
    std::string const who =
        demand.requiredBy.has_value()
            ? demand.requiredBy->first.str() + "@" + demand.requiredBy->second.str() + " requires "
            : std::string("the project requires ");
    lines.insert("  " + who + demand.requirement.str() + "\n");
  }
  for (const std::string& text : lines) {
    message += text;
  }
  const std::vector<SemVer>& versions = versionsOf(line.package);
  if (versions.empty()) {
    message += line.package.str() + " has no published versions (no tags named vX.Y.Z or X.Y.Z)";
    return message;
  }
  std::string onLine;
  std::string others;
  bool prereleaseOnly = true;
  for (const SemVer& version : versions) {
    std::string& list = version.line() == line.line ? onLine : others;
    list += (list.empty() ? "" : ", ") + version.str();
    if (version.line() == line.line && !version.isPrerelease()) {
      prereleaseOnly = false;
    }
  }
  if (onLine.empty()) {
    message += "no " + lineName + " versions are published (published: " + others + ")";
  } else {
    message += "published " + lineName + " versions: " + onLine;
    if (!others.empty()) {
      message += " (other lines: " + others + ")";
    }
    if (prereleaseOnly) {
      message += "\nprereleases are only used when a requirement names one exactly";
    }
  }
  return message;
}

auto PackageResolver::resolve(const std::vector<Requirement>& roots, const Locks& locked)
    -> Resolution {
  std::map<PackageLine, SemVer> chosen;
  for (const auto& [package, version] : locked) {
    chosen.insert_or_assign(PackageLine{.package = package, .line = version.line()}, version);
  }
  auto lineOf = [](const Requirement& requirement) -> PackageLine {
    return PackageLine{.package = requirement.package, .line = requirement.minimum.line()};
  };

  for (std::size_t round = 0; round < MAX_ROUNDS; ++round) {
    // What every line reachable from the roots through the current choices requires.
    std::map<PackageLine, std::vector<Demand>> demands;
    std::deque<PackageLine> queue;
    for (const Requirement& requirement : roots) {
      demands[lineOf(requirement)].push_back(
          Demand{.requiredBy = std::nullopt, .requirement = requirement});
      queue.push_back(lineOf(requirement));
    }
    std::set<PackageLine> expanded;
    while (!queue.empty()) {
      PackageLine const line = queue.front();
      queue.pop_front();
      auto choice = chosen.find(line);
      if (choice == chosen.end() || !expanded.insert(line).second) {
        continue;
      }
      SemVer const version = choice->second;
      for (const Requirement& requirement : requirementsOf(line.package, version)) {
        demands[lineOf(requirement)].push_back(Demand{
            .requiredBy = std::make_pair(line.package, version), .requirement = requirement});
        queue.push_back(lineOf(requirement));
      }
    }

    bool changed = false;
    for (const auto& [line, lineDemands] : demands) {
      auto choice = chosen.find(line);
      if (choice != chosen.end() && isAcceptable(choice->second, lineDemands)) {
        continue;
      }
      chosen.insert_or_assign(line, pickNewest(line, lineDemands));
      changed = true;
    }
    if (changed) {
      continue;
    }

    Resolution resolution;
    auto withVersion = [&chosen, &lineOf](const Requirement& requirement) -> ResolvedDependency {
      return ResolvedDependency{.requirement = requirement,
                                .version = chosen.at(lineOf(requirement))};
    };
    for (const Requirement& requirement : roots) {
      resolution.roots.push_back(withVersion(requirement));
    }
    for (const auto& [line, lineDemands] : demands) {
      ResolvedPackage resolved{
          .package = line.package, .version = chosen.at(line), .dependencies = {}};
      for (const Requirement& requirement : requirementsOf(line.package, resolved.version)) {
        resolved.dependencies.push_back(withVersion(requirement));
      }
      resolution.packages.push_back(std::move(resolved));
    }
    std::ranges::sort(resolution.packages,
                      [](const ResolvedPackage& a, const ResolvedPackage& b) -> bool {
                        return std::tie(a.package, a.version) < std::tie(b.package, b.version);
                      });
    return resolution;
  }
  throw PackageError(PackageErrorKind::Resolution, "the package versions did not settle after " +
                                                       std::to_string(MAX_ROUNDS) +
                                                       " rounds of choosing");
}

StorePackageSource::StorePackageSource(PackageStore& store, GitHubSource* github,
                                       ManifestReader readRequirements, bool offline, Pins pins)
    : store(store), github(github), readRequirements(std::move(readRequirements)), offline(offline),
      pins(std::move(pins)) {}

auto StorePackageSource::versions(const PackageId& package) -> std::vector<SemVer> {
  if (offline || github == nullptr) {
    return store.installedVersions(package);
  }
  std::vector<SemVer> versions;
  for (const TaggedVersion& tagged : github->versions(package)) {
    versions.push_back(tagged.version);
  }
  return versions;
}

auto StorePackageSource::requirements(const PackageId& package, const SemVer& version)
    -> std::vector<Requirement> {
  PackageStore::FetchRequest request{
      .package = package, .version = version, .commit = {}, .expectedHash = {}, .offline = offline};
  if (auto pin = pins.find(std::make_pair(package, version)); pin != pins.end()) {
    request.commit = pin->second.commit;
    if (!pin->second.contentHash.empty()) {
      request.expectedHash = pin->second.contentHash;
    }
  }
  StoredPackage const stored = store.fetch(request);
  if (fetchObserver) {
    fetchObserver(stored);
  }
  return readRequirements(package, version, stored.directory);
}

} // namespace lesma
