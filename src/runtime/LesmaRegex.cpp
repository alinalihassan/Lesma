// The `regex` module's matcher on native targets.
//
// src/stdlib/regex.les compiles a pattern into a flat program (four ints per instruction) and,
// on WebAssembly, runs it with a backtracking VM written in Lesma. Everywhere else the same
// program is handed to this file, which runs the same VM (same instruction semantics, same
// memo of failed (branch, position) pairs, same order of start positions), so both targets
// give the same matches; what this file adds is speed:
//
// - the VM loop in C++, on arrays without bounds checks;
// - finding start positions with SIMD: the literal prefix (as before), the set of bytes a
//   match can start with (a nibble-table lookup over 16 bytes at a time), or, when every
//   match must contain one of a few literals at a fixed distance from its start ("needles":
//   `[cgt]gggtaaa|tttaccc[acg]` needs `gggtaaa` one byte after its start or `tttaccc` at it),
//   a scan comparing up to four bytes of each literal per position;
// - `replace` with a template in one call, writing the result into one buffer.
//
// Skipping a start position the Lesma VM would try is only safe when the memo holds nothing
// but genuine failures, which holds unless a loop's body can match the empty string (there,
// re-entering a loop at the same position is treated as a failure). Needles are therefore
// used only for programs without such empty cycles; the other strategies try exactly the
// positions regex.les tries.

#include <cstdint>
#include <cstdlib>
#include <cstring>

#include "LesmaRuntime.h"
#include <hwy/highway.h>

namespace hn = hwy::HWY_NAMESPACE;

class LesmaRegex {
public:
  static auto create(const int64_t* code, int64_t codeLen, const int64_t* classData,
                     int64_t classLen, const int64_t* ranges, int64_t rangesLen,
                     int64_t capSlots) noexcept -> LesmaRegex*;
  auto destroy() noexcept -> void;
  auto search(const uint8_t* text, int64_t n, int64_t startAt, int64_t mode, int64_t* caps) noexcept
      -> bool;
  auto replace(const uint8_t* text, int64_t n, const uint8_t* tmpl, const int64_t* parts,
               int64_t partCount, int64_t limit, int64_t* caps, void* destroyFn) noexcept -> void*;

private:
  // Opcodes of the program (see the comment at the top of regex.les).
  enum : int32_t {
    OP_MATCH = 0,
    OP_CHAR = 1,
    OP_CHARI = 2,
    OP_ANY = 3,
    OP_ANYNL = 4,
    OP_CLASS = 5,
    OP_SPLIT = 6,
    OP_JMP = 7,
    OP_SAVE = 8,
    OP_ASSERT = 9,
    // Not in regex.les: a greedy loop over one character that can never give a character back
    // (makeLoopsPossessive). x = the loop body's instruction, y = where to continue.
    OP_SPAN = 10
  };
  // How search finds the positions to run the program from.
  enum : int32_t {
    START_ANCHORED = 0,
    START_PREFIX = 1,
    START_FIRST_SET = 2,
    START_EVERY_CHARACTER = 3,
    START_NEEDLES = 4
  };
  static constexpr int64_t MAX_NEEDLE_BYTES = 16;
  static constexpr int64_t MAX_NEEDLES = 8;
  static constexpr int64_t MAX_PATHS = 16;
  static constexpr int64_t MAX_PATH_STEPS = 512;
  static constexpr int64_t MAX_PROBES = MAX_NEEDLES * 4;

  struct Inst {
    int32_t op;
    int32_t x;
    int32_t y;
    int32_t z;
  };
  struct CharClass {
    uint64_t bits[2];
    int32_t negated;
    int32_t rangeStart;
    int32_t rangeCount;
    int32_t pad;
  };
  // A literal every match taking some route through the program has `offset` bytes after its
  // start; `probes` are the indices compared by the SIMD scan.
  struct Needle {
    int64_t offset;
    int64_t length;
    int64_t probeCount;
    int64_t probes[4];
    uint8_t bytes[MAX_NEEDLE_BYTES];
  };
  // One route through the program while looking for needles.
  struct Path {
    int64_t pc;
    int64_t offset;
    int64_t steps;
    int64_t runStart;
    int64_t runLength;
    int64_t bestOffset;
    int64_t bestLength;
    uint8_t run[MAX_NEEDLE_BYTES];
    uint8_t best[MAX_NEEDLE_BYTES];
  };

  Inst* code;
  int64_t count;
  CharClass* classes;
  int32_t* ranges;
  int64_t capSlots;
  int64_t splitCount;
  int32_t strategy;
  bool anchoredStart;
  bool useFirstSet;
  // No loop body can match the empty string: the memo then holds only genuine failures.
  bool exactMemo;
  bool firstSet[256];
  uint8_t* prefix;
  int64_t prefixLength;
  // Nibble tables of firstSet for the SIMD scan (see findInFirstSet).
  uint8_t lowNibbleLow[16];
  uint8_t lowNibbleHigh[16];
  Needle needles[MAX_NEEDLES];
  int64_t needleCount;
  int64_t needleReach;
  // The needles' probes, flattened for the scan: needle k's are [probeEnd[k - 1], probeEnd[k]).
  int64_t probeOffset[MAX_PROBES];
  uint8_t probeByte[MAX_PROBES];
  int64_t probeEnd[MAX_NEEDLES];
  // The last 32 positions findNeedle compared, from scanBlock in scanText: the candidates after
  // scanNext - 1 it has not handed out yet. A search that continues the previous one (findAll,
  // replace, split) usually resumes in the same block. Any other search drops it.
  const uint8_t* scanText;
  int64_t scanLength;
  int64_t scanBlock;
  int64_t scanNext;
  uint32_t scanBits;
  // Backtracking stack: (pc, pos) pairs; pc < 0 restores capture slot -1 - pc to pos.
  int64_t* stack;
  int64_t stackCapacity;
  // Memo of the (branch, position) pairs already tried: memoStride bytes per position from
  // memoBase; bytes [dirtyLo, dirtyHi] may be non-zero.
  uint8_t* memo;
  int64_t memoCapacity;
  int64_t memoStride;
  int64_t memoBase;
  int64_t dirtyLo;
  int64_t dirtyHi;

  auto analyze() noexcept -> void;
  auto findFirstSet() noexcept -> void;
  auto startsAnchored() noexcept -> bool;
  auto hasEmptyCycle() noexcept -> bool;
  auto makeLoopsPossessive() noexcept -> void;
  auto possessive(int64_t body, int64_t next) const noexcept -> bool;
  auto addStepBytes(const Inst& inst, bool* bytes) const noexcept -> void;
  auto spanEnd(const uint8_t* text, int64_t n, int64_t pos, const Inst& body) const noexcept
      -> int64_t;
  auto chooseNeedles() noexcept -> bool;
  auto findNeedles(bool expandClasses, Needle* out, int64_t& outCount) const noexcept -> bool;
  static auto finishPath(Path& path, Needle* out, int64_t& outCount) noexcept -> bool;
  static auto shortestNeedle(const Needle* list, int64_t listCount) noexcept -> int64_t;
  static auto chooseProbes(Needle& needle) noexcept -> void;
  auto classMayStart(int64_t cls, int64_t b) const noexcept -> bool;
  auto classAsciiMembers(int64_t cls, uint8_t* out, int64_t max) const noexcept -> int64_t;
  auto isAsciiOnlyClass(int64_t cls) const noexcept -> bool;

  auto run(const uint8_t* text, int64_t n, int64_t start, bool toEnd, int64_t* caps) noexcept
      -> bool;
  auto push(int64_t& sp, int64_t pc, int64_t pos) noexcept -> void;
  auto memoReset(int64_t base) noexcept -> void;
  auto memoRebase(int64_t base) noexcept -> void;
  auto memoGrow(int64_t positions) noexcept -> void;
  auto classStep(const uint8_t* text, int64_t n, int64_t pos, int64_t cls) const noexcept
      -> int64_t;
  auto eligible(const uint8_t* text, int64_t n, int64_t pos, int64_t startAt) const noexcept
      -> bool;
  auto findNeedle(const uint8_t* text, int64_t n, int64_t from) noexcept -> int64_t;
  auto needleAt(const uint8_t* text, int64_t n, int64_t pos) const noexcept -> bool;
  auto findInFirstSet(const uint8_t* text, int64_t n, int64_t from) const noexcept -> int64_t;

  static auto assertAt(const uint8_t* text, int64_t n, int64_t pos, int32_t kind) noexcept -> bool;
  static auto nextChar(const uint8_t* text, int64_t n, int64_t pos) noexcept -> int64_t;
  static auto isWord(uint8_t b) noexcept -> bool;
  static auto lower(uint8_t b) noexcept -> uint8_t;
  static auto appendBytes(uint8_t*& out, int64_t& length, int64_t& capacity, const uint8_t* src,
                          int64_t count) noexcept -> void;
};

auto LesmaRegex::create(const int64_t* code, int64_t codeLen, const int64_t* classData,
                        int64_t classLen, const int64_t* ranges, int64_t rangesLen,
                        int64_t capSlots) noexcept -> LesmaRegex* {
  auto* re = static_cast<LesmaRegex*>(std::calloc(1, sizeof(LesmaRegex)));
  if (re == nullptr) {
    return nullptr;
  }
  re->count = codeLen / 4;
  re->code = static_cast<Inst*>(std::malloc(static_cast<size_t>(re->count + 1) * sizeof(Inst)));
  for (int64_t i = 0; i < re->count; ++i) {
    re->code[i] = {static_cast<int32_t>(code[i * 4]), static_cast<int32_t>(code[i * 4 + 1]),
                   static_cast<int32_t>(code[i * 4 + 2]), 0};
    if (re->code[i].op == OP_SPLIT) {
      re->code[i].z = static_cast<int32_t>(re->splitCount++);
    }
  }
  const int64_t classCount = classLen / 5;
  re->classes =
      static_cast<CharClass*>(std::malloc(static_cast<size_t>(classCount + 1) * sizeof(CharClass)));
  for (int64_t c = 0; c < classCount; ++c) {
    const int64_t* d = classData + c * 5;
    re->classes[c] = {{static_cast<uint64_t>(d[0]), static_cast<uint64_t>(d[1])},
                      static_cast<int32_t>(d[2]),
                      static_cast<int32_t>(d[3]),
                      static_cast<int32_t>(d[4]),
                      0};
  }
  re->ranges = static_cast<int32_t*>(std::malloc(static_cast<size_t>(rangesLen + 1) * 4U));
  for (int64_t r = 0; r < rangesLen; ++r) {
    re->ranges[r] = static_cast<int32_t>(ranges[r]);
  }
  re->capSlots = capSlots;
  re->memoStride = (re->splitCount + 7) / 8;
  re->dirtyLo = INT64_MAX;
  re->dirtyHi = -1;
  re->analyze();
  return re;
}

auto LesmaRegex::destroy() noexcept -> void {
  std::free(code);
  std::free(classes);
  std::free(ranges);
  std::free(prefix);
  std::free(stack);
  std::free(memo);
  std::free(this);
}

// --- Analysis -------------------------------------------------------------------------------

auto LesmaRegex::analyze() noexcept -> void {
  findFirstSet();
  anchoredStart = startsAnchored();
  exactMemo = !hasEmptyCycle();
  // The literal bytes the program starts with (after the saves of group starts).
  prefix = static_cast<uint8_t*>(std::malloc(static_cast<size_t>(count + 1)));
  for (int64_t pc = 0; pc < count; ++pc) {
    if (code[pc].op == OP_CHAR) {
      prefix[prefixLength++] = static_cast<uint8_t>(code[pc].x);
    } else if (code[pc].op != OP_SAVE) {
      break;
    }
  }
  // regex.les never starts a match inside a multi-byte character unless the pattern asks for
  // a continuation byte first; needles assume it does not.
  bool continuationStart = prefixLength > 0 && (prefix[0] & 0xC0U) == 0x80U;
  for (int b = 0x80; b < 0xC0; ++b) {
    continuationStart = continuationStart || (useFirstSet && prefixLength == 0 && firstSet[b]);
  }
  if (anchoredStart) {
    strategy = START_ANCHORED;
  } else if (!continuationStart && exactMemo && chooseNeedles() &&
             (prefixLength < 4 || needleCount == 1)) {
    strategy = START_NEEDLES;
  } else if (prefixLength > 0) {
    strategy = START_PREFIX;
  } else if (useFirstSet) {
    strategy = START_FIRST_SET;
  } else {
    strategy = START_EVERY_CHARACTER;
  }
  for (int b = 0; b < 256; ++b) {
    if (firstSet[b]) {
      const auto bit = static_cast<uint8_t>(1U << ((b >> 4) & 7));
      if (b < 128) {
        lowNibbleLow[b & 15] |= bit;
      } else {
        lowNibbleHigh[b & 15] |= bit;
      }
    }
  }
  if (exactMemo) {
    makeLoopsPossessive();
  }
}

// The bytes a character matched by one consuming instruction can start with (conservatively
// every byte >= 128 for classes that may hold non-ASCII characters).
auto LesmaRegex::addStepBytes(const Inst& inst, bool* bytes) const noexcept -> void {
  for (int64_t b = 0; b < 256; ++b) {
    bool in = false;
    switch (inst.op) {
    case OP_CHAR:
      in = b == (inst.x & 255);
      break;
    case OP_CHARI:
      in = b == (inst.x & 255) || b == ((inst.x - 32) & 255);
      break;
    case OP_ANY:
      in = b != '\n';
      break;
    case OP_ANYNL:
      in = true;
      break;
    case OP_CLASS:
      in = classMayStart(inst.x, b);
      break;
    default:
      break;
    }
    bytes[b] = bytes[b] || in;
  }
}

// Whether the greedy loop over the one-character instruction `body`, followed by the code at
// `next`, never gains by giving a character back: everything that can follow consumes a
// character the body cannot start with, and no assertion (which might hold at an earlier
// position) comes first. Backtracking into the loop can then never succeed.
auto LesmaRegex::possessive(int64_t body, int64_t next) const noexcept -> bool {
  bool bodyBytes[256] = {};
  bool followBytes[256] = {};
  addStepBytes(code[body], bodyBytes);
  auto* seen = static_cast<uint8_t*>(std::calloc(static_cast<size_t>(count + 1), 1));
  auto* work = static_cast<int64_t*>(std::malloc(static_cast<size_t>(2 * count + 2) * 8U));
  int64_t top = 0;
  work[top++] = next;
  bool ok = true;
  while (top > 0 && ok) {
    const int64_t pc = work[--top];
    if (pc < 0 || pc >= count || seen[pc] != 0U) {
      continue;
    }
    seen[pc] = 1;
    const Inst inst = code[pc];
    switch (inst.op) {
    case OP_MATCH:
      break;
    case OP_ASSERT:
      ok = false;
      break;
    case OP_SAVE:
      work[top++] = pc + 1;
      break;
    case OP_JMP:
      work[top++] = inst.x;
      break;
    case OP_SPLIT:
      work[top++] = inst.y;
      work[top++] = inst.x;
      break;
    case OP_SPAN:
      addStepBytes(code[inst.x], followBytes);
      work[top++] = inst.y;
      break;
    default:
      addStepBytes(inst, followBytes);
      break;
    }
  }
  std::free(seen);
  std::free(work);
  for (int b = 0; b < 256 && ok; ++b) {
    ok = !(bodyBytes[b] && followBytes[b]);
  }
  return ok;
}

// Turns greedy loops over one character into OP_SPAN where giving a character back cannot help
// (`[^>]*>`, `[^\n]+\n`): no backtracking entry and no memo bit per character. The memo then
// misses failures it would have recorded, which only matters when it is not exact.
auto LesmaRegex::makeLoopsPossessive() noexcept -> void {
  auto consumesOne = [this](int64_t pc) {
    const int32_t op = code[pc].op;
    return op == OP_CHAR || op == OP_CHARI || op == OP_ANY || op == OP_ANYNL || op == OP_CLASS;
  };
  for (int64_t pc = 0; pc < count; ++pc) {
    const Inst inst = code[pc];
    if (inst.op != OP_SPLIT) {
      continue;
    }
    // x*: L: SPLIT L+1, L+3; L+1: body; L+2: JMP L
    if (inst.x == pc + 1 && inst.y == pc + 3 && pc + 2 < count && code[pc + 2].op == OP_JMP &&
        code[pc + 2].x == pc && consumesOne(pc + 1) && possessive(pc + 1, pc + 3)) {
      code[pc] = {OP_SPAN, inst.x, inst.y, inst.z};
    } else if (inst.x == pc - 1 && inst.y == pc + 1 && pc >= 1 && consumesOne(pc - 1) &&
               possessive(pc - 1, pc + 1)) {
      // x+: L: body; L+1: SPLIT L, L+2 (the body at L runs once before)
      code[pc] = {OP_SPAN, inst.x, inst.y, inst.z};
    }
  }
}

// Where a greedy run of `body` from pos ends.
auto LesmaRegex::spanEnd(const uint8_t* text, int64_t n, int64_t pos,
                         const Inst& body) const noexcept -> int64_t {
  switch (body.op) {
  case OP_CHAR:
    while (pos < n && text[pos] == static_cast<uint8_t>(body.x)) {
      ++pos;
    }
    return pos;
  case OP_CHARI:
    while (pos < n && lower(text[pos]) == static_cast<uint8_t>(body.x)) {
      ++pos;
    }
    return pos;
  case OP_ANYNL:
    return pos < n ? n : pos;
  case OP_ANY:
    while (pos < n) {
      const uint8_t b = text[pos];
      if (b == '\n') {
        break;
      }
      pos = b < 128 ? pos + 1 : nextChar(text, n, pos);
    }
    return pos;
  default: {
    const CharClass& c = classes[body.x];
    const bool negated = c.negated != 0;
    while (pos < n) {
      const uint8_t b = text[pos];
      if (b < 128) {
        if ((((c.bits[b >> 6] >> (b & 63)) & 1U) != 0U) == negated) {
          break;
        }
        ++pos;
      } else {
        const int64_t next = classStep(text, n, pos, body.x);
        if (next < 0) {
          break;
        }
        pos = next;
      }
    }
    return pos;
  }
  }
}

// The bytes a match can start with, and whether the program can match the empty string (then
// every position is tried).
auto LesmaRegex::findFirstSet() noexcept -> void {
  auto* seen = static_cast<uint8_t*>(std::calloc(static_cast<size_t>(count + 1), 1));
  auto* work = static_cast<int64_t*>(std::malloc(static_cast<size_t>(2 * count + 2) * 8U));
  int64_t top = 0;
  work[top++] = 0;
  bool canBeEmpty = false;
  while (top > 0) {
    const int64_t pc = work[--top];
    if (seen[pc] != 0U) {
      continue;
    }
    seen[pc] = 1;
    const Inst inst = code[pc];
    if (inst.op == OP_MATCH) {
      canBeEmpty = true;
    } else if (inst.op == OP_CHAR) {
      firstSet[inst.x & 255] = true;
    } else if (inst.op == OP_CHARI) {
      firstSet[inst.x & 255] = true;
      firstSet[(inst.x - 32) & 255] = true;
    } else if (inst.op == OP_ANY || inst.op == OP_ANYNL || inst.op == OP_CLASS) {
      for (int64_t b = 0; b < 256; ++b) {
        if (b >= 128 && b < 192) {
          continue;
        }
        if (inst.op == OP_ANYNL || (inst.op == OP_ANY && b != 10) ||
            (inst.op == OP_CLASS && classMayStart(inst.x, b))) {
          firstSet[b] = true;
        }
      }
    } else if (inst.op == OP_SPLIT) {
      work[top++] = inst.y;
      work[top++] = inst.x;
    } else if (inst.op == OP_JMP) {
      work[top++] = inst.x;
    } else {
      work[top++] = pc + 1;
    }
  }
  useFirstSet = !canBeEmpty;
  std::free(seen);
  std::free(work);
}

// True when every path from the start reaches \A before consuming input.
auto LesmaRegex::startsAnchored() noexcept -> bool {
  auto* seen = static_cast<uint8_t*>(std::calloc(static_cast<size_t>(count + 1), 1));
  auto* work = static_cast<int64_t*>(std::malloc(static_cast<size_t>(2 * count + 2) * 8U));
  int64_t top = 0;
  work[top++] = 0;
  bool anchored = true;
  while (top > 0 && anchored) {
    const int64_t pc = work[--top];
    if (seen[pc] != 0U) {
      continue;
    }
    seen[pc] = 1;
    const Inst inst = code[pc];
    if (inst.op == OP_ASSERT && inst.x == 0) {
      continue;
    }
    if (inst.op == OP_SPLIT) {
      work[top++] = inst.y;
      work[top++] = inst.x;
    } else if (inst.op == OP_JMP) {
      work[top++] = inst.x;
    } else if (inst.op == OP_SAVE || inst.op == OP_ASSERT) {
      work[top++] = pc + 1;
    } else {
      anchored = false;
    }
  }
  std::free(seen);
  std::free(work);
  return anchored;
}

// Whether the program can come back to an instruction without consuming input (a loop whose
// body can match the empty string).
auto LesmaRegex::hasEmptyCycle() noexcept -> bool {
  // Iterative depth-first search over the instructions that consume nothing; color 1 = on the
  // stack, 2 = done.
  auto* color = static_cast<uint8_t*>(std::calloc(static_cast<size_t>(count + 1), 1));
  auto* stackPc = static_cast<int64_t*>(std::malloc(static_cast<size_t>(count + 1) * 8U));
  auto* stackEdge = static_cast<int32_t*>(std::malloc(static_cast<size_t>(count + 1) * 4U));
  bool cycle = false;
  for (int64_t root = 0; root < count && !cycle; ++root) {
    if (color[root] != 0U) {
      continue;
    }
    int64_t top = 0;
    stackPc[top] = root;
    stackEdge[top] = 0;
    color[root] = 1;
    ++top;
    while (top > 0 && !cycle) {
      const int64_t pc = stackPc[top - 1];
      const Inst inst = code[pc];
      int64_t next = -1;
      const int32_t edge = stackEdge[top - 1]++;
      if (inst.op == OP_SPLIT) {
        next = edge == 0 ? inst.x : (edge == 1 ? inst.y : -1);
      } else if (inst.op == OP_JMP) {
        next = edge == 0 ? inst.x : -1;
      } else if (inst.op == OP_SAVE || inst.op == OP_ASSERT) {
        next = edge == 0 ? pc + 1 : -1;
      }
      if (next < 0 || next >= count) {
        color[pc] = 2;
        --top;
        continue;
      }
      if (color[next] == 1U) {
        cycle = true;
      } else if (color[next] == 0U) {
        color[next] = 1;
        stackPc[top] = next;
        stackEdge[top] = 0;
        ++top;
      }
    }
  }
  std::free(color);
  std::free(stackPc);
  std::free(stackEdge);
  return cycle;
}

auto LesmaRegex::isAsciiOnlyClass(int64_t cls) const noexcept -> bool {
  return classes[cls].negated == 0 && classes[cls].rangeCount == 0;
}

// The members of an ASCII-only class, when there are at most max of them; else -1.
auto LesmaRegex::classAsciiMembers(int64_t cls, uint8_t* out, int64_t max) const noexcept
    -> int64_t {
  int64_t members = 0;
  for (int b = 0; b < 128; ++b) {
    if (((classes[cls].bits[b >> 6] >> (b & 63)) & 1U) != 0U) {
      if (members == max) {
        return -1;
      }
      out[members++] = static_cast<uint8_t>(b);
    }
  }
  return members;
}

// Follows every route from the start (forking at branches and at classes of a few characters)
// while the distance from the match start stays fixed, and keeps the longest literal seen on
// each. Every match takes one of the routes, so it contains that route's literal at that
// distance from its start.
auto LesmaRegex::findNeedles(bool expandClasses, Needle* out, int64_t& outCount) const noexcept
    -> bool {
  Path work[MAX_PATHS];
  int64_t top = 0;
  int64_t created = 1;
  work[top] = Path{};
  work[top].pc = 0;
  ++top;
  outCount = 0;
  while (top > 0) {
    Path path = work[--top];
    bool live = true;
    while (live) {
      if (path.pc < 0 || path.pc >= count || ++path.steps > MAX_PATH_STEPS) {
        live = false;
        break;
      }
      const Inst inst = code[path.pc];
      uint8_t members[4];
      int64_t memberCount = -1;
      if (inst.op == OP_CHAR) {
        members[0] = static_cast<uint8_t>(inst.x);
        memberCount = 1;
      } else if (inst.op == OP_CHARI) {
        members[0] = static_cast<uint8_t>(inst.x);
        members[1] = static_cast<uint8_t>(inst.x - 32);
        memberCount = expandClasses ? 2 : 0;
      } else if (inst.op == OP_CLASS && isAsciiOnlyClass(inst.x)) {
        memberCount = expandClasses ? classAsciiMembers(inst.x, members, 4) : 0;
        if (memberCount < 0) {
          memberCount = 0; // one byte, but too many to fork on
        }
      }
      if (memberCount >= 0) {
        if (memberCount == 0 || created + memberCount - 1 > MAX_PATHS) {
          // One byte that is not a literal: the run ends, the distance stays fixed.
          if (path.runLength > path.bestLength) {
            path.bestLength = path.runLength;
            path.bestOffset = path.runStart;
            std::memcpy(path.best, path.run, sizeof(path.run));
          }
          path.runLength = 0;
        } else {
          for (int64_t m = memberCount - 1; m >= 0; --m) {
            Path* target = &path;
            if (m > 0) {
              work[top] = path;
              target = &work[top];
              ++top;
              ++created;
            }
            if (target->runLength == 0) {
              target->runStart = target->offset;
            }
            if (target->runLength < MAX_NEEDLE_BYTES) {
              target->run[target->runLength++] = members[m];
            }
            if (m > 0) {
              ++target->offset;
              ++target->pc;
            }
          }
        }
        ++path.offset;
        ++path.pc;
        continue;
      }
      switch (inst.op) {
      case OP_SAVE:
      case OP_ASSERT:
        ++path.pc;
        break;
      case OP_JMP:
        path.pc = inst.x;
        break;
      case OP_SPLIT:
        if (created < MAX_PATHS) {
          work[top] = path;
          work[top].pc = inst.y;
          ++top;
          ++created;
          path.pc = inst.x;
        } else {
          live = false;
        }
        break;
      default:
        // MATCH, `.`, or a class whose characters may take several bytes.
        live = false;
        break;
      }
    }
    if (!finishPath(path, out, outCount)) {
      return false;
    }
  }
  return outCount > 0;
}

auto LesmaRegex::shortestNeedle(const Needle* list, int64_t listCount) noexcept -> int64_t {
  int64_t shortest = MAX_NEEDLE_BYTES;
  for (int64_t i = 0; i < listCount; ++i) {
    shortest = list[i].length < shortest ? list[i].length : shortest;
  }
  return shortest;
}

// Picks the needles: the literals as written, or, when they are short, with small classes
// expanded (`a[NSt]|BY` needs one of aN, aS, at, BY rather than one of a, BY).
auto LesmaRegex::chooseNeedles() noexcept -> bool {
  Needle expanded[MAX_NEEDLES];
  int64_t expandedCount = 0;
  const bool plain = findNeedles(false, needles, needleCount);
  if (!plain || shortestNeedle(needles, needleCount) < 4) {
    if (findNeedles(true, expanded, expandedCount) &&
        (!plain ||
         shortestNeedle(expanded, expandedCount) > shortestNeedle(needles, needleCount))) {
      std::memcpy(needles, expanded, sizeof(expanded));
      needleCount = expandedCount;
    } else if (!plain) {
      return false;
    }
  }
  int64_t probes = 0;
  needleReach = 0;
  for (int64_t i = 0; i < needleCount; ++i) {
    Needle& needle = needles[i];
    const int64_t reach = needle.offset + needle.length;
    needleReach = reach > needleReach ? reach : needleReach;
    chooseProbes(needle);
    for (int64_t p = 0; p < needle.probeCount; ++p) {
      probeOffset[probes] = needle.offset + needle.probes[p];
      probeByte[probes] = needle.bytes[needle.probes[p]];
      ++probes;
    }
    probeEnd[i] = probes;
  }
  // Single bytes are only worth it when there are few of them (memchr2 / memchr3); otherwise
  // the first-byte set does as well.
  return shortestNeedle(needles, needleCount) >= 2 || needleCount <= 3;
}

// Adds a finished route's literal to the needles; false when the route has none.
auto LesmaRegex::finishPath(Path& path, Needle* out, int64_t& outCount) noexcept -> bool {
  if (path.runLength > path.bestLength) {
    path.bestLength = path.runLength;
    path.bestOffset = path.runStart;
    std::memcpy(path.best, path.run, sizeof(path.run));
  }
  if (path.bestLength == 0) {
    return false;
  }
  for (int64_t i = 0; i < outCount; ++i) {
    if (out[i].offset == path.bestOffset && out[i].length == path.bestLength &&
        std::memcmp(out[i].bytes, path.best, static_cast<size_t>(path.bestLength)) == 0) {
      return true;
    }
  }
  if (outCount == MAX_NEEDLES) {
    return false;
  }
  Needle& needle = out[outCount++];
  needle = Needle{};
  needle.offset = path.bestOffset;
  needle.length = path.bestLength;
  std::memcpy(needle.bytes, path.best, static_cast<size_t>(path.bestLength));
  return true;
}

// The bytes the scan compares: the first two and the last two (fewer for short needles).
auto LesmaRegex::chooseProbes(Needle& needle) noexcept -> void {
  const int64_t len = needle.length;
  int64_t picks[4] = {0, 1, len - 2, len - 1};
  needle.probeCount = 0;
  for (const int64_t p : picks) {
    bool dup = p < 0 || p >= len;
    for (int64_t j = 0; j < needle.probeCount && !dup; ++j) {
      dup = needle.probes[j] == p;
    }
    if (!dup) {
      needle.probes[needle.probeCount++] = p;
    }
  }
}

// Whether a character starting with byte b may be in class cls (lead bytes: conservatively).
auto LesmaRegex::classMayStart(int64_t cls, int64_t b) const noexcept -> bool {
  const CharClass& c = classes[cls];
  if (b >= 128) {
    return c.negated != 0 || c.rangeCount > 0;
  }
  const bool hit = ((c.bits[b >> 6] >> (b & 63)) & 1U) != 0U;
  return c.negated != 0 ? !hit : hit;
}

// --- Matching -------------------------------------------------------------------------------

auto LesmaRegex::isWord(uint8_t b) noexcept -> bool {
  return (b >= 'a' && b <= 'z') || (b >= 'A' && b <= 'Z') || (b >= '0' && b <= '9') || b == '_';
}

auto LesmaRegex::lower(uint8_t b) noexcept -> uint8_t {
  return b >= 'A' && b <= 'Z' ? static_cast<uint8_t>(b + 32) : b;
}

auto LesmaRegex::nextChar(const uint8_t* text, int64_t n, int64_t pos) noexcept -> int64_t {
  int64_t next = pos + 1;
  while (next < n && (text[next] & 0xC0U) == 0x80U) {
    ++next;
  }
  return next;
}

auto LesmaRegex::assertAt(const uint8_t* text, int64_t n, int64_t pos, int32_t kind) noexcept
    -> bool {
  switch (kind) {
  case 0:
    return pos == 0;
  case 1:
    return pos == n;
  case 2:
    return pos == 0 || text[pos - 1] == '\n';
  case 3:
    return pos == n || text[pos] == '\n';
  default: {
    const bool before = pos > 0 && isWord(text[pos - 1]);
    const bool after = pos < n && isWord(text[pos]);
    return kind == 4 ? before != after : before == after;
  }
  }
}

// Offset after the class character at pos, or -1 when it does not match.
auto LesmaRegex::classStep(const uint8_t* text, int64_t n, int64_t pos, int64_t cls) const noexcept
    -> int64_t {
  if (pos >= n) {
    return -1;
  }
  const CharClass& c = classes[cls];
  const uint8_t b = text[pos];
  bool hit = false;
  int64_t size = 1;
  if (b < 128) {
    hit = ((c.bits[b >> 6] >> (b & 63)) & 1U) != 0U;
  } else {
    // Decode one UTF-8 sequence; invalid UTF-8 is one byte (its value as the code point).
    int64_t cp = b;
    if (b >= 192 && b < 248) {
      int64_t need = 3;
      int64_t value = b & 7;
      if (b < 224) {
        need = 1;
        value = b & 31;
      } else if (b < 240) {
        need = 2;
        value = b & 15;
      }
      if (pos + need < n) {
        bool valid = true;
        for (int64_t j = 1; j <= need; ++j) {
          const uint8_t cont = text[pos + j];
          if ((cont & 0xC0U) != 0x80U) {
            valid = false;
            break;
          }
          value = (value << 6) | (cont & 63);
        }
        if (valid) {
          cp = value;
          size = need + 1;
        }
      }
    }
    const int32_t* r = ranges + c.rangeStart;
    for (int32_t i = 0; i < c.rangeCount; ++i) {
      if (cp >= r[2 * i] && cp <= r[2 * i + 1]) {
        hit = true;
        break;
      }
    }
  }
  if (c.negated != 0) {
    hit = !hit;
  }
  return hit ? pos + size : -1;
}

auto LesmaRegex::push(int64_t& sp, int64_t pc, int64_t pos) noexcept -> void {
  if (sp + 2 > stackCapacity) {
    const int64_t capacity = stackCapacity < 64 ? 64 : stackCapacity * 2;
    stack = static_cast<int64_t*>(std::realloc(stack, static_cast<size_t>(capacity) * 8U));
    stackCapacity = capacity;
  }
  stack[sp] = pc;
  stack[sp + 1] = pos;
  sp += 2;
}

auto LesmaRegex::memoGrow(int64_t positions) noexcept -> void {
  int64_t capacity = memoCapacity < 1024 ? 1024 : memoCapacity;
  while (capacity < positions * memoStride) {
    capacity *= 2;
  }
  memo = static_cast<uint8_t*>(std::realloc(memo, static_cast<size_t>(capacity)));
  std::memset(memo + memoCapacity, 0, static_cast<size_t>(capacity - memoCapacity));
  memoCapacity = capacity;
}

auto LesmaRegex::memoReset(int64_t base) noexcept -> void {
  if (dirtyHi >= dirtyLo) {
    std::memset(memo + dirtyLo, 0, static_cast<size_t>(dirtyHi - dirtyLo + 1));
  }
  dirtyLo = INT64_MAX;
  dirtyHi = -1;
  memoBase = base;
}

// Moves the memo's origin to base: runs from base never look at positions before it.
auto LesmaRegex::memoRebase(int64_t base) noexcept -> void {
  if (splitCount == 0) {
    return;
  }
  if (dirtyHi < dirtyLo) {
    memoBase = base;
    return;
  }
  const int64_t shift = (base - memoBase) * memoStride;
  if (shift <= 0) {
    return;
  }
  if (shift > dirtyHi) {
    memoReset(base);
    return;
  }
  const int64_t live = dirtyHi + 1 - shift;
  if (shift < 65536 || shift < live) {
    return; // cheaper to keep the dead part for now
  }
  std::memmove(memo, memo + shift, static_cast<size_t>(live));
  std::memset(memo + live, 0, static_cast<size_t>(dirtyHi + 1 - live));
  dirtyLo = dirtyLo > shift ? dirtyLo - shift : 0;
  dirtyHi = live - 1;
  memoBase = base;
}

// Runs the program from offset start. On success caps holds the match.
auto LesmaRegex::run(const uint8_t* text, int64_t n, int64_t start, bool toEnd,
                     int64_t* caps) noexcept -> bool {
  const Inst* prog = code;
  int64_t sp = 0;
  push(sp, 0, start);
  while (sp > 0) {
    sp -= 2;
    int64_t pc = stack[sp];
    int64_t pos = stack[sp + 1];
    if (pc < 0) {
      // Undo a SAVE while backtracking.
      caps[-1 - pc] = pos;
      continue;
    }
    for (;;) {
      const Inst inst = prog[pc];
      if (inst.op == OP_CHAR) {
        if (pos < n && text[pos] == static_cast<uint8_t>(inst.x)) {
          ++pc;
          ++pos;
          continue;
        }
        break;
      }
      if (inst.op == OP_SPLIT) {
        const int64_t rel = pos - memoBase;
        const int64_t index = rel * memoStride + (inst.z >> 3);
        if (index >= memoCapacity) {
          memoGrow(rel + 1);
        }
        const auto bit = static_cast<uint8_t>(1U << (inst.z & 7));
        if ((memo[index] & bit) != 0U) {
          break;
        }
        memo[index] |= bit;
        dirtyLo = index < dirtyLo ? index : dirtyLo;
        dirtyHi = index > dirtyHi ? index : dirtyHi;
        push(sp, inst.y, pos);
        pc = inst.x;
        continue;
      }
      if (inst.op == OP_CLASS) {
        const int64_t next = classStep(text, n, pos, inst.x);
        if (next < 0) {
          break;
        }
        pos = next;
        ++pc;
        continue;
      }
      if (inst.op == OP_JMP) {
        pc = inst.x;
        continue;
      }
      if (inst.op == OP_SAVE) {
        push(sp, -1 - inst.x, caps[inst.x]);
        caps[inst.x] = pos;
        ++pc;
        continue;
      }
      if (inst.op == OP_CHARI) {
        if (pos < n && lower(text[pos]) == static_cast<uint8_t>(inst.x)) {
          ++pc;
          ++pos;
          continue;
        }
        break;
      }
      if (inst.op == OP_ANY || inst.op == OP_ANYNL) {
        if (pos >= n) {
          break;
        }
        const uint8_t b = text[pos];
        if (b < 128) {
          if (b == '\n' && inst.op == OP_ANY) {
            break;
          }
          ++pos;
        } else {
          pos = nextChar(text, n, pos);
        }
        ++pc;
        continue;
      }
      if (inst.op == OP_ASSERT) {
        if (!assertAt(text, n, pos, inst.x)) {
          break;
        }
        ++pc;
        continue;
      }
      if (inst.op == OP_SPAN) {
        pos = spanEnd(text, n, pos, prog[inst.x]);
        pc = inst.y;
        continue;
      }
      // MATCH
      if (toEnd && pos != n) {
        break;
      }
      return true;
    }
  }
  return false;
}

// Whether regex.les would try a match at pos (needles find candidates it may not try).
auto LesmaRegex::eligible(const uint8_t* text, int64_t n, int64_t pos,
                          int64_t startAt) const noexcept -> bool {
  if (prefixLength > 0) {
    return pos + prefixLength <= n &&
           std::memcmp(text + pos, prefix, static_cast<size_t>(prefixLength)) == 0;
  }
  if (useFirstSet) {
    return pos < n && firstSet[text[pos]];
  }
  return pos == startAt || pos == n || (text[pos] & 0xC0U) != 0x80U;
}

auto LesmaRegex::needleAt(const uint8_t* text, int64_t n, int64_t pos) const noexcept -> bool {
  for (int64_t i = 0; i < needleCount; ++i) {
    const Needle& needle = needles[i];
    if (pos + needle.offset + needle.length > n) {
      continue;
    }
    const uint8_t* at = text + pos + needle.offset;
    int64_t j = 0;
    while (j < needle.length && at[j] == needle.bytes[j]) {
      ++j;
    }
    if (j == needle.length) {
      return true;
    }
  }
  return false;
}

// The first position >= from where some needle is at its offset, or -1.
auto LesmaRegex::findNeedle(const uint8_t* text, int64_t n, int64_t from) noexcept -> int64_t {
  constexpr int64_t BLOCK = 32;
  int64_t i = from;
  if (text == scanText && n == scanLength && from >= scanNext && from < scanBlock + BLOCK) {
    uint32_t bits = scanBits & ~((1U << static_cast<uint32_t>(from - scanBlock)) - 1U);
    while (bits != 0U) {
      const int64_t pos = scanBlock + __builtin_ctz(bits);
      bits &= bits - 1U;
      if (needleAt(text, n, pos)) {
        scanBits = bits;
        scanNext = pos + 1;
        return pos;
      }
    }
    i = scanBlock + BLOCK;
  }
  scanText = nullptr;
  if (needleCount == 1 && needles[0].length == 1) {
    // One byte: the runtime's memchr.
    const int64_t at = needles[0].offset + i;
    const int64_t found = at < n
                              ? __lesma_rt_str_find_byte(reinterpret_cast<const char*>(text + at),
                                                         n - at, needles[0].bytes[0])
                              : -1;
    return found < 0 ? -1 : i + found;
  }
  const hn::FixedTag<uint8_t, 16> d;
  using V = hn::Vec<decltype(d)>;
  constexpr int64_t LANES = 16;
  V splat[MAX_PROBES];
  const int64_t probes = probeEnd[needleCount - 1];
  for (int64_t j = 0; j < probes; ++j) {
    splat[j] = hn::Set(d, probeByte[j]);
  }
  // Two vectors (32 positions) per step: each needle is the AND of its probes' comparisons.
  while (i + BLOCK + needleReach <= n) {
    auto any0 = hn::FirstN(d, 0);
    auto any1 = any0;
    int64_t j = 0;
    for (int64_t k = 0; k < needleCount; ++k) {
      const uint8_t* at = text + i + probeOffset[j];
      auto m0 = hn::Eq(hn::LoadU(d, at), splat[j]);
      auto m1 = hn::Eq(hn::LoadU(d, at + LANES), splat[j]);
      for (++j; j < probeEnd[k]; ++j) {
        const uint8_t* next = text + i + probeOffset[j];
        m0 = hn::And(m0, hn::Eq(hn::LoadU(d, next), splat[j]));
        m1 = hn::And(m1, hn::Eq(hn::LoadU(d, next + LANES), splat[j]));
      }
      any0 = hn::Or(any0, m0);
      any1 = hn::Or(any1, m1);
    }
    if (!hn::AllFalse(d, hn::Or(any0, any1))) {
      uint8_t bytes[4] = {};
      hn::StoreMaskBits(d, any0, bytes);
      hn::StoreMaskBits(d, any1, bytes + 2);
      uint32_t bits = static_cast<uint32_t>(bytes[0]) | (static_cast<uint32_t>(bytes[1]) << 8U) |
                      (static_cast<uint32_t>(bytes[2]) << 16U) |
                      (static_cast<uint32_t>(bytes[3]) << 24U);
      while (bits != 0U) {
        const int64_t pos = i + __builtin_ctz(bits);
        bits &= bits - 1U;
        if (needleAt(text, n, pos)) {
          scanText = text;
          scanLength = n;
          scanBlock = i;
          scanNext = pos + 1;
          scanBits = bits;
          return pos;
        }
      }
    }
    i += BLOCK;
  }
  for (; i < n; ++i) {
    if (needleAt(text, n, i)) {
      return i;
    }
  }
  return -1;
}

// The first position >= from whose byte is in firstSet, or -1.
auto LesmaRegex::findInFirstSet(const uint8_t* text, int64_t n, int64_t from) const noexcept
    -> int64_t {
  const hn::FixedTag<uint8_t, 16> d;
  constexpr int64_t LANES = 16;
  // Byte b is in the set when lowNibble*[b & 15] has bit (b >> 4) & 7 set, in the table of
  // its half (low or high 128).
  alignas(16) static constexpr uint8_t HIGH_BIT_LOW[16] = {1, 2, 4, 8, 16, 32, 64, 128,
                                                           0, 0, 0, 0, 0,  0,  0,  0};
  alignas(16) static constexpr uint8_t HIGH_BIT_HIGH[16] = {0, 0, 0, 0, 0,  0,  0,  0,
                                                            1, 2, 4, 8, 16, 32, 64, 128};
  const auto tableLow = hn::LoadU(d, lowNibbleLow);
  const auto tableHigh = hn::LoadU(d, lowNibbleHigh);
  const auto bitLow = hn::Load(d, HIGH_BIT_LOW);
  const auto bitHigh = hn::Load(d, HIGH_BIT_HIGH);
  const auto nibbleMask = hn::Set(d, 0x0F);
  int64_t i = from;
  while (i + LANES <= n) {
    const auto v = hn::LoadU(d, text + i);
    const auto lo = hn::And(v, nibbleMask);
    const auto hi = hn::ShiftRight<4>(v);
    const auto member =
        hn::Or(hn::And(hn::TableLookupBytes(tableLow, lo), hn::TableLookupBytes(bitLow, hi)),
               hn::And(hn::TableLookupBytes(tableHigh, lo), hn::TableLookupBytes(bitHigh, hi)));
    const intptr_t idx = hn::FindFirstTrue(d, hn::Ne(member, hn::Zero(d)));
    if (idx >= 0) {
      return i + idx;
    }
    i += LANES;
  }
  for (; i < n; ++i) {
    if (firstSet[text[i]]) {
      return i;
    }
  }
  return -1;
}

// Looks for a match starting at or after startAt (mode 0, or 3 when this search continues the
// previous one on the same text, after its match), exactly at startAt (1), or exactly at
// startAt and ending at n (2), trying start positions in the order regex.les does.
auto LesmaRegex::search(const uint8_t* text, int64_t n, int64_t startAt, int64_t mode,
                        int64_t* caps) noexcept -> bool {
  if (mode == 3) {
    mode = 0;
  } else {
    scanText = nullptr;
  }
  for (int64_t j = 0; j < capSlots; ++j) {
    caps[j] = -1;
  }
  memoReset(startAt);
  const bool toEnd = mode == 2;
  if (mode != 0 || strategy == START_ANCHORED) {
    return run(text, n, startAt, toEnd, caps);
  }
  int64_t s = startAt;
  switch (strategy) {
  case START_NEEDLES:
    while (s <= n) {
      const int64_t p = findNeedle(text, n, s);
      if (p < 0) {
        return false;
      }
      if (eligible(text, n, p, startAt)) {
        memoRebase(p);
        if (run(text, n, p, toEnd, caps)) {
          return true;
        }
      }
      s = p + 1;
    }
    return false;
  case START_PREFIX:
    while (s <= n) {
      const int64_t at = __lesma_rt_str_find(reinterpret_cast<const char*>(text + s), n - s,
                                             reinterpret_cast<const char*>(prefix), prefixLength);
      if (at < 0) {
        return false;
      }
      s += at;
      memoRebase(s);
      if (run(text, n, s, toEnd, caps)) {
        return true;
      }
      if (s >= n) {
        return false;
      }
      s = nextChar(text, n, s);
    }
    return false;
  case START_FIRST_SET:
    while (s <= n) {
      s = findInFirstSet(text, n, s);
      if (s < 0) {
        return false;
      }
      memoRebase(s);
      if (run(text, n, s, toEnd, caps)) {
        return true;
      }
      s = nextChar(text, n, s);
    }
    return false;
  default:
    while (s <= n) {
      memoRebase(s);
      if (run(text, n, s, toEnd, caps)) {
        return true;
      }
      if (s >= n) {
        return false;
      }
      s = nextChar(text, n, s);
    }
    return false;
  }
}

auto LesmaRegex::appendBytes(uint8_t*& out, int64_t& length, int64_t& capacity, const uint8_t* src,
                             int64_t count) noexcept -> void {
  if (count <= 0) {
    return;
  }
  if (length + count > capacity) {
    int64_t grown = capacity < 64 ? 64 : capacity;
    while (grown < length + count) {
      grown *= 2;
    }
    out = static_cast<uint8_t*>(std::realloc(out, static_cast<size_t>(grown)));
    capacity = grown;
  }
  uint8_t* dst = out + length;
  if (count >= 8 && count <= 16) {
    // Two overlapping 8-byte moves instead of a call.
    uint64_t head = 0;
    uint64_t tail = 0;
    std::memcpy(&head, src, 8);
    std::memcpy(&tail, src + count - 8, 8);
    std::memcpy(dst, &head, 8);
    std::memcpy(dst + count - 8, &tail, 8);
  } else if (count < 8) {
    for (int64_t i = 0; i < count; ++i) {
      dst[i] = src[i];
    }
  } else {
    std::memcpy(dst, src, static_cast<size_t>(count));
  }
  length += count;
}

// Regex.replace with a template: parts are (group, start, end) triples, a literal
// tmpl[start, end) when group < 0. caps holds the first match, which the caller found.
auto LesmaRegex::replace(const uint8_t* text, int64_t n, const uint8_t* tmpl, const int64_t* parts,
                         int64_t partCount, int64_t limit, int64_t* caps, void* destroyFn) noexcept
    -> void* {
  int64_t capacity = n + 64;
  int64_t length = 0;
  auto* out = static_cast<uint8_t*>(std::malloc(static_cast<size_t>(capacity)));
  int64_t last = 0;
  int64_t pos = 0;
  int64_t done = 0;
  bool first = true;
  while (true) {
    if (!first) {
      if (pos > n || (limit >= 0 && done >= limit) || !search(text, n, pos, 3, caps)) {
        break;
      }
    }
    first = false;
    const int64_t s = caps[0];
    const int64_t e = caps[1];
    pos = e > s ? e : nextChar(text, n, e);
    appendBytes(out, length, capacity, text + last, s - last);
    for (int64_t k = 0; k < partCount; ++k) {
      const int64_t group = parts[k * 3];
      if (group < 0) {
        appendBytes(out, length, capacity, tmpl + parts[k * 3 + 1],
                    parts[k * 3 + 2] - parts[k * 3 + 1]);
      } else if (group * 2 + 1 < capSlots) {
        const int64_t gs = caps[group * 2];
        const int64_t ge = caps[group * 2 + 1];
        if (gs >= 0 && ge >= 0) {
          appendBytes(out, length, capacity, text + gs, ge - gs);
        }
      }
    }
    last = e;
    ++done;
  }
  appendBytes(out, length, capacity, text + last, n - last);
  void* result = __lesma_rt_str_new(reinterpret_cast<const char*>(out), length, destroyFn);
  std::free(out);
  return result;
}

extern "C" {

auto __lesma_rt_regex_new(const int64_t* code, int64_t codeLen, const int64_t* classData,
                          int64_t classLen, const int64_t* ranges, int64_t rangesLen,
                          int64_t capSlots) noexcept -> void* {
  return LesmaRegex::create(code, codeLen, classData, classLen, ranges, rangesLen, capSlots);
}

auto __lesma_rt_regex_free(void* re) noexcept -> void {
  if (re != nullptr) {
    static_cast<LesmaRegex*>(re)->destroy();
  }
}

auto __lesma_rt_regex_exec(void* re, const char* text, int64_t n, int64_t start, int64_t mode,
                           int64_t* caps) noexcept -> uint8_t {
  return static_cast<LesmaRegex*>(re)->search(reinterpret_cast<const uint8_t*>(text), n, start,
                                              mode, caps)
             ? 1
             : 0;
}

auto __lesma_rt_regex_replace(void* re, const char* text, int64_t n, const char* tmpl,
                              const int64_t* parts, int64_t partsLen, int64_t limit, int64_t* caps,
                              void* destroyFn) noexcept -> void* {
  return static_cast<LesmaRegex*>(re)->replace(reinterpret_cast<const uint8_t*>(text), n,
                                               reinterpret_cast<const uint8_t*>(tmpl), parts,
                                               partsLen / 3, limit, caps, destroyFn);
}

} // extern "C"
