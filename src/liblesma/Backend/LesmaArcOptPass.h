#pragma once

#include <llvm/ADT/DenseMap.h>
#include <llvm/Analysis/LoopInfo.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/PassManager.h>

namespace lesma {

/// Pre-inline ARC call optimizer (Swift ObjCARCOpt / Julia LICM inspired):
/// Runs only on functions that actually call `__lesma_arc_retain` (O(retain sites)):
/// 1. Inlines trivial `__lesma_arc_release_storage_*` wrappers and promotes locals to SSA.
/// 2. Eliminates redundant same-block `__lesma_arc_retain(p)` + `__lesma_arc_release(p)` pairs
///    when no intervening instruction can release an object or mutate refcounts.
/// 3. Appends to a string in place when `s + t` is followed by the release of a uniquely
///    referenced `s` (see appendToUniqueStrings).
/// 4. Moves the retain/release of reference variables assigned in a loop to the loop's exits
///    when nothing in the loop can release an object (see borrowLoopCarriedReferences).
/// Before all of these, borrowed locals (see removeBorrowGroups): the retain of a local's value
/// and the releases of its slot go when nothing can release an object while the local holds it,
/// judged with which functions of the module can release at all (findNonReleasingFunctions).
class LesmaArcCallOptPass : public llvm::PassInfoMixin<LesmaArcCallOptPass> {
public:
  auto run(llvm::Module& mod, llvm::ModuleAnalysisManager& mam) -> llvm::PreservedAnalyses;

private:
  /// Retains and the releases that give their references back: a local's slot (each store of a
  /// value followed by the retain of the slot, released by its frame and before the next store),
  /// or `retain(v)` and the next `release(v)` in one block (an argument held for a call).
  struct BorrowGroup {
    llvm::SmallVector<llvm::CallBase*, 2> retains;
    llvm::SmallVector<llvm::CallBase*, 4> releases;
  };
  static auto collectBorrowGroups(llvm::Function& fn) -> std::vector<BorrowGroup>;
  /// Whether nothing can release an object between \p group's retains and its releases, with
  /// the groups in \p removed gone. A path that leaves the function without a release of the
  /// group (a slot whose reference is handed on) keeps it.
  auto isBorrowRegionFree(const BorrowGroup& group,
                          const llvm::SmallPtrSetImpl<const llvm::Instruction*>& removed) -> bool;
  /// The groups of \p groups that can go (in \p removed), given what cannotRelease says of the
  /// functions called. Returns whether \p fn then releases nothing.
  auto planBorrowRemoval(llvm::Function& fn, const std::vector<BorrowGroup>& groups,
                         llvm::SmallPtrSetImpl<const llvm::Instruction*>& removed) -> bool;
  /// The largest set of the module's functions that release nothing once their removable groups
  /// are gone (an optimistic fixpoint, so recursion such as a tree walk qualifies), recorded in
  /// cannotRelease.
  auto findNonReleasingFunctions(llvm::Module& mod,
                                 llvm::DenseMap<llvm::Function*, std::vector<BorrowGroup>>& groups)
      -> void;
  auto removeBorrowGroups(llvm::Module& mod) -> bool;

  /// Whether running \p inst can lower no object's reference count (so it frees none).
  auto instructionCannotRelease(const llvm::Instruction& inst, unsigned depth) -> bool;
  auto functionCannotRelease(const llvm::Function& fn, unsigned depth) -> bool;
  /// Whether a virtual method call (through the receiver's vtable) can lower no count.
  auto virtualCallCannotRelease(const llvm::CallBase& call, unsigned depth) -> bool;
  static auto isHarmlessExternCall(const llvm::CallBase& call) -> bool;
  /// Whether \p value is, on every path, something \p loop loaded or \p variable itself.
  static auto isBorrowedInLoop(llvm::Value* value, const llvm::PHINode* variable,
                               const llvm::Loop& loop) -> bool;
  auto borrowLoopCarriedReferences(llvm::Function& fn) -> bool;
  auto eliminateLocalArcPairs(llvm::Function& fn) -> bool;
  static auto isStrConcatCall(const llvm::Instruction& inst) -> bool;
  /// Whether \p a and \p b are one value, or two reads of one field or variable in a block.
  static auto isSameReference(llvm::Value* a, llvm::Value* b) -> bool;
  /// Appends in place where `s + t` is followed by the release of a uniquely referenced `s`.
  static auto appendToUniqueStrings(llvm::Function& fn) -> bool;

  llvm::DenseMap<const llvm::Function*, bool> cannotRelease;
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
