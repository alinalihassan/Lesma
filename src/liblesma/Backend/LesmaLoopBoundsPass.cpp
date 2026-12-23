#include "LesmaLoopBoundsPass.h"

#include <cstdint>
#include <vector>

#include <llvm/ADT/APInt.h>
#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Analysis/AliasAnalysis.h>
#include <llvm/Analysis/DomTreeUpdater.h>
#include <llvm/Analysis/Loads.h>
#include <llvm/Analysis/LoopAccessAnalysis.h>
#include <llvm/Analysis/LoopInfo.h>
#include <llvm/Analysis/MemoryLocation.h>
#include <llvm/Analysis/ScalarEvolution.h>
#include <llvm/Analysis/ScalarEvolutionExpressions.h>
#include <llvm/Analysis/SimplifyQuery.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/MDBuilder.h>
#include <llvm/IR/Metadata.h>
#include <llvm/IR/Module.h>
#include <llvm/Transforms/Scalar/LoopPassManager.h>
#include <llvm/Transforms/Utils/BasicBlockUtils.h>
#include <llvm/Transforms/Utils/Cloning.h>
#include <llvm/Transforms/Utils/LoopUtils.h>
#include <llvm/Transforms/Utils/LoopVersioning.h>
#include <llvm/Transforms/Utils/ScalarEvolutionExpander.h>
#include <llvm/Transforms/Utils/ValueMapper.h>

namespace lesma {

struct HoistableBoundsCheck {
  llvm::BasicBlock* exitingBB = nullptr;
  llvm::BasicBlock* okBB = nullptr;
  llvm::BasicBlock* failBB = nullptr;
  const llvm::SCEV* startScev = nullptr;
  int64_t step = 0;
  llvm::Value* lenVal = nullptr;
  // Non-null when `lenVal` is still inside the loop (after an earlier bounds check) and must be
  // materialized in the preheader guard from `lenLoad` (and optionally `storageLoad`).
  llvm::LoadInst* lenLoad = nullptr;
  llvm::LoadInst* storageLoad = nullptr;
  llvm::Value* storageObjPtr = nullptr; // Loop-invariant `list<T>*` (base of `storageLoad` GEP)
  int64_t storageFieldOffset = 0;
  int64_t lenFieldOffset = 0;
  // The buffer `lenLoad` reads is not known to exist before the loop: the guard tests it.
  bool guardsNull = false;
};

static constexpr const char* BOUNDS_VERSIONED_MD = "lesma.bounds.versioned";
static constexpr const char* DEFER_UNROLL_MD = "lesma.defer.unroll";
static constexpr unsigned MAX_LOOP_INSTS = 350U;
static constexpr unsigned MAX_ALIAS_CHECKS = 16U;

static auto hasLoopMetadataTag(const llvm::Loop& loop, llvm::StringRef tag) -> bool {
  llvm::MDNode* id = loop.getLoopID();
  if (id == nullptr) {
    return false;
  }
  for (unsigned i = 1U; i < id->getNumOperands(); ++i) {
    if (auto* md = llvm::dyn_cast<llvm::MDNode>(id->getOperand(i));
        md != nullptr && md->getNumOperands() >= 1U) {
      if (auto* str = llvm::dyn_cast<llvm::MDString>(md->getOperand(0));
          str != nullptr && str->getString() == tag) {
        return true;
      }
    }
  }
  return false;
}

static auto markLoopVersioned(llvm::Loop& loop) -> void {
  llvm::LLVMContext& ctx = loop.getHeader()->getContext();
  llvm::MDNode* tag = llvm::MDNode::get(ctx, llvm::MDString::get(ctx, BOUNDS_VERSIONED_MD));
  llvm::MDNode* newId = llvm::makePostTransformationMetadata(ctx, loop.getLoopID(), {}, {tag});
  loop.setLoopID(newId);
}

static auto markColdFallbackLoop(llvm::Loop& loop) -> void {
  llvm::LLVMContext& ctx = loop.getHeader()->getContext();
  llvm::MDNode* verTag = llvm::MDNode::get(ctx, llvm::MDString::get(ctx, BOUNDS_VERSIONED_MD));
  llvm::MDNode* noUnroll =
      llvm::MDNode::get(ctx, llvm::MDString::get(ctx, "llvm.loop.unroll.disable"));
  llvm::MDNode* noVec = llvm::MDNode::get(
      ctx, {llvm::MDString::get(ctx, "llvm.loop.vectorize.enable"),
            llvm::ConstantAsMetadata::get(llvm::ConstantInt::getFalse(ctx))});
  llvm::MDNode* newId =
      llvm::makePostTransformationMetadata(ctx, loop.getLoopID(), {}, {verTag, noUnroll, noVec});
  loop.setLoopID(newId);
}

static auto markDeferUnrollUntilVectorize(llvm::Loop& loop) -> void {
  llvm::LLVMContext& ctx = loop.getHeader()->getContext();
  llvm::MDNode* deferTag = llvm::MDNode::get(ctx, llvm::MDString::get(ctx, DEFER_UNROLL_MD));
  llvm::MDNode* noUnroll =
      llvm::MDNode::get(ctx, llvm::MDString::get(ctx, "llvm.loop.unroll.disable"));
  llvm::MDNode* newId =
      llvm::makePostTransformationMetadata(ctx, loop.getLoopID(), {}, {deferTag, noUnroll});
  loop.setLoopID(newId);
}

static auto clearDeferredUnrollRecursive(llvm::Loop& loop) -> bool {
  bool changed = false;
  if (hasLoopMetadataTag(loop, DEFER_UNROLL_MD)) {
    llvm::LLVMContext& ctx = loop.getHeader()->getContext();
    llvm::MDNode* newId = llvm::makePostTransformationMetadata(
        ctx, loop.getLoopID(), {DEFER_UNROLL_MD, "llvm.loop.unroll.disable"}, {});
    loop.setLoopID(newId);
    changed = true;
  }
  for (llvm::Loop* sub : loop.getSubLoops()) {
    changed |= clearDeferredUnrollRecursive(*sub);
  }
  return changed;
}

auto LesmaClearDeferredUnrollPass::run(llvm::Function& fn, llvm::FunctionAnalysisManager& fam)
    -> llvm::PreservedAnalyses {
  llvm::LoopInfo& li = fam.getResult<llvm::LoopAnalysis>(fn);
  for (llvm::Loop* top : li) {
    clearDeferredUnrollRecursive(*top);
  }
  return llvm::PreservedAnalyses::all();
}

/// The block that every case of \p choice goes to, when it only computes a few cheap values on the
/// way to where the default goes; null otherwise.
static auto cheapCaseBlock(llvm::SwitchInst& choice) -> llvm::BasicBlock* {
  constexpr unsigned MAX_CASES = 4;
  constexpr unsigned MAX_INSTRUCTIONS = 3;
  if (choice.getNumCases() == 0 || choice.getNumCases() > MAX_CASES) {
    return nullptr;
  }
  llvm::BasicBlock* const taken = choice.case_begin()->getCaseSuccessor();
  llvm::BasicBlock* const after = choice.getDefaultDest();
  bool const isDetour =
      taken != after && taken != choice.getParent() &&
      taken->getUniquePredecessor() == choice.getParent() && taken->getSingleSuccessor() == after &&
      !taken->hasAddressTaken() && !llvm::isa<llvm::PHINode>(taken->front()) &&
      taken->size() <= MAX_INSTRUCTIONS + 1U;
  bool const isCheap = isDetour && llvm::all_of(*taken, [](const llvm::Instruction& inst) {
    return inst.isTerminator() ||
           (!inst.mayReadOrWriteMemory() && !inst.isIntDivRem() &&
            !llvm::isa<llvm::CallBase>(inst) && llvm::isSafeToSpeculativelyExecute(&inst));
  });
  bool const isOneBlock = isCheap && llvm::all_of(choice.cases(), [&](const auto& one) {
    return one.getCaseSuccessor() == taken;
  });
  return isOneBlock ? taken : nullptr;
}

auto LesmaSwitchToSelectPass::run(llvm::Function& fn, llvm::FunctionAnalysisManager& fam)
    -> llvm::PreservedAnalyses {
  llvm::LoopInfo& li = fam.getResult<llvm::LoopAnalysis>(fn);
  llvm::SmallVector<llvm::SwitchInst*, 4> found;
  for (llvm::BasicBlock& block : fn) {
    auto* choice = llvm::dyn_cast_or_null<llvm::SwitchInst>(block.getTerminatorOrNull());
    llvm::Loop* const loop = choice != nullptr ? li.getLoopFor(&block) : nullptr;
    if (loop != nullptr && loop->isInnermost() && cheapCaseBlock(*choice) != nullptr &&
        loop->contains(choice->getDefaultDest())) {
      found.push_back(choice);
    }
  }
  for (llvm::SwitchInst* choice : found) {
    llvm::BasicBlock* const block = choice->getParent();
    llvm::BasicBlock* const taken = choice->case_begin()->getCaseSuccessor();
    llvm::BasicBlock* const after = choice->getDefaultDest();
    llvm::IRBuilder<> builder(choice);
    llvm::Value* matches = nullptr;
    for (const auto& one : choice->cases()) {
      llvm::Value* const equal = builder.CreateICmpEQ(choice->getCondition(), one.getCaseValue());
      matches = matches == nullptr ? equal : builder.CreateOr(matches, equal);
    }
    for (llvm::Instruction& inst : llvm::make_early_inc_range(*taken)) {
      if (!inst.isTerminator()) {
        // What held only on the way through the block (nuw, a range) no longer does.
        inst.dropPoisonGeneratingAnnotations();
        inst.moveBefore(choice->getIterator());
      }
    }
    for (llvm::PHINode& phi : after->phis()) {
      llvm::Value* const chosen = phi.getIncomingValueForBlock(taken);
      llvm::Value* const other = phi.getIncomingValueForBlock(block);
      if (chosen != other) {
        phi.setIncomingValueForBlock(block, builder.CreateSelect(matches, chosen, other));
      }
    }
    builder.CreateBr(after);
    choice->eraseFromParent();
    llvm::DeleteDeadBlock(taken);
  }
  return found.empty() ? llvm::PreservedAnalyses::all() : llvm::PreservedAnalyses::none();
}

static auto hasTbaaTagName(const llvm::Instruction* inst, llvm::StringRef tagName) -> bool {
  if (inst == nullptr) {
    return false;
  }
  llvm::MDNode* tbaa = inst->getMetadata(llvm::LLVMContext::MD_tbaa);
  if (tbaa == nullptr || tbaa->getNumOperands() < 1U) {
    return false;
  }
  auto* typeNode = llvm::dyn_cast<llvm::MDNode>(tbaa->getOperand(0));
  if (typeNode == nullptr || typeNode->getNumOperands() < 1U) {
    return false;
  }
  auto* str = llvm::dyn_cast<llvm::MDString>(typeNode->getOperand(0));
  return str != nullptr && str->getString() == tagName;
}

static auto isUnmodifiedInLoop(const llvm::Loop& loop, const llvm::LoadInst* ld,
                               llvm::AAResults& aa) -> bool {
  llvm::MemoryLocation loc = llvm::MemoryLocation::get(ld);
  for (llvm::BasicBlock* bb : loop.blocks()) {
    for (llvm::Instruction& inst : *bb) {
      if (inst.mayWriteToMemory() && llvm::isModSet(aa.getModRefInfo(&inst, loc))) {
        return false;
      }
    }
  }
  return true;
}

static auto stripConstByteOffset(llvm::Value* ptr, const llvm::DataLayout& dl, int64_t& byteOffset)
    -> llvm::Value* {
  llvm::APInt offset(dl.getIndexSizeInBits(ptr->getType()->getPointerAddressSpace()), 0);
  llvm::Value* base = ptr->stripAndAccumulateConstantOffsets(dl, offset, /*AllowNonInbounds=*/true);
  if (offset.getActiveBits() > 63U) {
    return nullptr;
  }
  byteOffset = offset.getSExtValue();
  return base;
}

static auto isColdBoundsFailBlock(const llvm::BasicBlock* bb) -> bool {
  if (bb == nullptr) {
    return false;
  }
  if (!llvm::isa<llvm::UnreachableInst>(bb->getTerminator())) {
    return false;
  }
  // Bounds-fail blocks are tiny cold error+exit stubs with no successors.
  unsigned count = 0U;
  for (const llvm::Instruction& inst : *bb) {
    if (++count > 12U) {
      return false;
    }
    if (llvm::isa<llvm::PHINode>(&inst)) {
      return false;
    }
  }
  return true;
}

/// A buffer header of no elements, for a guard to read when the loop's own buffer is null.
static auto emptyBufferHeader(llvm::Module& mod) -> llvm::Constant* {
  constexpr const char* NAME = "lesma.bounds.empty";
  if (auto* existing = mod.getNamedGlobal(NAME)) {
    return existing;
  }
  auto* type = llvm::ArrayType::get(llvm::Type::getInt64Ty(mod.getContext()), 3U);
  auto* header = new llvm::GlobalVariable(mod, type, /*isConstant=*/true,
                                          llvm::GlobalValue::PrivateLinkage,
                                          llvm::Constant::getNullValue(type), NAME);
  header->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
  header->setAlignment(llvm::Align(8));
  return header;
}

static auto extractBoundsCheck(llvm::Loop& loop, llvm::BasicBlock* eb,
                               llvm::LoopStandardAnalysisResults& lar, llvm::Instruction* guardPt,
                               HoistableBoundsCheck& out) -> bool {
  llvm::ScalarEvolution& se = lar.SE;
  const llvm::DataLayout& dl = eb->getModule()->getDataLayout();
  auto* br = llvm::dyn_cast<llvm::CondBrInst>(eb->getTerminator());
  if (br == nullptr) {
    return false;
  }
  llvm::BasicBlock* succ0 = br->getSuccessor(0);
  llvm::BasicBlock* succ1 = br->getSuccessor(1);
  bool okOnTrue = false;
  llvm::BasicBlock* okBB = nullptr;
  llvm::BasicBlock* failBB = nullptr;
  if (loop.contains(succ0) && !loop.contains(succ1) && isColdBoundsFailBlock(succ1)) {
    okOnTrue = true;
    okBB = succ0;
    failBB = succ1;
  } else if (loop.contains(succ1) && !loop.contains(succ0) && isColdBoundsFailBlock(succ0)) {
    okOnTrue = false;
    okBB = succ1;
    failBB = succ0;
  } else {
    return false;
  }

  auto* cmp = llvm::dyn_cast<llvm::ICmpInst>(br->getCondition());
  if (cmp == nullptr) {
    return false;
  }
  llvm::ICmpInst::Predicate pred = cmp->getPredicate();
  if (!okOnTrue) {
    pred = llvm::ICmpInst::getInversePredicate(pred);
  }

  // Normalize to a check implied by `idx <u len` (for all iterations).
  // IndVarSimplify may rewrite `idx <u len` into `idx != len` or `idx <s len` (when len >= 0).
  llvm::Value* idxVal = nullptr;
  llvm::Value* lenVal = nullptr;
  if (pred == llvm::ICmpInst::ICMP_ULT) {
    idxVal = cmp->getOperand(0);
    lenVal = cmp->getOperand(1);
  } else if (pred == llvm::ICmpInst::ICMP_UGT) {
    idxVal = cmp->getOperand(1);
    lenVal = cmp->getOperand(0);
  } else if (pred == llvm::ICmpInst::ICMP_SLT) {
    idxVal = cmp->getOperand(0);
    lenVal = cmp->getOperand(1);
    if (!se.isKnownNonNegative(se.getSCEV(lenVal))) {
      return false;
    }
  } else if (pred == llvm::ICmpInst::ICMP_SGT) {
    idxVal = cmp->getOperand(1);
    lenVal = cmp->getOperand(0);
    if (!se.isKnownNonNegative(se.getSCEV(lenVal))) {
      return false;
    }
  } else if (pred == llvm::ICmpInst::ICMP_NE) {
    llvm::Value* op0 = cmp->getOperand(0);
    llvm::Value* op1 = cmp->getOperand(1);
    bool inv0 = loop.isLoopInvariant(op0);
    bool inv1 = loop.isLoopInvariant(op1);
    if (inv1 && !inv0) {
      idxVal = op0;
      lenVal = op1;
    } else if (inv0 && !inv1) {
      idxVal = op1;
      lenVal = op0;
    } else {
      return false;
    }
  } else {
    return false;
  }

  if (!idxVal->getType()->isIntegerTy(64) || !lenVal->getType()->isIntegerTy(64)) {
    return false;
  }

  llvm::LoadInst* lenLoad = nullptr;
  llvm::LoadInst* storageLoad = nullptr;
  llvm::Value* storageObjPtr = nullptr;
  int64_t storageFieldOffset = 0;
  int64_t lenFieldOffset = 0;

  if (!loop.isLoopInvariant(lenVal)) {
    // LICM cannot speculatively hoist `list.len` past an earlier bounds check when `list.storage`
    // lost `!dereferenceable` on speculative hoisting. Recognize invariant `lesma.list.header`
    // length loads (and their `lesma.list.storage` base load) directly.
    auto* ld = llvm::dyn_cast<llvm::LoadInst>(lenVal);
    if (ld == nullptr || !hasTbaaTagName(ld, "lesma.list.header") ||
        !isUnmodifiedInLoop(loop, ld, lar.AA)) {
      return false;
    }
    int64_t lenOff = 0;
    llvm::Value* storageBase = stripConstByteOffset(ld->getPointerOperand(), dl, lenOff);
    if (storageBase == nullptr || lenOff < 0 || lenOff > 16) {
      return false;
    }
    llvm::SimplifyQuery sq(dl, &lar.TLI, &lar.DT, &lar.AC, guardPt);
    if (loop.isLoopInvariant(storageBase)) {
      // `storageBase` is already hoisted; since `ld` is tagged `lesma.list.header`, `storageBase`
      // is a `__buffer<T>` header (always 24 bytes when non-null). Check non-null or deref.
      // Otherwise the guard reads the length through a pointer it has tested (`guardsNull`).
      out.guardsNull =
          !(hasTbaaTagName(llvm::dyn_cast<llvm::LoadInst>(storageBase), "lesma.list.storage") ||
            llvm::isKnownNonZero(storageBase, sq) ||
            llvm::isDereferenceableAndAlignedPointer(ld->getPointerOperand(), ld->getType(),
                                                     ld->getAlign(), sq, /*IgnoreFree=*/true));
      lenLoad = ld;
      lenFieldOffset = lenOff;
    } else {
      auto* sld = llvm::dyn_cast<llvm::LoadInst>(storageBase);
      if (sld == nullptr || !hasTbaaTagName(sld, "lesma.list.storage") ||
          !isUnmodifiedInLoop(loop, sld, lar.AA)) {
        return false;
      }
      int64_t stOff = 0;
      llvm::Value* listObj = stripConstByteOffset(sld->getPointerOperand(), dl, stOff);
      if (listObj == nullptr || !loop.isLoopInvariant(listObj) || stOff < 0 || stOff > 64) {
        return false;
      }
      // Verify `listObj + stOff` is dereferenceable at `guardPt` (guaranteed for non-optional
      // class params/fields/allocations). IgnoreFree is safe because `listObj` is live into the
      // loop and `isUnmodifiedInLoop` verified no call/store in the loop can free it.
      llvm::APInt sizeAp(dl.getIndexSizeInBits(listObj->getType()->getPointerAddressSpace()),
                         static_cast<uint64_t>(stOff) + 8U);
      if (!llvm::isDereferenceableAndAlignedPointer(listObj, llvm::Align(8), sizeAp, sq,
                                                    /*IgnoreFree=*/true)) {
        return false;
      }
      lenLoad = ld;
      storageLoad = sld;
      storageObjPtr = listObj;
      storageFieldOffset = stOff;
      lenFieldOffset = lenOff;
    }
  }

  const llvm::SCEV* idxScev = se.getSCEV(idxVal);
  const llvm::SCEV* startScev = nullptr;
  int64_t step = 0;
  if (se.isLoopInvariant(idxScev, &loop)) {
    startScev = idxScev;
    step = 0;
  } else if (auto* ar = llvm::dyn_cast<llvm::SCEVAddRecExpr>(idxScev);
             ar != nullptr && ar->getLoop() == &loop && ar->isAffine()) {
    auto* stepC = llvm::dyn_cast<llvm::SCEVConstant>(ar->getStepRecurrence(se));
    if (stepC == nullptr) {
      return false;
    }
    const llvm::APInt& stepAp = stepC->getAPInt();
    if (stepAp.getBitWidth() > 64U || stepAp.isMinSignedValue()) {
      return false;
    }
    step = stepAp.getSExtValue();
    startScev = ar->getStart();
    if (!se.isLoopInvariant(startScev, &loop)) {
      return false;
    }
  } else {
    return false;
  }

  out.exitingBB = eb;
  out.okBB = okBB;
  out.failBB = failBB;
  out.startScev = startScev;
  out.step = step;
  out.lenVal = lenVal;
  out.lenLoad = lenLoad;
  out.storageLoad = storageLoad;
  out.storageObjPtr = storageObjPtr;
  out.storageFieldOffset = storageFieldOffset;
  out.lenFieldOffset = lenFieldOffset;
  return true;
}

static auto mapOrOriginal(llvm::Value* val, const llvm::ValueToValueMapTy& vmap) -> llvm::Value* {
  auto it = vmap.find(val);
  return it != vmap.end() ? static_cast<llvm::Value*>(it->second) : val;
}

auto LesmaLoopBoundsPass::run(llvm::Loop& loop, llvm::LoopAnalysisManager& /*lam*/,
                              llvm::LoopStandardAnalysisResults& lar, llvm::LPMUpdater& updater)
    -> llvm::PreservedAnalyses {
  // Only run in the MSSA-free loop pipeline (LateLoopOptimizations) on innermost simplified loops.
  if (lar.MSSA != nullptr || !loop.isInnermost()) {
    return llvm::PreservedAnalyses::all();
  }
  if (hasLoopMetadataTag(loop, BOUNDS_VERSIONED_MD)) {
    return llvm::PreservedAnalyses::all();
  }

  llvm::BasicBlock* preheader = loop.getLoopPreheader();
  llvm::BasicBlock* latch = loop.getLoopLatch();
  if (preheader == nullptr || latch == nullptr || !loop.isRotatedForm()) {
    return llvm::PreservedAnalyses::all();
  }

  // Keep code size bounded.
  unsigned instCount = 0U;
  for (llvm::BasicBlock* bb : loop.blocks()) {
    instCount += static_cast<unsigned>(bb->size());
    if (instCount > MAX_LOOP_INSTS) {
      return llvm::PreservedAnalyses::all();
    }
  }

  llvm::SmallVector<llvm::BasicBlock*, 8> exitingBlocks;
  loop.getExitingBlocks(exitingBlocks);
  if (exitingBlocks.size() < 2U) {
    return llvm::PreservedAnalyses::all();
  }

  llvm::BasicBlock* normalExitingBB = nullptr;
  llvm::BasicBlock* normalExitBB = nullptr;
  std::vector<HoistableBoundsCheck> checks;

  llvm::Instruction* guardInsertPt = preheader->getTerminator();
  for (llvm::BasicBlock* eb : exitingBlocks) {
    HoistableBoundsCheck check;
    if (extractBoundsCheck(loop, eb, lar, guardInsertPt, check)) {
      checks.push_back(check);
      continue;
    }
    // Otherwise this must be the unique normal loop exit (from the latch).
    if (normalExitingBB != nullptr || eb != latch) {
      return llvm::PreservedAnalyses::all();
    }
    auto* br = llvm::dyn_cast<llvm::CondBrInst>(eb->getTerminator());
    if (br == nullptr) {
      return llvm::PreservedAnalyses::all();
    }
    llvm::BasicBlock* s0 = br->getSuccessor(0);
    llvm::BasicBlock* s1 = br->getSuccessor(1);
    if (loop.contains(s0) && !loop.contains(s1)) {
      normalExitingBB = eb;
      normalExitBB = s1;
    } else if (loop.contains(s1) && !loop.contains(s0)) {
      normalExitingBB = eb;
      normalExitBB = s0;
    } else {
      return llvm::PreservedAnalyses::all();
    }
  }

  if (checks.empty() || normalExitingBB == nullptr || normalExitBB == nullptr) {
    return llvm::PreservedAnalyses::all();
  }

  // Verify LCSSA: every value defined in `loop` and used outside must only be used by PHIs in
  // `normalExitBB` (which must have `normalExitingBB` as its only predecessor from `loop`).
  for (llvm::BasicBlock* pred : llvm::predecessors(normalExitBB)) {
    if (loop.contains(pred) && pred != normalExitingBB) {
      return llvm::PreservedAnalyses::all();
    }
  }
  for (llvm::BasicBlock* bb : loop.blocks()) {
    for (llvm::Instruction& inst : *bb) {
      for (llvm::User* user : inst.users()) {
        auto* userInst = llvm::dyn_cast<llvm::Instruction>(user);
        if (userInst == nullptr) {
          return llvm::PreservedAnalyses::all();
        }
        if (loop.contains(userInst->getParent())) {
          continue;
        }
        if (!llvm::isa<llvm::PHINode>(userInst) || userInst->getParent() != normalExitBB) {
          return llvm::PreservedAnalyses::all();
        }
      }
    }
  }

  // Compute the exact backedge-taken count of the normal latch exit (ignoring cold bounds exits).
  const llvm::SCEV* btcScev = lar.SE.getExitCount(&loop, normalExitingBB);
  if (llvm::isa<llvm::SCEVCouldNotCompute>(btcScev) || !btcScev->getType()->isIntegerTy() ||
      btcScev->getType()->getIntegerBitWidth() > 64U) {
    return llvm::PreservedAnalyses::all();
  }

  llvm::Module* mod = preheader->getModule();
  llvm::SCEVExpander expander(lar.SE, "lesma.bounds");
  llvm::Instruction* insertPt = preheader->getTerminator();

  // Check expandability of BTC and every start SCEV at the preheader before modifying any IR.
  if (!expander.isSafeToExpandAt(btcScev, insertPt)) {
    return llvm::PreservedAnalyses::all();
  }
  for (const HoistableBoundsCheck& c : checks) {
    if (!expander.isSafeToExpandAt(c.startScev, insertPt)) {
      return llvm::PreservedAnalyses::all();
    }
  }

  // Build the combined overflow-safe bounds guard in the preheader (soon to become guardBB).
  llvm::IRBuilder<> builder(insertPt);
  llvm::Type* i64Ty = builder.getInt64Ty();
  llvm::Value* btcRaw = expander.expandCodeFor(btcScev, btcScev->getType(), insertPt);
  llvm::Value* btcVal =
      btcRaw->getType() == i64Ty ? btcRaw : builder.CreateZExt(btcRaw, i64Ty, "bounds.btc");

  struct GuardKey {
    const llvm::SCEV* start;
    int64_t step;
    llvm::Value* len;
  };
  llvm::SmallVector<GuardKey, 8> emittedGuards;
  llvm::DenseMap<llvm::Value*, llvm::Value*> hoistedStorageByObj;
  llvm::DenseMap<llvm::Value*, llvm::Value*> hoistedLenByStorage;
  llvm::Value* guardCond = builder.getTrue();

  for (const HoistableBoundsCheck& c : checks) {
    llvm::Value* lenVal = c.lenVal;
    if (c.lenLoad != nullptr) {
      llvm::Value* storageVal = nullptr;
      if (c.storageLoad != nullptr) {
        auto it = hoistedStorageByObj.find(c.storageObjPtr);
        if (it != hoistedStorageByObj.end()) {
          storageVal = it->second;
        } else {
          llvm::Value* sPtr = builder.CreateInBoundsPtrAdd(
              c.storageObjPtr, builder.getInt64(static_cast<uint64_t>(c.storageFieldOffset)),
              "bounds.storage.ptr");
          auto* sLd = builder.CreateLoad(builder.getPtrTy(), sPtr, "bounds.storage");
          sLd->setAlignment(c.storageLoad->getAlign());
          sLd->copyMetadata(*c.storageLoad);
          storageVal = sLd;
          hoistedStorageByObj[c.storageObjPtr] = storageVal;
        }
      } else {
        int64_t unusedOff = 0;
        storageVal = stripConstByteOffset(c.lenLoad->getPointerOperand(), mod->getDataLayout(),
                                          unusedOff);
        if (c.guardsNull) {
          // Nothing says the buffer exists before the loop reads it (argument promotion passes
          // `list.storage` itself, without what its load knew). A buffer that is not null is a
          // whole header, so one that is null is read as an empty header instead: its length of
          // zero fails the guard, and the loop with its checks runs.
          llvm::Value* exists = builder.CreateIsNotNull(storageVal, "bounds.storage.exists");
          storageVal = builder.CreateSelect(exists, storageVal, emptyBufferHeader(*mod),
                                            "bounds.storage.safe");
        }
      }
      auto lit = hoistedLenByStorage.find(storageVal);
      if (lit != hoistedLenByStorage.end()) {
        lenVal = lit->second;
      } else {
        llvm::Value* lPtr = builder.CreateInBoundsPtrAdd(
            storageVal, builder.getInt64(static_cast<uint64_t>(c.lenFieldOffset)),
            "bounds.len.ptr");
        auto* lLd = builder.CreateLoad(i64Ty, lPtr, "bounds.len");
        lLd->setAlignment(c.lenLoad->getAlign());
        lLd->copyMetadata(*c.lenLoad);
        lenVal = lLd;
        hoistedLenByStorage[storageVal] = lenVal;
      }
    }

    bool duplicate = false;
    for (const GuardKey& k : emittedGuards) {
      if (k.start == c.startScev && k.step == c.step && k.len == lenVal) {
        duplicate = true;
        break;
      }
    }
    if (duplicate) {
      continue;
    }
    emittedGuards.push_back({c.startScev, c.step, lenVal});

    llvm::Value* startVal = expander.expandCodeFor(c.startScev, i64Ty, insertPt);
    llvm::Value* cStart = builder.CreateICmpULT(startVal, lenVal, "bounds.start.ok");
    llvm::Value* checkOk = cStart;

    if (c.step > 0) {
      llvm::Value* rem = builder.CreateSub(lenVal, startVal, "bounds.rem");
      if (c.step == 1) {
        llvm::Value* cEnd = builder.CreateICmpULT(btcVal, rem, "bounds.end.ok");
        checkOk = builder.CreateAnd(cStart, cEnd, "bounds.ok");
      } else {
        llvm::Function* umulFn =
            llvm::Intrinsic::getOrInsertDeclaration(mod, llvm::Intrinsic::umul_with_overflow, {i64Ty});
        llvm::Value* mulRes =
            builder.CreateCall(umulFn, {btcVal, builder.getInt64(static_cast<uint64_t>(c.step))});
        llvm::Value* span = builder.CreateExtractValue(mulRes, 0, "bounds.span");
        llvm::Value* ovf = builder.CreateExtractValue(mulRes, 1, "bounds.ovf");
        llvm::Value* noOvf = builder.CreateNot(ovf, "bounds.noovf");
        llvm::Value* cEnd = builder.CreateICmpULT(span, rem, "bounds.end.ok");
        checkOk = builder.CreateAnd(cStart, builder.CreateAnd(noOvf, cEnd), "bounds.ok");
      }
    } else if (c.step < 0) {
      uint64_t absStep = static_cast<uint64_t>(-c.step);
      if (absStep == 1U) {
        llvm::Value* cEnd = builder.CreateICmpULE(btcVal, startVal, "bounds.end.ok");
        checkOk = builder.CreateAnd(cStart, cEnd, "bounds.ok");
      } else {
        llvm::Function* umulFn =
            llvm::Intrinsic::getOrInsertDeclaration(mod, llvm::Intrinsic::umul_with_overflow, {i64Ty});
        llvm::Value* mulRes = builder.CreateCall(umulFn, {btcVal, builder.getInt64(absStep)});
        llvm::Value* span = builder.CreateExtractValue(mulRes, 0, "bounds.span");
        llvm::Value* ovf = builder.CreateExtractValue(mulRes, 1, "bounds.ovf");
        llvm::Value* noOvf = builder.CreateNot(ovf, "bounds.noovf");
        llvm::Value* cEnd = builder.CreateICmpULE(span, startVal, "bounds.end.ok");
        checkOk = builder.CreateAnd(cStart, builder.CreateAnd(noOvf, cEnd), "bounds.ok");
      }
    }

    guardCond =
        guardCond == builder.getTrue() ? checkOk : builder.CreateAnd(guardCond, checkOk, "bounds.all");
  }

  // Split preheader into guardBB -> fastPH -> header.
  llvm::BasicBlock* guardBB = preheader;
  llvm::BasicBlock* fastPH =
      llvm::SplitBlock(guardBB, guardBB->getTerminator(), &lar.DT, &lar.LI, nullptr, "bounds.fast.ph");

  // Clone the original loop (with its bounds checks intact) into slowLoop.
  llvm::ValueToValueMapTy vmap;
  llvm::SmallVector<llvm::BasicBlock*, 16> clonedBlocks;
  llvm::Loop* slowLoop = llvm::cloneLoopWithPreheader(
      normalExitBB, guardBB, &loop, vmap, ".bounds.slow", &lar.LI, &lar.DT, clonedBlocks);
  llvm::remapInstructionsInBlocks(clonedBlocks, vmap);
  llvm::BasicBlock* slowPH = slowLoop->getLoopPreheader();
  auto* slowNormalExitingBB = llvm::cast<llvm::BasicBlock>(vmap[normalExitingBB]);

  // Create dedicated exit blocks fastExit -> normalExitBB and slowExit -> normalExitBB so both
  // loops stay in LoopSimplify + LCSSA form.
  llvm::Function* fn = guardBB->getParent();
  llvm::Loop* parentLoop = loop.getParentLoop();
  auto* fastExit = llvm::BasicBlock::Create(fn->getContext(), "bounds.fast.exit", fn, normalExitBB);
  auto* slowExit = llvm::BasicBlock::Create(fn->getContext(), "bounds.slow.exit", fn, normalExitBB);
  if (parentLoop != nullptr) {
    parentLoop->addBasicBlockToLoop(fastExit, lar.LI);
    parentLoop->addBasicBlockToLoop(slowExit, lar.LI);
  }
  llvm::UncondBrInst::Create(normalExitBB, fastExit);
  llvm::UncondBrInst::Create(normalExitBB, slowExit);

  // Wire guardBB -> (fastPH | slowPH).
  guardBB->getTerminator()->eraseFromParent();
  builder.SetInsertPoint(guardBB);
  auto* guardBr = builder.CreateCondBr(guardCond, fastPH, slowPH);
  llvm::MDBuilder mdb(fn->getContext());
  guardBr->setMetadata(llvm::LLVMContext::MD_prof, mdb.createBranchWeights(1000, 1));

  // Redirect normal exits through fastExit and slowExit.
  normalExitingBB->getTerminator()->replaceSuccessorWith(normalExitBB, fastExit);
  slowNormalExitingBB->getTerminator()->replaceSuccessorWith(normalExitBB, slowExit);

  // Maintain LCSSA PHIs across fastExit / slowExit / normalExitBB.
  for (llvm::PHINode& phi : normalExitBB->phis()) {
    int idx = phi.getBasicBlockIndex(normalExitingBB);
    if (idx < 0) {
      continue;
    }
    llvm::Value* fastIn = phi.getIncomingValue(static_cast<unsigned>(idx));
    llvm::Value* slowIn = mapOrOriginal(fastIn, vmap);

    auto* fastPhi = llvm::PHINode::Create(phi.getType(), 1U, phi.getName() + ".fast",
                                          fastExit->getFirstInsertionPt());
    fastPhi->addIncoming(fastIn, normalExitingBB);

    auto* slowPhi = llvm::PHINode::Create(phi.getType(), 1U, phi.getName() + ".slow",
                                          slowExit->getFirstInsertionPt());
    slowPhi->addIncoming(slowIn, slowNormalExitingBB);

    phi.setIncomingBlock(static_cast<unsigned>(idx), fastExit);
    phi.setIncomingValue(static_cast<unsigned>(idx), fastPhi);
    phi.addIncoming(slowPhi, slowExit);
  }

  // Drop every hoisted bounds check from the fast loop (`loop`), leaving slowLoop unchanged.
  llvm::DomTreeUpdater dtu(lar.DT, llvm::DomTreeUpdater::UpdateStrategy::Lazy);
  dtu.applyUpdates({
      {llvm::DominatorTree::Delete, normalExitingBB, normalExitBB},
      {llvm::DominatorTree::Insert, normalExitingBB, fastExit},
      {llvm::DominatorTree::Insert, fastExit, normalExitBB},
      {llvm::DominatorTree::Insert, slowNormalExitingBB, slowExit},
      {llvm::DominatorTree::Insert, slowExit, normalExitBB},
  });

  for (const HoistableBoundsCheck& c : checks) {
    c.exitingBB->getTerminator()->eraseFromParent();
    llvm::UncondBrInst::Create(c.okBB, c.exitingBB);
    auto* slowEB = llvm::cast<llvm::BasicBlock>(vmap[c.exitingBB]);
    dtu.applyUpdates({
        {llvm::DominatorTree::Delete, c.exitingBB, c.failBB},
        {llvm::DominatorTree::Insert, slowEB, c.failBB},
    });
  }
  dtu.flush();

  markLoopVersioned(loop);
  markColdFallbackLoop(*slowLoop);
  updater.addSiblingLoops(slowLoop);

  // Restore `!tbaa "lesma.list.header"` on preheader `list.data.ptr` loads that LICM speculatively
  // hoisted from a bounds-checked block (LLVM's `dropUBImplyingAttrsAndMetadata` strips `!tbaa`,
  // which then blocks outer-loop LICM from hoisting `list.data.ptr` and outer-loop unswitching
  // from hoisting the alias checks). Because every `__buffer<T>` header (the base of a
  // `lesma.list.header` length load) unconditionally holds `{ptr data, i64 len, i64 cap}`, a
  // `ptr` load at byte offset 0 of that header always has TBAA tag `lesma.list.header`.
  {
    llvm::SmallPtrSet<llvm::Value*, 8> knownHeaders;
    llvm::MDNode* headerTbaa = nullptr;
    const llvm::DataLayout& dl = mod->getDataLayout();
    for (const HoistableBoundsCheck& c : checks) {
      llvm::LoadInst* lld = c.lenLoad != nullptr ? c.lenLoad : llvm::dyn_cast<llvm::LoadInst>(c.lenVal);
      if (lld == nullptr || !hasTbaaTagName(lld, "lesma.list.header")) {
        continue;
      }
      headerTbaa = lld->getMetadata(llvm::LLVMContext::MD_tbaa);
      int64_t lenOff = 0;
      llvm::Value* hdr = stripConstByteOffset(lld->getPointerOperand(), dl, lenOff);
      if (hdr != nullptr && lenOff == 8) {
        knownHeaders.insert(hdr);
      }
    }
    if (headerTbaa != nullptr && !knownHeaders.empty()) {
      for (llvm::BasicBlock* bb : loop.blocks()) {
        for (llvm::Instruction& inst : *bb) {
          llvm::Value* memPtr = nullptr;
          if (auto* l = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
            if (hasTbaaTagName(l, "lesma.list.elem")) {
              memPtr = l->getPointerOperand();
            }
          } else if (auto* s = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
            if (hasTbaaTagName(s, "lesma.list.elem")) {
              memPtr = s->getPointerOperand();
            }
          }
          if (memPtr == nullptr) {
            continue;
          }
          llvm::Value* base = llvm::getUnderlyingObject(memPtr);
          auto* dataLd = llvm::dyn_cast<llvm::LoadInst>(base);
          if (dataLd != nullptr && dataLd->getType()->isPointerTy() &&
              dataLd->getMetadata(llvm::LLVMContext::MD_tbaa) == nullptr) {
            int64_t off = 0;
            llvm::Value* hdr = stripConstByteOffset(dataLd->getPointerOperand(), dl, off);
            if (hdr != nullptr && off == 0 && knownHeaders.contains(hdr)) {
              dataLd->setMetadata(llvm::LLVMContext::MD_tbaa, headerTbaa);
            }
          }
        }
      }
    }
  }

  // Now that all hoisted bounds checks are gone from `fastLoop` (`loop`), hoist loop-invariant
  // list storage/header loads (and their GEPs) from unconditionally-executed blocks into `fastPH`
  // so every `list.elem.ptr` becomes an affine SCEV over a loop-invariant base pointer before
  // `LoopAccessInfo` / `LoopVersioning` analyzes the loop.
  if (llvm::BasicBlock* curFastPH = loop.getLoopPreheader(); curFastPH != nullptr) {
    llvm::Instruction* phTerm = curFastPH->getTerminator();
    for (unsigned round = 0U; round < 4U; ++round) {
      llvm::SmallVector<llvm::Instruction*, 16> toHoist;
      for (llvm::BasicBlock* bb : loop.blocks()) {
        if (!lar.DT.dominates(bb, normalExitingBB)) {
          continue;
        }
        for (llvm::Instruction& inst : *bb) {
          bool allInv = true;
          for (llvm::Value* op : inst.operands()) {
            if (!loop.isLoopInvariant(op)) {
              allInv = false;
              break;
            }
          }
          if (!allInv) {
            continue;
          }
          if (llvm::isa<llvm::GetElementPtrInst>(&inst)) {
            toHoist.push_back(&inst);
          } else if (auto* ld = llvm::dyn_cast<llvm::LoadInst>(&inst)) {
            if ((hasTbaaTagName(ld, "lesma.list.storage") ||
                 hasTbaaTagName(ld, "lesma.list.header")) &&
                isUnmodifiedInLoop(loop, ld, lar.AA)) {
              toHoist.push_back(ld);
            }
          }
        }
      }
      if (toHoist.empty()) {
        break;
      }
      for (llvm::Instruction* inst : toHoist) {
        lar.SE.forgetValue(inst);
        inst->moveBefore(phTerm->getIterator());
      }
    }
  }

  // Merge trivial single-predecessor blocks inside `fastLoop` (created by dropping bounds branches)
  // so `LoopAccessInfo` sees a clean loop body.
  {
    llvm::SmallVector<llvm::BasicBlock*, 8> mergeCandidates;
    for (const HoistableBoundsCheck& c : checks) {
      if (c.okBB != loop.getHeader()) {
        mergeCandidates.push_back(c.okBB);
      }
    }
    for (llvm::BasicBlock* bb : mergeCandidates) {
      llvm::BasicBlock* pred = bb->getSinglePredecessor();
      if (pred != nullptr && pred != bb && loop.contains(pred) &&
          pred->getSingleSuccessor() == bb) {
        llvm::MergeBlockIntoPredecessor(bb, &dtu, &lar.LI);
      }
    }
  }
  dtu.flush();

  // Forget stale SCEV info for `loop` (its exit structure and hoisted pointers just simplified!).
  lar.SE.forgetBlockAndLoopDispositions();
  lar.SE.forgetTopmostLoop(&loop);
  for (llvm::BasicBlock* bb : loop.blocks()) {
    for (llvm::Instruction& inst : *bb) {
      lar.SE.forgetValue(&inst);
    }
  }
  lar.SE.forgetBlockAndLoopDispositions();

  // Immediately run LLVM's LoopVersioning on the now-single-exit fast loop to emit runtime
  // pointer-aliasing checks and `!alias.scope` / `!noalias` metadata across distinct list buffers.
  if (loop.getLoopPreheader() != nullptr && loop.getExitBlock() != nullptr) {
    llvm::ScalarEvolution freshSE(*fn, lar.TLI, lar.AC, lar.DT, lar.LI);
    llvm::LoopAccessInfo lai(&loop, &freshSE, &lar.TTI, &lar.TLI, &lar.AA, &lar.DT, &lar.LI,
                             &lar.AC);
    const llvm::RuntimePointerChecking* rtCheck = lai.getRuntimePointerChecking();
    if (rtCheck != nullptr && rtCheck->Need && !rtCheck->getChecks().empty() &&
        rtCheck->getChecks().size() <= MAX_ALIAS_CHECKS) {
      llvm::LoopVersioning lv(lai, rtCheck->getChecks(), &loop, &lar.LI, &lar.DT, &freshSE);
      lv.versionLoop();
      lv.annotateLoopWithNoAlias();
      markLoopVersioned(loop);
      if (lai.canVectorizeMemory()) {
        markDeferUnrollUntilVectorize(loop);
      }
      if (llvm::Loop* nonVer = lv.getNonVersionedLoop(); nonVer != nullptr) {
        markColdFallbackLoop(*nonVer);
        updater.addSiblingLoops(nonVer);
      }
      lar.SE.forgetTopmostLoop(&loop);
      lar.SE.forgetBlockAndLoopDispositions();
    } else if (lai.canVectorizeMemory()) {
      markDeferUnrollUntilVectorize(loop);
    }
  }

  return llvm::getLoopPassPreservedAnalyses();
}

} // namespace lesma
