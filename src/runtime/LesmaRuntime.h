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

/// The string `chr(b)` and `s[i]` give: a static object per byte value (`__lesma_rt_byte_strings`),
/// with a count nothing brings near zero. LlvmTypeLayout::emitStrOfByte finds one by its index.
struct LesmaByteStr {
  int64_t refCount;
  void (*destroyFn)(void*);
  LesmaStrPayload str;
  char bytes[8];
};
extern LesmaByteStr __lesma_rt_byte_strings[256];

/// Matches Lesma's `__buffer<T>` payload layout (`{ ptr data, i64 length, i64 capacity }`).
struct LesmaBufferPayload {
  void* data;
  int64_t length;
  int64_t capacity;
};

// --- Multithreading notification for lock-free runtime pools ---
auto __lesma_rt_enable_mt() noexcept -> void;

// --- Small-block allocator (LesmaAlloc.h) for objects, strings and list buffers ---
// `free` also takes malloc's blocks (and null), so a block's origin never matters to its owner.
auto __lesma_rt_alloc(int64_t bytes) noexcept -> void*;
void __lesma_rt_free(void* block) noexcept;
auto __lesma_rt_realloc(void* block, int64_t bytes) noexcept -> void*;

// --- Fast integer formatting ---
auto __lesma_rt_i64_to_chars(char* buf, int64_t value) noexcept -> int64_t;
auto __lesma_rt_u64_to_chars(char* buf, uint64_t value) noexcept -> int64_t;

// --- Hash kernels on CPU instructions (ARMv8 SHA-1/SHA-2/SHA-512/CRC32) ---
// Compresses `blocks` whole blocks at `data` into `state` (native-endian words): SHA-1 (5 x 32
// bits, 64-byte blocks), SHA-256 (8 x 32, 64) or SHA-512 (8 x 64, 128), with the algorithm's
// round constants at `constants` (unused for SHA-1). Returns 0, having done nothing, when this
// CPU has no instructions for it: the caller then uses its own code.
// MD5 (4 x 32, 64-byte blocks) has no instructions: it is portable C, on every native target.
enum : int64_t {
  LESMA_RT_HASH_SHA1 = 1,
  LESMA_RT_HASH_SHA256 = 2,
  LESMA_RT_HASH_SHA512 = 3,
  LESMA_RT_HASH_MD5 = 4
};
auto __lesma_rt_hash_blocks(int64_t kind, void* state, const void* constants, const char* data,
                            int64_t blocks) noexcept -> uint8_t;
// The CRC-32 register (IEEE polynomial; the caller inverts before and after) after `len` bytes.
auto __lesma_rt_crc32(int64_t crc, const char* data, int64_t len) noexcept -> int64_t;

// --- Shortest round-trip float text (Dragonbox), into a 32-byte buffer ---
auto __lesma_rt_float_text(char* out, double x) noexcept -> void;
auto __lesma_rt_float32_text(char* out, double x) noexcept -> void;
// The same text as __lesma_rt_float_text; returns its length.
auto __lesma_rt_float_text_len(char* out, double x) noexcept -> int64_t;

// --- Single-allocation inline `str` constructors ---
auto __lesma_rt_str_new(const char* bytes, int64_t len, void* destroyFn) noexcept -> void*;
auto __lesma_rt_str_concat2(const char* a, int64_t aLen, const char* b, int64_t bLen,
                            void* destroyFn) noexcept -> void*;
auto __lesma_rt_str_append_unique(void* oldStr, const void* rhsStr) noexcept -> void*;
auto __lesma_rt_str_append_in_place(void* str, const void* rhsStr) noexcept -> int32_t;
auto __lesma_rt_str_append_bytes(void* str, const char* bytes, int64_t length) noexcept -> int32_t;
// Destroys a string whose bytes are in a buffer of its own that appends grow, whose capacity is
// kept where the object's own bytes were (code that appends one byte compares with it).
auto __lesma_rt_str_destroy_ext(void* payload) noexcept -> void;
auto __lesma_rt_str_from_i64(int64_t value, void* destroyFn) noexcept -> void*;
auto __lesma_rt_str_from_u64(uint64_t value, void* destroyFn) noexcept -> void*;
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
// Integers of 1, 2, 4 or 8 bytes.
auto __lesma_rt_sort_int(void* data, int64_t len, int64_t bytes, uint8_t isSigned) noexcept -> void;
// `str` references, by their bytes as `<` orders them (stable).
auto __lesma_rt_sort_str(void* data, int64_t len) noexcept -> void;

// --- Numbers from text: str.parseInt and str.parseFloat (0: not a number) ---
auto __lesma_rt_parse_int(const char* s, int64_t len, int64_t* out) noexcept -> uint8_t;
auto __lesma_rt_parse_float(const char* s, int64_t len, double* out) noexcept -> uint8_t;

// --- Fast 64-bit word string hashing & Google Highway SIMD SwissTable kernels ---
auto __lesma_rt_bytes_equal(const char* a, const char* b, int64_t len) noexcept -> uint8_t;
auto __lesma_rt_hash_bytes(const char* data, int64_t len) noexcept -> int64_t;
auto __lesma_rt_swiss_init(void* ctrlBuf, void* slotsBuf, int64_t cap) noexcept -> void;
auto __lesma_rt_swiss_find_str(const uint8_t* ctrl, const int32_t* slots,
                               const void* const* keyStrs, int64_t slotMask,
                               const void* keyStr) noexcept -> int64_t;
auto __lesma_rt_swiss_rebuild_i64(void* ctrlBuf, void* slotsBuf, const int64_t* keys, int64_t n,
                                  int64_t cap) noexcept -> void;
auto __lesma_rt_swiss_rebuild_str(void* ctrlBuf, void* slotsBuf, const void* const* keyStrs,
                                  int64_t n, int64_t cap) noexcept -> void;

// --- JSON kernels ---
// The index of the first quote, backslash or control character at or after `pos`, else `len`.
auto __lesma_rt_json_scan(const char* s, int64_t len, int64_t pos) noexcept -> int64_t;
// The JSON number at `pos`: end * 2 + 1 for a float (*outFloat), end * 2 for an int (*outInt,
// clamped to the int range), or one of these errors.
enum : int64_t {
  LESMA_RT_JSON_BAD_NUMBER = -1,
  LESMA_RT_JSON_LEADING_ZERO = -2,
  LESMA_RT_JSON_BAD_FRACTION = -3,
  LESMA_RT_JSON_BAD_EXPONENT = -4
};
auto __lesma_rt_json_number(const char* s, int64_t len, int64_t pos, double* outFloat,
                            int64_t* outInt) noexcept -> int64_t;

// --- The regex module's matcher (LesmaRegex.cpp) ---
// Compiles regex.les's program (code: 4 ints per instruction, classes: 5 ints each, code-point
// ranges) into a matcher; capSlots is the number of capture slots (2 per group, group 0 too).
auto __lesma_rt_regex_new(const int64_t* code, int64_t codeLen, const int64_t* classData,
                          int64_t classLen, const int64_t* ranges, int64_t rangesLen,
                          int64_t capSlots) noexcept -> void*;
auto __lesma_rt_regex_free(void* re) noexcept -> void;
// A match at or after start (mode 0; 3 when continuing the previous search of the same text
// after its match), at start (1) or at start and to the end (2), as regex.les's Regex.exec: 1
// with the capture slots in caps, else 0.
auto __lesma_rt_regex_exec(void* re, const char* text, int64_t n, int64_t start, int64_t mode,
                           int64_t* caps) noexcept -> uint8_t;
// Regex.replace with a template, after the caller found the first match (in caps): parts are
// (group, start, end) triples, the literal tmpl[start, end) when group < 0. A new str.
auto __lesma_rt_regex_replace(void* re, const char* text, int64_t n, const char* tmpl,
                              const int64_t* parts, int64_t partsLen, int64_t limit, int64_t* caps,
                              void* destroyFn) noexcept -> void*;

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

// Errors (`throw`, `try`). A function that throws leaves the error in its thread's slot and
// returns; the caller's `try` looks there. The slot holds an `Error` trait value (object,
// witness table): a null object means no error.
auto __lesma_rt_error_slot() noexcept -> void*;
// The slot while the program has one thread; a program that never starts another names it itself.
extern void* __lesma_rt_only_error_slot[2];
// The error's way out, for the report of an error nothing handled: where it was thrown and each
// `try` it passed (static "path:line:column" strings).
auto __lesma_rt_error_trace_push(const char* location) noexcept -> void;
auto __lesma_rt_error_trace_clear() noexcept -> void;
auto __lesma_rt_error_trace_print() noexcept -> void;
} // extern "C"

/// Memory/throw effect class of a Lesma runtime symbol, used by Codegen to attach LLVM attributes
/// uniformly to both `func extern __lesma_rt_*` declarations and compiler-synthesized calls.
enum class LesmaRuntimeEffect : uint8_t {
  Plain,        // NoUnwind, WillReturn
  ReadArgMem,   // NoUnwind, WillReturn, argMemOnly(Ref)
  ReadOnly,     // NoUnwind, WillReturn, onlyReadsMemory
  ModRefArgMem, // NoUnwind, WillReturn, argMemOnly(ModRef)
  Alloc,             // NoUnwind, WillReturn, NoAlias return
  AllocInaccessible, // NoUnwind, WillReturn, NoAlias return, inaccessibleMemOnly(ModRef)
  Free,              // NoUnwind, WillReturn, argMemOnly(ModRef) | inaccessibleMemOnly(ModRef)
  AllocArgRead,      // NoUnwind, WillReturn, NoAlias return, argMemOnly(Ref) | inaccessibleMemOnly(ModRef)
};

/// Single source of truth for every exported runtime C symbol and its LLVM effect class.
/// Drives both JIT symbol registration (`CodegenPipeline.cpp`) and LLVM function attribute
/// attachment (`CodegenBufferHelpers.cpp` / `CodegenVisit.cpp`).
#define LESMA_RUNTIME_SYMBOLS(X)                                                                   \
  X(__lesma_rt_enable_mt, Plain)                                                                   \
  X(__lesma_rt_alloc, AllocInaccessible)                                                           \
  X(__lesma_rt_free, Free)                                                                         \
  X(__lesma_rt_realloc, Plain)                                                                     \
  X(__lesma_rt_error_slot, Plain)                                                                  \
  X(__lesma_rt_error_trace_push, Plain)                                                            \
  X(__lesma_rt_error_trace_clear, Plain)                                                           \
  X(__lesma_rt_error_trace_print, Plain)                                                           \
  X(__lesma_rt_i64_to_chars, ModRefArgMem)                                                         \
  X(__lesma_rt_u64_to_chars, ModRefArgMem)                                                         \
  X(__lesma_rt_str_new, AllocArgRead)                                                              \
  X(__lesma_rt_str_concat2, AllocArgRead)                                                          \
  X(__lesma_rt_str_from_i64, AllocInaccessible)                                                    \
  X(__lesma_rt_float_text, ModRefArgMem)                                                           \
  X(__lesma_rt_float_text_len, ModRefArgMem)                                                       \
  X(__lesma_rt_json_scan, ReadArgMem)                                                              \
  X(__lesma_rt_json_number, ModRefArgMem)                                                          \
  X(__lesma_rt_hash_blocks, Plain)                                                                 \
  X(__lesma_rt_crc32, Plain)                                                                       \
  X(__lesma_rt_float32_text, ModRefArgMem)                                                         \
  X(__lesma_rt_str_append_unique, Plain)                                                           \
  X(__lesma_rt_str_append_in_place, Plain)                                                         \
  X(__lesma_rt_str_append_bytes, Plain)                                                            \
  X(__lesma_rt_str_destroy_ext, Plain)                                                             \
  X(__lesma_rt_str_lit_i64, AllocArgRead)                                                          \
  X(__lesma_rt_str_join, Alloc)                                                                    \
  X(__lesma_rt_str_find_byte, ReadArgMem)                                                          \
  X(__lesma_rt_str_find, ReadArgMem)                                                               \
  X(__lesma_rt_str_count, ReadArgMem)                                                              \
  X(__lesma_rt_str_split_into_buf, Plain)                                                          \
  X(__lesma_rt_str_tolower, AllocArgRead)                                                          \
  X(__lesma_rt_str_toupper, AllocArgRead)                                                          \
  X(__lesma_rt_str_trim_start_idx, ReadArgMem)                                                     \
  X(__lesma_rt_str_trim_end_len, ReadArgMem)                                                       \
  X(__lesma_rt_str_is_digit, ReadArgMem)                                                           \
  X(__lesma_rt_str_is_alpha, ReadArgMem)                                                           \
  X(__lesma_rt_str_is_alnum, ReadArgMem)                                                           \
  X(__lesma_rt_str_is_space, ReadArgMem)                                                           \
  X(__lesma_rt_bn_alloc, Plain)                                                                    \
  X(__lesma_rt_bn_free, Plain)                                                                     \
  X(__lesma_rt_bn_cmp, ReadArgMem)                                                                 \
  X(__lesma_rt_bn_add, Plain)                                                                      \
  X(__lesma_rt_bn_sub, Plain)                                                                      \
  X(__lesma_rt_bn_add_1, Plain)                                                                    \
  X(__lesma_rt_bn_sub_1, Plain)                                                                    \
  X(__lesma_rt_bn_mul, Plain)                                                                      \
  X(__lesma_rt_bn_mul_1, Plain)                                                                    \
  X(__lesma_rt_bn_divmod, Plain)                                                                   \
  X(__lesma_rt_bn_divrem_1, Plain)                                                                 \
  X(__lesma_rt_bn_shl, Plain)                                                                      \
  X(__lesma_rt_bn_shr, Plain)                                                                      \
  X(__lesma_rt_bn_to_text, Plain)                                                                  \
  X(__lesma_rt_bn_from_text, Plain)                                                                \
  X(__lesma_rt_find_i64, ReadArgMem)                                                               \
  X(__lesma_rt_count_i64, ReadArgMem)                                                              \
  X(__lesma_rt_sort_i64, ModRefArgMem)                                                             \
  X(__lesma_rt_sort_int, ModRefArgMem)                                                             \
  X(__lesma_rt_sort_str, Plain)                                                                    \
  X(__lesma_rt_parse_int, ModRefArgMem)                                                            \
  X(__lesma_rt_parse_float, ModRefArgMem)                                                          \
  X(__lesma_rt_str_from_u64, AllocInaccessible)                                                    \
  X(__lesma_rt_sort_f64, ModRefArgMem)                                                             \
  X(__lesma_rt_bytes_equal, ReadArgMem)                                                            \
  X(__lesma_rt_hash_bytes, ReadArgMem)                                                             \
  X(__lesma_rt_swiss_init, Plain)                                                                  \
  X(__lesma_rt_swiss_find_str, ReadOnly)                                                           \
  X(__lesma_rt_swiss_rebuild_i64, Plain)                                                           \
  X(__lesma_rt_swiss_rebuild_str, Plain)                                                           \
  X(__lesma_rt_regex_new, Plain)                                                                   \
  X(__lesma_rt_regex_free, Plain)                                                                  \
  X(__lesma_rt_regex_exec, Plain)                                                                  \
  X(__lesma_rt_regex_replace, Alloc)
