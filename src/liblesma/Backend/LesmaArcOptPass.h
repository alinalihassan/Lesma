#pragma once

#include <llvm/IR/PassManager.h>

namespace lesma {

/// Pre-inline ARC call optimizer (Swift ObjCARCOpt / Julia LICM inspired):
/// Runs only on functions that actually call `__lesma_arc_retain` (O(retain sites)):
/// 1. Inlines trivial `__lesma_arc_release_storage_*` wrappers and promotes locals to SSA.
/// 2. Eliminates redundant same-block `__lesma_arc_retain(p)` + `__lesma_arc_release(p)` pairs
///    when no intervening instruction can release an object or mutate refcounts.
/// 3. Elides loop-carried retain/release traffic on read-only `for v in list` loops where the
///    owning container is unmodified and the loop variable is only released after loop exit.
class LesmaArcCallOptPass : public llvm::PassInfoMixin<LesmaArcCallOptPass> {
public:
  auto run(llvm::Module& mod, llvm::ModuleAnalysisManager& mam) -> llvm::PreservedAnalyses;
};

/// Post-O3 LLVM optimization pass for Lesma ARC objects:
/// 1. Devirtualizes indirect ARC destructor calls (`load (payload - 8)`) when every
///    reaching ARC allocation installs the same constant destructor function.
/// 2. Inlines trivial ARC destructors (e.g. `{ free(payload - 16); ret; }`).
/// 3. Performs sound escape analysis and promotes non-escaping ARC allocations — including
///    loop-carried single-PHI allocations via ping-pong stack slots — from heap `malloc`/`free`
///    to stack `alloca`s so LLVM's SROA scalarizes fields directly into CPU registers.
class LesmaArcOptPass : public llvm::PassInfoMixin<LesmaArcOptPass> {
public:
  auto run(llvm::Module& mod, llvm::ModuleAnalysisManager& mam) -> llvm::PreservedAnalyses;
};

} // namespace lesma
