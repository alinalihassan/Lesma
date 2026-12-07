#include "liblesma/Package/PackageId.h"

#include "liblesma/Package/PackageError.h"

namespace lesma {

auto PackageId::toLower(std::string_view text) -> std::string {
  std::string lower(text);
  for (char& c : lower) {
    if (c >= 'A' && c <= 'Z') {
      c = static_cast<char>(c - 'A' + 'a');
    }
  }
  return lower;
}

auto PackageId::ownerProblem(std::string_view owner) -> std::string {
  if (owner.empty()) {
    return "the owner is empty";
  }
  if (owner.size() > 39) {
    return "the owner is longer than 39 characters";
  }
  for (char const c : owner) {
    bool const ok =
        (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-';
    if (!ok) {
      return "the owner may only contain letters, digits and '-'";
    }
  }
  if (owner.front() == '-' || owner.back() == '-' || owner.contains("--")) {
    return "the owner may not start or end with '-' or contain '--'";
  }
  return {};
}

auto PackageId::repoProblem(std::string_view repo) -> std::string {
  if (repo.empty()) {
    return "the repository name is empty";
  }
  if (repo.size() > 100) {
    return "the repository name is longer than 100 characters";
  }
  for (char const c : repo) {
    bool const ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                    c == '-' || c == '_' || c == '.';
    if (!ok) {
      return "the repository name may only contain letters, digits, '-', '_' and '.'";
    }
  }
  if (repo == "." || repo == "..") {
    return "the repository name may not be '.' or '..'";
  }
  if (toLower(repo).ends_with(".git")) {
    return "name the repository without '.git'";
  }
  return {};
}

auto PackageId::parse(std::string_view text) -> std::optional<PackageId> {
  std::size_t const slash = text.find('/');
  if (slash == std::string_view::npos) {
    return std::nullopt;
  }
  std::string_view const owner = text.substr(0, slash);
  std::string_view const repo = text.substr(slash + 1);
  if (!ownerProblem(owner).empty() || !repoProblem(repo).empty()) {
    return std::nullopt;
  }
  return PackageId(toLower(owner), toLower(repo));
}

auto PackageId::make(std::string_view owner, std::string_view repo) -> PackageId {
  std::string problem = ownerProblem(owner);
  if (problem.empty()) {
    problem = repoProblem(repo);
  }
  if (!problem.empty()) {
    throw PackageError(PackageErrorKind::Invalid, "'" + std::string(owner) + "/" +
                                                      std::string(repo) +
                                                      "' is not a package name: " + problem);
  }
  return {toLower(owner), toLower(repo)};
}

auto PackageId::parseOrThrow(std::string_view text) -> PackageId {
  std::size_t const slash = text.find('/');
  if (slash == std::string_view::npos) {
    throw PackageError(PackageErrorKind::Invalid,
                       "'" + std::string(text) +
                           "' is not a package name: expected a GitHub repository, owner/repo");
  }
  return make(text.substr(0, slash), text.substr(slash + 1));
}

auto Requirement::parse(std::string_view text) -> Requirement {
  std::size_t const at = text.rfind('@');
  if (at == std::string_view::npos) {
    throw PackageError(PackageErrorKind::Invalid,
                       "'" + std::string(text) +
                           "' is not a requirement: expected owner/repo@version, e.g. "
                           "owner/repo@1.4.0");
  }
  return Requirement{.package = PackageId::parseOrThrow(text.substr(0, at)),
                     .minimum = SemVer::parseOrThrow(text.substr(at + 1))};
}

} // namespace lesma
