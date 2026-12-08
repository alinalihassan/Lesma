#include "liblesma/Package/Lockfile.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <iterator>
#include <map>
#include <set>
#include <system_error>
#include <tuple>
#include <utility>

#include <llvm/ADT/SmallString.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/JSON.h>
#include <llvm/Support/raw_ostream.h>

#include <fmt/format.h>

#include "liblesma/Package/ContentHash.h"
#include "liblesma/Package/PackageError.h"

namespace lesma {

namespace fs = std::filesystem;

auto Lockfile::parse(std::string_view text, const fs::path& path) -> Lockfile {
  auto fail = [&path](const std::string& message) -> PackageError {
    return PackageError(PackageErrorKind::Invalid, path.string() + ": " + message);
  };
  constexpr std::string_view resolveAgain =
      "; fix it, or delete it to resolve the dependencies again (lesma install)";
  llvm::Expected<llvm::json::Value> parsed = llvm::json::parse(text);
  if (!parsed) {
    throw fail("not valid JSON: " + llvm::toString(parsed.takeError()) + std::string(resolveAgain));
  }
  const llvm::json::Object* root = parsed->getAsObject();
  if (root == nullptr) {
    throw fail("expected an object" + std::string(resolveAgain));
  }
  std::optional<int64_t> const format = root->getInteger("lockfileVersion");
  if (!format) {
    throw fail("not a lockfile: it has no \"lockfileVersion\"" + std::string(resolveAgain));
  }
  if (*format > FORMAT_VERSION) {
    throw fail("written by a newer lesma (lockfile format " + std::to_string(*format) +
               "; this lesma reads format " + std::to_string(FORMAT_VERSION) +
               "): upgrade lesma, or delete it to resolve the dependencies again");
  }
  if (*format < FORMAT_VERSION) {
    throw fail("unknown lockfile format " + std::to_string(*format) + std::string(resolveAgain));
  }

  Lockfile lockfile;
  const llvm::json::Value* packages = root->get("packages");
  if (packages == nullptr) {
    return lockfile;
  }
  const llvm::json::Object* packageObject = packages->getAsObject();
  if (packageObject == nullptr) {
    throw fail("\"packages\" must be an object" + std::string(resolveAgain));
  }
  for (const auto& [key, value] : *packageObject) {
    std::string const name = key.str();
    auto failEntry = [&](const std::string& message) -> PackageError {
      return fail(fmt::format("package \"{}\": {}{}", name, message, resolveAgain));
    };
    std::size_t const at = name.rfind('@');
    std::optional<PackageId> package =
        at == std::string::npos ? std::nullopt : PackageId::parse(name.substr(0, at));
    std::optional<SemVer> version =
        at == std::string::npos ? std::nullopt : SemVer::parse(name.substr(at + 1));
    if (!package || !version) {
      throw failEntry("expected \"owner/repo@X.Y.Z\"");
    }
    const llvm::json::Object* entry = value.getAsObject();
    if (entry == nullptr) {
      throw failEntry("expected an object");
    }
    LockedPackage locked{.package = *package,
                         .version = *version,
                         .tag = entry->getString("tag").value_or("").str(),
                         .commit = entry->getString("commit").value_or("").str(),
                         .contentHash = entry->getString("hash").value_or("").str(),
                         .dependencies = {}};
    if (!ContentHash::isWellFormed(locked.contentHash)) {
      throw failEntry("\"hash\" must be a content hash, sha256-<hex>");
    }
    bool const commitValid = (locked.commit.size() == 40 || locked.commit.size() == 64) &&
                             std::ranges::all_of(locked.commit, [](char c) -> bool {
                               return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
                             });
    if (!locked.commit.empty() && !commitValid) {
      throw failEntry("\"commit\" must be a commit id (40 or 64 lowercase hex digits)");
    }
    if (const llvm::json::Value* dependencies = entry->get("dependencies")) {
      const llvm::json::Object* object = dependencies->getAsObject();
      if (object == nullptr) {
        throw failEntry("\"dependencies\" must be an object");
      }
      for (const auto& [requirementText, chosen] : *object) {
        std::optional<llvm::StringRef> const chosenText = chosen.getAsString();
        std::optional<SemVer> chosenVersion =
            chosenText ? SemVer::parse(chosenText->str()) : std::nullopt;
        std::optional<Requirement> requirement;
        try {
          requirement = Requirement::parse(requirementText.str());
        } catch (const PackageError&) { // NOLINT(bugprone-empty-catch)
        }
        if (!requirement || !chosenVersion) {
          throw failEntry("dependency \"" + requirementText.str() +
                          "\": expected \"owner/repo@X.Y.Z\": \"X.Y.Z\"");
        }
        locked.dependencies.push_back(
            LockedPackage::Dependency{.requirement = *requirement, .version = *chosenVersion});
      }
    }
    lockfile.packages.push_back(std::move(locked));
  }
  lockfile.sort();
  return lockfile;
}

auto Lockfile::read(const fs::path& path) -> std::optional<Lockfile> {
  std::ifstream file(path, std::ios::binary);
  if (!file) {
    std::error_code ec;
    if (!fs::exists(path, ec)) {
      return std::nullopt;
    }
    throw PackageError(PackageErrorKind::Io, path.string() + ": cannot read the file");
  }
  std::string const text((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
  return parse(text, path);
}

auto Lockfile::sort() -> void {
  for (LockedPackage& locked : packages) {
    std::ranges::sort(
        locked.dependencies,
        [](const LockedPackage::Dependency& a, const LockedPackage::Dependency& b) -> bool {
          return std::tie(a.requirement.package, a.requirement.minimum, a.version) <
                 std::tie(b.requirement.package, b.requirement.minimum, b.version);
        });
  }
  std::ranges::sort(packages, [](const LockedPackage& a, const LockedPackage& b) -> bool {
    return std::tie(a.package, a.version) < std::tie(b.package, b.version);
  });
}

auto Lockfile::quote(std::string_view text) -> std::string {
  // Every value is a name, version, tag, commit or hash, but a tag may hold anything git allows.
  std::string quoted = "\"";
  for (char const c : text) {
    if (c == '"' || c == '\\') {
      quoted += '\\';
      quoted += c;
    } else if (static_cast<unsigned char>(c) < 0x20) {
      std::array<char, 8> escape{};
      (void) std::snprintf(escape.data(), escape.size(), "\\u%04x", static_cast<unsigned>(c));
      quoted += escape.data();
    } else {
      quoted += c;
    }
  }
  return quoted + "\"";
}

auto Lockfile::str() const -> std::string {
  Lockfile sorted = *this;
  sorted.sort();
  std::string text = "{\n  \"lockfileVersion\": " + std::to_string(FORMAT_VERSION) + ",\n";
  if (sorted.packages.empty()) {
    return text + "  \"packages\": {}\n}\n";
  }
  text += "  \"packages\": {\n";
  for (std::size_t i = 0; i < sorted.packages.size(); ++i) {
    const LockedPackage& locked = sorted.packages[i];
    text += "    " + quote(locked.package.str() + "@" + locked.version.str()) + ": {\n";
    text += "      \"tag\": " + quote(locked.tag) + ",\n";
    text += "      \"commit\": " + quote(locked.commit) + ",\n";
    text += "      \"hash\": " + quote(locked.contentHash) + ",\n";
    if (locked.dependencies.empty()) {
      text += "      \"dependencies\": {}\n";
    } else {
      text += "      \"dependencies\": {\n";
      for (std::size_t j = 0; j < locked.dependencies.size(); ++j) {
        const LockedPackage::Dependency& dependency = locked.dependencies[j];
        text += "        " + quote(dependency.requirement.str()) + ": " +
                quote(dependency.version.str()) +
                (j + 1 < locked.dependencies.size() ? ",\n" : "\n");
      }
      text += "      }\n";
    }
    text += i + 1 < sorted.packages.size() ? "    },\n" : "    }\n";
  }
  return text + "  }\n}\n";
}

auto Lockfile::write(const fs::path& path) const -> void {
  std::string const text = str();
  {
    std::ifstream existing(path, std::ios::binary);
    if (existing && std::string((std::istreambuf_iterator<char>(existing)),
                                std::istreambuf_iterator<char>()) == text) {
      return; // unchanged: leave the file (and its modification time) alone
    }
  }
  llvm::SmallString<256> temporary;
  int fd = -1;
  if (llvm::sys::fs::createUniqueFile(path.string() + ".tmp-%%%%%%", fd, temporary)) {
    throw PackageError(PackageErrorKind::Io, "cannot write " + path.string());
  }
  {
    llvm::raw_fd_ostream out(fd, /*shouldClose=*/true);
    out << text;
    out.close();
    if (out.has_error()) {
      out.clear_error();
      std::error_code ec;
      fs::remove(temporary.str().str(), ec);
      throw PackageError(PackageErrorKind::Io, "cannot write " + path.string());
    }
  }
  if (std::rename(temporary.c_str(), path.c_str()) != 0) {
    int const error = errno;
    std::error_code ec;
    fs::remove(temporary.str().str(), ec);
    throw PackageError(PackageErrorKind::Io,
                       "cannot write " + path.string() + ": " + std::strerror(error));
  }
}

auto Lockfile::find(const PackageId& package, const CompatLine& line) const
    -> const LockedPackage* {
  auto it = std::ranges::find_if(packages, [&](const LockedPackage& locked) -> bool {
    return locked.package == package && locked.version.line() == line;
  });
  return it == packages.end() ? nullptr : &*it;
}

auto Lockfile::accepts(const SemVer& version, const Requirement& requirement,
                       const std::vector<Requirement>& onLine) -> bool {
  if (version.line() != requirement.minimum.line() ||
      SemVer::comparePrecedence(version, requirement.minimum) < 0) {
    return false;
  }
  return !version.isPrerelease() ||
         std::ranges::any_of(onLine, [&version](const Requirement& other) -> bool {
           return version.samePrecedence(other.minimum);
         });
}

auto Lockfile::differences(const std::vector<Requirement>& roots) const
    -> std::vector<std::string> {
  std::vector<std::string> found;
  // Every requirement on each line, the roots' and the locked packages' own.
  std::map<std::pair<PackageId, CompatLine>, std::vector<Requirement>> onLine;
  for (const Requirement& requirement : roots) {
    onLine[{requirement.package, requirement.minimum.line()}].push_back(requirement);
  }
  for (const LockedPackage& locked : packages) {
    for (const LockedPackage::Dependency& dependency : locked.dependencies) {
      onLine[{dependency.requirement.package, dependency.requirement.minimum.line()}].push_back(
          dependency.requirement);
    }
  }
  auto check = [&](const Requirement& requirement, const std::string& who) -> const LockedPackage* {
    const LockedPackage* locked = find(requirement.package, requirement.minimum.line());
    if (locked == nullptr) {
      found.push_back(who + " requires " + requirement.str() + ", which " + std::string(FILE_NAME) +
                      " does not list");
      return nullptr;
    }
    if (!accepts(locked->version, requirement,
                 onLine[{requirement.package, requirement.minimum.line()}])) {
      found.push_back(who + " requires " + requirement.str() + ", but " + std::string(FILE_NAME) +
                      " has " + locked->package.str() + " " + locked->version.str());
      return nullptr;
    }
    return locked;
  };

  std::set<const LockedPackage*> reached;
  std::deque<const LockedPackage*> queue;
  for (const Requirement& requirement : roots) {
    if (const LockedPackage* locked = check(requirement, "the project")) {
      queue.push_back(locked);
    }
  }
  while (!queue.empty()) {
    const LockedPackage* locked = queue.front();
    queue.pop_front();
    if (!reached.insert(locked).second) {
      continue;
    }
    std::string const who = locked->package.str() + " " + locked->version.str();
    for (const LockedPackage::Dependency& dependency : locked->dependencies) {
      const LockedPackage* target = check(dependency.requirement, who);
      if (target != nullptr && target->version != dependency.version) {
        found.push_back(std::string(FILE_NAME) + " records " + dependency.version.str() + " for " +
                        who + "'s " + dependency.requirement.str() + " but lists " +
                        target->version.str());
      }
      if (target != nullptr) {
        queue.push_back(target);
      }
    }
  }
  for (const LockedPackage& locked : packages) {
    if (!reached.contains(&locked)) {
      found.push_back(std::string(FILE_NAME) + " lists " + locked.package.str() + " " +
                      locked.version.str() + ", which nothing requires");
    }
  }
  return found;
}

} // namespace lesma
