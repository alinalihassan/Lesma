#include "liblesma/Common/IntegerLiteralParse.h"

#include <climits>
#include <string_view>

namespace lesma {

/** The value of hex digit \p c (either case); 16 for anything else. */
[[nodiscard]] static auto digitValue(char c) -> unsigned {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'a' && c <= 'f') {
    return 10U + (c - 'a');
  }
  if (c >= 'A' && c <= 'F') {
    return 10U + (c - 'A');
  }
  return 16U;
}

[[nodiscard]] static auto parseMagnitude(std::string_view digits, unsigned base)
    -> std::optional<unsigned long long> {
  if (digits.empty()) {
    return std::nullopt;
  }
  unsigned long long acc = 0;
  for (char c : digits) {
    unsigned const v = digitValue(c);
    if (v >= base || acc > (ULLONG_MAX - v) / base) {
      return std::nullopt;
    }
    acc = acc * base + v;
  }
  return acc;
}

/** The base a `0b` / `0o` / `0x` prefix (either case) selects; 0 without one. */
[[nodiscard]] static auto explicitRadix(std::string_view s) -> unsigned {
  if (s.size() < 2U || s[0] != '0') {
    return 0U;
  }
  switch (s[1]) {
  case 'b':
  case 'B':
    return 2U;
  case 'o':
  case 'O':
    return 8U;
  case 'x':
  case 'X':
    return 16U;
  default:
    return 0U;
  }
}

auto integerLiteralHasExplicitRadix(std::string_view s) -> bool { return explicitRadix(s) != 0U; }

auto parseLesmaIntegerLiteral(std::string_view s) -> std::optional<long long> {
  auto const bits = parseLesmaIntegerLiteralBits(s);
  if (!bits.has_value() || *bits > static_cast<unsigned long long>(LLONG_MAX)) {
    return std::nullopt;
  }
  return static_cast<long long>(*bits);
}

auto integerLiteralNeedsUnsigned64(std::string_view s) -> bool {
  auto const bits = parseLesmaIntegerLiteralBits(s);
  return bits.has_value() && *bits > static_cast<unsigned long long>(LLONG_MAX);
}

auto integerLiteralIsInt64MinMagnitude(std::string_view s) -> bool {
  auto const bits = parseLesmaIntegerLiteralBits(s);
  return bits.has_value() && *bits == static_cast<unsigned long long>(LLONG_MAX) + 1ULL;
}

auto parseLesmaIntegerLiteralBits(std::string_view s) -> std::optional<unsigned long long> {
  unsigned const radix = explicitRadix(s);
  return radix != 0U ? parseMagnitude(s.substr(2), radix) : parseMagnitude(s, 10U);
}

} // namespace lesma
