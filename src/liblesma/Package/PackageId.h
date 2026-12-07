#pragma once

#include <compare>
#include <optional>
#include <string>
#include <string_view>

#include "liblesma/Package/SemVer.h"

namespace lesma {

/** A package: a GitHub repository, `owner/repo`.
 *
 *  GitHub compares owner and repository names without regard to case, so a PackageId is
 *  normalised to lowercase ASCII when it is made: `Lesma-Lang/JSON` and `lesma-lang/json` are one
 *  package, with one directory in the store and one URL. Only names GitHub itself accepts are
 *  valid, so a PackageId is always safe as a path component and in a URL:
 *  - owner: 1-39 letters, digits and `-`, not starting or ending with `-`, no `--`;
 *  - repo: 1-100 letters, digits, `-`, `_` and `.`, not `.` or `..`, not ending in `.git`. */
class PackageId {
public:
  /** \p text as `owner/repo`; nullopt if it is not a valid name. */
  [[nodiscard]] static auto parse(std::string_view text) -> std::optional<PackageId>;
  /** As parse(), but an invalid name throws PackageError (Invalid) saying what is wrong. */
  [[nodiscard]] static auto parseOrThrow(std::string_view text) -> PackageId;
  /** From the two parts; throws PackageError (Invalid) if either is not a valid name. */
  [[nodiscard]] static auto make(std::string_view owner, std::string_view repo) -> PackageId;

  [[nodiscard]] auto owner() const -> const std::string& { return ownerName; }
  [[nodiscard]] auto repo() const -> const std::string& { return repoName; }
  /** `owner/repo`, lowercase. */
  [[nodiscard]] auto str() const -> std::string { return ownerName + "/" + repoName; }

  auto operator<=>(const PackageId&) const = default;
  auto operator==(const PackageId&) const -> bool = default;

  /** Why \p owner is not a valid owner name, or empty if it is. */
  [[nodiscard]] static auto ownerProblem(std::string_view owner) -> std::string;
  /** Why \p repo is not a valid repository name, or empty if it is. */
  [[nodiscard]] static auto repoProblem(std::string_view repo) -> std::string;

private:
  PackageId(std::string owner, std::string repo)
      : ownerName(std::move(owner)), repoName(std::move(repo)) {}
  [[nodiscard]] static auto toLower(std::string_view text) -> std::string;

  std::string ownerName;
  std::string repoName;
};

/** A dependency: \p package at \p minimum or any later version on the same compatibility line.
 *  Written `owner/repo@1.4.0`. */
struct Requirement {
  PackageId package;
  SemVer minimum;

  /** `owner/repo@1.4.0`; throws PackageError (Invalid). */
  [[nodiscard]] static auto parse(std::string_view text) -> Requirement;
  [[nodiscard]] auto str() const -> std::string { return package.str() + "@" + minimum.str(); }
  auto operator==(const Requirement&) const -> bool = default;
};

} // namespace lesma
