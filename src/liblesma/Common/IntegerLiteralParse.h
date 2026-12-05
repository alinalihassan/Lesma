#pragma once

#include <optional>
#include <string_view>

namespace lesma {

/**
 * Parse a Lesma integer literal (decimal, or `0b` / `0o` / `0x` with optional `B`/`O`/`X`) whose
 * value fits in `int64`; nullopt otherwise.
 */
[[nodiscard]] auto parseLesmaIntegerLiteral(std::string_view s) -> std::optional<long long>;

/** Parse a Lesma integer literal whose value fits in 64 unsigned bits; nullopt otherwise. */
[[nodiscard]] auto parseLesmaIntegerLiteralBits(std::string_view s)
    -> std::optional<unsigned long long>;

/**
 * True if \p s is a valid literal above `INT64_MAX` (up to `UINT64_MAX`): such a literal has type
 * `uint64` instead of `int`.
 */
[[nodiscard]] auto integerLiteralNeedsUnsigned64(std::string_view s) -> bool;

/** True if \p s is 2^63 (`9223372036854775808`), so `-s` is `INT64_MIN`, an `int`. */
[[nodiscard]] auto integerLiteralIsInt64MinMagnitude(std::string_view s) -> bool;

/** True if \p s uses an explicit radix prefix (`0b` / `0o` / `0x`, any case for the letter). */
[[nodiscard]] auto integerLiteralHasExplicitRadix(std::string_view s) -> bool;

} // namespace lesma
