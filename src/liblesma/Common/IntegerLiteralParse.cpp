#include "liblesma/Common/IntegerLiteralParse.h"

#include <climits>
#include <string_view>

namespace lesma {

[[nodiscard]] static auto digitValueBase2(char c) -> int {
  if (c == '0' || c == '1') {
    return c - '0';
  }
  return -1;
}

[[nodiscard]] static auto digitValueBase8(char c) -> int {
  if (c >= '0' && c <= '7') {
    return c - '0';
  }
  return -1;
}

[[nodiscard]] static auto digitValueBase10(char c) -> int {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  return -1;
}

[[nodiscard]] static auto digitValueBase16(char c) -> int {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'a' && c <= 'f') {
    return 10 + (c - 'a');
  }
  if (c >= 'A' && c <= 'F') {
    return 10 + (c - 'A');
  }
  return -1;
}

[[nodiscard]] static auto parseMagnitude(std::string_view digits, int base)
    -> std::optional<unsigned long long> {
  if (digits.empty()) {
    return std::nullopt;
  }
  auto digitAt = [base](char c) -> int {
    switch (base) {
    case 2:
      return digitValueBase2(c);
    case 8:
      return digitValueBase8(c);
    case 10:
      return digitValueBase10(c);
    case 16:
      return digitValueBase16(c);
    default:
      return -1;
    }
  };
  unsigned long long acc = 0;
  for (char c : digits) {
    int const v = digitAt(c);
    if (v < 0) {
      return std::nullopt;
    }
    auto const baseU = static_cast<unsigned long long>(base);
    auto const vU = static_cast<unsigned long long>(v);
    if (acc > (ULLONG_MAX - vU) / baseU) {
      return std::nullopt;
    }
    acc = acc * baseU + vU;
  }
  return acc;
}

auto integerLiteralHasExplicitRadix(std::string_view s) -> bool {
  return s.size() >= 2U && s[0] == '0' &&
         (s[1] == 'b' || s[1] == 'B' || s[1] == 'o' || s[1] == 'O' || s[1] == 'x' || s[1] == 'X');
}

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
  if (s.empty()) {
    return std::nullopt;
  }
  if (s.size() >= 2 && s[0] == '0') {
    char const q = s[1];
    if (q == 'b' || q == 'B') {
      return parseMagnitude(s.substr(2), 2);
    }
    if (q == 'o' || q == 'O') {
      return parseMagnitude(s.substr(2), 8);
    }
    if (q == 'x' || q == 'X') {
      return parseMagnitude(s.substr(2), 16);
    }
  }
  return parseMagnitude(s, 10);
}

} // namespace lesma
