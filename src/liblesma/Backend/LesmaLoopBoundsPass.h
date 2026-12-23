#pragma once

#include <llvm/Analysis/LoopAnalysisManager.h>
#include <llvm/IR/PassManager.h>

namespace llvm {
class Loop;
class LPMUpdater;
} // namespace llvm

namespace lesma {

/// Versions innermost loops whose cold-noreturn list bounds checks are affine functions of the
/// loop induction variable against loop-invariant lengths.
///
/// The fast version drops all in-loop bounds checks (guarded by a single overflow-safe preheader
/// check) so the loop becomes single-exit, and immediately applies LLVM's LoopVersioning to attach
/// `!noalias` metadata across distinct list buffers. This enables enclosing-loop unswitching,
/// register promotion, and Loop/SLP vectorization while preserving exact trap behavior on the
/// fallback path whenever any iteration would go out of bounds or buffers alias.
class LesmaLoopBoundsPass : public llvm::PassInfoMixin<LesmaLoopBoundsPass> {
public:
  auto run(llvm::Loop& loop, llvm::LoopAnalysisManager& lam,
           llvm::LoopStandardAnalysisResults& lar, llvm::LPMUpdater& updater)
      -> llvm::PreservedAnalyses;
};

/// Clears the temporary `llvm.loop.unroll.disable` placed on bounds-versioned vectorizable loops
/// (tagged `lesma.defer.unroll`) right before LoopVectorizePass runs, so early LoopFullUnroll does
/// not prematurely scalar-unroll them before vectorization while post-vectorize unrolling still
/// applies.
class LesmaClearDeferredUnrollPass : public llvm::PassInfoMixin<LesmaClearDeferredUnrollPass> {
public:
  auto run(llvm::Function& fn, llvm::FunctionAnalysisManager& fam) -> llvm::PreservedAnalyses;
};

/// Turns a `switch` inside an innermost loop that only decides whether a few cheap instructions
/// apply (`if c == "e" or c == "o" { n += 1 }`, whose test SimplifyCFG folds into one) into a
/// comparison and selects: LoopVectorizePass gives up on a `switch`.
class LesmaSwitchToSelectPass : public llvm::PassInfoMixin<LesmaSwitchToSelectPass> {
public:
  auto run(llvm::Function& fn, llvm::FunctionAnalysisManager& fam) -> llvm::PreservedAnalyses;
};

} // namespace lesma
