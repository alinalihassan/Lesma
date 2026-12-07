#pragma once

#include <string_view>

namespace lesma::codegen::runtime {

inline constexpr std::string_view LLVM_MODULE_NAME = "Lesma";
inline constexpr std::string_view IMPLICIT_STDLIB_MODULE = "base.les";

inline constexpr std::string_view MALLOC = "malloc";
inline constexpr std::string_view CALLOC = "calloc";
inline constexpr std::string_view REALLOC = "realloc";
inline constexpr std::string_view FREE = "free";
inline constexpr std::string_view MEMCPY = "memcpy";
inline constexpr std::string_view STRLEN = "strlen";
inline constexpr std::string_view EXIT = "exit";
/// A new `str` holding a copy of a literal's bytes (see getOrCreateStrLiteralFunction).
inline constexpr std::string_view STR_LITERAL = "__lesma_str_literal";
/// Defined by the program's main module: its argc and argv (see emitProgramArgumentAccessors).
inline constexpr std::string_view PROGRAM_ARGC = "__lesma_argc";
inline constexpr std::string_view PROGRAM_ARGV = "__lesma_argv";
/// `__lesma_arg(i)`: argv[i], for the prelude's `args()`.
inline constexpr std::string_view PROGRAM_ARG = "__lesma_arg";
/// Nonzero once the program has started a thread: refcounts are then updated atomically.
inline constexpr std::string_view ARC_THREADS_ACTIVE = "__lesma_threads_active";
/// The closure the `thread` module registers (`__thread_at_exit`) for the end of the program,
/// a `func() -> bool` pair; defined by the program's main module (see emitThreadExitHookCall).
inline constexpr std::string_view THREAD_EXIT_HOOK = "__lesma_thread_exit_hook";
inline constexpr std::string_view ARC_DEBUG_DELTA = "__lesma_arc_debug_delta";
inline constexpr std::string_view ARC_DEBUG_REPORT = "__lesma_arc_debug_report";
inline constexpr std::string_view ARC_DEBUG_LIVE_COUNT = "__lesma_arc_debug_live_count";
inline constexpr std::string_view ARC_DEBUG_CLEANUP_BEGIN = "__lesma_arc_debug_cleanup_begin";
inline constexpr std::string_view ARC_DEBUG_CLEANUP_STEP = "__lesma_arc_debug_cleanup_step";
inline constexpr std::string_view ARC_DEBUG_MODULE_ROOTS_TOTAL =
    "__lesma_arc_debug_module_roots_total";
inline constexpr std::string_view ARC_DEBUG_MODULE_ROOTS_REMAINING =
    "__lesma_arc_debug_module_roots_remaining";

} // namespace lesma::codegen::runtime
