#pragma once

#include <llvm/IR/PassManager.h>

namespace lesma {

/// Custom LLVM optimization pass for Lesma ARC objects:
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
