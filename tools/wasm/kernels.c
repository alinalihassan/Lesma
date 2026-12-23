// The part of the native runtime (src/runtime/LesmaRuntime.cpp) that compiled code itself calls,
// for WebAssembly programs: the text of a float, the hash of a string's bytes and the buffers of
// a dict's index. The rest of that runtime has no WebAssembly build; the stdlib asks
// `__str_rt_is_native()` and runs its own code instead. Same names, same results as the native
// functions (a hash aside: nothing shows its value), so the compiler emits one call on every
// target.
//
// Built by scripts/build-wasm-runtime.sh.
#include <math.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// What callers give a float's text: room for the longest one and its 0 byte.
enum { FLOAT_TEXT_SIZE = 32 };

// The digits are found with the C library, whose printf rounds correctly and whose strtod reads
// back the nearest double: the shortest digit count whose rounding reads back as x is the
// shortest round-trip text. Below `exactDigits` the rounding is the only candidate that can; at
// `nudgeDigits` a power of two (whose neighbour below is closer) may read back only through the
// other neighbour; one digit more always does. Subnormals, being less precise, can need fewer.
// The layout is the native runtime's (`floatText`): a change to either is made in both.
static void floatText(char* out, double x, bool single) {
  const double magnitude = fabs(x);
  if (!(magnitude < INFINITY) || x == 0.0) {
    snprintf(out, FLOAT_TEXT_SIZE, "%g", x); // nan, inf, -inf, 0 and -0 as printf writes them
    return;
  }
  const int exactDigits = single ? 6 : 15;
  const int nudgeDigits = single ? 8 : 16;
  const double smallestNormal = single ? 1.17549435082228750797e-38 : 2.2250738585072014e-308;
  char digits[FLOAT_TEXT_SIZE]; // "[-]d.ddd…e±XX" with `count` significant digits
  int count = magnitude < smallestNormal ? 1 : exactDigits;
  for (;; ++count) {
    snprintf(digits, sizeof digits, "%#.*e", count - 1, x); // '#' keeps the '.' for one digit
    const double rounded = single ? (double) strtof(digits, NULL) : strtod(digits, NULL);
    if (rounded == x) {
      break;
    }
    if (count != nudgeDigits) {
      continue;
    }
    // The other neighbour: the last digit one step away from the rounding, towards x.
    const bool towardsLarger = fabs(rounded) < magnitude;
    const int sign = digits[0] == '-';
    int position = sign + count; // the first digit, then '.', then count - 1 digits
    bool stepped = false;
    for (;;) {
      char* const digit = &digits[position];
      if (*digit != (towardsLarger ? '9' : '0')) {
        *digit += towardsLarger ? 1 : -1;
        stepped = true;
        break;
      }
      // Carry or borrow: this digit wraps, the one before it steps (skipping the '.').
      *digit = towardsLarger ? '0' : '9';
      if (position == sign) {
        break; // past the first digit the exponent would change: one digit more is right there
      }
      position = position == sign + 2 ? sign : position - 1;
    }
    if (stepped && digits[sign] != '0' &&
        (single ? (double) strtof(digits, NULL) : strtod(digits, NULL)) == x) {
      break;
    }
  }

  const int sign = digits[0] == '-';
  // Digit `index` of the significand: the '.' sits after the first.
  #define DIGIT(index) digits[sign + (index) + ((index) != 0)]
  const int exponent = atoi(&digits[sign + count + 2]); // after the 'e'
  int significant = count;
  while (significant > 1 && DIGIT(significant - 1) == '0') {
    --significant; // trailing zeros are not significant
  }
  int written = 0;
  if (sign) {
    out[written++] = '-';
  }
  if (exponent < -4 || exponent >= 16) {
    // d[.ddd]e±XX, the exponent as printf's %e writes it.
    out[written++] = DIGIT(0);
    if (significant > 1) {
      out[written++] = '.';
      for (int i = 1; i < significant; ++i) {
        out[written++] = DIGIT(i);
      }
    }
    snprintf(out + written, (size_t) (FLOAT_TEXT_SIZE - written), "e%+03d", exponent);
    return;
  }
  if (exponent < 0) {
    // 0.000ddd
    out[written++] = '0';
    out[written++] = '.';
    for (int i = 0; i < -exponent - 1; ++i) {
      out[written++] = '0';
    }
    for (int i = 0; i < significant; ++i) {
      out[written++] = DIGIT(i);
    }
  } else {
    // ddd[000][.ddd]
    const int integerDigits = exponent + 1;
    for (int i = 0; i < integerDigits; ++i) {
      out[written++] = i < significant ? DIGIT(i) : '0';
    }
    if (significant > integerDigits) {
      out[written++] = '.';
      for (int i = integerDigits; i < significant; ++i) {
        out[written++] = DIGIT(i);
      }
    }
  }
  #undef DIGIT
  out[written] = 0;
}

void __lesma_rt_float_text(char* out, double x) { floatText(out, x, false); }

void __lesma_rt_float32_text(char* out, double x) { floatText(out, x, true); }

int64_t __lesma_rt_float_text_len(char* out, double x) {
  floatText(out, x, false);
  return (int64_t) strlen(out);
}

// FNV-1a over the bytes: (pointer, length), since a string may hold 0 bytes.
int64_t __lesma_rt_hash_bytes(const char* data, int64_t length) {
  uint64_t hash = 0xcbf29ce484222325ULL;
  for (int64_t i = 0; i < length; ++i) {
    hash = (hash ^ (uint8_t) data[i]) * 0x100000001b3ULL;
  }
  return (int64_t) hash;
}

// A `__buffer<T>`: what the compiler lays out for one.
struct Buffer {
  void* data;
  int64_t length;
  int64_t capacity;
};

// A dict's index for `capacity` slots: a control byte per slot, all empty (0x80), and a group
// more that mirrors the first, then an entry number (32 bits) per slot.
void __lesma_rt_swiss_init(struct Buffer* control, struct Buffer* slots, int64_t capacity) {
  const int64_t controlBytes = capacity + 16;
  if (control->capacity < controlBytes) {
    free(control->data);
    control->data = malloc((size_t) controlBytes);
    control->capacity = controlBytes;
  }
  control->length = controlBytes;
  memset(control->data, 0x80, (size_t) controlBytes);
  if (slots->capacity < capacity) {
    free(slots->data);
    slots->data = malloc((size_t) capacity * sizeof(int32_t));
    slots->capacity = capacity;
  }
  slots->length = capacity;
}

// A `str`'s ARC header and fields, as the compiler lays them out for wasm32.
struct ArcHeader {
  int64_t refCount;
  void (*destroyFn)(void*);
};

struct Str {
  void* vtable;
  char* storage;
  int64_t length;
};

// The string for each byte value: LesmaByteStr in the native runtime.
struct ByteStr {
  struct ArcHeader header;
  struct Str str;
  char bytes[8];
};
extern struct ByteStr __lesma_rt_byte_strings[256];
#define BYTE_STR(b) {{1LL << 62, 0}, {0, __lesma_rt_byte_strings[b].bytes, 1}, {(char) (b), 0}}
#define BYTE_STR4(b) BYTE_STR(b), BYTE_STR((b) + 1), BYTE_STR((b) + 2), BYTE_STR((b) + 3)
#define BYTE_STR16(b) BYTE_STR4(b), BYTE_STR4((b) + 4), BYTE_STR4((b) + 8), BYTE_STR4((b) + 12)
#define BYTE_STR64(b) BYTE_STR16(b), BYTE_STR16((b) + 16), BYTE_STR16((b) + 32), BYTE_STR16((b) + 48)
struct ByteStr __lesma_rt_byte_strings[256] = {BYTE_STR64(0), BYTE_STR64(64), BYTE_STR64(128),
                                               BYTE_STR64(192)};

size_t malloc_usable_size(void* block);

// `s += t` and `s.append(t)` where `s`'s place holds the only reference: appends `t` where `s`
// is and returns 1, else 0 (the caller then stores `s + t`). The native runtime's
// `__lesma_rt_str_append_in_place`, for wasm, where every string is an object of the `str`
// class: a literal's bytes sit right after the object, any other string's in a buffer of its
// own, which the class's destroy function frees.
int32_t __lesma_rt_str_append_in_place(void* str, const void* rhsStr) {
  struct ArcHeader* hdr = (struct ArcHeader*) ((char*) str - sizeof(struct ArcHeader));
  if (hdr->refCount != 1) {
    return 0;
  }
  struct Str* s = (struct Str*) str;
  const struct Str* rhs = (const struct Str*) rhsStr;
  const size_t aLen = s->length > 0 ? (size_t) s->length : 0U;
  const size_t bLen = rhs->length > 0 ? (size_t) rhs->length : 0U;
  if (bLen == 0U) {
    return 1;
  }
  const size_t needed = aLen + bLen + 1U;
  // `s += s`: the appended bytes may be this string's own.
  const char* b = rhs->storage;
  const bool inside = b >= s->storage && b <= s->storage + aLen;
  const size_t bOffset = inside ? (size_t) (b - s->storage) : 0U;
  if (s->storage == (char*) str + sizeof(struct Str)) {
    size_t capacity = needed * 2U;
    capacity = capacity < 64U ? 64U : capacity;
    char* buffer = malloc(capacity);
    memcpy(buffer, s->storage, aLen);
    if (inside) {
      b = buffer + bOffset;
    }
    s->storage = buffer;
  } else {
    const size_t capacity = malloc_usable_size(s->storage);
    if (needed > capacity) {
      const size_t grown = capacity * 2U;
      s->storage = realloc(s->storage, needed > grown ? needed : grown);
      if (inside) {
        b = s->storage + bOffset;
      }
    }
  }
  memcpy(s->storage + aLen, b, bLen);
  s->length = (int64_t) (aLen + bLen);
  s->storage[aLen + bLen] = '\0';
  return 1;
}
