#pragma once

#include <cstddef>
#include <cstdint>

#if defined(LESMA_HAS_HIGHWAY)
#include <hwy/highway.h>
#endif

namespace lesma::simd {

#if defined(LESMA_HAS_HIGHWAY)
namespace hn = hwy::HWY_NAMESPACE;
#endif

/// Advance \p p past all ASCII space (' ') bytes using Google Highway SIMD.
[[nodiscard]] inline auto skipSpaces(const char* p, const char* end) noexcept -> const char* {
#if defined(LESMA_HAS_HIGHWAY)
  const hn::ScalableTag<uint8_t> d;
  const size_t N = hn::Lanes(d);
  const auto vSpace = hn::Set(d, static_cast<uint8_t>(' '));
  while (static_cast<size_t>(end - p) >= N) {
    const auto v = hn::LoadU(d, reinterpret_cast<const uint8_t*>(p));
    const intptr_t first = hn::FindFirstTrue(d, hn::Ne(v, vSpace));
    if (first >= 0) {
      return p + first;
    }
    p += N;
  }
#endif
  while (p < end && *p == ' ') {
    ++p;
  }
  return p;
}

/// Advance \p p past all ASCII spaces (' ') and tabs ('\t') using Google Highway SIMD.
[[nodiscard]] inline auto skipSpacesAndTabs(const char* p, const char* end) noexcept
    -> const char* {
#if defined(LESMA_HAS_HIGHWAY)
  const hn::ScalableTag<uint8_t> d;
  const size_t N = hn::Lanes(d);
  const auto vSpace = hn::Set(d, static_cast<uint8_t>(' '));
  const auto vTab = hn::Set(d, static_cast<uint8_t>('\t'));
  while (static_cast<size_t>(end - p) >= N) {
    const auto v = hn::LoadU(d, reinterpret_cast<const uint8_t*>(p));
    const auto isWs = hn::Or(hn::Eq(v, vSpace), hn::Eq(v, vTab));
    const intptr_t first = hn::FindFirstTrue(d, hn::Not(isWs));
    if (first >= 0) {
      return p + first;
    }
    p += N;
  }
#endif
  while (p < end && (*p == ' ' || *p == '\t')) {
    ++p;
  }
  return p;
}

/// Advance \p p past identifier continuation bytes [a-zA-Z0-9_] using Google Highway SIMD.
[[nodiscard]] inline auto scanIdentRest(const char* p, const char* end) noexcept -> const char* {
#if defined(LESMA_HAS_HIGHWAY)
  const hn::ScalableTag<uint8_t> d;
  const size_t N = hn::Lanes(d);
  const auto vLowerA = hn::Set(d, static_cast<uint8_t>('a'));
  const auto vLowerZ = hn::Set(d, static_cast<uint8_t>('z'));
  const auto vZero = hn::Set(d, static_cast<uint8_t>('0'));
  const auto vNine = hn::Set(d, static_cast<uint8_t>('9'));
  const auto vUnder = hn::Set(d, static_cast<uint8_t>('_'));
  const auto vFoldBit = hn::Set(d, static_cast<uint8_t>(0x20));
  while (static_cast<size_t>(end - p) >= N) {
    const auto v = hn::LoadU(d, reinterpret_cast<const uint8_t*>(p));
    // Lowercase and uppercase differ only by bit 0x20: fold to lowercase for alpha check.
    const auto vFold = hn::Or(v, vFoldBit);
    const auto isAlpha = hn::And(hn::Ge(vFold, vLowerA), hn::Le(vFold, vLowerZ));
    const auto isDigit = hn::And(hn::Ge(v, vZero), hn::Le(v, vNine));
    const auto isIdent = hn::Or(hn::Or(isAlpha, isDigit), hn::Eq(v, vUnder));
    const intptr_t first = hn::FindFirstTrue(d, hn::Not(isIdent));
    if (first >= 0) {
      return p + first;
    }
    p += N;
  }
#endif
  while (p < end) {
    const unsigned char c = static_cast<unsigned char>(*p);
    if (((c | 0x20U) >= 'a' && (c | 0x20U) <= 'z') || (c >= '0' && c <= '9') || c == '_') {
      ++p;
    } else {
      break;
    }
  }
  return p;
}

/// Advance \p p past ASCII decimal digits [0-9] using Google Highway SIMD.
[[nodiscard]] inline auto scanDigits(const char* p, const char* end) noexcept -> const char* {
#if defined(LESMA_HAS_HIGHWAY)
  const hn::ScalableTag<uint8_t> d;
  const size_t N = hn::Lanes(d);
  const auto vZero = hn::Set(d, static_cast<uint8_t>('0'));
  const auto vNine = hn::Set(d, static_cast<uint8_t>('9'));
  while (static_cast<size_t>(end - p) >= N) {
    const auto v = hn::LoadU(d, reinterpret_cast<const uint8_t*>(p));
    const auto isDig = hn::And(hn::Ge(v, vZero), hn::Le(v, vNine));
    const intptr_t first = hn::FindFirstTrue(d, hn::Not(isDig));
    if (first >= 0) {
      return p + first;
    }
    p += N;
  }
#endif
  while (p < end && *p >= '0' && *p <= '9') {
    ++p;
  }
  return p;
}

/// Find the first occurrence of \p target in [p, end), or return \p end.
[[nodiscard]] inline auto findByte(const char* p, const char* end, char target) noexcept
    -> const char* {
#if defined(LESMA_HAS_HIGHWAY)
  const hn::ScalableTag<uint8_t> d;
  const size_t N = hn::Lanes(d);
  const auto vTarget = hn::Set(d, static_cast<uint8_t>(target));
  while (static_cast<size_t>(end - p) >= N) {
    const auto v = hn::LoadU(d, reinterpret_cast<const uint8_t*>(p));
    const intptr_t first = hn::FindFirstTrue(d, hn::Eq(v, vTarget));
    if (first >= 0) {
      return p + first;
    }
    p += N;
  }
#endif
  while (p < end && *p != target) {
    ++p;
  }
  return p;
}

/// Find the first byte in [p, end) that is '"', '\\', '$', or '\n' (string literal scan).
[[nodiscard]] inline auto scanStringPlain(const char* p, const char* end) noexcept -> const char* {
#if defined(LESMA_HAS_HIGHWAY)
  const hn::ScalableTag<uint8_t> d;
  const size_t N = hn::Lanes(d);
  const auto vQuote = hn::Set(d, static_cast<uint8_t>('"'));
  const auto vSlash = hn::Set(d, static_cast<uint8_t>('\\'));
  const auto vDollar = hn::Set(d, static_cast<uint8_t>('$'));
  const auto vNewline = hn::Set(d, static_cast<uint8_t>('\n'));
  while (static_cast<size_t>(end - p) >= N) {
    const auto v = hn::LoadU(d, reinterpret_cast<const uint8_t*>(p));
    const auto stop = hn::Or(hn::Or(hn::Eq(v, vQuote), hn::Eq(v, vSlash)),
                             hn::Or(hn::Eq(v, vDollar), hn::Eq(v, vNewline)));
    const intptr_t first = hn::FindFirstTrue(d, stop);
    if (first >= 0) {
      return p + first;
    }
    p += N;
  }
#endif
  while (p < end) {
    const char c = *p;
    if (c == '"' || c == '\\' || c == '$' || c == '\n') {
      return p;
    }
    ++p;
  }
  return end;
}

/// Find the first byte in [p, end) that is '*' or '\n' (block comment scan).
[[nodiscard]] inline auto findStarOrNewline(const char* p, const char* end) noexcept
    -> const char* {
#if defined(LESMA_HAS_HIGHWAY)
  const hn::ScalableTag<uint8_t> d;
  const size_t N = hn::Lanes(d);
  const auto vStar = hn::Set(d, static_cast<uint8_t>('*'));
  const auto vNewline = hn::Set(d, static_cast<uint8_t>('\n'));
  while (static_cast<size_t>(end - p) >= N) {
    const auto v = hn::LoadU(d, reinterpret_cast<const uint8_t*>(p));
    const auto hit = hn::Or(hn::Eq(v, vStar), hn::Eq(v, vNewline));
    const intptr_t first = hn::FindFirstTrue(d, hit);
    if (first >= 0) {
      return p + first;
    }
    p += N;
  }
#endif
  while (p < end && *p != '*' && *p != '\n') {
    ++p;
  }
  return p;
}

} // namespace lesma::simd
