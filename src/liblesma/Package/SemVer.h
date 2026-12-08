#pragma once

#include <compare>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace lesma {

/** A package's compatibility line: versions on one line are interchangeable for code written
 *  against the line's oldest. The major version from 1.0.0 on; below it the minor, as Cargo
 *  does (`0.3.1` and `0.3.9` share line `0.3`, `0.4.0` starts another). A program has at most one
 *  version of a package per line. */
struct CompatLine {
  std::uint64_t major = 0;
  /** Set only when `major` is 0. */
  std::optional<std::uint64_t> minor;

  auto operator<=>(const CompatLine&) const = default;
  auto operator==(const CompatLine&) const -> bool = default;
  /** `1` or `0.3`. */
  [[nodiscard]] auto str() const -> std::string;
};

/** A Semantic Versioning 2.0.0 version: `MAJOR.MINOR.PATCH[-prerelease][+build]`, numbers
 *  without leading zeros, prerelease and build parts dot-separated identifiers of letters,
 *  digits and `-` (numeric prerelease identifiers without leading zeros).
 *
 *  Ordering is SemVer precedence (`1.0.0-alpha < 1.0.0-alpha.1 < 1.0.0-beta < 1.0.0`); build
 *  metadata does not take part in precedence (`samePrecedence`), but `<=>` and `==` compare it
 *  last so that the ordering is total and two different spellings are never equal. */
class SemVer {
public:
  std::uint64_t major = 0;
  std::uint64_t minor = 0;
  std::uint64_t patch = 0;
  /** Dot-separated identifiers after `-`; empty for a release. */
  std::vector<std::string> prerelease;
  /** Dot-separated identifiers after `+`; empty without build metadata. */
  std::vector<std::string> build;

  SemVer() = default;
  SemVer(std::uint64_t major, std::uint64_t minor, std::uint64_t patch)
      : major(major), minor(minor), patch(patch) {}

  /** \p text as a version (no `v` prefix, no surrounding space); nullopt if it is not one. */
  [[nodiscard]] static auto parse(std::string_view text) -> std::optional<SemVer>;
  /** As parse(), but a version that is not valid throws PackageError (Invalid) naming it. */
  [[nodiscard]] static auto parseOrThrow(std::string_view text) -> SemVer;
  /** A git tag naming a version: `vX.Y.Z...` or `X.Y.Z...`. */
  [[nodiscard]] static auto fromTag(std::string_view tag) -> std::optional<SemVer>;

  [[nodiscard]] auto isPrerelease() const -> bool { return !prerelease.empty(); }
  [[nodiscard]] auto line() const -> CompatLine;
  /** The canonical spelling, as parsed. */
  [[nodiscard]] auto str() const -> std::string;

  /** SemVer precedence: <0, 0 or >0. Build metadata is ignored. */
  [[nodiscard]] static auto comparePrecedence(const SemVer& a, const SemVer& b) -> int;
  [[nodiscard]] auto samePrecedence(const SemVer& other) const -> bool {
    return comparePrecedence(*this, other) == 0;
  }

  /** Whether this version may be used for a requirement whose minimum is \p minimum, on its own:
   *  the same compatibility line, at least as new, and not a prerelease unless it is the very
   *  prerelease \p minimum names. (With several requirements on one line, a prerelease any of
   *  them names is allowed for all: see PackageResolver.) */
  [[nodiscard]] auto satisfiesMinimum(const SemVer& minimum) const -> bool;

  auto operator<=>(const SemVer& other) const -> std::strong_ordering;
  auto operator==(const SemVer& other) const -> bool {
    return (*this <=> other) == std::strong_ordering::equal;
  }

private:
  [[nodiscard]] static auto parseNumber(std::string_view text) -> std::optional<std::uint64_t>;
  [[nodiscard]] static auto parseIdentifiers(std::string_view text, bool prerelease)
      -> std::optional<std::vector<std::string>>;
  [[nodiscard]] static auto isNumeric(std::string_view identifier) -> bool;
  [[nodiscard]] static auto compareIdentifier(const std::string& a, const std::string& b) -> int;
};

} // namespace lesma
