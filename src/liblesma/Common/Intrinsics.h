#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

namespace lesma {

/// Closed table of compiler intrinsics shared between Typechecker and Codegen.
/// Pure C-ABI runtime helpers belong in `src/runtime/LesmaRuntime.h` and are declared with
/// `func extern __lesma_rt_*` in `src/stdlib/` rather than added here.
enum class IntrinsicId : std::uint8_t {
  // Raw pointer / cstr helpers
  CstrByteAt,
  CstrByteSet,
  CstrWordAt,
  CstrWordSet,
  CstrOffset,

  // Polymorphic __buffer<T> primitives
  BufferNew,
  BufferZeroed,
  BufferData,
  BufferReserve,
  BufferSetLen,
  BufferTakeUnchecked,
  BufferMoveUnchecked,
  BufferGetUnchecked,
  BufferInitUnchecked,
  BufferSetUnchecked,
  BufferSortNumeric,
  BufferFindNumeric,
  BufferCountNumeric,
  BufferLen,
  BufferCapacity, // how many elements fit without growing
  BufferCopy,
  BufferClear,
  BufferPush,
  BufferGet,
  BufferSet,
  BufferPop,

  // SwissTable SIMD / specialized helpers
  SwissInit,
  SwissMatch,
  SwissSetSlot,
  SwissFindFast,
  SwissRebuildFast,
  SwissCtz,
  SwissHome, // the slot a hash starts at: (hash, slot mask)
  SwissTag,  // its control byte: (hash, slot mask)

  // Target / ARC-str-allocating runtime bridges
  StrRtIsNative,
  StrRtSplit,
  StrRtJoin,
  StrRtConcat,
  StrRtNew,
  StrRtToLower,
  StrRtToUpper,
  StrAppendInPlace,
  StrAppendBytes, // the same for a literal: (string, bytes, length); not on WebAssembly
  StrAppendByte,  // the same for a one-byte string: (string, byte)
  StrOfByte,      // the one-byte string for a byte: a static object, never counted
  // Written by lowering only (no name a program can call)
  StrIsUnique,    // whether nothing else holds the string, so it can change where it is
  StrEqualsBytes, // a string against a literal: (string, bytes, length)
  ByteIs,         // whether a byte is of a class: (byte, ByteClass)
  FloatText,
  RegexRtReplace,

  // Type-directed hashing & diagnostics
  Hash,
  Hashable,
  IsPlain, // whether values of the argument's type hold no counted references
  CallerLocation,
  Describe,
  ErrorTracePrint,
  // Written by lowering only (no name a program can call)
  ErrorTake,       // the error a call left in the thread's slot (the slot is empty again)
  ErrorTraceClear, // a handler took the error: forget where it went
  DestroyUnbuilt,  // an object whose constructor threw: its fields go, no `deinit` runs

  // Concurrency, atomics & coroutines
  ThreadSpawn,
  ThreadDetach,
  ThreadAtExit,
  CpuCount,
  AtomicLoad,
  AtomicStore,
  AtomicAdd,
  AtomicCas,
  CoroResume,
  CoroBegin,
  CoroAwait,
};

enum class IntrinsicParamKind : std::uint8_t {
  None,
  Any,        // any non-null type
  Int,        // any TY_INT
  Int8,       // TY_INT with width 8
  Int64,      // TY_INT with width 64
  Cstr,       // TY_STRING (raw cstr)
  Ptr,        // TY_PTR
  Buffer,     // TY_ARRAY (__buffer<T>)
  BufferElem, // assignable to arg[0]'s buffer element type
  FuncVoid,   // func() -> void
  FuncBool,   // func() -> bool
};

/// What `IntrinsicId::ByteIs` asks, as the `str` methods do of every byte (ASCII).
enum class ByteClass : std::uint8_t { Digit, Alpha, Alnum, Space };

enum class IntrinsicReturnKind : std::uint8_t {
  Void,
  Bool,
  Int64,
  UInt8,
  UInt64,
  Cstr,
  Str,        // stdlib `str` class
  Buffer,     // arg[0] buffer type (or newly constructed __buffer<T>)
  BufferElem, // arg[0] element type
  Custom,     // handled explicitly (e.g. __coro_await, __buffer_new/zeroed)
};

struct IntrinsicSpec {
  std::string_view name;
  IntrinsicId id;
  std::uint8_t arity;
  std::array<IntrinsicParamKind, 8> params;
  IntrinsicReturnKind ret;
  bool allowFromAsyncSyntax = false;
};

namespace detail {
using P = IntrinsicParamKind;
using R = IntrinsicReturnKind;

inline constexpr std::array<IntrinsicSpec, 62> INTRINSIC_SPECS = {{
    // Raw pointer / cstr
    {"__cstr_byte_at", IntrinsicId::CstrByteAt, 2, {P::Cstr, P::Int}, R::UInt8},
    {"__cstr_byte_set", IntrinsicId::CstrByteSet, 3, {P::Cstr, P::Int, P::Int8}, R::Void},
    {"__cstr_word_at", IntrinsicId::CstrWordAt, 2, {P::Cstr, P::Int}, R::UInt64},
    {"__cstr_word_set", IntrinsicId::CstrWordSet, 3, {P::Cstr, P::Int, P::Int64}, R::Void},
    {"__cstr_offset", IntrinsicId::CstrOffset, 2, {P::Cstr, P::Int}, R::Cstr},

    // Polymorphic __buffer<T>
    {"__buffer_new", IntrinsicId::BufferNew, 0, {}, R::Custom},
    {"__buffer_zeroed", IntrinsicId::BufferZeroed, 1, {P::Int}, R::Custom},
    {"__buffer_data", IntrinsicId::BufferData, 1, {P::Buffer}, R::Cstr},
    {"__buffer_reserve", IntrinsicId::BufferReserve, 2, {P::Buffer, P::Int}, R::Void},
    {"__buffer_set_len", IntrinsicId::BufferSetLen, 2, {P::Buffer, P::Int}, R::Void},
    {"__buffer_take_unchecked",
     IntrinsicId::BufferTakeUnchecked,
     2,
     {P::Buffer, P::Int},
     R::BufferElem},
    {"__buffer_move_unchecked",
     IntrinsicId::BufferMoveUnchecked,
     3,
     {P::Buffer, P::Int, P::Int},
     R::Void},
    {"__buffer_get_unchecked",
     IntrinsicId::BufferGetUnchecked,
     2,
     {P::Buffer, P::Int},
     R::BufferElem},
    {"__buffer_init_unchecked",
     IntrinsicId::BufferInitUnchecked,
     3,
     {P::Buffer, P::Int, P::BufferElem},
     R::Void},
    {"__buffer_set_unchecked",
     IntrinsicId::BufferSetUnchecked,
     3,
     {P::Buffer, P::Int, P::BufferElem},
     R::Void},
    {"__buffer_sort_numeric", IntrinsicId::BufferSortNumeric, 1, {P::Buffer}, R::Bool},
    {"__buffer_find_numeric", IntrinsicId::BufferFindNumeric, 2, {P::Buffer, P::Any}, R::Int64},
    {"__buffer_count_numeric", IntrinsicId::BufferCountNumeric, 2, {P::Buffer, P::Any}, R::Int64},
    {"__buffer_len", IntrinsicId::BufferLen, 1, {P::Buffer}, R::Int64},
    {"__buffer_capacity", IntrinsicId::BufferCapacity, 1, {P::Buffer}, R::Int64},
    {"__buffer_copy", IntrinsicId::BufferCopy, 1, {P::Buffer}, R::Buffer},
    {"__buffer_clear", IntrinsicId::BufferClear, 1, {P::Buffer}, R::Void},
    {"__buffer_push", IntrinsicId::BufferPush, 2, {P::Buffer, P::BufferElem}, R::Void},
    {"__buffer_get", IntrinsicId::BufferGet, 2, {P::Buffer, P::Int}, R::BufferElem},
    {"__buffer_set", IntrinsicId::BufferSet, 3, {P::Buffer, P::Int, P::BufferElem}, R::Void},
    {"__buffer_pop", IntrinsicId::BufferPop, 1, {P::Buffer}, R::BufferElem},

    // SwissTable
    {"__swiss_init", IntrinsicId::SwissInit, 3, {P::Buffer, P::Buffer, P::Int}, R::Void},
    {"__swiss_match", IntrinsicId::SwissMatch, 3, {P::Buffer, P::Int, P::Int}, R::Int64},
    {"__swiss_set_slot",
     IntrinsicId::SwissSetSlot,
     6,
     {P::Buffer, P::Buffer, P::Int, P::Int, P::Int, P::Int},
     R::Void},
    {"__swiss_find_fast",
     IntrinsicId::SwissFindFast,
     5,
     {P::Buffer, P::Buffer, P::Buffer, P::Int, P::Any},
     R::Int64},
    {"__swiss_rebuild_fast",
     IntrinsicId::SwissRebuildFast,
     5,
     {P::Buffer, P::Buffer, P::Buffer, P::Int, P::Int},
     R::Bool},
    {"__swiss_ctz", IntrinsicId::SwissCtz, 1, {P::Int}, R::Int64},
    {"__swiss_home", IntrinsicId::SwissHome, 2, {P::Int, P::Int}, R::Int64},
    {"__swiss_tag", IntrinsicId::SwissTag, 2, {P::Int, P::Int}, R::Int64},

    // Target / ARC-str-allocating runtime bridges
    {"__str_rt_is_native", IntrinsicId::StrRtIsNative, 0, {}, R::Bool},
    {"__str_rt_split",
     IntrinsicId::StrRtSplit,
     5,
     {P::Any, P::Any, P::Any, P::Any, P::Any},
     R::Bool},
    {"__str_rt_join", IntrinsicId::StrRtJoin, 3, {P::Any, P::Any, P::Any}, R::Str},
    {"__str_rt_concat", IntrinsicId::StrRtConcat, 4, {P::Any, P::Any, P::Any, P::Any}, R::Str},
    {"__str_rt_new", IntrinsicId::StrRtNew, 2, {P::Any, P::Any}, R::Str},
    {"__str_rt_tolower", IntrinsicId::StrRtToLower, 2, {P::Any, P::Any}, R::Str},
    {"__str_rt_toupper", IntrinsicId::StrRtToUpper, 2, {P::Any, P::Any}, R::Str},
    // `s += t` where `s`'s place holds the only reference: appended where it is (true).
    {"__str_append_in_place", IntrinsicId::StrAppendInPlace, 2, {P::Any, P::Any}, R::Bool},
    // Its argument is a byte (0-255).
    {"__str_of_byte", IntrinsicId::StrOfByte, 1, {P::Int}, R::Str},
    {"__float_text", IntrinsicId::FloatText, 2, {P::Any, P::Any}, R::Int64},
    {"__regex_rt_replace",
     IntrinsicId::RegexRtReplace,
     7,
     {P::Cstr, P::Cstr, P::Int, P::Cstr, P::Buffer, P::Int, P::Buffer},
     R::Str},

    // Type-directed hashing & diagnostics
    {"__hash", IntrinsicId::Hash, 1, {P::Any}, R::Int64, true}, // `@derive(Eq)` writes calls of it
    {"__hashable", IntrinsicId::Hashable, 1, {P::Any}, R::Bool},
    {"__is_plain", IntrinsicId::IsPlain, 1, {P::Any}, R::Bool},
    {"__caller_location", IntrinsicId::CallerLocation, 0, {}, R::Str},
    {"__describe", IntrinsicId::Describe, 1, {P::Any}, R::Str},
    {"__error_trace_print", IntrinsicId::ErrorTracePrint, 0, {}, R::Void},

    // Concurrency, atomics & coroutines
    {"__thread_spawn", IntrinsicId::ThreadSpawn, 1, {P::FuncVoid}, R::Int64},
    {"__thread_detach", IntrinsicId::ThreadDetach, 1, {P::Int}, R::Void},
    {"__thread_at_exit", IntrinsicId::ThreadAtExit, 1, {P::FuncBool}, R::Void},
    {"__cpu_count", IntrinsicId::CpuCount, 0, {}, R::Int64},
    {"__atomic_load", IntrinsicId::AtomicLoad, 1, {P::Ptr}, R::Int64},
    {"__atomic_store", IntrinsicId::AtomicStore, 2, {P::Ptr, P::Int}, R::Void},
    {"__atomic_add", IntrinsicId::AtomicAdd, 2, {P::Ptr, P::Int}, R::Int64},
    {"__atomic_cas", IntrinsicId::AtomicCas, 3, {P::Ptr, P::Int, P::Int}, R::Bool},
    {"__coro_resume", IntrinsicId::CoroResume, 1, {P::Int}, R::Void},
    {"__coro_begin", IntrinsicId::CoroBegin, 1, {P::Any}, R::Custom, true},
    {"__coro_await", IntrinsicId::CoroAwait, 1, {P::Any}, R::Custom, true},
}};
} // namespace detail

inline auto lookupIntrinsic(std::string_view name) -> const IntrinsicSpec* {
  if (!name.starts_with("__")) {
    return nullptr;
  }
  for (const auto& spec : detail::INTRINSIC_SPECS) {
    if (spec.name == name) {
      return &spec;
    }
  }
  return nullptr;
}

} // namespace lesma
