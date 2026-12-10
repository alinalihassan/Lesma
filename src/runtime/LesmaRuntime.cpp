#include "LesmaRuntime.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>

#if defined(__APPLE__)
#include <malloc/malloc.h>
#include <sys/sysctl.h>
#elif defined(__linux__)
#include <malloc.h>
#include <sys/auxv.h>
#endif
#if defined(__aarch64__)
#include <arm_acle.h>
#include <arm_neon.h>
#endif

#include <cstdio>

// Dragonbox (shortest round-trip digits of a float) as fmt ships it; header-only here, so the
// runtime archive holds the code and programs still link nothing but the C library.
#ifndef FMT_HEADER_ONLY
#define FMT_HEADER_ONLY 1
#endif
#include <fast_float/fast_float.h>
#include <fmt/format.h>
#include <hwy/highway.h>

namespace {

namespace hn = hwy::HWY_NAMESPACE;

// 2-digit lookup table for fast integer-to-decimal conversion (~3 ns vs snprintf ~80 ns).
alignas(64) constexpr char DIGIT_PAIRS[201] =
    "0001020304050607080910111213141516171819"
    "2021222324252627282930313233343536373839"
    "4041424344454647484950515253545556575859"
    "6061626364656667686970717273747576777879"
    "8081828384858687888990919293949596979899";

inline auto formatU64(char* buf, uint64_t value) noexcept -> int64_t {
  char tmp[24];
  char* p = tmp + sizeof(tmp);
  while (value >= 100U) {
    const uint64_t q = value / 100U;
    const uint64_t r = (value - q * 100U) * 2U;
    value = q;
    p -= 2;
    p[0] = DIGIT_PAIRS[r];
    p[1] = DIGIT_PAIRS[r + 1U];
  }
  if (value >= 10U) {
    const uint64_t r = value * 2U;
    p -= 2;
    p[0] = DIGIT_PAIRS[r];
    p[1] = DIGIT_PAIRS[r + 1U];
  } else {
    *--p = static_cast<char>('0' + value);
  }
  const int64_t len = static_cast<int64_t>((tmp + sizeof(tmp)) - p);
  std::memcpy(buf, p, static_cast<size_t>(len));
  return len;
}

// Fast 64-byte slab/freelist pool for small inline `str` objects (len <= 23 bytes).
// Single-threaded fast path uses 2-instruction non-atomic bump/freelist (~3 ns alloc, ~1.5 ns free);
// once `thread.spawn` invokes `__lesma_rt_enable_mt()`, new allocations fall back to malloc and
// frees of pre-existing slab strings push atomically onto a lock-free freelist.
constexpr size_t STR_SLAB_SLOT_BYTES = 64U;
constexpr size_t STR_SLAB_MAX_INLINE_LEN =
    STR_SLAB_SLOT_BYTES - sizeof(LesmaArcHeader) - sizeof(LesmaStrPayload) - 1U; // 23 bytes
constexpr size_t STR_SLAB_SLOTS_PER_CHUNK = 1024U; // 64 KiB per chunk

struct StrSlabChunk {
  StrSlabChunk* next;
  // Padding so slot 0 starts at offset 64 (64-byte aligned within the chunk).
  char pad[STR_SLAB_SLOT_BYTES - sizeof(StrSlabChunk*)];
  char slots[STR_SLAB_SLOTS_PER_CHUNK * STR_SLAB_SLOT_BYTES];
};

std::atomic<uint8_t> g_rt_mt{0U};
StrSlabChunk* g_slab_chunks = nullptr;
char* g_slab_bump = nullptr;
char* g_slab_end = nullptr;
void* g_slab_free_head = nullptr;
std::atomic<void*> g_slab_mt_free_head{nullptr};

extern "C" void __lesma_rt_str_destroy_slab(void* payload) noexcept {
  char* raw = static_cast<char*>(payload) - sizeof(LesmaArcHeader);
  if (__builtin_expect(g_rt_mt.load(std::memory_order_relaxed) == 0U, 1)) {
    *reinterpret_cast<void**>(raw) = g_slab_free_head;
    g_slab_free_head = raw;
  } else {
    void* head = g_slab_mt_free_head.load(std::memory_order_relaxed);
    do {
      *reinterpret_cast<void**>(raw) = head;
    } while (!g_slab_mt_free_head.compare_exchange_weak(
        head, raw, std::memory_order_release, std::memory_order_relaxed));
  }
}

extern "C" void __lesma_rt_str_destroy_heap(void* payload) noexcept {
  char* raw = static_cast<char*>(payload) - sizeof(LesmaArcHeader);
  std::free(raw);
}

// A runtime string whose bytes `__lesma_rt_str_append_in_place` moved out of its block into a
// buffer of their own: that buffer goes too.
extern "C" void __lesma_rt_str_destroy_heap_ext(void* payload) noexcept {
  std::free(static_cast<LesmaStrPayload*>(payload)->storage);
  __lesma_rt_str_destroy_heap(payload);
}

extern "C" void __lesma_rt_str_destroy_slab_ext(void* payload) noexcept {
  std::free(static_cast<LesmaStrPayload*>(payload)->storage);
  __lesma_rt_str_destroy_slab(payload);
}

// The text of a float as Lesma writes it, into `out` (32 bytes): the shortest digits that read
// back as x, in fixed-point for exponents -4 to 15 and as d.ddde±XX outside; nan, the
// infinities and the zeros as printf's %g writes them. tools/wasm/kernels.c
// is the same layout for targets without this runtime.
template <typename T>
inline auto floatText(char* out, T x) noexcept -> int64_t {
  constexpr size_t BUFFER_BYTES = 32U;
  const T magnitude = x < 0 ? -x : x;
  if (!(magnitude < std::numeric_limits<T>::infinity()) || x == 0) {
    return std::snprintf(out, BUFFER_BYTES, "%g", static_cast<double>(x));
  }
  const auto decimal = fmt::detail::dragonbox::to_decimal(magnitude);
  auto significand = static_cast<uint64_t>(decimal.significand);
  int exponent10 = decimal.exponent;
  while (significand % 10U == 0U) {
    significand /= 10U;
    ++exponent10;
  }
  // The digits, first one first, two at a time (a 17-digit significand took 17 dependent
  // divisions one by one).
  char digits[24];
  const auto count = static_cast<int>(formatU64(digits, significand));
  // digits[0] is the first digit; the number is d.ddd x 10^exponent.
  const int exponent = exponent10 + count - 1;
  char* at = out;
  if (x < 0) {
    *at++ = '-';
  }
  auto copyDigits = [&](int from, int to) -> void {
    std::memcpy(at, digits + from, static_cast<size_t>(to - from));
    at += to - from;
  };
  if (exponent < -4 || exponent >= 16) {
    *at++ = digits[0];
    if (count > 1) {
      *at++ = '.';
      copyDigits(1, count);
    }
    *at++ = 'e';
    *at++ = exponent < 0 ? '-' : '+';
    const int shown = exponent < 0 ? -exponent : exponent;
    if (shown >= 100) {
      *at++ = static_cast<char>('0' + shown / 100);
    }
    *at++ = static_cast<char>('0' + shown / 10 % 10);
    *at++ = static_cast<char>('0' + shown % 10);
  } else if (exponent < 0) {
    *at++ = '0';
    *at++ = '.';
    for (int i = 0; i < -exponent - 1; ++i) {
      *at++ = '0';
    }
    copyDigits(0, count);
  } else {
    const int integerDigits = exponent + 1;
    if (count <= integerDigits) {
      copyDigits(0, count);
      for (int i = count; i < integerDigits; ++i) {
        *at++ = '0';
      }
    } else {
      copyDigits(0, integerDigits);
      *at++ = '.';
      copyDigits(integerDigits, count);
    }
  }
  *at = '\0';
  return at - out;
}

// The bytes malloc really gave a block (its size class), or 0 when the C library cannot say.
inline auto allocatedBytes(void* block) noexcept -> size_t {
#if defined(__APPLE__)
  return malloc_size(block);
#elif defined(__linux__)
  return malloc_usable_size(block);
#else
  (void)block;
  return 0U;
#endif
}

inline auto allocSmallStrSlab() noexcept -> char* {
  if (void* slot = g_slab_free_head; slot != nullptr) {
    g_slab_free_head = *reinterpret_cast<void**>(slot);
    return static_cast<char*>(slot);
  }
  if (__builtin_expect(g_slab_bump < g_slab_end, 1)) {
    char* slot = g_slab_bump;
    g_slab_bump += STR_SLAB_SLOT_BYTES;
    return slot;
  }
  auto* chunk = static_cast<StrSlabChunk*>(std::malloc(sizeof(StrSlabChunk)));
  chunk->next = g_slab_chunks;
  g_slab_chunks = chunk;
  g_slab_bump = chunk->slots + STR_SLAB_SLOT_BYTES;
  g_slab_end = chunk->slots + sizeof(chunk->slots);
  return chunk->slots;
}

inline auto allocInlineStr(int64_t len, void* destroyFn, char*& outBytes) noexcept
    -> LesmaStrPayload* {
  const size_t n = len > 0 ? static_cast<size_t>(len) : 0U;
  char* raw = nullptr;
  void (*resolvedDestroy)(void*) = reinterpret_cast<void (*)(void*)>(destroyFn);
  if (destroyFn == nullptr && n <= STR_SLAB_MAX_INLINE_LEN &&
      __builtin_expect(g_rt_mt.load(std::memory_order_relaxed) == 0U, 1)) {
    raw = allocSmallStrSlab();
    resolvedDestroy = &__lesma_rt_str_destroy_slab;
  } else {
    const size_t total = sizeof(LesmaArcHeader) + sizeof(LesmaStrPayload) + n + 1U;
    raw = static_cast<char*>(std::malloc(total));
    if (resolvedDestroy == nullptr) {
      resolvedDestroy = &__lesma_rt_str_destroy_heap;
    }
  }
  auto* hdr = reinterpret_cast<LesmaArcHeader*>(raw);
  hdr->refCount = 1;
  hdr->destroyFn = resolvedDestroy;
  auto* payload = reinterpret_cast<LesmaStrPayload*>(raw + sizeof(LesmaArcHeader));
  char* inlineBuf = raw + sizeof(LesmaArcHeader) + sizeof(LesmaStrPayload);
  payload->vtable = nullptr;
  payload->storage = inlineBuf;
  payload->length = static_cast<int64_t>(n);
  inlineBuf[n] = '\0';
  outBytes = inlineBuf;
  return payload;
}

inline auto simdFindBytePtr(const char* p, const char* end, uint8_t needle) noexcept
    -> const char* {
  const hn::ScalableTag<uint8_t> d;
  const size_t N = hn::Lanes(d);
  const auto vNeedle = hn::Set(d, needle);
  while (static_cast<size_t>(end - p) >= N) {
    const auto v = hn::LoadU(d, reinterpret_cast<const uint8_t*>(p));
    const intptr_t idx = hn::FindFirstTrue(d, hn::Eq(v, vNeedle));
    if (idx >= 0) {
      return p + idx;
    }
    p += N;
  }
  while (p < end) {
    if (static_cast<uint8_t>(*p) == needle) {
      return p;
    }
    ++p;
  }
  return nullptr;
}

inline auto simdCountByte(const char* p, int64_t len, uint8_t needle) noexcept -> int64_t {
  const hn::ScalableTag<uint8_t> d;
  const size_t N = hn::Lanes(d);
  const auto vNeedle = hn::Set(d, needle);
  const char* const end = p + len;
  int64_t total = 0;
  while (static_cast<size_t>(end - p) >= N) {
    const auto v = hn::LoadU(d, reinterpret_cast<const uint8_t*>(p));
    total += static_cast<int64_t>(hn::CountTrue(d, hn::Eq(v, vNeedle)));
    p += N;
  }
  while (p < end) {
    if (static_cast<uint8_t>(*p) == needle) {
      ++total;
    }
    ++p;
  }
  return total;
}

inline auto isAsciiWs(uint8_t b) noexcept -> bool {
  return b == 32U || (b >= 9U && b <= 13U);
}

// Stable LSD radix sort on uint64_t keys with automatic skipping of constant bytes.
inline void radixSortU64(uint64_t* data, size_t n) noexcept {
  if (n < 2U) {
    return;
  }
  if (n <= 32U) {
    // Stable insertion sort for tiny arrays.
    for (size_t i = 1U; i < n; ++i) {
      const uint64_t key = data[i];
      size_t j = i;
      while (j > 0U && data[j - 1U] > key) {
        data[j] = data[j - 1U];
        --j;
      }
      data[j] = key;
    }
    return;
  }

  // Single heap allocation for histograms + scratch buffer (avoids >4 KiB stack frame / chkstk).
  constexpr size_t HIST_SLOTS = 8U * 256U;
  auto* scratchMem =
      static_cast<uint64_t*>(std::malloc((n + HIST_SLOTS + 256U) * sizeof(uint64_t)));
  if (scratchMem == nullptr) {
    return;
  }
  auto* counts = reinterpret_cast<size_t (*)[256]>(scratchMem);
  auto* offsets = reinterpret_cast<size_t*>(scratchMem + HIST_SLOTS);
  uint64_t* scratch = scratchMem + HIST_SLOTS + 256U;
  std::memset(counts, 0, HIST_SLOTS * sizeof(size_t));
  bool alreadySorted = true;
  uint64_t prev = data[0];
  for (size_t i = 0U; i < n; ++i) {
    const uint64_t v = data[i];
    if (v < prev) {
      alreadySorted = false;
    }
    prev = v;
    counts[0][v & 0xFFU]++;
    counts[1][(v >> 8U) & 0xFFU]++;
    counts[2][(v >> 16U) & 0xFFU]++;
    counts[3][(v >> 24U) & 0xFFU]++;
    counts[4][(v >> 32U) & 0xFFU]++;
    counts[5][(v >> 40U) & 0xFFU]++;
    counts[6][(v >> 48U) & 0xFFU]++;
    counts[7][(v >> 56U) & 0xFFU]++;
  }
  if (alreadySorted) {
    std::free(scratchMem);
    return;
  }

  uint64_t* src = data;
  uint64_t* dst = scratch;
  for (unsigned pass = 0U; pass < 8U; ++pass) {
    const unsigned shift = pass * 8U;
    const uint8_t sampleByte = static_cast<uint8_t>((src[0] >> shift) & 0xFFU);
    if (counts[pass][sampleByte] == n) {
      continue; // All keys share this byte: skip entire pass!
    }
    size_t sum = 0U;
    for (size_t b = 0U; b < 256U; ++b) {
      offsets[b] = sum;
      sum += counts[pass][b];
    }
    for (size_t i = 0U; i < n; ++i) {
      const uint64_t v = src[i];
      dst[offsets[(v >> shift) & 0xFFU]++] = v;
    }
    uint64_t* tmp = src;
    src = dst;
    dst = tmp;
  }
  if (src != data) {
    std::memcpy(data, src, n * sizeof(uint64_t));
  }
  std::free(scratchMem);
}

// --- Hash kernels on the CPU's own instructions -------------------------------------------
// Functions that use an instruction-set extension are compiled for it alone (the rest of the
// runtime is baseline code) and called only when the CPU reports it.
#if defined(__aarch64__)
#if defined(__clang__)
#define LESMA_RT_TARGET(feature) __attribute__((target(feature)))
#else
#define LESMA_RT_TARGET(feature) __attribute__((target("+" feature)))
#endif

// The round loops are written once and unrolled: their conditions are constants per round.
#if defined(__clang__)
#define LESMA_RT_UNROLL _Pragma("clang loop unroll(full)")
#else
#define LESMA_RT_UNROLL _Pragma("GCC unroll 64")
#endif

struct ArmHashFeatures {
  bool sha1 = false;
  bool sha2 = false;
  bool sha512 = false;
  bool crc32 = false;
};

inline auto detectArmHashFeatures() noexcept -> ArmHashFeatures {
  ArmHashFeatures features;
#if defined(__APPLE__)
  // Every Apple-silicon Mac has these; SHA-512 is asked for, as it came with ARMv8.2.
  features.sha1 = features.sha2 = features.crc32 = true;
  int has = 0;
  size_t size = sizeof(has);
  features.sha512 =
      sysctlbyname("hw.optional.arm.FEAT_SHA512", &has, &size, nullptr, 0) == 0 && has != 0;
#elif defined(__linux__)
  constexpr unsigned long SHA1_BIT = 1UL << 5U;
  constexpr unsigned long SHA2_BIT = 1UL << 6U;
  constexpr unsigned long CRC32_BIT = 1UL << 7U;
  constexpr unsigned long SHA512_BIT = 1UL << 21U;
  const unsigned long caps = getauxval(AT_HWCAP);
  features.sha1 = (caps & SHA1_BIT) != 0U;
  features.sha2 = (caps & SHA2_BIT) != 0U;
  features.crc32 = (caps & CRC32_BIT) != 0U;
  features.sha512 = (caps & SHA512_BIT) != 0U;
#endif
  return features;
}

// Asked once. Not a function-local static: its guard is a C++ runtime call, and programs link
// only the C library. Two threads asking at once both store the same bits.
std::atomic<uint32_t> g_arm_hash_features{0U};

inline auto armHashFeatures() noexcept -> ArmHashFeatures {
  constexpr uint32_t KNOWN = 1U << 31U;
  uint32_t bits = g_arm_hash_features.load(std::memory_order_relaxed);
  if (bits == 0U) {
    const ArmHashFeatures found = detectArmHashFeatures();
    bits = KNOWN | (found.sha1 ? 1U : 0U) | (found.sha2 ? 2U : 0U) | (found.sha512 ? 4U : 0U) |
           (found.crc32 ? 8U : 0U);
    g_arm_hash_features.store(bits, std::memory_order_relaxed);
  }
  return {.sha1 = (bits & 1U) != 0U,
          .sha2 = (bits & 2U) != 0U,
          .sha512 = (bits & 4U) != 0U,
          .crc32 = (bits & 8U) != 0U};
}

LESMA_RT_TARGET("sha2")
void sha1BlocksArm(uint32_t* state, const uint8_t* data, size_t blocks) noexcept {
  constexpr uint32_t ROUND_CONSTANTS[4] = {0x5A827999U, 0x6ED9EBA1U, 0x8F1BBCDCU, 0xCA62C1D6U};
  uint32x4_t abcd = vld1q_u32(state);
  uint32_t e = state[4];
  for (; blocks != 0U; --blocks, data += 64) {
    const uint32x4_t abcdSaved = abcd;
    const uint32_t eSaved = e;
    uint32x4_t w[4];
    for (int i = 0; i < 4; ++i) {
      w[i] = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(data + 16 * i)));
    }
    // Twenty groups of four rounds: choose, parity, majority, parity.
LESMA_RT_UNROLL
    for (int i = 0; i < 20; ++i) {
      uint32x4_t words = w[i & 3];
      if (i >= 4) {
        words = vsha1su1q_u32(vsha1su0q_u32(w[i & 3], w[(i + 1) & 3], w[(i + 2) & 3]),
                              w[(i + 3) & 3]);
        w[i & 3] = words;
      }
      const uint32x4_t wk = vaddq_u32(words, vdupq_n_u32(ROUND_CONSTANTS[i / 5]));
      const uint32_t nextE = vsha1h_u32(vgetq_lane_u32(abcd, 0));
      if (i < 5) {
        abcd = vsha1cq_u32(abcd, e, wk);
      } else if (i >= 10 && i < 15) {
        abcd = vsha1mq_u32(abcd, e, wk);
      } else {
        abcd = vsha1pq_u32(abcd, e, wk);
      }
      e = nextE;
    }
    abcd = vaddq_u32(abcd, abcdSaved);
    e += eSaved;
  }
  vst1q_u32(state, abcd);
  state[4] = e;
}

LESMA_RT_TARGET("sha2")
void sha256BlocksArm(uint32_t* state, const uint32_t* k, const uint8_t* data,
                     size_t blocks) noexcept {
  uint32x4_t abcd = vld1q_u32(state);
  uint32x4_t efgh = vld1q_u32(state + 4);
  for (; blocks != 0U; --blocks, data += 64) {
    const uint32x4_t abcdSaved = abcd;
    const uint32x4_t efghSaved = efgh;
    uint32x4_t w[4];
    for (int i = 0; i < 4; ++i) {
      w[i] = vreinterpretq_u32_u8(vrev32q_u8(vld1q_u8(data + 16 * i)));
    }
    // Sixteen groups of four rounds; a group's words are replaced by those four groups on.
LESMA_RT_UNROLL
    for (int i = 0; i < 16; ++i) {
      const uint32x4_t wk = vaddq_u32(w[i & 3], vld1q_u32(k + 4 * i));
      if (i < 12) {
        w[i & 3] = vsha256su1q_u32(vsha256su0q_u32(w[i & 3], w[(i + 1) & 3]), w[(i + 2) & 3],
                                   w[(i + 3) & 3]);
      }
      const uint32x4_t abcdBefore = abcd;
      abcd = vsha256hq_u32(abcd, efgh, wk);
      efgh = vsha256h2q_u32(efgh, abcdBefore, wk);
    }
    abcd = vaddq_u32(abcd, abcdSaved);
    efgh = vaddq_u32(efgh, efghSaved);
  }
  vst1q_u32(state, abcd);
  vst1q_u32(state + 4, efgh);
}

LESMA_RT_TARGET("sha3")
void sha512BlocksArm(uint64_t* state, const uint64_t* k, const uint8_t* data,
                     size_t blocks) noexcept {
  // v[0..3] are the pairs (a,b) (c,d) (e,f) (g,h); every two rounds they rotate by one.
  uint64x2_t v[4];
  for (int i = 0; i < 4; ++i) {
    v[i] = vld1q_u64(state + 2 * i);
  }
  for (; blocks != 0U; --blocks, data += 128) {
    const uint64x2_t saved[4] = {v[0], v[1], v[2], v[3]};
    uint64x2_t w[8];
    for (int i = 0; i < 8; ++i) {
      w[i] = vreinterpretq_u64_u8(vrev64q_u8(vld1q_u8(data + 16 * i)));
    }
LESMA_RT_UNROLL
    for (int i = 0; i < 40; ++i) {
      if (i >= 8) {
        w[i & 7] = vsha512su1q_u64(vsha512su0q_u64(w[i & 7], w[(i + 1) & 7]), w[(i + 7) & 7],
                                   vextq_u64(w[(i + 4) & 7], w[(i + 5) & 7], 1));
      }
      uint64x2_t& ab = v[(4 - (i & 3)) & 3];
      uint64x2_t& cd = v[(5 - (i & 3)) & 3];
      uint64x2_t& ef = v[(6 - (i & 3)) & 3];
      uint64x2_t& gh = v[(7 - (i & 3)) & 3];
      const uint64x2_t wk = vaddq_u64(w[i & 7], vld1q_u64(k + 2 * i));
      const uint64x2_t sum = vaddq_u64(vextq_u64(wk, wk, 1), gh);
      const uint64x2_t mixed = vsha512hq_u64(sum, vextq_u64(ef, gh, 1), vextq_u64(cd, ef, 1));
      gh = vsha512h2q_u64(mixed, cd, ab);
      cd = vaddq_u64(cd, mixed);
    }
    for (int i = 0; i < 4; ++i) {
      v[i] = vaddq_u64(v[i], saved[i]);
    }
  }
  for (int i = 0; i < 4; ++i) {
    vst1q_u64(state + 2 * i, v[i]);
  }
}

LESMA_RT_TARGET("crc")
auto crc32Arm(uint32_t crc, const uint8_t* data, size_t len) noexcept -> uint32_t {
  for (; len >= 8U; len -= 8U, data += 8) {
    uint64_t word = 0;
    std::memcpy(&word, data, sizeof(word));
    crc = __crc32d(crc, word);
  }
  for (; len != 0U; --len, ++data) {
    crc = __crc32b(crc, *data);
  }
  return crc;
}
#endif // __aarch64__

// CRC-32 (the IEEE polynomial, reflected) eight bytes at a time: table[j][b] is the CRC of byte
// b followed by j zero bytes.
struct Crc32Tables {
  uint32_t table[8][256];
  constexpr Crc32Tables() noexcept : table() {
    for (uint32_t n = 0; n < 256U; ++n) {
      uint32_t c = n;
      for (int bit = 0; bit < 8; ++bit) {
        c = (c & 1U) != 0U ? 0xEDB88320U ^ (c >> 1U) : c >> 1U;
      }
      table[0][n] = c;
    }
    for (uint32_t n = 0; n < 256U; ++n) {
      for (int j = 1; j < 8; ++j) {
        table[j][n] = table[0][table[j - 1][n] & 0xFFU] ^ (table[j - 1][n] >> 8U);
      }
    }
  }
};
constexpr Crc32Tables CRC32_TABLES;

inline auto crc32Portable(uint32_t crc, const uint8_t* data, size_t len) noexcept -> uint32_t {
  const auto& t = CRC32_TABLES.table;
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
  for (; len >= 8U; len -= 8U, data += 8) {
    uint32_t low = 0;
    uint32_t high = 0;
    std::memcpy(&low, data, sizeof(low));
    std::memcpy(&high, data + 4, sizeof(high));
    low ^= crc;
    crc = t[7][low & 0xFFU] ^ t[6][(low >> 8U) & 0xFFU] ^ t[5][(low >> 16U) & 0xFFU] ^
          t[4][low >> 24U] ^ t[3][high & 0xFFU] ^ t[2][(high >> 8U) & 0xFFU] ^
          t[1][(high >> 16U) & 0xFFU] ^ t[0][high >> 24U];
  }
#endif
  for (; len != 0U; --len, ++data) {
    crc = t[0][(crc ^ *data) & 0xFFU] ^ (crc >> 8U);
  }
  return crc;
}

// MD5's compression function over whole 64-byte blocks, every round written out (RFC 1321):
// the state stays in registers and the message words are read once per block.
inline void md5Blocks(uint32_t* state, const uint8_t* data, size_t blocks) noexcept {
  uint32_t a0 = state[0];
  uint32_t b0 = state[1];
  uint32_t c0 = state[2];
  uint32_t d0 = state[3];
  for (size_t block = 0U; block < blocks; ++block, data += 64) {
    uint32_t m[16];
    for (int i = 0; i < 16; ++i) {
      m[i] = static_cast<uint32_t>(data[i * 4]) | (static_cast<uint32_t>(data[(i * 4) + 1]) << 8U) |
             (static_cast<uint32_t>(data[(i * 4) + 2]) << 16U) |
             (static_cast<uint32_t>(data[(i * 4) + 3]) << 24U);
    }
    uint32_t a = a0;
    uint32_t b = b0;
    uint32_t c = c0;
    uint32_t d = d0;
    auto rotl = [](uint32_t x, int n) -> uint32_t { return (x << n) | (x >> (32 - n)); };
    // The four round functions, each step with its message word, constant and rotation.
    auto ff = [&](uint32_t& w, uint32_t x, uint32_t y, uint32_t z, int i, uint32_t k, int s) {
      w = x + rotl(w + ((x & y) | (~x & z)) + k + m[i], s);
    };
    auto gg = [&](uint32_t& w, uint32_t x, uint32_t y, uint32_t z, int i, uint32_t k, int s) {
      w = x + rotl(w + ((x & z) | (y & ~z)) + k + m[i], s);
    };
    auto hh = [&](uint32_t& w, uint32_t x, uint32_t y, uint32_t z, int i, uint32_t k, int s) {
      w = x + rotl(w + (x ^ y ^ z) + k + m[i], s);
    };
    auto ii = [&](uint32_t& w, uint32_t x, uint32_t y, uint32_t z, int i, uint32_t k, int s) {
      w = x + rotl(w + (y ^ (x | ~z)) + k + m[i], s);
    };
    ff(a, b, c, d, 0, 0xd76aa478U, 7);
    ff(d, a, b, c, 1, 0xe8c7b756U, 12);
    ff(c, d, a, b, 2, 0x242070dbU, 17);
    ff(b, c, d, a, 3, 0xc1bdceeeU, 22);
    ff(a, b, c, d, 4, 0xf57c0fafU, 7);
    ff(d, a, b, c, 5, 0x4787c62aU, 12);
    ff(c, d, a, b, 6, 0xa8304613U, 17);
    ff(b, c, d, a, 7, 0xfd469501U, 22);
    ff(a, b, c, d, 8, 0x698098d8U, 7);
    ff(d, a, b, c, 9, 0x8b44f7afU, 12);
    ff(c, d, a, b, 10, 0xffff5bb1U, 17);
    ff(b, c, d, a, 11, 0x895cd7beU, 22);
    ff(a, b, c, d, 12, 0x6b901122U, 7);
    ff(d, a, b, c, 13, 0xfd987193U, 12);
    ff(c, d, a, b, 14, 0xa679438eU, 17);
    ff(b, c, d, a, 15, 0x49b40821U, 22);
    gg(a, b, c, d, 1, 0xf61e2562U, 5);
    gg(d, a, b, c, 6, 0xc040b340U, 9);
    gg(c, d, a, b, 11, 0x265e5a51U, 14);
    gg(b, c, d, a, 0, 0xe9b6c7aaU, 20);
    gg(a, b, c, d, 5, 0xd62f105dU, 5);
    gg(d, a, b, c, 10, 0x02441453U, 9);
    gg(c, d, a, b, 15, 0xd8a1e681U, 14);
    gg(b, c, d, a, 4, 0xe7d3fbc8U, 20);
    gg(a, b, c, d, 9, 0x21e1cde6U, 5);
    gg(d, a, b, c, 14, 0xc33707d6U, 9);
    gg(c, d, a, b, 3, 0xf4d50d87U, 14);
    gg(b, c, d, a, 8, 0x455a14edU, 20);
    gg(a, b, c, d, 13, 0xa9e3e905U, 5);
    gg(d, a, b, c, 2, 0xfcefa3f8U, 9);
    gg(c, d, a, b, 7, 0x676f02d9U, 14);
    gg(b, c, d, a, 12, 0x8d2a4c8aU, 20);
    hh(a, b, c, d, 5, 0xfffa3942U, 4);
    hh(d, a, b, c, 8, 0x8771f681U, 11);
    hh(c, d, a, b, 11, 0x6d9d6122U, 16);
    hh(b, c, d, a, 14, 0xfde5380cU, 23);
    hh(a, b, c, d, 1, 0xa4beea44U, 4);
    hh(d, a, b, c, 4, 0x4bdecfa9U, 11);
    hh(c, d, a, b, 7, 0xf6bb4b60U, 16);
    hh(b, c, d, a, 10, 0xbebfbc70U, 23);
    hh(a, b, c, d, 13, 0x289b7ec6U, 4);
    hh(d, a, b, c, 0, 0xeaa127faU, 11);
    hh(c, d, a, b, 3, 0xd4ef3085U, 16);
    hh(b, c, d, a, 6, 0x04881d05U, 23);
    hh(a, b, c, d, 9, 0xd9d4d039U, 4);
    hh(d, a, b, c, 12, 0xe6db99e5U, 11);
    hh(c, d, a, b, 15, 0x1fa27cf8U, 16);
    hh(b, c, d, a, 2, 0xc4ac5665U, 23);
    ii(a, b, c, d, 0, 0xf4292244U, 6);
    ii(d, a, b, c, 7, 0x432aff97U, 10);
    ii(c, d, a, b, 14, 0xab9423a7U, 15);
    ii(b, c, d, a, 5, 0xfc93a039U, 21);
    ii(a, b, c, d, 12, 0x655b59c3U, 6);
    ii(d, a, b, c, 3, 0x8f0ccc92U, 10);
    ii(c, d, a, b, 10, 0xffeff47dU, 15);
    ii(b, c, d, a, 1, 0x85845dd1U, 21);
    ii(a, b, c, d, 8, 0x6fa87e4fU, 6);
    ii(d, a, b, c, 15, 0xfe2ce6e0U, 10);
    ii(c, d, a, b, 6, 0xa3014314U, 15);
    ii(b, c, d, a, 13, 0x4e0811a1U, 21);
    ii(a, b, c, d, 4, 0xf7537e82U, 6);
    ii(d, a, b, c, 11, 0xbd3af235U, 10);
    ii(c, d, a, b, 2, 0x2ad7d2bbU, 15);
    ii(b, c, d, a, 9, 0xeb86d391U, 21);
    a0 += a;
    b0 += b;
    c0 += c;
    d0 += d;
  }
  state[0] = a0;
  state[1] = b0;
  state[2] = c0;
  state[3] = d0;
}

// The int of the decimal digits [first, last), negated when `negative`; one too large for an int
// is clamped, as strtoll does.
inline auto jsonInteger(const char* first, const char* last, bool negative) noexcept -> int64_t {
  uint64_t magnitude = 0U;
  bool overflow = false;
  for (const char* at = first; at < last; ++at) {
    const auto digit = static_cast<uint64_t>(*at - '0');
    overflow = overflow || __builtin_mul_overflow(magnitude, 10U, &magnitude) ||
               __builtin_add_overflow(magnitude, digit, &magnitude);
  }
  constexpr uint64_t MAX_POSITIVE = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
  if (negative) {
    return overflow || magnitude > MAX_POSITIVE + 1U ? std::numeric_limits<int64_t>::min()
                                                     : static_cast<int64_t>(0U - magnitude);
  }
  return overflow || magnitude > MAX_POSITIVE ? std::numeric_limits<int64_t>::max()
                                              : static_cast<int64_t>(magnitude);
}

} // namespace

// The error in flight on this thread and the places it passed. Plain data, so `thread_local`
// needs no constructor or guard.
constexpr uint32_t ERROR_TRACE_CAPACITY = 32U;
struct ErrorState {
  void* slot[2];
  const char* trace[ERROR_TRACE_CAPACITY];
  uint32_t count;
  uint32_t dropped;
};
thread_local ErrorState errorState = {};

extern "C" {

auto __lesma_rt_error_slot() noexcept -> void* { return static_cast<void*>(errorState.slot); }

auto __lesma_rt_error_trace_push(const char* location) noexcept -> void {
  // The first entries are where the error began, which is what a report needs most.
  if (errorState.count < ERROR_TRACE_CAPACITY) {
    errorState.trace[errorState.count++] = location;
  } else {
    ++errorState.dropped;
  }
}

auto __lesma_rt_error_trace_clear() noexcept -> void {
  errorState.count = 0U;
  errorState.dropped = 0U;
}

auto __lesma_rt_error_trace_print() noexcept -> void {
  for (uint32_t i = 0; i < errorState.count; ++i) {
    dprintf(2, "  %s %s\n", i == 0U ? "thrown at" : "       at", errorState.trace[i]);
  }
  if (errorState.dropped > 0U) {
    dprintf(2, "       ... and %u more\n", errorState.dropped);
  }
}

auto __lesma_rt_enable_mt() noexcept -> void {
  g_rt_mt.store(1U, std::memory_order_release);
}

auto __lesma_rt_u64_to_chars(char* buf, uint64_t value) noexcept -> int64_t {
  return formatU64(buf, value);
}

auto __lesma_rt_i64_to_chars(char* buf, int64_t value) noexcept -> int64_t {
  if (value >= 0) {
    return formatU64(buf, static_cast<uint64_t>(value));
  }
  buf[0] = '-';
  // Safe negation even for INT64_MIN.
  const uint64_t mag = static_cast<uint64_t>(-(value + 1)) + 1ULL;
  return 1 + formatU64(buf + 1, mag);
}

auto __lesma_rt_str_new(const char* bytes, int64_t len, void* destroyFn) noexcept -> void* {
  char* outBytes = nullptr;
  LesmaStrPayload* s = allocInlineStr(len, destroyFn, outBytes);
  if (len > 0 && bytes != nullptr) {
    std::memcpy(outBytes, bytes, static_cast<size_t>(len));
  }
  return s;
}

auto __lesma_rt_str_concat2(const char* a, int64_t aLen, const char* b, int64_t bLen,
                            void* destroyFn) noexcept -> void* {
  const int64_t nA = aLen > 0 ? aLen : 0;
  const int64_t nB = bLen > 0 ? bLen : 0;
  char* outBytes = nullptr;
  LesmaStrPayload* s = allocInlineStr(nA + nB, destroyFn, outBytes);
  if (nA > 0) {
    std::memcpy(outBytes, a, static_cast<size_t>(nA));
  }
  if (nB > 0) {
    std::memcpy(outBytes + nA, b, static_cast<size_t>(nB));
  }
  return s;
}

auto __lesma_rt_str_append_unique(void* oldStr, const void* rhsStr) noexcept -> void* {
  // `s = s + t` where the caller holds the only reference to `s` and gives it up: grow `s`
  // in place instead of copying it into a new string, so building a string piece by piece is
  // linear (the block doubles when it is full). Returns the string that now owns the text,
  // with the caller's one reference.
  auto* old = static_cast<LesmaStrPayload*>(oldStr);
  const auto* rhs = static_cast<const LesmaStrPayload*>(rhsStr);
  const size_t aLen = old->length > 0 ? static_cast<size_t>(old->length) : 0U;
  const size_t bLen = rhs->length > 0 ? static_cast<size_t>(rhs->length) : 0U;
  constexpr size_t FIXED = sizeof(LesmaArcHeader) + sizeof(LesmaStrPayload);
  char* raw = static_cast<char*>(oldStr) - sizeof(LesmaArcHeader);
  auto* hdr = reinterpret_cast<LesmaArcHeader*>(raw);
  const size_t needed = FIXED + aLen + bLen + 1U;
  const bool inlineBytes = old->storage == raw + FIXED;
  const bool heap = hdr->destroyFn == &__lesma_rt_str_destroy_heap;
  const bool slab = hdr->destroyFn == &__lesma_rt_str_destroy_slab;
  if (inlineBytes && (heap || (slab && needed <= STR_SLAB_SLOT_BYTES))) {
    // `s + s` and `s + s.slice(...)`-like operands may point into the block that moves.
    const char* b = rhs->storage;
    const bool inside = b >= old->storage && b <= old->storage + aLen;
    const size_t bOffset = inside ? static_cast<size_t>(b - old->storage) : 0U;
    if (heap) {
      const size_t capacity = allocatedBytes(raw);
      if (needed > capacity) {
        const size_t grown = capacity * 2U;
        raw = static_cast<char*>(std::realloc(raw, needed > grown ? needed : grown));
        old = reinterpret_cast<LesmaStrPayload*>(raw + sizeof(LesmaArcHeader));
        old->storage = raw + FIXED;
      }
    }
    if (inside) {
      b = old->storage + bOffset;
    }
    if (bLen > 0U) {
      std::memcpy(old->storage + aLen, b, bLen);
    }
    old->length = static_cast<int64_t>(aLen + bLen);
    old->storage[aLen + bLen] = '\0';
    return old;
  }
  // Any other string (a literal's, one with separate storage): its text moves to a block of the
  // runtime's, which later appends grow, and the old string is destroyed (its count is 1).
  raw = static_cast<char*>(std::malloc(needed));
  auto* fresh = reinterpret_cast<LesmaArcHeader*>(raw);
  fresh->refCount = 1;
  fresh->destroyFn = &__lesma_rt_str_destroy_heap;
  auto* out = reinterpret_cast<LesmaStrPayload*>(raw + sizeof(LesmaArcHeader));
  out->vtable = old->vtable;
  out->storage = raw + FIXED;
  out->length = static_cast<int64_t>(aLen + bLen);
  if (aLen > 0U) {
    std::memcpy(out->storage, old->storage, aLen);
  }
  if (bLen > 0U) {
    std::memcpy(out->storage + aLen, rhs->storage, bLen);
  }
  out->storage[aLen + bLen] = '\0';
  hdr->destroyFn(oldStr);
  return out;
}

auto __lesma_rt_str_append_in_place(void* str, const void* rhsStr) noexcept -> int32_t {
  // `s += t` and `s.append(t)`: when `s`'s place holds the only reference (count 1), nobody else
  // can see the string change, so `t` is appended to it where it is and 1 is returned; else 0,
  // and the caller stores `s + t` instead. The object never moves (the place keeps pointing at
  // it): bytes that sit in the object's block move once to a buffer of their own, which later
  // appends grow geometrically, so a string built piece by piece costs linear time.
  // tools/wasm/kernels.c is the same for WebAssembly.
  char* raw = static_cast<char*>(str) - sizeof(LesmaArcHeader);
  auto* hdr = reinterpret_cast<LesmaArcHeader*>(raw);
  if (__atomic_load_n(&hdr->refCount, __ATOMIC_RELAXED) != 1) {
    return 0;
  }
  auto* s = static_cast<LesmaStrPayload*>(str);
  const auto* rhs = static_cast<const LesmaStrPayload*>(rhsStr);
  const size_t aLen = s->length > 0 ? static_cast<size_t>(s->length) : 0U;
  const size_t bLen = rhs->length > 0 ? static_cast<size_t>(rhs->length) : 0U;
  if (bLen == 0U) {
    return 1;
  }
  const size_t needed = aLen + bLen + 1U;
  constexpr size_t FIXED = sizeof(LesmaArcHeader) + sizeof(LesmaStrPayload);
  char* const inlineBytes = raw + FIXED;
  // `s += s`, `s += s.slice(...)`: the appended bytes may be this string's own.
  const char* b = rhs->storage;
  const bool inside = b >= s->storage && b <= s->storage + aLen;
  const size_t bOffset = inside ? static_cast<size_t>(b - s->storage) : 0U;
  if (s->storage == inlineBytes) {
    const bool heap = hdr->destroyFn == &__lesma_rt_str_destroy_heap;
    if (!heap || allocatedBytes(raw) < FIXED + needed) {
      // The bytes leave the block (which stays, holding the object): to a buffer later appends
      // grow, which the string's destroy function frees from now on.
      size_t capacity = needed * 2U;
      capacity = capacity < 64U ? 64U : capacity;
      char* buffer = static_cast<char*>(std::malloc(capacity));
      std::memcpy(buffer, s->storage, aLen);
      if (inside) {
        b = buffer + bOffset;
      }
      s->storage = buffer;
      if (heap) {
        hdr->destroyFn = &__lesma_rt_str_destroy_heap_ext;
      } else if (hdr->destroyFn == &__lesma_rt_str_destroy_slab) {
        hdr->destroyFn = &__lesma_rt_str_destroy_slab_ext;
      }
      // Otherwise the class's own destroy function (a string `--arc-debug` counts), which
      // frees bytes that are not in the block.
    }
  } else {
    // A buffer of the string's own.
    const size_t capacity = allocatedBytes(s->storage);
    if (needed > capacity) {
      const size_t grown = capacity * 2U;
      s->storage = static_cast<char*>(std::realloc(s->storage, needed > grown ? needed : grown));
      if (inside) {
        b = s->storage + bOffset;
      }
    }
  }
  std::memcpy(s->storage + aLen, b, bLen);
  s->length = static_cast<int64_t>(aLen + bLen);
  s->storage[aLen + bLen] = '\0';
  return 1;
}

auto __lesma_rt_hash_blocks(int64_t kind, void* state, const void* constants, const char* data,
                            int64_t blocks) noexcept -> uint8_t {
  if (blocks <= 0) {
    return 1U;
  }
  if (kind == LESMA_RT_HASH_MD5) {
    (void) constants;
    md5Blocks(static_cast<uint32_t*>(state), reinterpret_cast<const uint8_t*>(data),
              static_cast<size_t>(blocks));
    return 1U;
  }
#if defined(__aarch64__)
  const ArmHashFeatures cpu = armHashFeatures();
  const auto* bytes = reinterpret_cast<const uint8_t*>(data);
  const auto count = static_cast<size_t>(blocks);
  if (kind == LESMA_RT_HASH_SHA1 && cpu.sha1) {
    sha1BlocksArm(static_cast<uint32_t*>(state), bytes, count);
    return 1U;
  }
  if (kind == LESMA_RT_HASH_SHA256 && cpu.sha2) {
    sha256BlocksArm(static_cast<uint32_t*>(state), static_cast<const uint32_t*>(constants), bytes,
                    count);
    return 1U;
  }
  if (kind == LESMA_RT_HASH_SHA512 && cpu.sha512) {
    sha512BlocksArm(static_cast<uint64_t*>(state), static_cast<const uint64_t*>(constants), bytes,
                    count);
    return 1U;
  }
#else
  (void)kind;
  (void)state;
  (void)constants;
  (void)data;
#endif
  return 0U;
}

auto __lesma_rt_crc32(int64_t crc, const char* data, int64_t len) noexcept -> int64_t {
  const auto* bytes = reinterpret_cast<const uint8_t*>(data);
  const size_t count = len > 0 ? static_cast<size_t>(len) : 0U;
  const auto start = static_cast<uint32_t>(crc);
#if defined(__aarch64__)
  if (armHashFeatures().crc32) {
    return static_cast<int64_t>(crc32Arm(start, bytes, count));
  }
#endif
  return static_cast<int64_t>(crc32Portable(start, bytes, count));
}

auto __lesma_rt_float_text(char* out, double x) noexcept -> void { floatText(out, x); }

auto __lesma_rt_float_text_len(char* out, double x) noexcept -> int64_t {
  return floatText(out, x);
}

auto __lesma_rt_float32_text(char* out, double x) noexcept -> void {
  floatText(out, static_cast<float>(x));
}

auto __lesma_rt_str_from_i64(int64_t value, void* destroyFn) noexcept -> void* {
  char tmp[32];
  const int64_t len = __lesma_rt_i64_to_chars(tmp, value);
  return __lesma_rt_str_new(tmp, len, destroyFn);
}

auto __lesma_rt_str_lit_i64(const char* lit, int64_t litLen, int64_t value,
                            void* destroyFn) noexcept -> void* {
  char numBuf[32];
  const int64_t numLen = __lesma_rt_i64_to_chars(numBuf, value);
  const int64_t nLit = litLen > 0 ? litLen : 0;
  char* outBytes = nullptr;
  LesmaStrPayload* s = allocInlineStr(nLit + numLen, destroyFn, outBytes);
  if (nLit > 0) {
    std::memcpy(outBytes, lit, static_cast<size_t>(nLit));
  }
  std::memcpy(outBytes + nLit, numBuf, static_cast<size_t>(numLen));
  return s;
}

auto __lesma_rt_str_join(const void* const* strPtrs, int64_t count, const char* sep, int64_t sepLen,
                         void* destroyFn) noexcept -> void* {
  if (count <= 0) {
    return __lesma_rt_str_new("", 0, destroyFn);
  }
  const int64_t sLen = sepLen > 0 ? sepLen : 0;
  int64_t total = sLen * (count - 1);
  for (int64_t i = 0; i < count; ++i) {
    const auto* piece = static_cast<const LesmaStrPayload*>(strPtrs[i]);
    total += piece->length;
  }
  char* outBytes = nullptr;
  LesmaStrPayload* out = allocInlineStr(total, destroyFn, outBytes);
  char* dst = outBytes;
  for (int64_t i = 0; i < count; ++i) {
    if (i > 0 && sLen > 0) {
      std::memcpy(dst, sep, static_cast<size_t>(sLen));
      dst += sLen;
    }
    const auto* piece = static_cast<const LesmaStrPayload*>(strPtrs[i]);
    const int64_t pLen = piece->length;
    if (pLen > 0) {
      std::memcpy(dst, piece->storage, static_cast<size_t>(pLen));
      dst += pLen;
    }
  }
  return out;
}

auto __lesma_rt_str_find_byte(const char* hay, int64_t hayLen, uint8_t needle) noexcept -> int64_t {
  if (hayLen <= 0) {
    return -1;
  }
  const char* found = simdFindBytePtr(hay, hay + hayLen, needle);
  return found != nullptr ? static_cast<int64_t>(found - hay) : -1;
}

auto __lesma_rt_str_find(const char* hay, int64_t hayLen, const char* needle,
                         int64_t needleLen) noexcept -> int64_t {
  if (needleLen <= 0) {
    return 0;
  }
  if (needleLen > hayLen) {
    return -1;
  }
  if (needleLen == 1) {
    return __lesma_rt_str_find_byte(hay, hayLen, static_cast<uint8_t>(needle[0]));
  }

  // Google Highway SIMD two-byte (first + last byte) vectorized substring search.
  const hn::ScalableTag<uint8_t> d;
  const size_t N = hn::Lanes(d);
  const uint8_t firstByte = static_cast<uint8_t>(needle[0]);
  const uint8_t lastByte = static_cast<uint8_t>(needle[needleLen - 1]);
  const auto vFirst = hn::Set(d, firstByte);
  const auto vLast = hn::Set(d, lastByte);
  const size_t limit = static_cast<size_t>(hayLen - needleLen + 1);
  const size_t tailOff = static_cast<size_t>(needleLen - 1);
  const size_t midLen = static_cast<size_t>(needleLen - 2);
  size_t i = 0U;

  while (i + N <= limit) {
    const auto bFirst = hn::LoadU(d, reinterpret_cast<const uint8_t*>(hay + i));
    const auto bLast = hn::LoadU(d, reinterpret_cast<const uint8_t*>(hay + i + tailOff));
    auto eq = hn::And(hn::Eq(bFirst, vFirst), hn::Eq(bLast, vLast));
    if (!hn::AllFalse(d, eq)) {
      // Check each matching candidate position within this vector.
      for (size_t lane = 0U; lane < N; ++lane) {
        if (static_cast<uint8_t>(hay[i + lane]) == firstByte &&
            static_cast<uint8_t>(hay[i + lane + tailOff]) == lastByte) {
          if (midLen == 0U || std::memcmp(hay + i + lane + 1U, needle + 1, midLen) == 0) {
            return static_cast<int64_t>(i + lane);
          }
        }
      }
    }
    i += N;
  }

  for (; i < limit; ++i) {
    if (static_cast<uint8_t>(hay[i]) == firstByte &&
        static_cast<uint8_t>(hay[i + tailOff]) == lastByte &&
        (midLen == 0U || std::memcmp(hay + i + 1U, needle + 1, midLen) == 0)) {
      return static_cast<int64_t>(i);
    }
  }
  return -1;
}

auto __lesma_rt_str_count(const char* hay, int64_t hayLen, const char* needle,
                          int64_t needleLen) noexcept -> int64_t {
  if (needleLen <= 0 || needleLen > hayLen) {
    return 0;
  }
  if (needleLen == 1) {
    return simdCountByte(hay, hayLen, static_cast<uint8_t>(needle[0]));
  }
  int64_t total = 0;
  int64_t pos = 0;
  while (pos <= hayLen - needleLen) {
    const int64_t rel = __lesma_rt_str_find(hay + pos, hayLen - pos, needle, needleLen);
    if (rel < 0) {
      break;
    }
    ++total;
    pos += rel + needleLen;
  }
  return total;
}

auto __lesma_rt_str_split_into_buf(const char* hay, int64_t hayLen, const char* sep, int64_t sepLen,
                                   void* strDestroyFn, void* bufPayload) noexcept -> int64_t {
  auto* buf = static_cast<LesmaBufferPayload*>(bufPayload);
  if (sepLen == 0) {
    const int64_t count = hayLen > 0 ? hayLen : 0;
    if (count == 0) {
      return 0;
    }
    auto** arr = static_cast<void**>(std::malloc(static_cast<size_t>(count) * sizeof(void*)));
    for (int64_t k = 0; k < count; ++k) {
      arr[k] = __lesma_rt_str_new(hay + k, 1, strDestroyFn);
    }
    buf->data = arr;
    buf->length = count;
    buf->capacity = count;
    return count;
  }

  // Pass 1: exact piece count via Highway SIMD (zero reallocations!).
  const int64_t seps = __lesma_rt_str_count(hay, hayLen, sep, sepLen);
  const int64_t count = seps + 1;
  auto** arr = static_cast<void**>(std::malloc(static_cast<size_t>(count) * sizeof(void*)));
  int64_t outIdx = 0;

  if (sepLen == 1) {
    const uint8_t sepByte = static_cast<uint8_t>(sep[0]);
    const char* cur = hay;
    const char* const end = hay + hayLen;
    while (true) {
      const char* hit = simdFindBytePtr(cur, end, sepByte);
      if (hit == nullptr) {
        arr[outIdx++] = __lesma_rt_str_new(cur, static_cast<int64_t>(end - cur), strDestroyFn);
        break;
      }
      arr[outIdx++] = __lesma_rt_str_new(cur, static_cast<int64_t>(hit - cur), strDestroyFn);
      cur = hit + 1;
    }
  } else {
    int64_t start = 0;
    while (start <= hayLen) {
      const int64_t rel = __lesma_rt_str_find(hay + start, hayLen - start, sep, sepLen);
      if (rel < 0) {
        arr[outIdx++] = __lesma_rt_str_new(hay + start, hayLen - start, strDestroyFn);
        break;
      }
      arr[outIdx++] = __lesma_rt_str_new(hay + start, rel, strDestroyFn);
      start += rel + sepLen;
    }
  }

  buf->data = arr;
  buf->length = outIdx;
  buf->capacity = count;
  return outIdx;
}

auto __lesma_rt_str_tolower(const char* src, int64_t len, void* destroyFn) noexcept -> void* {
  char* dst = nullptr;
  LesmaStrPayload* s = allocInlineStr(len, destroyFn, dst);
  if (len <= 0) {
    return s;
  }
  const hn::ScalableTag<uint8_t> d;
  const size_t N = hn::Lanes(d);
  const auto vA = hn::Set(d, static_cast<uint8_t>('A'));
  const auto vZ = hn::Set(d, static_cast<uint8_t>('Z'));
  const auto vDiff = hn::Set(d, static_cast<uint8_t>(32));
  size_t i = 0U;
  const size_t n = static_cast<size_t>(len);
  while (i + N <= n) {
    const auto v = hn::LoadU(d, reinterpret_cast<const uint8_t*>(src + i));
    const auto isUpper = hn::And(hn::Ge(v, vA), hn::Le(v, vZ));
    const auto out = hn::IfThenElse(isUpper, hn::Add(v, vDiff), v);
    hn::StoreU(out, d, reinterpret_cast<uint8_t*>(dst + i));
    i += N;
  }
  for (; i < n; ++i) {
    uint8_t b = static_cast<uint8_t>(src[i]);
    if (b >= 'A' && b <= 'Z') {
      b += 32U;
    }
    dst[i] = static_cast<char>(b);
  }
  return s;
}

auto __lesma_rt_str_toupper(const char* src, int64_t len, void* destroyFn) noexcept -> void* {
  char* dst = nullptr;
  LesmaStrPayload* s = allocInlineStr(len, destroyFn, dst);
  if (len <= 0) {
    return s;
  }
  const hn::ScalableTag<uint8_t> d;
  const size_t N = hn::Lanes(d);
  const auto va = hn::Set(d, static_cast<uint8_t>('a'));
  const auto vz = hn::Set(d, static_cast<uint8_t>('z'));
  const auto vDiff = hn::Set(d, static_cast<uint8_t>(32));
  size_t i = 0U;
  const size_t n = static_cast<size_t>(len);
  while (i + N <= n) {
    const auto v = hn::LoadU(d, reinterpret_cast<const uint8_t*>(src + i));
    const auto isLower = hn::And(hn::Ge(v, va), hn::Le(v, vz));
    const auto out = hn::IfThenElse(isLower, hn::Sub(v, vDiff), v);
    hn::StoreU(out, d, reinterpret_cast<uint8_t*>(dst + i));
    i += N;
  }
  for (; i < n; ++i) {
    uint8_t b = static_cast<uint8_t>(src[i]);
    if (b >= 'a' && b <= 'z') {
      b -= 32U;
    }
    dst[i] = static_cast<char>(b);
  }
  return s;
}

auto __lesma_rt_str_trim_start_idx(const char* s, int64_t len) noexcept -> int64_t {
  const hn::ScalableTag<uint8_t> d;
  const size_t N = hn::Lanes(d);
  const auto vSpace = hn::Set(d, static_cast<uint8_t>(32));
  const auto vTab = hn::Set(d, static_cast<uint8_t>(9));
  const auto vCr = hn::Set(d, static_cast<uint8_t>(13));
  size_t i = 0U;
  const size_t n = len > 0 ? static_cast<size_t>(len) : 0U;
  while (i + N <= n) {
    const auto v = hn::LoadU(d, reinterpret_cast<const uint8_t*>(s + i));
    const auto ws = hn::Or(hn::Eq(v, vSpace), hn::And(hn::Ge(v, vTab), hn::Le(v, vCr)));
    const intptr_t first = hn::FindFirstTrue(d, hn::Not(ws));
    if (first >= 0) {
      return static_cast<int64_t>(i + static_cast<size_t>(first));
    }
    i += N;
  }
  while (i < n && isAsciiWs(static_cast<uint8_t>(s[i]))) {
    ++i;
  }
  return static_cast<int64_t>(i);
}

auto __lesma_rt_str_trim_end_len(const char* s, int64_t len) noexcept -> int64_t {
  int64_t j = len;
  while (j > 0 && isAsciiWs(static_cast<uint8_t>(s[j - 1]))) {
    --j;
  }
  return j;
}

auto __lesma_rt_str_is_digit(const char* s, int64_t len) noexcept -> uint8_t {
  if (len <= 0) {
    return 0U;
  }
  const hn::ScalableTag<uint8_t> d;
  const size_t N = hn::Lanes(d);
  const auto v0 = hn::Set(d, static_cast<uint8_t>('0'));
  const auto v9 = hn::Set(d, static_cast<uint8_t>('9'));
  size_t i = 0U;
  const size_t n = static_cast<size_t>(len);
  while (i + N <= n) {
    const auto v = hn::LoadU(d, reinterpret_cast<const uint8_t*>(s + i));
    if (!hn::AllTrue(d, hn::And(hn::Ge(v, v0), hn::Le(v, v9)))) {
      return 0U;
    }
    i += N;
  }
  for (; i < n; ++i) {
    if (s[i] < '0' || s[i] > '9') {
      return 0U;
    }
  }
  return 1U;
}

auto __lesma_rt_str_is_alpha(const char* s, int64_t len) noexcept -> uint8_t {
  if (len <= 0) {
    return 0U;
  }
  const hn::ScalableTag<uint8_t> d;
  const size_t N = hn::Lanes(d);
  const auto va = hn::Set(d, static_cast<uint8_t>('a'));
  const auto vz = hn::Set(d, static_cast<uint8_t>('z'));
  const auto vFold = hn::Set(d, static_cast<uint8_t>(0x20));
  size_t i = 0U;
  const size_t n = static_cast<size_t>(len);
  while (i + N <= n) {
    const auto v = hn::Or(hn::LoadU(d, reinterpret_cast<const uint8_t*>(s + i)), vFold);
    if (!hn::AllTrue(d, hn::And(hn::Ge(v, va), hn::Le(v, vz)))) {
      return 0U;
    }
    i += N;
  }
  for (; i < n; ++i) {
    const uint8_t c = static_cast<uint8_t>(s[i]) | 0x20U;
    if (c < 'a' || c > 'z') {
      return 0U;
    }
  }
  return 1U;
}

auto __lesma_rt_str_is_alnum(const char* s, int64_t len) noexcept -> uint8_t {
  if (len <= 0) {
    return 0U;
  }
  const hn::ScalableTag<uint8_t> d;
  const size_t N = hn::Lanes(d);
  const auto v0 = hn::Set(d, static_cast<uint8_t>('0'));
  const auto v9 = hn::Set(d, static_cast<uint8_t>('9'));
  const auto va = hn::Set(d, static_cast<uint8_t>('a'));
  const auto vz = hn::Set(d, static_cast<uint8_t>('z'));
  const auto vFold = hn::Set(d, static_cast<uint8_t>(0x20));
  size_t i = 0U;
  const size_t n = static_cast<size_t>(len);
  while (i + N <= n) {
    const auto v = hn::LoadU(d, reinterpret_cast<const uint8_t*>(s + i));
    const auto f = hn::Or(v, vFold);
    const auto ok =
        hn::Or(hn::And(hn::Ge(v, v0), hn::Le(v, v9)), hn::And(hn::Ge(f, va), hn::Le(f, vz)));
    if (!hn::AllTrue(d, ok)) {
      return 0U;
    }
    i += N;
  }
  for (; i < n; ++i) {
    const uint8_t c = static_cast<uint8_t>(s[i]);
    const uint8_t f = c | 0x20U;
    if (!((c >= '0' && c <= '9') || (f >= 'a' && f <= 'z'))) {
      return 0U;
    }
  }
  return 1U;
}

auto __lesma_rt_str_is_space(const char* s, int64_t len) noexcept -> uint8_t {
  if (len <= 0) {
    return 0U;
  }
  const hn::ScalableTag<uint8_t> d;
  const size_t N = hn::Lanes(d);
  const auto vSpace = hn::Set(d, static_cast<uint8_t>(32));
  const auto vTab = hn::Set(d, static_cast<uint8_t>(9));
  const auto vCr = hn::Set(d, static_cast<uint8_t>(13));
  size_t i = 0U;
  const size_t n = static_cast<size_t>(len);
  while (i + N <= n) {
    const auto v = hn::LoadU(d, reinterpret_cast<const uint8_t*>(s + i));
    const auto ws = hn::Or(hn::Eq(v, vSpace), hn::And(hn::Ge(v, vTab), hn::Le(v, vCr)));
    if (!hn::AllTrue(d, ws)) {
      return 0U;
    }
    i += N;
  }
  for (; i < n; ++i) {
    if (!isAsciiWs(static_cast<uint8_t>(s[i]))) {
      return 0U;
    }
  }
  return 1U;
}

auto __lesma_rt_find_i64(const int64_t* data, int64_t len, int64_t needle) noexcept -> int64_t {
  if (len <= 0) {
    return -1;
  }
  const hn::ScalableTag<int64_t> d;
  const size_t N = hn::Lanes(d);
  const auto vNeedle = hn::Set(d, needle);
  size_t i = 0U;
  const size_t n = static_cast<size_t>(len);
  const size_t step4 = 4U * N;
  while (i + step4 <= n) {
    const auto m0 = hn::Eq(hn::LoadU(d, data + i), vNeedle);
    const auto m1 = hn::Eq(hn::LoadU(d, data + i + N), vNeedle);
    const auto m2 = hn::Eq(hn::LoadU(d, data + i + 2U * N), vNeedle);
    const auto m3 = hn::Eq(hn::LoadU(d, data + i + 3U * N), vNeedle);
    const auto any = hn::Or(hn::Or(m0, m1), hn::Or(m2, m3));
    if (__builtin_expect(!hn::AllFalse(d, any), 0)) {
      if (const intptr_t k = hn::FindFirstTrue(d, m0); k >= 0) {
        return static_cast<int64_t>(i + static_cast<size_t>(k));
      }
      if (const intptr_t k = hn::FindFirstTrue(d, m1); k >= 0) {
        return static_cast<int64_t>(i + N + static_cast<size_t>(k));
      }
      if (const intptr_t k = hn::FindFirstTrue(d, m2); k >= 0) {
        return static_cast<int64_t>(i + 2U * N + static_cast<size_t>(k));
      }
      return static_cast<int64_t>(i + 3U * N + static_cast<size_t>(hn::FindFirstTrue(d, m3)));
    }
    i += step4;
  }
  while (i + N <= n) {
    const auto v = hn::LoadU(d, data + i);
    const intptr_t idx = hn::FindFirstTrue(d, hn::Eq(v, vNeedle));
    if (idx >= 0) {
      return static_cast<int64_t>(i + static_cast<size_t>(idx));
    }
    i += N;
  }
  for (; i < n; ++i) {
    if (data[i] == needle) {
      return static_cast<int64_t>(i);
    }
  }
  return -1;
}

auto __lesma_rt_count_i64(const int64_t* data, int64_t len, int64_t needle) noexcept -> int64_t {
  if (len <= 0) {
    return 0;
  }
  const hn::ScalableTag<int64_t> d;
  const size_t N = hn::Lanes(d);
  const auto vNeedle = hn::Set(d, needle);
  auto acc0 = hn::Zero(d);
  auto acc1 = hn::Zero(d);
  auto acc2 = hn::Zero(d);
  auto acc3 = hn::Zero(d);
  size_t i = 0U;
  const size_t n = static_cast<size_t>(len);
  const size_t step4 = 4U * N;
  while (i + step4 <= n) {
    // True mask lanes are all-1s (-1 as int64_t), so subtracting accumulates +1 per match!
    acc0 = hn::Sub(acc0, hn::VecFromMask(d, hn::Eq(hn::LoadU(d, data + i), vNeedle)));
    acc1 = hn::Sub(acc1, hn::VecFromMask(d, hn::Eq(hn::LoadU(d, data + i + N), vNeedle)));
    acc2 = hn::Sub(acc2, hn::VecFromMask(d, hn::Eq(hn::LoadU(d, data + i + 2U * N), vNeedle)));
    acc3 = hn::Sub(acc3, hn::VecFromMask(d, hn::Eq(hn::LoadU(d, data + i + 3U * N), vNeedle)));
    i += step4;
  }
  auto acc = hn::Add(hn::Add(acc0, acc1), hn::Add(acc2, acc3));
  while (i + N <= n) {
    acc = hn::Sub(acc, hn::VecFromMask(d, hn::Eq(hn::LoadU(d, data + i), vNeedle)));
    i += N;
  }
  int64_t total = hn::ReduceSum(d, acc);
  for (; i < n; ++i) {
    if (data[i] == needle) {
      ++total;
    }
  }
  return total;
}

auto __lesma_rt_sort_i64(int64_t* data, int64_t len) noexcept -> void {
  if (len < 2) {
    return;
  }
  const size_t n = static_cast<size_t>(len);
  auto* udata = reinterpret_cast<uint64_t*>(data);
  // Flip sign bit using Google Highway SIMD so signed order == unsigned order.
  const hn::ScalableTag<uint64_t> d;
  const size_t N = hn::Lanes(d);
  const auto vSign = hn::Set(d, 0x8000000000000000ULL);
  size_t i = 0U;
  for (; i + N <= n; i += N) {
    hn::StoreU(hn::Xor(hn::LoadU(d, udata + i), vSign), d, udata + i);
  }
  for (; i < n; ++i) {
    udata[i] ^= 0x8000000000000000ULL;
  }
  radixSortU64(udata, n);
  i = 0U;
  for (; i + N <= n; i += N) {
    hn::StoreU(hn::Xor(hn::LoadU(d, udata + i), vSign), d, udata + i);
  }
  for (; i < n; ++i) {
    udata[i] ^= 0x8000000000000000ULL;
  }
}

auto __lesma_rt_sort_f64(double* data, int64_t len) noexcept -> void {
  if (len < 2) {
    return;
  }
  const size_t n = static_cast<size_t>(len);
  auto* udata = reinterpret_cast<uint64_t*>(data);
  // Order-preserving IEEE-754 float64 -> uint64 bijection.
  for (size_t i = 0U; i < n; ++i) {
    const uint64_t u = udata[i];
    const uint64_t mask = (u & 0x8000000000000000ULL) != 0ULL ? ~0ULL : 0x8000000000000000ULL;
    udata[i] = u ^ mask;
  }
  radixSortU64(udata, n);
  for (size_t i = 0U; i < n; ++i) {
    const uint64_t u = udata[i];
    const uint64_t mask = (u & 0x8000000000000000ULL) != 0ULL ? 0x8000000000000000ULL : ~0ULL;
    udata[i] = u ^ mask;
  }
}

// --- Fast 64-bit word string hash & Google Highway SIMD SwissTable kernels ---
// Control byte encoding (Abseil SwissTable / Rust hashbrown):
//   0x80      = EMPTY
//   0x00..0x7F = H2(hash) = (uint64_t(hash) >> 57) & 0x7F (FULL)
constexpr uint8_t SWISS_EMPTY = 0x80U;
constexpr int64_t SWISS_GROUP_WIDTH = 16;

// The hash of an integer key, as `__hash` computes it inline (ProgramEmitter::emitHash): the high
// and low halves of its 128-bit product with the golden ratio, xored (wyhash's "mum").
inline auto swissIntHash(uint64_t x) noexcept -> uint64_t {
  const __uint128_t prod = static_cast<__uint128_t>(x) * 0x9e3779b97f4a7c15ULL;
  return static_cast<uint64_t>(prod) ^ static_cast<uint64_t>(prod >> 64U);
}

inline auto wyMix(uint64_t a, uint64_t b) noexcept -> uint64_t {
  const __uint128_t prod = static_cast<__uint128_t>(a) * static_cast<__uint128_t>(b);
  return static_cast<uint64_t>(prod) ^ static_cast<uint64_t>(prod >> 64U);
}

inline auto readU64Unaligned(const char* p) noexcept -> uint64_t {
  uint64_t v = 0;
  std::memcpy(&v, p, sizeof(v));
  return v;
}

inline auto readU32Unaligned(const char* p) noexcept -> uint32_t {
  uint32_t v = 0;
  std::memcpy(&v, p, sizeof(v));
  return v;
}

inline auto hashBytesFast(const char* data, int64_t len) noexcept -> uint64_t {
  constexpr uint64_t S0 = 0xa0761d6478bd642fULL;
  constexpr uint64_t S1 = 0xe7037ed1a0b428dbULL;
  constexpr uint64_t S2 = 0x8ebc6af09c88c6e3ULL;
  const size_t n = len > 0 ? static_cast<size_t>(len) : 0U;
  uint64_t seed = S0 ^ wyMix(S1, static_cast<uint64_t>(n));
  uint64_t a = 0;
  uint64_t b = 0;
  if (n <= 16U) {
    if (n >= 4U) {
      a = (static_cast<uint64_t>(readU32Unaligned(data)) << 32U) |
          static_cast<uint64_t>(readU32Unaligned(data + ((n >> 3U) << 2U)));
      b = (static_cast<uint64_t>(readU32Unaligned(data + n - 4U)) << 32U) |
          static_cast<uint64_t>(readU32Unaligned(data + n - 4U - ((n >> 3U) << 2U)));
    } else if (n > 0U) {
      a = (static_cast<uint64_t>(static_cast<uint8_t>(data[0])) << 16U) |
          (static_cast<uint64_t>(static_cast<uint8_t>(data[n >> 1U])) << 8U) |
          static_cast<uint64_t>(static_cast<uint8_t>(data[n - 1U]));
      b = 0;
    }
  } else {
    const char* p = data;
    size_t rem = n;
    while (rem > 16U) {
      seed = wyMix(readU64Unaligned(p) ^ S1, readU64Unaligned(p + 8U) ^ seed);
      p += 16U;
      rem -= 16U;
    }
    a = readU64Unaligned(data + n - 16U);
    b = readU64Unaligned(data + n - 8U);
  }
  return wyMix(S1 ^ static_cast<uint64_t>(n), wyMix(a ^ S2, b ^ seed));
}

inline auto swissMask16(const hn::FixedTag<uint8_t, 16>& d,
                        hn::Mask<hn::FixedTag<uint8_t, 16>> m) noexcept -> uint32_t {
  uint8_t bits[2] = {0, 0};
  (void) hn::StoreMaskBits(d, m, bits);
  return static_cast<uint32_t>(bits[0]) | (static_cast<uint32_t>(bits[1]) << 8U);
}

inline void swissSetCtrlMirror(uint8_t* ctrl, int64_t slotMask, int64_t pos, uint8_t h2) noexcept {
  ctrl[pos] = h2;
  ctrl[((pos - SWISS_GROUP_WIDTH) & slotMask) + SWISS_GROUP_WIDTH] = h2;
}

inline void swissInsertUnique(uint8_t* ctrl, int32_t* slots, int64_t slotMask, uint64_t hash,
                              int32_t entryIdx) noexcept {
  const hn::FixedTag<uint8_t, 16> d;
  const auto vEmpty = hn::Set(d, SWISS_EMPTY);
  const uint8_t h2 = static_cast<uint8_t>((hash >> 57U) & 0x7FU);
  int64_t pos = static_cast<int64_t>(hash) & slotMask;
  int64_t step = 0;
  for (;;) {
    const auto v = hn::LoadU(d, ctrl + pos);
    const intptr_t emptyLane = hn::FindFirstTrue(d, hn::Eq(v, vEmpty));
    if (emptyLane >= 0) {
      const int64_t slot = (pos + static_cast<int64_t>(emptyLane)) & slotMask;
      swissSetCtrlMirror(ctrl, slotMask, slot, h2);
      slots[slot] = entryIdx;
      return;
    }
    step += SWISS_GROUP_WIDTH;
    pos = (pos + step) & slotMask;
  }
}

inline void swissResetBuffers(LesmaBufferPayload* ctrlBuf, LesmaBufferPayload* slotsBuf,
                              int64_t cap) noexcept {
  const size_t ctrlBytes = static_cast<size_t>(cap + SWISS_GROUP_WIDTH);
  if (ctrlBuf->capacity < static_cast<int64_t>(ctrlBytes)) {
    std::free(ctrlBuf->data);
    ctrlBuf->data = std::malloc(ctrlBytes);
    ctrlBuf->capacity = static_cast<int64_t>(ctrlBytes);
  }
  ctrlBuf->length = static_cast<int64_t>(ctrlBytes);
  std::memset(ctrlBuf->data, SWISS_EMPTY, ctrlBytes);

  if (slotsBuf->capacity < cap) {
    std::free(slotsBuf->data);
    slotsBuf->data = std::malloc(static_cast<size_t>(cap) * sizeof(int32_t));
    slotsBuf->capacity = cap;
  }
  slotsBuf->length = cap;
}

auto __lesma_rt_hash_bytes(const char* data, int64_t len) noexcept -> int64_t {
  return static_cast<int64_t>(hashBytesFast(data, len));
}

auto __lesma_rt_swiss_init(void* ctrlBuf, void* slotsBuf, int64_t cap) noexcept -> void {
  swissResetBuffers(static_cast<LesmaBufferPayload*>(ctrlBuf),
                    static_cast<LesmaBufferPayload*>(slotsBuf), cap);
}

auto __lesma_rt_swiss_find_str(const uint8_t* ctrl, const int32_t* slots,
                               const void* const* keyStrs, int64_t slotMask,
                               const void* keyStr) noexcept -> int64_t {
  const auto* needle = static_cast<const LesmaStrPayload*>(keyStr);
  const char* const needleData = needle->storage;
  const int64_t needleLen = needle->length;
  const uint64_t hash = hashBytesFast(needleData, needleLen);
  const uint8_t h2 = static_cast<uint8_t>((hash >> 57U) & 0x7FU);
  const hn::FixedTag<uint8_t, 16> d;
  const auto vH2 = hn::Set(d, h2);
  const auto vEmpty = hn::Set(d, SWISS_EMPTY);
  int64_t pos = static_cast<int64_t>(hash) & slotMask;
  int64_t step = 0;
  for (;;) {
    const auto v = hn::LoadU(d, ctrl + pos);
    uint32_t matchMask = swissMask16(d, hn::Eq(v, vH2));
    while (matchMask != 0U) {
      const unsigned bit = static_cast<unsigned>(__builtin_ctz(matchMask));
      const int64_t slot = (pos + static_cast<int64_t>(bit)) & slotMask;
      const int32_t entry = slots[slot];
      const auto* cand = static_cast<const LesmaStrPayload*>(keyStrs[entry]);
      if (cand->length == needleLen &&
          (needleLen == 0 ||
           std::memcmp(cand->storage, needleData, static_cast<size_t>(needleLen)) == 0)) {
        return static_cast<int64_t>(entry);
      }
      matchMask &= matchMask - 1U;
    }
    const intptr_t emptyLane = hn::FindFirstTrue(d, hn::Eq(v, vEmpty));
    if (__builtin_expect(emptyLane >= 0, 1)) {
      const int64_t emptySlot = (pos + static_cast<int64_t>(emptyLane)) & slotMask;
      const int64_t encoded = (emptySlot << 7) | static_cast<int64_t>(h2);
      return -(encoded + 1);
    }
    step += SWISS_GROUP_WIDTH;
    pos = (pos + step) & slotMask;
  }
}

auto __lesma_rt_swiss_rebuild_i64(void* ctrlBuf, void* slotsBuf, const int64_t* keys, int64_t n,
                                  int64_t cap) noexcept -> void {
  auto* cb = static_cast<LesmaBufferPayload*>(ctrlBuf);
  auto* sb = static_cast<LesmaBufferPayload*>(slotsBuf);
  swissResetBuffers(cb, sb, cap);
  auto* ctrl = static_cast<uint8_t*>(cb->data);
  auto* slots = static_cast<int32_t*>(sb->data);
  const int64_t slotMask = cap - 1;
  for (int64_t i = 0; i < n; ++i) {
    swissInsertUnique(ctrl, slots, slotMask, swissIntHash(static_cast<uint64_t>(keys[i])),
                      static_cast<int32_t>(i));
  }
}

auto __lesma_rt_swiss_rebuild_str(void* ctrlBuf, void* slotsBuf, const void* const* keyStrs,
                                  int64_t n, int64_t cap) noexcept -> void {
  auto* cb = static_cast<LesmaBufferPayload*>(ctrlBuf);
  auto* sb = static_cast<LesmaBufferPayload*>(slotsBuf);
  swissResetBuffers(cb, sb, cap);
  auto* ctrl = static_cast<uint8_t*>(cb->data);
  auto* slots = static_cast<int32_t*>(sb->data);
  const int64_t slotMask = cap - 1;
  for (int64_t i = 0; i < n; ++i) {
    const auto* s = static_cast<const LesmaStrPayload*>(keyStrs[i]);
    swissInsertUnique(ctrl, slots, slotMask, hashBytesFast(s->storage, s->length),
                      static_cast<int32_t>(i));
  }
}

// --- JSON kernels (the `json` module) ---

auto __lesma_rt_json_scan(const char* s, int64_t len, int64_t pos) noexcept -> int64_t {
  // The first byte from `pos` on that a JSON string cannot hold as it is: a quote, a backslash
  // or a control character. The parser finds where a string ends with it (and whether it has
  // escapes), the writer which runs of a string it can copy whole.
  const auto* bytes = reinterpret_cast<const uint8_t*>(s);
  const auto n = static_cast<size_t>(len > 0 ? len : 0);
  auto i = static_cast<size_t>(pos > 0 ? pos : 0);
  const hn::ScalableTag<uint8_t> d;
  const size_t lanes = hn::Lanes(d);
  const auto quote = hn::Set(d, static_cast<uint8_t>('"'));
  const auto backslash = hn::Set(d, static_cast<uint8_t>('\\'));
  const auto space = hn::Set(d, static_cast<uint8_t>(0x20U));
  for (; i + lanes <= n; i += lanes) {
    const auto v = hn::LoadU(d, bytes + i);
    const auto special = hn::Or(hn::Or(hn::Eq(v, quote), hn::Eq(v, backslash)), hn::Lt(v, space));
    if (!hn::AllFalse(d, special)) {
      return static_cast<int64_t>(i + hn::FindKnownFirstTrue(d, special));
    }
  }
  for (; i < n; ++i) {
    const uint8_t b = bytes[i];
    if (b == '"' || b == '\\' || b < 0x20U) {
      return static_cast<int64_t>(i);
    }
  }
  return static_cast<int64_t>(n);
}

auto __lesma_rt_json_number(const char* s, int64_t len, int64_t pos, double* outFloat,
                            int64_t* outInt) noexcept -> int64_t {
  // The JSON number at `pos`. Returns its end times 2, plus 1 for a number with a fraction or
  // an exponent (a float, in *outFloat; otherwise an int, in *outInt), or a LESMA_RT_JSON_*
  // error. fast_float reads the number in its JSON mode (the grammar's checks included) in one
  // pass; only a number it rejects is read again below, to say what is wrong with it.
  const auto* bytes = reinterpret_cast<const uint8_t*>(s);
  const auto number =
      fast_float::parse_number_string<true, char>(s + pos, s + len, fast_float::parse_options());
  const int64_t end = number.lastmatch - s;
  const int next = end < len ? static_cast<int>(bytes[end]) : -1;
  // It stops before an exponent without digits ("1e"): that is an error here, found below.
  if (number.valid && next != 'e' && next != 'E' && next != '.') {
    if (number.lastmatch != number.integer.ptr + number.integer.len()) {
      // Correctly rounded, as strtod (out of range: an infinity or a zero, as strtod).
      double value = 0.0;
      auto parsed = number;
      fast_float::from_chars_advanced(parsed, value);
      *outFloat = value;
      return (end * 2) + 1;
    }
    *outInt =
        jsonInteger(number.integer.ptr, number.integer.ptr + number.integer.len(), number.negative);
    return end * 2;
  }
  int64_t i = pos;
  auto byteAt = [&](int64_t at) -> int { return at < len ? static_cast<int>(bytes[at]) : -1; };
  auto isDigit = [](int b) -> bool { return b >= '0' && b <= '9'; };
  const bool negative = byteAt(i) == '-';
  if (negative) {
    ++i;
    if (i >= len) {
      return LESMA_RT_JSON_BAD_NUMBER;
    }
  }
  const int64_t digitsStart = i;
  if (byteAt(i) == '0') {
    ++i;
    if (isDigit(byteAt(i))) {
      return LESMA_RT_JSON_LEADING_ZERO;
    }
  } else {
    if (!isDigit(byteAt(i))) {
      return LESMA_RT_JSON_BAD_NUMBER;
    }
    while (isDigit(byteAt(i))) {
      ++i;
    }
  }
  const int64_t digitsEnd = i;
  bool isFloat = false;
  if (byteAt(i) == '.') {
    isFloat = true;
    ++i;
    if (!isDigit(byteAt(i))) {
      return LESMA_RT_JSON_BAD_FRACTION;
    }
    while (isDigit(byteAt(i))) {
      ++i;
    }
  }
  if (byteAt(i) == 'e' || byteAt(i) == 'E') {
    isFloat = true;
    ++i;
    if (byteAt(i) == '+' || byteAt(i) == '-') {
      ++i;
    }
    if (!isDigit(byteAt(i))) {
      return LESMA_RT_JSON_BAD_EXPONENT;
    }
    while (isDigit(byteAt(i))) {
      ++i;
    }
  }
  if (isFloat) {
    // Correctly rounded, as strtod (out of range: an infinity or a zero, as strtod).
    double value = 0.0;
    fast_float::from_chars(s + pos, s + i, value);
    *outFloat = value;
    return (i * 2) + 1;
  }
  *outInt = jsonInteger(s + digitsStart, s + digitsEnd, negative);
  return i * 2;
}

} // extern "C"
