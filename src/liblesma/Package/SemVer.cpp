#include "liblesma/Package/SemVer.h"

#include <algorithm>
#include <array>
#include <limits>

#include "liblesma/Package/PackageError.h"

namespace lesma {

auto CompatLine::str() const -> std::string {
  if (minor.has_value()) {
    return std::to_string(major) + "." + std::to_string(*minor);
  }
  return std::to_string(major);
}

auto SemVer::parseNumber(std::string_view text) -> std::optional<std::uint64_t> {
  if (text.empty() || (text.size() > 1 && text.front() == '0')) {
    return std::nullopt;
  }
  std::uint64_t value = 0;
  for (char const c : text) {
    if (c < '0' || c > '9') {
      return std::nullopt;
    }
    auto const digit = static_cast<std::uint64_t>(c - '0');
    if (value > (std::numeric_limits<std::uint64_t>::max() - digit) / 10U) {
      return std::nullopt;
    }
    value = (value * 10U) + digit;
  }
  return value;
}

auto SemVer::isNumeric(std::string_view identifier) -> bool {
  return !identifier.empty() &&
         std::ranges::all_of(identifier, [](char c) -> bool { return c >= '0' && c <= '9'; });
}

auto SemVer::parseIdentifiers(std::string_view text, bool prerelease)
    -> std::optional<std::vector<std::string>> {
  std::vector<std::string> identifiers;
  while (true) {
    std::size_t const dot = text.find('.');
    std::string_view const part = text.substr(0, dot);
    if (part.empty()) {
      return std::nullopt;
    }
    for (char const c : part) {
      bool const ok =
          (c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-';
      if (!ok) {
        return std::nullopt;
      }
    }
    // Numeric prerelease identifiers take part in precedence, so `01` would be ambiguous.
    if (prerelease && isNumeric(part) && part.size() > 1 && part.front() == '0') {
      return std::nullopt;
    }
    identifiers.emplace_back(part);
    if (dot == std::string_view::npos) {
      return identifiers;
    }
    text.remove_prefix(dot + 1);
  }
}

auto SemVer::parse(std::string_view text) -> std::optional<SemVer> {
  SemVer version;
  std::size_t const plus = text.find('+');
  if (plus != std::string_view::npos) {
    auto build = parseIdentifiers(text.substr(plus + 1), false);
    if (!build) {
      return std::nullopt;
    }
    version.build = std::move(*build);
    text = text.substr(0, plus);
  }
  std::size_t const dash = text.find('-');
  if (dash != std::string_view::npos) {
    auto pre = parseIdentifiers(text.substr(dash + 1), true);
    if (!pre) {
      return std::nullopt;
    }
    version.prerelease = std::move(*pre);
    text = text.substr(0, dash);
  }
  std::array<std::uint64_t*, 3> const parts = {&version.major, &version.minor, &version.patch};
  for (std::size_t i = 0; i < 3; ++i) {
    std::size_t const dot = text.find('.');
    if ((i < 2) == (dot == std::string_view::npos)) {
      return std::nullopt;
    }
    auto number = parseNumber(text.substr(0, dot));
    if (!number) {
      return std::nullopt;
    }
    *parts.at(i) = *number;
    text = i < 2 ? text.substr(dot + 1) : std::string_view();
  }
  return version;
}

auto SemVer::parseOrThrow(std::string_view text) -> SemVer {
  if (auto version = parse(text)) {
    return *version;
  }
  throw PackageError(PackageErrorKind::Invalid,
                     "'" + std::string(text) +
                         "' is not a version: expected MAJOR.MINOR.PATCH, e.g. 1.4.0");
}

auto SemVer::fromTag(std::string_view tag) -> std::optional<SemVer> {
  if (tag.starts_with('v')) {
    tag.remove_prefix(1);
  }
  return parse(tag);
}

auto SemVer::line() const -> CompatLine {
  if (major == 0) {
    return CompatLine{.major = 0, .minor = minor};
  }
  return CompatLine{.major = major, .minor = std::nullopt};
}

auto SemVer::str() const -> std::string {
  std::string text =
      std::to_string(major) + "." + std::to_string(minor) + "." + std::to_string(patch);
  auto append = [&text](char separator, const std::vector<std::string>& identifiers) -> void {
    for (std::size_t i = 0; i < identifiers.size(); ++i) {
      text += i == 0 ? separator : '.';
      text += identifiers[i];
    }
  };
  append('-', prerelease);
  append('+', build);
  return text;
}

auto SemVer::compareIdentifier(const std::string& a, const std::string& b) -> int {
  bool const aNumeric = isNumeric(a);
  bool const bNumeric = isNumeric(b);
  if (aNumeric && bNumeric) {
    // No leading zeros, so the longer number is the larger.
    if (a.size() != b.size()) {
      return a.size() < b.size() ? -1 : 1;
    }
  } else if (aNumeric != bNumeric) {
    return aNumeric ? -1 : 1;
  }
  // Same-length numbers compare as text too.
  int const c = a.compare(b);
  if (c == 0) {
    return 0;
  }
  return c < 0 ? -1 : 1;
}

auto SemVer::comparePrecedence(const SemVer& a, const SemVer& b) -> int {
  for (auto [x, y] :
       {std::pair{a.major, b.major}, std::pair{a.minor, b.minor}, std::pair{a.patch, b.patch}}) {
    if (x != y) {
      return x < y ? -1 : 1;
    }
  }
  // A release is newer than any of its prereleases.
  if (a.prerelease.empty() != b.prerelease.empty()) {
    return a.prerelease.empty() ? 1 : -1;
  }
  std::size_t const n = std::min(a.prerelease.size(), b.prerelease.size());
  for (std::size_t i = 0; i < n; ++i) {
    if (int const c = compareIdentifier(a.prerelease[i], b.prerelease[i]); c != 0) {
      return c;
    }
  }
  if (a.prerelease.size() != b.prerelease.size()) {
    return a.prerelease.size() < b.prerelease.size() ? -1 : 1;
  }
  return 0;
}

auto SemVer::operator<=>(const SemVer& other) const -> std::strong_ordering {
  if (int const c = comparePrecedence(*this, other); c != 0) {
    return c < 0 ? std::strong_ordering::less : std::strong_ordering::greater;
  }
  return build <=> other.build;
}

auto SemVer::satisfiesMinimum(const SemVer& minimum) const -> bool {
  if (line() != minimum.line() || comparePrecedence(*this, minimum) < 0) {
    return false;
  }
  return !isPrerelease() || samePrecedence(minimum);
}

} // namespace lesma
