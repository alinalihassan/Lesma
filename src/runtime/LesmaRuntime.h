#pragma once

#include <cstdint>

extern "C" {

/// Matches Lesma's ARC header layout (`{ i64 refCount, ptr destroyFn }`) immediately before payload.
struct LesmaArcHeader {
  int64_t refCount;
  void (*destroyFn)(void*);
};

/// Matches Lesma's `str` class payload layout (`{ ptr vtable, ptr storage, i64 length }`).
struct LesmaStrPayload {
  void* vtable;
  char* storage;
  int64_t length;
};

/// Matches Lesma's `__buffer<T>` payload layout (`{ ptr data, i64 length, i64 capacity }`).
struct LesmaBufferPayload {
  void* data;
  int64_t length;
  int64_t capacity;
};

// --- Multithreading notification for lock-free runtime pools ---
auto __lesma_rt_enable_mt() noexcept -> void;

// --- Fast integer formatting ---
auto __lesma_rt_i64_to_chars(char* buf, int64_t value) noexcept -> int64_t;
auto __lesma_rt_u64_to_chars(char* buf, uint64_t value) noexcept -> int64_t;

// --- Hash kernels on CPU instructions (ARMv8 SHA-1/SHA-2/SHA-512/CRC32) ---
// Compresses `blocks` whole blocks at `data` into `state` (native-endian words): SHA-1 (5 x 32
// bits, 64-byte blocks), SHA-256 (8 x 32, 64) or SHA-512 (8 x 64, 128), with the algorithm's
// round constants at `constants` (unused for SHA-1). Returns 0, having done nothing, when this
// CPU has no instructions for it: the caller then uses its own code.
enum : int64_t { LESMA_RT_HASH_SHA1 = 1, LESMA_RT_HASH_SHA256 = 2, LESMA_RT_HASH_SHA512 = 3 };
auto __lesma_rt_hash_blocks(int64_t kind, void* state, const void* constants, const char* data,
                            int64_t blocks) noexcept -> uint8_t;
// The CRC-32 register (IEEE polynomial; the caller inverts before and after) after `len` bytes.
auto __lesma_rt_crc32(int64_t crc, const char* data, int64_t len) noexcept -> int64_t;

// --- Shortest round-trip float text (Dragonbox), into a 32-byte buffer ---
auto __lesma_rt_float_text(char* out, double x) noexcept -> void;
auto __lesma_rt_float32_text(char* out, double x) noexcept -> void;

// --- Single-allocation inline `str` constructors ---
auto __lesma_rt_str_new(const char* bytes, int64_t len, void* destroyFn) noexcept -> void*;
auto __lesma_rt_str_concat2(const char* a, int64_t aLen, const char* b, int64_t bLen,
                            void* destroyFn) noexcept -> void*;
auto __lesma_rt_str_append_unique(void* oldStr, const void* rhsStr) noexcept -> void*;
auto __lesma_rt_str_from_i64(int64_t value, void* destroyFn) noexcept -> void*;
auto __lesma_rt_str_lit_i64(const char* lit, int64_t litLen, int64_t value,
                            void* destroyFn) noexcept -> void*;
auto __lesma_rt_str_join(const void* const* strPtrs, int64_t count, const char* sep, int64_t sepLen,
                         void* destroyFn) noexcept -> void*;

// --- Google Highway SIMD string kernels ---
auto __lesma_rt_str_find_byte(const char* hay, int64_t hayLen, uint8_t needle) noexcept -> int64_t;
auto __lesma_rt_str_find(const char* hay, int64_t hayLen, const char* needle,
                         int64_t needleLen) noexcept -> int64_t;
auto __lesma_rt_str_count(const char* hay, int64_t hayLen, const char* needle,
                          int64_t needleLen) noexcept -> int64_t;
auto __lesma_rt_str_split_into_buf(const char* hay, int64_t hayLen, const char* sep, int64_t sepLen,
                                   void* strDestroyFn, void* bufPayload) noexcept -> int64_t;
auto __lesma_rt_str_tolower(const char* src, int64_t len, void* destroyFn) noexcept -> void*;
auto __lesma_rt_str_toupper(const char* src, int64_t len, void* destroyFn) noexcept -> void*;
auto __lesma_rt_str_trim_start_idx(const char* s, int64_t len) noexcept -> int64_t;
auto __lesma_rt_str_trim_end_len(const char* s, int64_t len) noexcept -> int64_t;
auto __lesma_rt_str_is_digit(const char* s, int64_t len) noexcept -> uint8_t;
auto __lesma_rt_str_is_alpha(const char* s, int64_t len) noexcept -> uint8_t;
auto __lesma_rt_str_is_alnum(const char* s, int64_t len) noexcept -> uint8_t;
auto __lesma_rt_str_is_space(const char* s, int64_t len) noexcept -> uint8_t;

// --- Google Highway SIMD numeric list kernels ---
auto __lesma_rt_find_i64(const int64_t* data, int64_t len, int64_t needle) noexcept -> int64_t;
auto __lesma_rt_count_i64(const int64_t* data, int64_t len, int64_t needle) noexcept -> int64_t;
auto __lesma_rt_sort_i64(int64_t* data, int64_t len) noexcept -> void;
auto __lesma_rt_sort_f64(double* data, int64_t len) noexcept -> void;

// --- Fast 64-bit word string hashing & Google Highway SIMD SwissTable kernels ---
auto __lesma_rt_hash_bytes(const char* data, int64_t len) noexcept -> int64_t;
auto __lesma_rt_swiss_match(const uint8_t* ctrl, uint8_t tag) noexcept -> uint32_t;
auto __lesma_rt_swiss_match_pair(const uint8_t* ctrl, int64_t pos, uint8_t h2) noexcept -> int64_t;
auto __lesma_rt_swiss_init(void* ctrlBuf, void* slotsBuf, int64_t cap) noexcept -> void;
auto __lesma_rt_swiss_find_i64(const uint8_t* ctrl, const int32_t* slots, const int64_t* keys,
                               int64_t slotMask, int64_t key) noexcept -> int64_t;
auto __lesma_rt_swiss_find_str(const uint8_t* ctrl, const int32_t* slots,
                               const void* const* keyStrs, int64_t slotMask,
                               const void* keyStr) noexcept -> int64_t;
auto __lesma_rt_swiss_rebuild_i64(void* ctrlBuf, void* slotsBuf, const int64_t* keys, int64_t n,
                                  int64_t cap) noexcept -> void;
auto __lesma_rt_swiss_rebuild_str(void* ctrlBuf, void* slotsBuf, const void* const* keyStrs,
                                  int64_t n, int64_t cap) noexcept -> void;

// --- Arbitrary-precision integer kernels (LesmaBigInt.cpp, the stdlib's `bigint` module) ---
// Magnitudes are 64-bit limbs, least significant first, normalized (no zero top limb); each
// function writes its result into r (sized by the caller) and returns the result's length.
// A block for `limbs` limbs (recycled per thread when small), freed by __lesma_rt_bn_free only.
auto __lesma_rt_bn_alloc(int64_t limbs) noexcept -> uint64_t*;
void __lesma_rt_bn_free(uint64_t* block) noexcept;
auto __lesma_rt_bn_cmp(const uint64_t* a, int64_t an, const uint64_t* b, int64_t bn) noexcept
    -> int64_t;
auto __lesma_rt_bn_add(uint64_t* r, const uint64_t* a, int64_t an, const uint64_t* b,
                       int64_t bn) noexcept -> int64_t;
auto __lesma_rt_bn_sub(uint64_t* r, const uint64_t* a, int64_t an, const uint64_t* b,
                       int64_t bn) noexcept -> int64_t;
auto __lesma_rt_bn_add_1(uint64_t* r, const uint64_t* a, int64_t an, uint64_t v) noexcept
    -> int64_t;
auto __lesma_rt_bn_sub_1(uint64_t* r, const uint64_t* a, int64_t an, uint64_t v) noexcept
    -> int64_t;
auto __lesma_rt_bn_mul(uint64_t* r, const uint64_t* a, int64_t an, const uint64_t* b,
                       int64_t bn) noexcept -> int64_t;
auto __lesma_rt_bn_mul_1(uint64_t* r, const uint64_t* a, int64_t an, uint64_t m,
                         uint64_t addend) noexcept -> int64_t;
auto __lesma_rt_bn_divmod(uint64_t* q, uint64_t* r, const uint64_t* a, int64_t an,
                          const uint64_t* b, int64_t bn) noexcept -> int64_t;
auto __lesma_rt_bn_divrem_1(uint64_t* q, const uint64_t* a, int64_t an, uint64_t d) noexcept
    -> uint64_t;
auto __lesma_rt_bn_shl(uint64_t* r, const uint64_t* a, int64_t an, int64_t bits) noexcept
    -> int64_t;
auto __lesma_rt_bn_shr(uint64_t* r, const uint64_t* a, int64_t an, int64_t bits) noexcept
    -> int64_t;
auto __lesma_rt_bn_to_text(char* out, const uint64_t* a, int64_t an, int64_t base) noexcept
    -> int64_t;
auto __lesma_rt_bn_from_text(uint64_t* r, const char* s, int64_t n, int64_t base) noexcept
    -> int64_t;

} // extern "C"
