// Arbitrary-precision integer kernels for the stdlib's `bigint` module.
//
// Numbers are magnitudes: arrays of 64-bit limbs, least significant first, with no zero limb on
// top (a length of 0 is zero). The module keeps the sign and the allocation; these functions only
// read their operands and write their result into a block the caller sized. Products of two limbs
// are 128-bit (`unsigned __int128`), which is what makes 64-bit limbs pay.
//
// Algorithms, with the sizes (in limbs) where each takes over, measured on Apple silicon:
// - multiplication: schoolbook, Karatsuba from MUL_KARATSUBA_THRESHOLD (squaring has its own
//   schoolbook, which computes each cross product once, and its own Karatsuba threshold);
//   unbalanced operands are multiplied a block of the shorter one's size at a time;
// - division: schoolbook (Knuth's algorithm D with a precomputed reciprocal of the divisor's top
//   limb, Moller-Granlund), recursive divide and conquer (Burnikel-Ziegler, as GMP's dcpi1) from
//   DIV_DC_THRESHOLD;
// - decimal text, both ways: divide and conquer over the powers 10^(19 * 2^k) from
//   TEXT_DC_THRESHOLD, one limb of 19 digits at a time below it.
//
// No C++ runtime (see CMakeLists.txt): memory is malloc'd, nothing throws.

#include "LesmaRuntime.h"

#include <cstdint>
#include <cstdlib>
#include <cstring>

namespace lesma_rt_bigint {

using Limb = uint64_t;
using Wide = unsigned __int128;

constexpr int64_t MUL_KARATSUBA_THRESHOLD = 32;
constexpr int64_t SQR_KARATSUBA_THRESHOLD = 48;
constexpr int64_t DIV_DC_THRESHOLD = 48;
constexpr int64_t TEXT_DC_THRESHOLD = 24;
constexpr Limb TEN19 = 10000000000000000000ULL;
constexpr int64_t TEN19_DIGITS = 19;
constexpr int64_t INLINE_LIMBS = 64;

// Small limb blocks are recycled per thread: every BigInt result has a block of its own, and
// modular arithmetic on 256-bit numbers makes millions of 4- to 9-limb ones (malloc and free were
// half of secp256k1's time). Each block has its capacity in the word before it; a block of up to
// POOL_MAX_LIMBS limbs goes back to its thread's list of that size, at most POOL_MAX_FREE of them.
// A block freed on another thread joins that thread's list. Plain data, so thread_local needs no
// C++ runtime.
constexpr int64_t POOL_MAX_LIMBS = 16;
constexpr int32_t POOL_MAX_FREE = 1024;

struct LimbPool {
  Limb* head[POOL_MAX_LIMBS + 1];
  int32_t count[POOL_MAX_LIMBS + 1];
};

thread_local LimbPool limbPool = {};

inline auto allocLimbs(int64_t n) noexcept -> Limb* {
  if (n < 1) {
    n = 1;
  }
  if (n <= POOL_MAX_LIMBS) {
    LimbPool& pool = limbPool;
    if (Limb* block = pool.head[n]; block != nullptr) {
      pool.head[n] = reinterpret_cast<Limb*>(block[0]);
      --pool.count[n];
      return block;
    }
  }
  auto* raw = static_cast<Limb*>(std::malloc(static_cast<size_t>(n + 1) * 8U));
  raw[0] = static_cast<Limb>(n);
  return raw + 1;
}

inline void freeLimbs(Limb* block) noexcept {
  if (block == nullptr) {
    return;
  }
  const auto n = static_cast<int64_t>(block[-1]);
  if (n <= POOL_MAX_LIMBS) {
    LimbPool& pool = limbPool;
    if (pool.count[n] < POOL_MAX_FREE) {
      block[0] = reinterpret_cast<Limb>(pool.head[n]);
      pool.head[n] = block;
      ++pool.count[n];
      return;
    }
  }
  std::free(block - 1);
}

// A scratch block of limbs: on the stack when small, else malloc'd. Freed when it goes out of scope.
class Scratch {
public:
  explicit Scratch(int64_t n) noexcept
      : limbs(n <= INLINE_LIMBS ? inlineLimbs
                                : static_cast<Limb*>(std::malloc(static_cast<size_t>(n) * 8U))) {}
  ~Scratch() {
    if (limbs != inlineLimbs) {
      std::free(limbs);
    }
  }
  Scratch(const Scratch&) = delete;
  auto operator=(const Scratch&) -> Scratch& = delete;
  [[nodiscard]] auto get() const noexcept -> Limb* { return limbs; }

private:
  Limb inlineLimbs[INLINE_LIMBS];
  Limb* limbs;
};

inline auto normalized(const Limb* a, int64_t n) noexcept -> int64_t {
  while (n > 0 && a[n - 1] == 0U) {
    --n;
  }
  return n;
}

inline void copy(Limb* r, const Limb* a, int64_t n) noexcept {
  if (n > 0 && r != a) {
    std::memmove(r, a, static_cast<size_t>(n) * 8U);
  }
}

inline void zero(Limb* r, int64_t n) noexcept {
  if (n > 0) {
    std::memset(r, 0, static_cast<size_t>(n) * 8U);
  }
}

// r = a + b over n limbs; returns the carry.
inline auto addN(Limb* r, const Limb* a, const Limb* b, int64_t n) noexcept -> Limb {
  unsigned long long carry = 0U;
  for (int64_t i = 0; i < n; ++i) {
    r[i] = __builtin_addcll(a[i], b[i], carry, &carry);
  }
  return carry;
}

// r = a - b over n limbs; returns the borrow.
inline auto subN(Limb* r, const Limb* a, const Limb* b, int64_t n) noexcept -> Limb {
  unsigned long long borrow = 0U;
  for (int64_t i = 0; i < n; ++i) {
    r[i] = __builtin_subcll(a[i], b[i], borrow, &borrow);
  }
  return borrow;
}

// r = a + v (a of n limbs); returns the carry.
inline auto add1(Limb* r, const Limb* a, int64_t n, Limb v) noexcept -> Limb {
  int64_t i = 0;
  for (; i < n && v != 0U; ++i) {
    const Limb s = a[i] + v;
    v = s < v ? 1U : 0U;
    r[i] = s;
  }
  copy(r + i, a + i, n - i);
  return v;
}

// r = a - v (a of n limbs); returns the borrow.
inline auto sub1(Limb* r, const Limb* a, int64_t n, Limb v) noexcept -> Limb {
  int64_t i = 0;
  for (; i < n && v != 0U; ++i) {
    const Limb x = a[i];
    r[i] = x - v;
    v = x < v ? 1U : 0U;
  }
  copy(r + i, a + i, n - i);
  return v;
}

// r = a + b with an >= bn; returns the carry.
inline auto add(Limb* r, const Limb* a, int64_t an, const Limb* b, int64_t bn) noexcept -> Limb {
  const Limb carry = addN(r, a, b, bn);
  return add1(r + bn, a + bn, an - bn, carry);
}

// r = a - b with an >= bn; returns the borrow.
inline auto sub(Limb* r, const Limb* a, int64_t an, const Limb* b, int64_t bn) noexcept -> Limb {
  const Limb borrow = subN(r, a, b, bn);
  return sub1(r + bn, a + bn, an - bn, borrow);
}

inline auto cmpN(const Limb* a, const Limb* b, int64_t n) noexcept -> int {
  for (int64_t i = n - 1; i >= 0; --i) {
    if (a[i] != b[i]) {
      return a[i] < b[i] ? -1 : 1;
    }
  }
  return 0;
}

inline auto cmp(const Limb* a, int64_t an, const Limb* b, int64_t bn) noexcept -> int {
  if (an != bn) {
    return an < bn ? -1 : 1;
  }
  return cmpN(a, b, an);
}

// r = a * m (n limbs); returns the carry limb.
inline auto mul1(Limb* r, const Limb* a, int64_t n, Limb m) noexcept -> Limb {
  Limb carry = 0U;
  for (int64_t i = 0; i < n; ++i) {
    const Wide p = static_cast<Wide>(a[i]) * m + carry;
    r[i] = static_cast<Limb>(p);
    carry = static_cast<Limb>(p >> 64U);
  }
  return carry;
}

// r += a * m (n limbs); returns the carry limb.
inline auto addMul1(Limb* r, const Limb* a, int64_t n, Limb m) noexcept -> Limb {
  Limb carry = 0U;
  int64_t i = 0;
  for (; i + 2 <= n; i += 2) {
    const Wide p0 = static_cast<Wide>(a[i]) * m + r[i] + carry;
    r[i] = static_cast<Limb>(p0);
    const Wide p1 = static_cast<Wide>(a[i + 1]) * m + r[i + 1] + static_cast<Limb>(p0 >> 64U);
    r[i + 1] = static_cast<Limb>(p1);
    carry = static_cast<Limb>(p1 >> 64U);
  }
  if (i < n) {
    const Wide p = static_cast<Wide>(a[i]) * m + r[i] + carry;
    r[i] = static_cast<Limb>(p);
    carry = static_cast<Limb>(p >> 64U);
  }
  return carry;
}

// r -= a * m (n limbs); returns the borrow limb.
inline auto subMul1(Limb* r, const Limb* a, int64_t n, Limb m) noexcept -> Limb {
  Limb carry = 0U;
  for (int64_t i = 0; i < n; ++i) {
    const Wide p = static_cast<Wide>(a[i]) * m + carry;
    const Limb lo = static_cast<Limb>(p);
    carry = static_cast<Limb>(p >> 64U);
    const Limb x = r[i];
    r[i] = x - lo;
    carry += x < lo ? 1U : 0U;
  }
  return carry;
}

// r = a << cnt (0 < cnt < 64, n limbs); returns the bits shifted out. r may be a, or above it.
inline auto lshift(Limb* r, const Limb* a, int64_t n, unsigned cnt) noexcept -> Limb {
  const unsigned back = 64U - cnt;
  const Limb out = a[n - 1] >> back;
  for (int64_t i = n - 1; i > 0; --i) {
    r[i] = (a[i] << cnt) | (a[i - 1] >> back);
  }
  r[0] = a[0] << cnt;
  return out;
}

// r = a >> cnt (0 < cnt < 64, n limbs). r may be a, or below it.
inline void rshift(Limb* r, const Limb* a, int64_t n, unsigned cnt) noexcept {
  const unsigned back = 64U - cnt;
  for (int64_t i = 0; i + 1 < n; ++i) {
    r[i] = (a[i] >> cnt) | (a[i + 1] << back);
  }
  r[n - 1] = a[n - 1] >> cnt;
}

// --- Multiplication ---

// r = a * b, an >= bn >= 1; r has an + bn limbs and overlaps neither.
inline void mulBasecase(Limb* r, const Limb* a, int64_t an, const Limb* b, int64_t bn) noexcept {
  r[an] = mul1(r, a, an, b[0]);
  for (int64_t j = 1; j < bn; ++j) {
    r[an + j] = addMul1(r + j, a, an, b[j]);
  }
}

// r = a * a (n limbs; r has 2n): each cross product once, doubled, plus the squares.
inline void sqrBasecase(Limb* r, const Limb* a, int64_t n) noexcept {
  if (n == 1) {
    const Wide p = static_cast<Wide>(a[0]) * a[0];
    r[0] = static_cast<Limb>(p);
    r[1] = static_cast<Limb>(p >> 64U);
    return;
  }
  r[0] = 0U;
  r[n] = mul1(r + 1, a + 1, n - 1, a[0]);
  for (int64_t i = 1; i + 1 < n; ++i) {
    r[n + i] = addMul1(r + 2 * i + 1, a + i + 1, n - 1 - i, a[i]);
  }
  r[2 * n - 1] = 0U;
  lshift(r, r, 2 * n, 1U);
  unsigned long long carry = 0U;
  for (int64_t i = 0; i < n; ++i) {
    const Wide p = static_cast<Wide>(a[i]) * a[i];
    r[2 * i] = __builtin_addcll(r[2 * i], static_cast<Limb>(p), carry, &carry);
    r[2 * i + 1] = __builtin_addcll(r[2 * i + 1], static_cast<Limb>(p >> 64U), carry, &carry);
  }
}

// d = |x - y| where x has xn limbs and y has yn (xn - 1 <= yn <= xn); d has xn limbs. Returns
// whether x < y.
inline auto absDiff(Limb* d, const Limb* x, int64_t xn, const Limb* y, int64_t yn) noexcept
    -> bool {
  if (xn > yn && x[xn - 1] != 0U) {
    sub(d, x, xn, y, yn);
    return false;
  }
  if (cmpN(x, y, yn) >= 0) {
    subN(d, x, y, yn);
    zero(d + yn, xn - yn);
    return false;
  }
  subN(d, y, x, yn);
  zero(d + yn, xn - yn);
  return true;
}

// Scratch limbs the Karatsuba functions need for n-limb operands.
inline auto karatsubaScratch(int64_t n) noexcept -> int64_t { return 6 * n + 256; }

void mulN(Limb* r, const Limb* a, const Limb* b, int64_t n, Limb* scratch) noexcept;
void sqrN(Limb* r, const Limb* a, int64_t n, Limb* scratch) noexcept;

// The middle step of Karatsuba: r holds z0 = a0*b0 (2lo limbs) and z2 = a1*b1 (2hi limbs) side by
// side; adds z0 + z2 -+ z1 at r + lo (z1 = |a0-a1| * |b0-b1|, subtracted when `subtract`).
inline void karatsubaCombine(Limb* r, int64_t n, int64_t lo, const Limb* z1, bool subtract,
                             Limb* t) noexcept {
  const int64_t hi = n - lo;
  t[2 * lo] = add(t, r, 2 * lo, r + 2 * lo, 2 * hi);
  if (subtract) {
    t[2 * lo] -= subN(t, t, z1, 2 * lo);
  } else {
    t[2 * lo] += addN(t, t, z1, 2 * lo);
  }
  add(r + lo, r + lo, 2 * n - lo, t, 2 * lo + 1);
}

// r = a * b, both of n limbs; r has 2n limbs.
void mulN(Limb* r, const Limb* a, const Limb* b, int64_t n, Limb* scratch) noexcept {
  if (n < MUL_KARATSUBA_THRESHOLD) {
    mulBasecase(r, a, n, b, n);
    return;
  }
  const int64_t hi = n / 2;
  const int64_t lo = n - hi;
  Limb* da = scratch;
  Limb* db = scratch + lo;
  Limb* z1 = scratch + 2 * lo;
  Limb* next = scratch + 4 * lo;
  const bool aSwapped = absDiff(da, a, lo, a + lo, hi);
  const bool bSwapped = absDiff(db, b, lo, b + lo, hi);
  mulN(z1, da, db, lo, next);
  mulN(r, a, b, lo, next);
  mulN(r + 2 * lo, a + lo, b + lo, hi, next);
  // (a0 - a1)(b0 - b1) = z0 + z2 - middle, so middle = z0 + z2 - (a0 - a1)(b0 - b1).
  karatsubaCombine(r, n, lo, z1, aSwapped == bSwapped, next);
}

// r = a * a (n limbs); r has 2n limbs.
void sqrN(Limb* r, const Limb* a, int64_t n, Limb* scratch) noexcept {
  if (n < SQR_KARATSUBA_THRESHOLD) {
    sqrBasecase(r, a, n);
    return;
  }
  const int64_t hi = n / 2;
  const int64_t lo = n - hi;
  Limb* da = scratch;
  Limb* z1 = scratch + 2 * lo;
  Limb* next = scratch + 4 * lo;
  absDiff(da, a, lo, a + lo, hi);
  sqrN(z1, da, lo, next);
  sqrN(r, a, lo, next);
  sqrN(r + 2 * lo, a + lo, hi, next);
  karatsubaCombine(r, n, lo, z1, true, next);
}

// r = a * b for any an, bn >= 1; r has an + bn limbs and overlaps neither.
void mul(Limb* r, const Limb* a, int64_t an, const Limb* b, int64_t bn) noexcept {
  if (an < bn) {
    const Limb* t = a;
    a = b;
    b = t;
    const int64_t tn = an;
    an = bn;
    bn = tn;
  }
  if (a == b && an == bn) {
    if (an < SQR_KARATSUBA_THRESHOLD) {
      sqrBasecase(r, a, an);
      return;
    }
    Scratch scratch(karatsubaScratch(an));
    sqrN(r, a, an, scratch.get());
    return;
  }
  if (bn < MUL_KARATSUBA_THRESHOLD) {
    mulBasecase(r, a, an, b, bn);
    return;
  }
  Scratch scratch(karatsubaScratch(bn) + 2 * bn);
  Limb* part = scratch.get();
  Limb* rest = part + 2 * bn;
  mulN(r, a, b, bn, rest);
  int64_t pos = bn;
  // Each further block of bn limbs of a: its product overlaps the previous one's top bn limbs.
  for (; pos + bn <= an; pos += bn) {
    mulN(part, a + pos, b, bn, rest);
    copy(r + pos + bn, part + bn, bn);
    const Limb carry = addN(r + pos, r + pos, part, bn);
    add1(r + pos + bn, r + pos + bn, bn, carry);
  }
  if (pos < an) {
    const int64_t left = an - pos;
    mul(part, b, bn, a + pos, left);
    copy(r + pos + bn, part + bn, left);
    const Limb carry = addN(r + pos, r + pos, part, bn);
    add1(r + pos + bn, r + pos + bn, left, carry);
  }
}

// --- Division ---

// The reciprocal floor((B^2 - 1) / d) - B of a normalized limb (top bit set).
inline auto invertLimb(Limb d) noexcept -> Limb {
  const Wide n = (static_cast<Wide>(~d) << 64U) | ~static_cast<Limb>(0U);
  return static_cast<Limb>(n / d);
}

// invertLimb's last result on this thread: programs tend to divide by the same number again
// (a modulus), and the reciprocal costs a 128-bit division.
thread_local Limb lastInverted = 0U;
thread_local Limb lastInverse = 0U;

inline auto cachedInverse(Limb d) noexcept -> Limb {
  if (d != lastInverted) {
    lastInverse = invertLimb(d);
    lastInverted = d;
  }
  return lastInverse;
}

// (nh:nl) / d with nh < d, d normalized and dinv its reciprocal (Moller-Granlund).
inline auto divPreinv(Limb& rem, Limb nh, Limb nl, Limb d, Limb dinv) noexcept -> Limb {
  Wide p = static_cast<Wide>(nh) * dinv;
  p += (static_cast<Wide>(nh + 1U) << 64U) | nl;
  Limb qh = static_cast<Limb>(p >> 64U);
  const Limb ql = static_cast<Limb>(p);
  Limb r = nl - qh * d;
  if (r > ql) {
    --qh;
    r += d;
  }
  if (r >= d) {
    ++qh;
    r -= d;
  }
  rem = r;
  return qh;
}

// q = a / d (n limbs; q may be a); returns the remainder.
inline auto divRem1(Limb* q, const Limb* a, int64_t n, Limb d) noexcept -> Limb {
  const auto shift = static_cast<unsigned>(__builtin_clzll(d));
  const Limb dn = d << shift;
  const Limb dinv = invertLimb(dn);
  Limb r = 0U;
  if (shift == 0U) {
    for (int64_t i = n - 1; i >= 0; --i) {
      q[i] = divPreinv(r, r, a[i], dn, dinv);
    }
    return r;
  }
  const unsigned back = 64U - shift;
  r = a[n - 1] >> back;
  for (int64_t i = n - 1; i >= 0; --i) {
    const Limb nl = (a[i] << shift) | (i > 0 ? a[i - 1] >> back : 0U);
    q[i] = divPreinv(r, r, nl, dn, dinv);
  }
  return r >> shift;
}

// Schoolbook division of np (nn limbs) by dp (dn >= 2 limbs, top bit set; dinv the reciprocal of
// its top limb): the quotient's nn - dn low limbs go to qp and the remainder is left in
// np[0, dn). Returns the quotient's top limb (0 or 1).
auto divSchoolbook(Limb* qp, Limb* np, int64_t nn, const Limb* dp, int64_t dn, Limb dinv) noexcept
    -> Limb {
  Limb* top = np + nn - dn;
  Limb qh = 0U;
  if (cmpN(top, dp, dn) >= 0) {
    subN(top, top, dp, dn);
    qh = 1U;
  }
  const Limb d1 = dp[dn - 1];
  const Limb d0 = dp[dn - 2];
  for (int64_t i = nn - dn - 1; i >= 0; --i) {
    const Limb n2 = np[i + dn];
    const Limb n1 = np[i + dn - 1];
    const Limb n0 = np[i + dn - 2];
    Limb qhat = 0U;
    Limb rhat = 0U;
    bool rhatOverflow = false;
    if (n2 == d1) {
      qhat = ~static_cast<Limb>(0U);
      rhat = n1 + d1;
      rhatOverflow = rhat < n1;
    } else {
      qhat = divPreinv(rhat, n2, n1, d1, dinv);
    }
    while (!rhatOverflow &&
           static_cast<Wide>(qhat) * d0 > ((static_cast<Wide>(rhat) << 64U) | n0)) {
      --qhat;
      rhat += d1;
      rhatOverflow = rhat < d1;
    }
    const Limb borrow = subMul1(np + i, dp, dn, qhat);
    if (n2 < borrow) {
      --qhat;
      np[i + dn] = n2 - borrow + addN(np + i, np + i, dp, dn);
    } else {
      np[i + dn] = n2 - borrow;
    }
    qp[i] = qhat;
  }
  return qh;
}

// Divide and conquer: np (2n limbs) by dp (n limbs, normalized): quotient's n low limbs to qp,
// remainder in np[0, n); returns the quotient's top limb. GMP's mpn_dcpi1_div_qr_n.
auto divRecursive(Limb* qp, Limb* np, const Limb* dp, int64_t n, Limb dinv, Limb* tp) noexcept
    -> Limb {
  if (n < DIV_DC_THRESHOLD) {
    return divSchoolbook(qp, np, 2 * n, dp, n, dinv);
  }
  const int64_t lo = n / 2;
  const int64_t hi = n - lo;
  Limb qh = divRecursive(qp + lo, np + 2 * lo, dp + lo, hi, dinv, tp);
  mul(tp, qp + lo, hi, dp, lo);
  Limb cy = subN(np + lo, np + lo, tp, n);
  if (qh != 0U) {
    cy += subN(np + n, np + n, dp, lo);
  }
  while (cy != 0U) {
    qh -= sub1(qp + lo, qp + lo, hi, 1U);
    cy -= addN(np + lo, np + lo, dp, n);
  }
  const Limb ql = divRecursive(qp, np + hi, dp + hi, lo, dinv, tp);
  mul(tp, dp, hi, qp, lo);
  cy = subN(np, np, tp, n);
  if (ql != 0U) {
    cy += subN(np + lo, np + lo, dp, hi);
  }
  while (cy != 0U) {
    sub1(qp, qp, lo, 1U);
    cy -= addN(np, np, dp, n);
  }
  return qh;
}

// One block of k <= dn quotient limbs: wp (dn + k limbs) by dp (dn limbs, normalized). The
// quotient goes to qp, the remainder to wp[0, dn); returns the quotient's top limb.
auto divBlock(Limb* qp, Limb* wp, int64_t k, const Limb* dp, int64_t dn, Limb dinv, Limb* tp) noexcept
    -> Limb {
  if (k == dn) {
    return divRecursive(qp, wp, dp, dn, dinv, tp);
  }
  // Divide the top 2k limbs by the divisor's top k limbs, then account for its dn - k low ones.
  const int64_t rest = dn - k;
  Limb qh = k < DIV_DC_THRESHOLD ? divSchoolbook(qp, wp + rest, 2 * k, dp + rest, k, dinv)
                                 : divRecursive(qp, wp + rest, dp + rest, k, dinv, tp);
  mul(tp, qp, k, dp, rest);
  Limb cy = subN(wp, wp, tp, dn);
  if (qh != 0U) {
    cy += subN(wp + k, wp + k, dp, rest);
  }
  while (cy != 0U) {
    qh -= sub1(qp, qp, k, 1U);
    cy -= addN(wp, wp, dp, dn);
  }
  return qh;
}

// q = a / b and r = a % b, an >= bn >= 1. q has an - bn + 1 limbs, r has bn; either may be null.
// Returns the quotient's normalized length.
auto divMod(Limb* q, Limb* r, const Limb* a, int64_t an, const Limb* b, int64_t bn) noexcept
    -> int64_t {
  const int64_t qn = an - bn + 1;
  Scratch quotientScratch(q == nullptr ? qn : 0);
  if (q == nullptr) {
    q = quotientScratch.get();
  }
  if (bn == 1) {
    const Limb rem = divRem1(q, a, an, b[0]);
    if (r != nullptr) {
      r[0] = rem;
    }
    return normalized(q, qn);
  }
  // Normalize: shift both so the divisor's top bit is set; the numerator gains a limb.
  const auto shift = static_cast<unsigned>(__builtin_clzll(b[bn - 1]));
  const int64_t nn = an + 1;
  Scratch work(nn + bn);
  Limb* np = work.get();
  Limb* dp = np + nn;
  if (shift == 0U) {
    copy(np, a, an);
    np[an] = 0U;
    copy(dp, b, bn);
  } else {
    np[an] = lshift(np, a, an, shift);
    lshift(dp, b, bn, shift);
  }
  const Limb dinv = cachedInverse(dp[bn - 1]);
  if (bn < DIV_DC_THRESHOLD || qn < DIV_DC_THRESHOLD) {
    divSchoolbook(q, np, nn, dp, bn, dinv);
  } else {
    Scratch tp(karatsubaScratch(bn) + 4 * bn);
    int64_t k = qn % bn;
    if (k == 0) {
      k = bn;
    }
    int64_t pos = nn - bn - k;
    divBlock(q + pos, np + pos, k, dp, bn, dinv, tp.get());
    while (pos > 0) {
      pos -= bn;
      divBlock(q + pos, np + pos, bn, dp, bn, dinv, tp.get());
    }
  }
  if (r != nullptr) {
    if (shift == 0U) {
      copy(r, np, bn);
    } else {
      rshift(r, np, bn, shift);
    }
  }
  return normalized(q, qn);
}

// --- Text ---

// The powers 10^(19 * 2^k) up to the one that has about `limbs / 2` limbs.
class PowerTable {
public:
  static constexpr int MAX_LEVELS = 40;

  explicit PowerTable(int64_t limbs) noexcept {
    pw[0] = static_cast<Limb*>(std::malloc(8U));
    pw[0][0] = TEN19;
    len[0] = 1;
    digits[0] = TEN19_DIGITS;
    levels = 1;
    while (levels < MAX_LEVELS && len[levels - 1] * 2 <= limbs) {
      const int64_t n = len[levels - 1];
      Limb* sq = static_cast<Limb*>(std::malloc(static_cast<size_t>(2 * n) * 8U));
      mul(sq, pw[levels - 1], n, pw[levels - 1], n);
      pw[levels] = sq;
      len[levels] = normalized(sq, 2 * n);
      digits[levels] = digits[levels - 1] * 2;
      ++levels;
    }
  }
  ~PowerTable() {
    for (int i = 0; i < levels; ++i) {
      std::free(pw[i]);
    }
  }
  PowerTable(const PowerTable&) = delete;
  auto operator=(const PowerTable&) -> PowerTable& = delete;

  Limb* pw[MAX_LEVELS] = {};
  int64_t len[MAX_LEVELS] = {};
  int64_t digits[MAX_LEVELS] = {};
  int levels = 0;
};

// Writes `count` decimal digits of v (< 10^19), zero-padded, ending just before `end`.
inline void writeDigits(char* end, Limb v, int64_t count) noexcept {
  for (int64_t i = 0; i < count; ++i) {
    *--end = static_cast<char>('0' + v % 10U);
    v /= 10U;
  }
}

// Writes exactly `width` digits of a (an limbs, a < 10^width), zero-padded on the left. a is
// destroyed.
void toDecimal(char* out, int64_t width, Limb* a, int64_t an, const PowerTable& table) noexcept {
  an = normalized(a, an);
  if (an < TEXT_DC_THRESHOLD) {
    char* end = out + width;
    while (an > 0 && end > out) {
      const Limb rem = divRem1(a, a, an, TEN19);
      an = normalized(a, an);
      const int64_t count = end - out < TEN19_DIGITS ? end - out : TEN19_DIGITS;
      writeDigits(end, rem, count);
      end -= count;
    }
    std::memset(out, '0', static_cast<size_t>(end - out));
    return;
  }
  // The largest power with about half of a's limbs, and fewer digits than width.
  int level = table.levels - 1;
  while (level > 0 && (table.len[level] * 2 > an + 1 || table.digits[level] >= width)) {
    --level;
  }
  const int64_t lowDigits = table.digits[level];
  const Limb* p = table.pw[level];
  const int64_t pn = table.len[level];
  if (cmp(a, an, p, pn) < 0) {
    std::memset(out, '0', static_cast<size_t>(width - lowDigits));
    toDecimal(out + width - lowDigits, lowDigits, a, an, table);
    return;
  }
  const int64_t qn = an - pn + 1;
  Scratch buffers(qn + pn);
  Limb* q = buffers.get();
  Limb* r = q + qn;
  divMod(q, r, a, an, p, pn);
  toDecimal(out, width - lowDigits, q, qn, table);
  toDecimal(out + width - lowDigits, lowDigits, r, pn, table);
}

inline auto parseDigits(const char* s, int64_t n) noexcept -> Limb {
  Limb v = 0U;
  for (int64_t i = 0; i < n; ++i) {
    v = v * 10U + static_cast<Limb>(s[i] - '0');
  }
  return v;
}

// The value of n decimal digits into r (n / 19 + 3 limbs); returns its length.
auto fromDecimal(Limb* r, const char* s, int64_t n, const PowerTable& table) noexcept -> int64_t {
  if (n <= TEXT_DC_THRESHOLD * TEN19_DIGITS) {
    int64_t rn = 0;
    int64_t first = n % TEN19_DIGITS;
    if (first == 0) {
      first = TEN19_DIGITS;
    }
    for (int64_t at = 0; at < n;) {
      const int64_t count = at == 0 ? first : TEN19_DIGITS;
      const Limb chunk = parseDigits(s + at, count);
      if (rn == 0) {
        if (chunk != 0U) {
          r[rn++] = chunk;
        }
      } else {
        Limb scale = 1U;
        for (int64_t i = 0; i < count; ++i) {
          scale *= 10U;
        }
        Limb carry = mul1(r, r, rn, scale);
        carry += add1(r, r, rn, chunk);
        if (carry != 0U) {
          r[rn++] = carry;
        }
      }
      at += count;
    }
    return normalized(r, rn);
  }
  int level = table.levels - 1;
  while (level > 0 && table.digits[level] >= n) {
    --level;
  }
  const int64_t lowDigits = table.digits[level];
  const int64_t highDigits = n - lowDigits;
  const int64_t highCap = highDigits / TEN19_DIGITS + 3;
  const int64_t lowCap = lowDigits / TEN19_DIGITS + 3;
  Scratch buffers(highCap + lowCap);
  Limb* high = buffers.get();
  Limb* low = high + highCap;
  const int64_t hn = fromDecimal(high, s, highDigits, table);
  const int64_t ln = fromDecimal(low, s + highDigits, lowDigits, table);
  int64_t rn = 0;
  if (hn > 0) {
    mul(r, high, hn, table.pw[level], table.len[level]);
    rn = hn + table.len[level];
  }
  if (ln > 0) {
    if (rn == 0) {
      copy(r, low, ln);
      rn = ln;
    } else {
      // low < 10^lowDigits, so it has fewer limbs than the product and the sum no carry out.
      add(r, r, rn, low, ln);
    }
  }
  return normalized(r, rn);
}

inline auto digitValue(char c) noexcept -> Limb {
  if (c >= '0' && c <= '9') {
    return static_cast<Limb>(c - '0');
  }
  if (c >= 'a' && c <= 'z') {
    return static_cast<Limb>(c - 'a' + 10);
  }
  return static_cast<Limb>(c - 'A' + 10);
}

} // namespace lesma_rt_bigint

using namespace lesma_rt_bigint;

extern "C" {

auto __lesma_rt_bn_alloc(int64_t limbs) noexcept -> uint64_t* { return allocLimbs(limbs); }

void __lesma_rt_bn_free(uint64_t* block) noexcept { freeLimbs(block); }

auto __lesma_rt_bn_cmp(const uint64_t* a, int64_t an, const uint64_t* b, int64_t bn) noexcept
    -> int64_t {
  return cmp(a, an, b, bn);
}

auto __lesma_rt_bn_add(uint64_t* r, const uint64_t* a, int64_t an, const uint64_t* b,
                       int64_t bn) noexcept -> int64_t {
  if (an < bn) {
    const uint64_t* t = a;
    a = b;
    b = t;
    const int64_t tn = an;
    an = bn;
    bn = tn;
  }
  const Limb carry = add(r, a, an, b, bn);
  r[an] = carry;
  return an + (carry != 0U ? 1 : 0);
}

auto __lesma_rt_bn_sub(uint64_t* r, const uint64_t* a, int64_t an, const uint64_t* b,
                       int64_t bn) noexcept -> int64_t {
  sub(r, a, an, b, bn);
  return normalized(r, an);
}

auto __lesma_rt_bn_add_1(uint64_t* r, const uint64_t* a, int64_t an, uint64_t v) noexcept
    -> int64_t {
  if (an == 0) {
    r[0] = v;
    return v != 0U ? 1 : 0;
  }
  const Limb carry = add1(r, a, an, v);
  r[an] = carry;
  return an + (carry != 0U ? 1 : 0);
}

auto __lesma_rt_bn_sub_1(uint64_t* r, const uint64_t* a, int64_t an, uint64_t v) noexcept
    -> int64_t {
  sub1(r, a, an, v);
  return normalized(r, an);
}

auto __lesma_rt_bn_mul(uint64_t* r, const uint64_t* a, int64_t an, const uint64_t* b,
                       int64_t bn) noexcept -> int64_t {
  if (an == 0 || bn == 0) {
    return 0;
  }
  mul(r, a, an, b, bn);
  return normalized(r, an + bn);
}

auto __lesma_rt_bn_mul_1(uint64_t* r, const uint64_t* a, int64_t an, uint64_t m,
                         uint64_t addend) noexcept -> int64_t {
  Limb carry = mul1(r, a, an, m);
  carry += add1(r, r, an, addend);
  r[an] = carry;
  return normalized(r, an + 1);
}

auto __lesma_rt_bn_divmod(uint64_t* q, uint64_t* r, const uint64_t* a, int64_t an,
                          const uint64_t* b, int64_t bn) noexcept -> int64_t {
  return divMod(q, r, a, an, b, bn);
}

auto __lesma_rt_bn_divrem_1(uint64_t* q, const uint64_t* a, int64_t an, uint64_t d) noexcept
    -> uint64_t {
  return divRem1(q, a, an, d);
}

auto __lesma_rt_bn_shl(uint64_t* r, const uint64_t* a, int64_t an, int64_t bits) noexcept
    -> int64_t {
  if (an == 0) {
    return 0;
  }
  const int64_t limbs = bits / 64;
  const auto cnt = static_cast<unsigned>(bits % 64);
  if (cnt == 0U) {
    std::memmove(r + limbs, a, static_cast<size_t>(an) * 8U);
    zero(r, limbs);
    return an + limbs;
  }
  r[an + limbs] = lshift(r + limbs, a, an, cnt);
  zero(r, limbs);
  return normalized(r, an + limbs + 1);
}

auto __lesma_rt_bn_shr(uint64_t* r, const uint64_t* a, int64_t an, int64_t bits) noexcept
    -> int64_t {
  const int64_t limbs = bits / 64;
  if (limbs >= an) {
    return 0;
  }
  const auto cnt = static_cast<unsigned>(bits % 64);
  const int64_t rn = an - limbs;
  if (cnt == 0U) {
    std::memmove(r, a + limbs, static_cast<size_t>(rn) * 8U);
  } else {
    rshift(r, a + limbs, rn, cnt);
  }
  return normalized(r, rn);
}

// The digits of a in base 10 or a power of two up to 32 (lowercase), no sign, into out (sized by
// the caller: 20 per limb for base 10, 64 / log2(base) per limb else); returns the count.
auto __lesma_rt_bn_to_text(char* out, const uint64_t* a, int64_t an, int64_t base) noexcept
    -> int64_t {
  if (an == 0) {
    out[0] = '0';
    return 1;
  }
  if (base == 10) {
    const int64_t width = an * 20;
    Scratch copyOfA(an);
    copy(copyOfA.get(), a, an);
    PowerTable table(an);
    toDecimal(out, width, copyOfA.get(), an, table);
    int64_t skip = 0;
    while (skip + 1 < width && out[skip] == '0') {
      ++skip;
    }
    std::memmove(out, out + skip, static_cast<size_t>(width - skip));
    return width - skip;
  }
  const auto bitsPerDigit = static_cast<unsigned>(__builtin_ctzll(static_cast<uint64_t>(base)));
  const int64_t totalBits = an * 64 - __builtin_clzll(a[an - 1]);
  const int64_t count = (totalBits + bitsPerDigit - 1) / bitsPerDigit;
  const Limb mask = (static_cast<Limb>(1U) << bitsPerDigit) - 1U;
  for (int64_t i = 0; i < count; ++i) {
    const int64_t bit = i * bitsPerDigit;
    const int64_t limb = bit / 64;
    const auto offset = static_cast<unsigned>(bit % 64);
    Limb v = a[limb] >> offset;
    if (offset + bitsPerDigit > 64U && limb + 1 < an) {
      v |= a[limb + 1] << (64U - offset);
    }
    v &= mask;
    out[count - 1 - i] = "0123456789abcdefghijklmnopqrstuv"[v];
  }
  return count;
}

// The value of n digits (already checked) in base 10 or a power of two up to 32 into r (n / 19 + 3
// limbs for base 10, n * log2(base) / 64 + 1 else); returns its length.
auto __lesma_rt_bn_from_text(uint64_t* r, const char* s, int64_t n, int64_t base) noexcept
    -> int64_t {
  if (base == 10) {
    PowerTable table(n / TEN19_DIGITS + 1);
    return fromDecimal(r, s, n, table);
  }
  const auto bitsPerDigit = static_cast<unsigned>(__builtin_ctzll(static_cast<uint64_t>(base)));
  const int64_t limbs = (n * bitsPerDigit + 63) / 64;
  zero(r, limbs);
  for (int64_t i = 0; i < n; ++i) {
    const Limb v = digitValue(s[n - 1 - i]);
    const int64_t bit = i * bitsPerDigit;
    const int64_t limb = bit / 64;
    const auto offset = static_cast<unsigned>(bit % 64);
    r[limb] |= v << offset;
    if (offset + bitsPerDigit > 64U) {
      r[limb + 1] |= v >> (64U - offset);
    }
  }
  return normalized(r, limbs);
}

} // extern "C"
