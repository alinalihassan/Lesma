#include "LesmaArcOptPass.h"

#include <cstdint>
#include <optional>
#include <vector>

#include <llvm/ADT/DenseMap.h>
#include <llvm/ADT/DenseSet.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Analysis/LoopInfo.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DataLayout.h>
#include <llvm/IR/Dominators.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/InstIterator.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/IntrinsicInst.h>
#include <llvm/IR/MDBuilder.h>
#include <llvm/IR/Metadata.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Value.h>
#include <llvm/Support/Casting.h>
#include <llvm/TargetParser/Triple.h>
#include <llvm/Analysis/CFG.h>
#include <llvm/Transforms/Scalar/SROA.h>
#include <llvm/Transforms/Utils/BasicBlockUtils.h>
#include <llvm/Transforms/Utils/Cloning.h>
#include <llvm/Transforms/Utils/PromoteMemToReg.h>

using namespace lesma;

namespace {

constexpr uint64_t MAX_STACK_PROMOTE_BYTES = 4096U;
constexpr int64_t ARC_HEADER_BYTES = 16;
constexpr int64_t ARC_DESTROY_FN_OFFSET = 8;

/// Check if \p inst is a call to `malloc(constSize)` and return its byte size.
auto getConstMallocSize(const llvm::Value* v) -> std::optional<uint64_t> {
  const auto* cb = llvm::dyn_cast_if_present<llvm::CallBase>(v);
  if (cb == nullptr) {
    return std::nullopt;
  }
  const llvm::Function* callee = cb->getCalledFunction();
  if (callee == nullptr || callee->getName() != "malloc" || cb->arg_size() != 1U) {
    return std::nullopt;
  }
  const auto* sizeConst = llvm::dyn_cast<llvm::ConstantInt>(cb->getArgOperand(0));
  if (sizeConst == nullptr || sizeConst->isNegative() || sizeConst->getZExtValue() == 0U) {
    return std::nullopt;
  }
  return sizeConst->getZExtValue();
}

/// Check if \p cb is a call to `free(ptr)`.
auto isFreeCall(const llvm::CallBase* cb) -> bool {
  if (cb == nullptr) {
    return false;
  }
  const llvm::Function* callee = cb->getCalledFunction();
  return callee != nullptr && callee->getName() == "free" && cb->arg_size() == 1U;
}

/// Find the unique constant destructor function stored at offset +8 of a `malloc` raw pointer.
auto findInstalledDestroyFn(llvm::CallBase* mallocCall, const llvm::DataLayout& dl)
    -> llvm::Function* {
  llvm::Function* installed = nullptr;
  llvm::SmallVector<llvm::Value*, 8> worklist{mallocCall};
  llvm::SmallPtrSet<llvm::Value*, 16> visited{mallocCall};

  while (!worklist.empty()) {
    llvm::Value* cur = worklist.pop_back_val();
    for (llvm::User* u : cur->users()) {
      if (auto* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(u)) {
        if (visited.insert(gep).second) {
          worklist.push_back(gep);
        }
        continue;
      }
      if (auto* bc = llvm::dyn_cast<llvm::BitCastInst>(u)) {
        if (visited.insert(bc).second) {
          worklist.push_back(bc);
        }
        continue;
      }
      if (auto* si = llvm::dyn_cast<llvm::StoreInst>(u)) {
        if (si->getPointerOperand() != cur) {
          continue;
        }
        llvm::APInt offset(64, 0, true);
        const llvm::Value* base =
            si->getPointerOperand()->stripAndAccumulateConstantOffsets(dl, offset, true);
        if (base == mallocCall && offset.getSExtValue() == ARC_DESTROY_FN_OFFSET) {
          auto* fn = llvm::dyn_cast<llvm::Function>(si->getValueOperand());
          if (fn == nullptr) {
            return nullptr; // non-constant destructor stored
          }
          if (installed != nullptr && installed != fn) {
            return nullptr; // conflicting destructors
          }
          installed = fn;
        }
      }
    }
  }
  return installed;
}

/// Trace an ARC payload pointer back to its underlying `malloc` roots (each at offset +16).
auto collectArcMallocRoots(llvm::Value* payload, const llvm::DataLayout& dl,
                           llvm::SmallVectorImpl<llvm::CallBase*>& outRoots) -> bool {
  llvm::SmallVector<std::pair<llvm::Value*, int64_t>, 8> worklist{{payload, 0}};
  llvm::SmallPtrSet<llvm::Value*, 16> visited;

  while (!worklist.empty()) {
    auto [cur, accOffset] = worklist.pop_back_val();
    llvm::APInt stepOff(64, 0, true);
    llvm::Value* stripped = cur->stripAndAccumulateConstantOffsets(dl, stepOff, true);
    int64_t const totalOff = accOffset + stepOff.getSExtValue();

    if (llvm::isa<llvm::ConstantPointerNull>(stripped) || llvm::isa<llvm::UndefValue>(stripped)) {
      continue; // null cannot reach destroy block
    }
    if (!visited.insert(stripped).second) {
      continue;
    }
    if (auto* cb = llvm::dyn_cast<llvm::CallBase>(stripped)) {
      if (getConstMallocSize(cb).has_value() && totalOff == ARC_HEADER_BYTES) {
        outRoots.push_back(cb);
        continue;
      }
      return false;
    }
    if (auto* phi = llvm::dyn_cast<llvm::PHINode>(stripped)) {
      for (llvm::Value* inc : phi->incoming_values()) {
        worklist.emplace_back(inc, totalOff);
      }
      continue;
    }
    if (auto* sel = llvm::dyn_cast<llvm::SelectInst>(stripped)) {
      worklist.emplace_back(sel->getTrueValue(), totalOff);
      worklist.emplace_back(sel->getFalseValue(), totalOff);
      continue;
    }
    return false;
  }
  return !outRoots.empty();
}

/// Step 1: Devirtualize indirect calls to ARC destructors loaded from `payload - 8`.
auto devirtualizeArcDestructors(llvm::Function& fn, const llvm::DataLayout& dl) -> bool {
  bool changed = false;
  llvm::SmallVector<llvm::CallBase*, 8> directDestroyCalls;

  for (llvm::BasicBlock& bb : fn) {
    for (llvm::Instruction& inst : bb) {
      auto* cb = llvm::dyn_cast<llvm::CallBase>(&inst);
      if (cb == nullptr || !cb->isIndirectCall() || cb->arg_size() != 1U) {
        continue;
      }
      auto* loadFn = llvm::dyn_cast<llvm::LoadInst>(cb->getCalledOperand());
      if (loadFn == nullptr) {
        continue;
      }
      llvm::Value* payload = cb->getArgOperand(0);
      llvm::APInt loadOff(64, 0, true);
      llvm::Value* loadBase =
          loadFn->getPointerOperand()->stripAndAccumulateConstantOffsets(dl, loadOff, true);
      llvm::APInt argOff(64, 0, true);
      llvm::Value* argBase = payload->stripAndAccumulateConstantOffsets(dl, argOff, true);
      if (loadBase != argBase || (loadOff.getSExtValue() - argOff.getSExtValue()) != -8) {
        continue;
      }

      llvm::SmallVector<llvm::CallBase*, 4> roots;
      if (!collectArcMallocRoots(payload, dl, roots)) {
        continue;
      }
      llvm::Function* commonDestroy = nullptr;
      bool ok = true;
      for (llvm::CallBase* root : roots) {
        llvm::Function* d = findInstalledDestroyFn(root, dl);
        if (d == nullptr || (commonDestroy != nullptr && commonDestroy != d)) {
          ok = false;
          break;
        }
        commonDestroy = d;
      }
      if (!ok || commonDestroy == nullptr) {
        continue;
      }
      cb->setCalledOperand(commonDestroy);
      directDestroyCalls.push_back(cb);
      changed = true;
    }
  }

  // Inline trivial direct ARC destructors (e.g. plain classes whose destructor is just `free`).
  for (llvm::CallBase* cb : directDestroyCalls) {
    llvm::Function* callee = cb->getCalledFunction();
    if (callee != nullptr && !callee->isDeclaration() && callee->getInstructionCount() <= 16U) {
      llvm::InlineFunctionInfo ifi;
      llvm::InlineFunction(*cb, ifi);
    }
  }
  return changed;
}

/// Step 2: Promote non-escaping constant-size `malloc`/`free` components (including loop-carried
/// single-PHI components via ping-pong stack slots) to stack `alloca`s.
auto promoteNonEscapingAllocs(llvm::Function& fn, const llvm::DataLayout& dl) -> bool {
  llvm::SmallVector<llvm::CallBase*, 8> allMallocs;
  for (llvm::BasicBlock& bb : fn) {
    for (llvm::Instruction& inst : bb) {
      if (auto* cb = llvm::dyn_cast<llvm::CallBase>(&inst)) {
        if (auto sz = getConstMallocSize(cb); sz.has_value() && *sz <= MAX_STACK_PROMOTE_BYTES) {
          allMallocs.push_back(cb);
        }
      }
    }
  }
  if (allMallocs.empty()) {
    return false;
  }

  llvm::DominatorTree dt(fn);
  llvm::LoopInfo li(dt);

  bool changed = false;
  llvm::SmallPtrSet<llvm::CallBase*, 16> processedMallocs;

  for (llvm::CallBase* seed : allMallocs) {
    if (processedMallocs.contains(seed)) {
      continue;
    }

    // Discover the closed connected component of values (mallocs, GEPs, PHIs, Selects) and check
    // escape conditions simultaneously.
    llvm::SmallPtrSet<llvm::Value*, 32> compValues;
    llvm::SmallVector<llvm::Value*, 32> worklist;
    llvm::SmallPtrSet<llvm::CallBase*, 8> compMallocs;
    llvm::SmallPtrSet<llvm::CallBase*, 8> compFrees;
    llvm::SmallPtrSet<llvm::CallInst*, 8> compCalls;
    llvm::SmallVector<llvm::PHINode*, 4> loopCarriedPhis;
    llvm::SmallPtrSet<llvm::PHINode*, 8> seenLoopPhis;
    llvm::DenseMap<llvm::Value*, int64_t> offsetFromRaw;

    auto addValue = [&](llvm::Value* v, int64_t off) -> bool {
      if (auto it = offsetFromRaw.find(v); it != offsetFromRaw.end()) {
        return it->second == off; // consistent offset required
      }
      offsetFromRaw[v] = off;
      compValues.insert(v);
      worklist.push_back(v);
      return true;
    };

    addValue(seed, 0);
    compMallocs.insert(seed);
    bool escapes = false;

    while (!worklist.empty() && !escapes) {
      llvm::Value* cur = worklist.pop_back_val();
      const int64_t curOff = offsetFromRaw[cur];

      for (llvm::Use& use : cur->uses()) {
        llvm::User* user = use.getUser();
        if (auto* load = llvm::dyn_cast<llvm::LoadInst>(user)) {
          if (load->isVolatile() || load->isAtomic()) {
            escapes = true;
            break;
          }
          continue;
        }
        if (auto* store = llvm::dyn_cast<llvm::StoreInst>(user)) {
          // Only storing INTO the object is safe; storing the object's address elsewhere escapes.
          if (store->getPointerOperand() != cur || store->getValueOperand() == cur ||
              store->isVolatile() || store->isAtomic()) {
            escapes = true;
            break;
          }
          continue;
        }
        if (auto* gep = llvm::dyn_cast<llvm::GetElementPtrInst>(user)) {
          if (gep->getPointerOperand() != cur) {
            escapes = true;
            break;
          }
          llvm::APInt step(64, 0, true);
          if (!gep->accumulateConstantOffset(dl, step)) {
            escapes = true;
            break;
          }
          if (!addValue(gep, curOff + step.getSExtValue())) {
            escapes = true;
            break;
          }
          continue;
        }
        if (auto* bc = llvm::dyn_cast<llvm::BitCastInst>(user)) {
          if (!addValue(bc, curOff)) {
            escapes = true;
            break;
          }
          continue;
        }
        if (auto* icmp = llvm::dyn_cast<llvm::ICmpInst>(user)) {
          // Pointer comparison (e.g., null check) does not escape.
          (void) icmp;
          continue;
        }
        if (auto* mem = llvm::dyn_cast<llvm::MemIntrinsic>(user)) {
          // memset/memcpy/memmove on the object's own memory does not escape its address.
          // Must clear `tail` when promoting malloc -> alloca, since LLVM's `tail` forbids
          // accessing caller allocas!
          compCalls.insert(mem);
          continue;
        }
        if (auto* phi = llvm::dyn_cast<llvm::PHINode>(user)) {
          if (!addValue(phi, curOff)) {
            escapes = true;
            break;
          }
          // Pull in all other incoming values of this PHI to ensure the component is closed.
          for (unsigned i = 0; i < phi->getNumIncomingValues(); ++i) {
            llvm::Value* inc = phi->getIncomingValue(i);
            if (llvm::isa<llvm::ConstantPointerNull>(inc) || llvm::isa<llvm::UndefValue>(inc)) {
              continue;
            }
            if (compValues.contains(inc)) {
              if (offsetFromRaw[inc] != curOff) {
                escapes = true;
                break;
              }
              continue;
            }
            // Strip constant GEP back to root to see if it's another malloc or PHI/Select.
            llvm::APInt incOff(64, 0, true);
            llvm::Value* root = inc->stripAndAccumulateConstantOffsets(dl, incOff, true);
            if (auto sz = getConstMallocSize(root);
                sz.has_value() && *sz <= MAX_STACK_PROMOTE_BYTES) {
              auto* mcb = llvm::cast<llvm::CallBase>(root);
              if (incOff.getSExtValue() != curOff) {
                escapes = true;
                break;
              }
              compMallocs.insert(mcb);
              if (!addValue(mcb, 0)) {
                escapes = true;
                break;
              }
            } else if (llvm::isa<llvm::PHINode>(root) || llvm::isa<llvm::SelectInst>(root)) {
              if (!addValue(root, curOff - incOff.getSExtValue())) {
                escapes = true;
                break;
              }
            } else {
              escapes = true;
              break;
            }
          }
          if (!escapes && li.isLoopHeader(phi->getParent())) {
            llvm::Loop* loop = li.getLoopFor(phi->getParent());
            bool hasBackedge = false;
            for (unsigned i = 0; i < phi->getNumIncomingValues(); ++i) {
              if (loop != nullptr && loop->contains(phi->getIncomingBlock(i))) {
                hasBackedge = true;
                break;
              }
            }
            if (hasBackedge && seenLoopPhis.insert(phi).second) {
              loopCarriedPhis.push_back(phi);
            }
          }
          continue;
        }
        if (auto* sel = llvm::dyn_cast<llvm::SelectInst>(user)) {
          if (use.getOperandNo() == 0U) {
            escapes = true;
            break;
          }
          if (!addValue(sel, curOff)) {
            escapes = true;
            break;
          }
          for (llvm::Value* arm : {sel->getTrueValue(), sel->getFalseValue()}) {
            if (llvm::isa<llvm::ConstantPointerNull>(arm) || llvm::isa<llvm::UndefValue>(arm) ||
                compValues.contains(arm)) {
              continue;
            }
            llvm::APInt armOff(64, 0, true);
            llvm::Value* root = arm->stripAndAccumulateConstantOffsets(dl, armOff, true);
            if (auto sz = getConstMallocSize(root);
                sz.has_value() && *sz <= MAX_STACK_PROMOTE_BYTES &&
                armOff.getSExtValue() == curOff) {
              auto* mcb = llvm::cast<llvm::CallBase>(root);
              compMallocs.insert(mcb);
              if (!addValue(mcb, 0)) {
                escapes = true;
                break;
              }
            } else {
              escapes = true;
              break;
            }
          }
          continue;
        }
        if (auto* cb = llvm::dyn_cast<llvm::CallBase>(user)) {
          if (isFreeCall(cb) && curOff == 0) {
            compFrees.insert(cb);
            continue;
          }
          if (auto* intr = llvm::dyn_cast<llvm::IntrinsicInst>(cb)) {
            if (intr->isLifetimeStartOrEnd()) {
              compCalls.insert(intr);
              continue;
            }
          }
          escapes = true;
          break;
        }
        escapes = true;
        break;
      }
    }

    for (llvm::CallBase* m : compMallocs) {
      processedMallocs.insert(m);
    }
    if (escapes || compMallocs.empty()) {
      continue;
    }

    // Compute maximum byte size across the component.
    uint64_t maxSize = 0U;
    for (llvm::CallBase* m : compMallocs) {
      maxSize = std::max(maxSize, *getConstMallocSize(m));
    }

    llvm::BasicBlock& entryBB = fn.getEntryBlock();
    llvm::IRBuilder<> entryBuilder(&entryBB, entryBB.getFirstInsertionPt());
    auto* byteArrayTy = llvm::ArrayType::get(entryBuilder.getInt8Ty(), maxSize);

    if (loopCarriedPhis.empty()) {
      // Case A: Non-loop-carried allocations: promote each malloc directly to a stack alloca.
      for (llvm::CallInst* ci : compCalls) {
        ci->setTailCallKind(llvm::CallInst::TCK_None);
      }
      for (llvm::CallBase* m : compMallocs) {
        auto* slot = entryBuilder.CreateAlloca(byteArrayTy, nullptr, "arc.stack");
        slot->setAlignment(llvm::Align(8));
        m->replaceAllUsesWith(slot);
        m->eraseFromParent();
      }
      for (llvm::CallBase* f : compFrees) {
        f->eraseFromParent();
      }
      changed = true;
      continue;
    }

    if (loopCarriedPhis.size() == 1U) {
      // Case B: Single loop-carried PHI (e.g. `acc = acc.add(Point(1, 2))`).
      // Promote using 2 ping-pong stack slots when at most 1 malloc inside the loop feeds the
      // loop backedge (guarantees at most 2 live objects simultaneously, so zero aliasing!).
      llvm::PHINode* loopPhi = loopCarriedPhis.front();
      llvm::Loop* loop = li.getLoopFor(loopPhi->getParent());
      if (loop == nullptr) {
        continue;
      }
      llvm::SmallVector<llvm::CallBase*, 4> inLoopMallocs;
      llvm::SmallVector<llvm::CallBase*, 4> outLoopMallocs;
      for (llvm::CallBase* m : compMallocs) {
        if (loop->contains(m->getParent())) {
          inLoopMallocs.push_back(m);
        } else {
          outLoopMallocs.push_back(m);
        }
      }
      if (inLoopMallocs.size() != 1U) {
        continue;
      }
      llvm::CallBase* loopMalloc = inLoopMallocs.front();
      // Verify the loop-carried PHI dominates the loop malloc so we can inspect which slot is
      // currently live in loopPhi.
      if (!dt.dominates(loopPhi, loopMalloc)) {
        continue;
      }

      for (llvm::CallInst* ci : compCalls) {
        ci->setTailCallKind(llvm::CallInst::TCK_None);
      }
      auto* slot0 = entryBuilder.CreateAlloca(byteArrayTy, nullptr, "arc.pingpong.0");
      slot0->setAlignment(llvm::Align(8));
      auto* slot1 = entryBuilder.CreateAlloca(byteArrayTy, nullptr, "arc.pingpong.1");
      slot1->setAlignment(llvm::Align(8));

      for (llvm::CallBase* m : outLoopMallocs) {
        m->replaceAllUsesWith(slot0);
        m->eraseFromParent();
      }

      // Check whether every backedge of loopPhi comes unconditionally from loopMalloc
      // (and every entry edge from outside the loop comes from outLoopMallocs / slot0).
      // When so, slot0 and slot1 alternate strictly every iteration, so an `i1` toggle PHI
      // (`xor %t, true`) simplifies to a constant after 2x loop unrolling, letting SROA
      // completely scalarize both stack slots into pure CPU registers!
      bool strictAlternation = true;
      for (unsigned i = 0; i < loopPhi->getNumIncomingValues(); ++i) {
        llvm::BasicBlock* pred = loopPhi->getIncomingBlock(i);
        llvm::Value* inc = loopPhi->getIncomingValue(i);
        llvm::APInt off(64, 0, true);
        llvm::Value* root = inc->stripAndAccumulateConstantOffsets(dl, off, true);
        if (loop->contains(pred)) {
          if (root != loopMalloc) {
            strictAlternation = false;
            break;
          }
        } else {
          if (root != slot0 && !llvm::isa<llvm::ConstantPointerNull>(root) &&
              !llvm::isa<llvm::UndefValue>(root)) {
            strictAlternation = false;
            break;
          }
        }
      }

      llvm::IRBuilder<> atMalloc(loopMalloc);
      llvm::Value* nextSlot = nullptr;
      if (strictAlternation) {
        auto* i1Ty = llvm::Type::getInt1Ty(fn.getContext());
        auto* togglePhi = llvm::PHINode::Create(i1Ty, loopPhi->getNumIncomingValues(),
                                                "arc.pp.toggle", loopPhi->getIterator());
        llvm::Value* toggleNext = atMalloc.CreateXor(togglePhi, atMalloc.getTrue(),
                                                     "arc.pp.toggle.next");
        for (unsigned i = 0; i < loopPhi->getNumIncomingValues(); ++i) {
          llvm::BasicBlock* pred = loopPhi->getIncomingBlock(i);
          togglePhi->addIncoming(loop->contains(pred) ? toggleNext
                                                      : static_cast<llvm::Value*>(atMalloc.getFalse()),
                                 pred);
        }
        nextSlot = atMalloc.CreateSelect(togglePhi, slot0, slot1, "arc.pp.next");
      } else {
        const int64_t phiOff = offsetFromRaw[loopPhi];
        llvm::Value* phiRaw =
            phiOff == 0 ? static_cast<llvm::Value*>(loopPhi)
                        : atMalloc.CreateGEP(atMalloc.getInt8Ty(), loopPhi,
                                             atMalloc.getInt64(-phiOff), "arc.pp.raw");
        llvm::Value* isSlot0 = atMalloc.CreateICmpEQ(phiRaw, slot0, "arc.pp.is0");
        nextSlot = atMalloc.CreateSelect(isSlot0, slot1, slot0, "arc.pp.next");
      }
      loopMalloc->replaceAllUsesWith(nextSlot);
      loopMalloc->eraseFromParent();

      for (llvm::CallBase* f : compFrees) {
        f->eraseFromParent();
      }
      // Tag the loop for 2x unrolling so the ping-pong `slot0 <-> slot1` alternation constant-folds
      // away and LLVM's SROAPass promotes all fields of both slots into pure CPU registers!
      if (llvm::BasicBlock* latch = loop->getLoopLatch()) {
        if (llvm::Instruction* term = latch->getTerminator()) {
          llvm::LLVMContext& ctx = fn.getContext();
          llvm::MDNode* unrollCount = llvm::MDNode::get(
              ctx, {llvm::MDString::get(ctx, "llvm.loop.unroll.count"),
                    llvm::ConstantAsMetadata::get(llvm::ConstantInt::get(
                        llvm::Type::getInt32Ty(ctx), 2))});
          llvm::MDNode* tempId = llvm::MDNode::getDistinct(ctx, {});
          llvm::MDNode* loopId = llvm::MDNode::getDistinct(ctx, {tempId, unrollCount});
          loopId->replaceOperandWith(0, loopId);
          term->setMetadata(llvm::LLVMContext::MD_loop, loopId);
        }
      }
      changed = true;
    }
  }

  return changed;
}

auto isArcRetainCall(const llvm::Instruction& inst) -> bool {
  const auto* cb = llvm::dyn_cast<llvm::CallBase>(&inst);
  if (cb == nullptr || cb->arg_size() != 1U) {
    return false;
  }
  const llvm::Function* callee = cb->getCalledFunction();
  return callee != nullptr && callee->getName() == "__lesma_arc_retain";
}

auto isArcReleaseCall(const llvm::Instruction& inst) -> bool {
  const auto* cb = llvm::dyn_cast<llvm::CallBase>(&inst);
  if (cb == nullptr || cb->arg_size() != 1U) {
    return false;
  }
  const llvm::Function* callee = cb->getCalledFunction();
  return callee != nullptr && callee->getName() == "__lesma_arc_release";
}

auto isCalleeEffectivelyReadOnly(const llvm::CallBase* cb) -> bool {
  if (cb->onlyReadsMemory() || cb->doesNotAccessMemory()) {
    return true;
  }
  const llvm::Function* callee = cb->getCalledFunction();
  if (callee == nullptr || callee->isDeclaration()) {
    return false;
  }
  unsigned count = 0U;
  for (const llvm::BasicBlock& bb : *callee) {
    for (const llvm::Instruction& inst : bb) {
      if (++count > 24U) {
        return false;
      }
      if (llvm::isa<llvm::CallBase>(&inst) || llvm::isa<llvm::AtomicRMWInst>(&inst) ||
          llvm::isa<llvm::AtomicCmpXchgInst>(&inst)) {
        return false;
      }
      if (const auto* st = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        if (!llvm::isa<llvm::AllocaInst>(st->getPointerOperand()->stripInBoundsConstantOffsets()) ||
            st->isVolatile() || st->isAtomic()) {
          return false;
        }
      }
    }
  }
  return true;
}

auto isPureAllocOrReadOnlyCall(const llvm::CallBase* cb) -> bool {
  if (isCalleeEffectivelyReadOnly(cb)) {
    return true;
  }
  if (const auto* intr = llvm::dyn_cast<llvm::IntrinsicInst>(cb)) {
    if (intr->isLifetimeStartOrEnd()) {
      return true;
    }
  }
  const llvm::Function* callee = cb->getCalledFunction();
  if (callee == nullptr) {
    return false;
  }
  llvm::StringRef const name = callee->getName();
  return name == "malloc" || name == "calloc" || name == "__lesma_rt_str_new" ||
         name == "__lesma_rt_str_from_i64" || name == "__lesma_rt_str_lit_i64" ||
         name == "__lesma_rt_str_concat2" || name == "__lesma_rt_str_tolower" ||
         name == "__lesma_rt_str_toupper" || name == "__lesma_rt_str_join" ||
         name == "__lesma_str_literal";
}

// Pass 1 of LesmaArcCallOptPass (Swift ObjCARCOpt style): eliminate redundant same-block
// `__lesma_arc_retain(p)` + `__lesma_arc_release(p)` pairs when no intervening instruction can
// release an ARC object or drop refcounts.
auto eliminateLocalArcPairs(llvm::Function& fn) -> bool {
  bool changed = false;
  llvm::SmallVector<llvm::CallBase*, 16> toErase;

  for (llvm::BasicBlock& bb : fn) {
    llvm::DenseMap<llvm::Value*, llvm::SmallVector<llvm::CallBase*, 2>> activeRetains;
    for (llvm::Instruction& inst : bb) {
      if (isArcRetainCall(inst)) {
        auto* cb = llvm::cast<llvm::CallBase>(&inst);
        llvm::Value* key = cb->getArgOperand(0)->stripPointerCasts();
        activeRetains[key].push_back(cb);
        continue;
      }
      if (isArcReleaseCall(inst)) {
        auto* cb = llvm::cast<llvm::CallBase>(&inst);
        llvm::Value* key = cb->getArgOperand(0)->stripPointerCasts();
        if (auto it = activeRetains.find(key); it != activeRetains.end() && !it->second.empty()) {
          toErase.push_back(it->second.pop_back_val());
          toErase.push_back(cb);
          continue;
        }
        // Unmatched release can execute arbitrary destructors: invalidate all active retains.
        activeRetains.clear();
        continue;
      }
      if (auto* cb = llvm::dyn_cast<llvm::CallBase>(&inst)) {
        if (!isPureAllocOrReadOnlyCall(cb)) {
          activeRetains.clear();
        }
        continue;
      }
      if (llvm::isa<llvm::AtomicRMWInst>(&inst) || llvm::isa<llvm::AtomicCmpXchgInst>(&inst)) {
        activeRetains.clear();
        continue;
      }
      if (auto* st = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
        if (st->isVolatile() || st->isAtomic()) {
          activeRetains.clear();
        }
      }
    }
  }

  for (llvm::CallBase* cb : toErase) {
    cb->eraseFromParent();
    changed = true;
  }
  return changed;
}

} // namespace

auto LesmaArcCallOptPass::isHarmlessExternCall(const llvm::CallBase& call) -> bool {
  // A C function that takes no pointers can neither reach a Lesma object nor call back into
  // Lesma code (`sqrt`, `rand`). Every Lesma function's mangled name has a `:`.
  const llvm::Function* callee = call.getCalledFunction();
  if (callee == nullptr || !callee->isDeclaration() || callee->isVarArg() ||
      callee->getName().contains(':') || callee->getName().starts_with("__lesma")) {
    return false;
  }
  return llvm::none_of(callee->args(), [](const llvm::Argument& arg) -> bool {
    return arg.getType()->isPointerTy();
  });
}

auto LesmaArcCallOptPass::functionCannotRelease(const llvm::Function& fn, unsigned depth) -> bool {
  // LLVM infers `nofree` only for a function without a path to `free`, which every release has
  // (the destructor it may call).
  if (fn.getName() == "__lesma_arc_retain" || fn.hasFnAttribute(llvm::Attribute::NoFree) ||
      fn.onlyReadsMemory() || fn.doesNotAccessMemory()) {
    return true;
  }
  constexpr unsigned MAX_DEPTH = 3U;
  constexpr unsigned MAX_INSTRUCTIONS = 200U;
  if (fn.isDeclaration() || depth >= MAX_DEPTH) {
    return false;
  }
  if (auto known = cannotRelease.find(&fn); known != cannotRelease.end()) {
    return known->second;
  }
  cannotRelease[&fn] = false; // recursion: assume the worst
  unsigned count = 0U;
  for (const llvm::BasicBlock& bb : fn) {
    for (const llvm::Instruction& inst : bb) {
      if (++count > MAX_INSTRUCTIONS || !instructionCannotRelease(inst, depth + 1U)) {
        return false;
      }
    }
  }
  cannotRelease[&fn] = true;
  return true;
}

auto LesmaArcCallOptPass::instructionCannotRelease(const llvm::Instruction& inst, unsigned depth)
    -> bool {
  if (llvm::isa<llvm::AtomicRMWInst>(inst) || llvm::isa<llvm::AtomicCmpXchgInst>(inst)) {
    return false;
  }
  if (const auto* store = llvm::dyn_cast<llvm::StoreInst>(&inst)) {
    // Counts are only ever changed by the retain and release helpers at this point (they are
    // inlined later), so a plain store is data.
    return !store->isVolatile() && !store->isAtomic();
  }
  const auto* call = llvm::dyn_cast<llvm::CallBase>(&inst);
  if (call == nullptr) {
    return true;
  }
  if (isArcRetainCall(inst) || isPureAllocOrReadOnlyCall(call) ||
      llvm::isa<llvm::MemIntrinsic>(inst) || llvm::isa<llvm::DbgInfoIntrinsic>(inst) ||
      isHarmlessExternCall(*call)) {
    return true;
  }
  const llvm::Function* callee = call->getCalledFunction();
  return callee != nullptr && !callee->isIntrinsic() && functionCannotRelease(*callee, depth);
}

auto LesmaArcCallOptPass::isBorrowedInLoop(llvm::Value* value, const llvm::PHINode* variable,
                                           const llvm::Loop& loop) -> bool {
  llvm::SmallVector<llvm::Value*, 8> worklist{value};
  llvm::SmallPtrSet<llvm::Value*, 8> seen;
  while (!worklist.empty()) {
    llvm::Value* cur = worklist.pop_back_val()->stripPointerCasts();
    if (cur == variable || llvm::isa<llvm::ConstantPointerNull>(cur) || !seen.insert(cur).second) {
      continue;
    }
    auto* inst = llvm::dyn_cast<llvm::Instruction>(cur);
    if (inst == nullptr || !loop.contains(inst)) {
      return false;
    }
    if (llvm::isa<llvm::LoadInst>(inst)) {
      continue;
    }
    auto* phi = llvm::dyn_cast<llvm::PHINode>(inst);
    if (phi == nullptr) {
      return false;
    }
    for (llvm::Value* incoming : phi->incoming_values()) {
      worklist.push_back(incoming);
    }
  }
  return true;
}

auto LesmaArcCallOptPass::borrowLoopCarriedReferences(llvm::Function& fn) -> bool {
  // A reference variable assigned in a loop from something the loop reads (`let b = bodies[i]`,
  // the variable of `for v in list`) is retained, and its previous value released, on every pass.
  // When nothing in the loop can release an object, whatever the variable reads stays alive
  // without that: the loop borrows. The variable's count is put right where the loop is left
  // (retain what it holds then, release what it held on entry), so the code after the loop, and
  // an enclosing loop, see the counts they did before. Swift's OSSA borrows and its ARC loop
  // hoisting do the same.
  llvm::DominatorTree dt(fn);
  llvm::LoopInfo li(dt);
  if (li.empty()) {
    return false;
  }
  struct Borrow {
    llvm::CallBase* retain;
    llvm::CallBase* release;
    llvm::PHINode* variable;
    llvm::Value* entryValue;
  };
  bool changed = false;
  llvm::SmallVector<llvm::Loop*, 8> const loops = li.getLoopsInPreorder();
  // Inner loops first: what they put on their exits is what the enclosing loop matches.
  for (llvm::Loop* loop : llvm::reverse(loops)) {
    llvm::BasicBlock* header = loop->getHeader();
    llvm::BasicBlock* latch = loop->getLoopLatch();
    llvm::BasicBlock* preheader = loop->getLoopPreheader();
    if (latch == nullptr || preheader == nullptr) {
      continue;
    }
    llvm::SmallVector<llvm::CallBase*, 4> retains;
    llvm::SmallVector<llvm::CallBase*, 4> releases;
    bool safe = true;
    for (llvm::BasicBlock* bb : loop->blocks()) {
      for (llvm::Instruction& inst : *bb) {
        if (isArcReleaseCall(inst)) {
          releases.push_back(llvm::cast<llvm::CallBase>(&inst));
        } else if (isArcRetainCall(inst)) {
          retains.push_back(llvm::cast<llvm::CallBase>(&inst));
        } else if (!instructionCannotRelease(inst, 0U)) {
          safe = false;
          break;
        }
      }
      if (!safe) {
        break;
      }
    }
    if (!safe || releases.empty()) {
      continue;
    }
    // Every release must be a variable's previous value, paired with the retain of its next.
    auto runsOncePerPass = [&](const llvm::Instruction* inst) -> bool {
      return li.getLoopFor(inst->getParent()) == loop && dt.dominates(inst->getParent(), latch);
    };
    llvm::SmallVector<Borrow, 4> borrows;
    for (llvm::CallBase* release : releases) {
      auto* variable = llvm::dyn_cast<llvm::PHINode>(release->getArgOperand(0)->stripPointerCasts());
      if (variable == nullptr || variable->getParent() != header ||
          variable->getNumIncomingValues() != 2U || !runsOncePerPass(release)) {
        safe = false;
        break;
      }
      llvm::Value* next = variable->getIncomingValueForBlock(latch)->stripPointerCasts();
      auto* retain = llvm::find_if(retains, [&](const llvm::CallBase* candidate) -> bool {
        return candidate != nullptr && candidate->getArgOperand(0)->stripPointerCasts() == next &&
               runsOncePerPass(candidate);
      });
      if (retain == retains.end() || !isBorrowedInLoop(next, variable, *loop)) {
        safe = false;
        break;
      }
      borrows.push_back({.retain = *retain,
                         .release = release,
                         .variable = variable,
                         .entryValue = variable->getIncomingValueForBlock(preheader)});
      *retain = nullptr;
    }
    if (!safe) {
      continue;
    }
    // Where the loop is left: after both calls of a pass the variable holds its next value,
    // before both its previous one. A program that ends there needs neither.
    llvm::SmallVector<llvm::Loop::Edge, 4> exits;
    loop->getExitEdges(exits);
    llvm::erase_if(exits, [](const llvm::Loop::Edge& edge) -> bool {
      return llvm::isa<llvm::UnreachableInst>(edge.second->getTerminator());
    });
    for (const auto& [from, to] : exits) {
      if (to->getSinglePredecessor() == nullptr && !llvm::isCriticalEdge(from->getTerminator(), to)) {
        safe = false;
      }
      if (!llvm::isa<llvm::CondBrInst>(from->getTerminator()) || to->isEHPad()) {
        safe = false;
      }
      for (const Borrow& borrow : borrows) {
        if (dt.dominates(borrow.retain->getParent(), from) !=
            dt.dominates(borrow.release->getParent(), from)) {
          safe = false;
        }
      }
    }
    if (!safe) {
      continue;
    }
    for (const auto& [from, to] : exits) {
      llvm::BasicBlock* at = to;
      if (to->getSinglePredecessor() == nullptr) {
        at = llvm::SplitCriticalEdge(from, to, llvm::CriticalEdgeSplittingOptions(&dt, &li));
      }
      llvm::IRBuilder<> builder(at, at->getFirstInsertionPt());
      for (const Borrow& borrow : borrows) {
        bool const assigned = dt.dominates(borrow.retain->getParent(), from);
        builder.CreateCall(borrow.retain->getFunctionType(), borrow.retain->getCalledOperand(),
                           {assigned ? borrow.retain->getArgOperand(0) : borrow.variable});
      }
      // After the retains: an entry value's destructor may drop what the variable now holds.
      for (const Borrow& borrow : borrows) {
        if (!llvm::isa<llvm::ConstantPointerNull>(borrow.entryValue)) {
          builder.CreateCall(borrow.release->getFunctionType(), borrow.release->getCalledOperand(),
                             {borrow.entryValue});
        }
      }
    }
    for (const Borrow& borrow : borrows) {
      borrow.retain->eraseFromParent();
      borrow.release->eraseFromParent();
    }
    changed = true;
  }
  return changed;
}

auto LesmaArcCallOptPass::isStrConcatCall(const llvm::Instruction& inst) -> bool {
  const auto* call = llvm::dyn_cast<llvm::CallBase>(&inst);
  if (call == nullptr || call->arg_size() != 2U || !call->getType()->isPointerTy()) {
    return false;
  }
  const llvm::Function* callee = call->getCalledFunction();
  return callee != nullptr && callee->getName().starts_with("&base=>str::__operator_plus:");
}

auto LesmaArcCallOptPass::isSameReference(llvm::Value* a, llvm::Value* b) -> bool {
  a = a->stripPointerCasts();
  b = b->stripPointerCasts();
  if (a == b) {
    return true;
  }
  // Two reads of one field or module variable (the operand, then the value an assignment
  // releases): the caller checks that nothing is stored between them.
  auto* loadA = llvm::dyn_cast<llvm::LoadInst>(a);
  auto* loadB = llvm::dyn_cast<llvm::LoadInst>(b);
  if (loadA == nullptr || loadB == nullptr || loadA->isVolatile() || loadB->isVolatile() ||
      loadA->getParent() != loadB->getParent()) {
    return false;
  }
  llvm::Value* fromA = loadA->getPointerOperand()->stripPointerCasts();
  llvm::Value* fromB = loadB->getPointerOperand()->stripPointerCasts();
  if (fromA == fromB) {
    return true;
  }
  auto* gepA = llvm::dyn_cast<llvm::GetElementPtrInst>(fromA);
  auto* gepB = llvm::dyn_cast<llvm::GetElementPtrInst>(fromB);
  return gepA != nullptr && gepB != nullptr && gepA->isIdenticalTo(gepB);
}

auto LesmaArcCallOptPass::appendToUniqueStrings(llvm::Function& fn) -> bool {
  // `s = s + t`, `s += t` and the temporaries of `a + b + c`: the left string is released right
  // after the concatenation. When this code holds its only reference (count 1), nobody can see
  // the string change, so the runtime appends to it in place (growing its block geometrically)
  // instead of copying it: a string built piece by piece costs linear, not quadratic, time.
  // CPython does the same for `s += t`.
  struct Append {
    llvm::CallBase* concat;
    llvm::CallBase* release;
  };
  llvm::SmallVector<Append, 4> appends;
  for (llvm::BasicBlock& bb : fn) {
    for (llvm::Instruction& inst : bb) {
      if (!isArcReleaseCall(inst)) {
        continue;
      }
      auto* release = llvm::cast<llvm::CallBase>(&inst);
      llvm::Value* released = release->getArgOperand(0)->stripPointerCasts();
      // Back to the concatenation: only the release of its right operand, and the read of the
      // value being released, may lie between.
      llvm::CallBase* concat = nullptr;
      llvm::SmallVector<llvm::Value*, 2> releasedBetween;
      for (llvm::Instruction* at = release->getPrevNode(); at != nullptr; at = at->getPrevNode()) {
        if (isStrConcatCall(*at)) {
          concat = llvm::cast<llvm::CallBase>(at);
          break;
        }
        if (isArcReleaseCall(*at)) {
          releasedBetween.push_back(llvm::cast<llvm::CallBase>(at)->getArgOperand(0));
          continue;
        }
        if (at == released) {
          continue;
        }
        if (llvm::isa<llvm::CallBase>(at) || llvm::isa<llvm::LoadInst>(at) ||
            llvm::isa<llvm::StoreInst>(at) || at->mayHaveSideEffects() ||
            llvm::is_contained(at->operand_values(), released)) {
          break;
        }
      }
      if (concat == nullptr || concat == released ||
          !isSameReference(concat->getArgOperand(0), released)) {
        continue;
      }
      llvm::Value* left = concat->getArgOperand(0)->stripPointerCasts();
      llvm::Value* right = concat->getArgOperand(1)->stripPointerCasts();
      if (llvm::any_of(releasedBetween, [&](llvm::Value* value) -> bool {
            return value->stripPointerCasts() != right || isSameReference(value, left);
          })) {
        continue;
      }
      if (left != released) {
        // Read twice: nothing between the first read and the concatenation may store.
        bool unchanged = false;
        for (llvm::Instruction* at = concat->getPrevNode(); at != nullptr; at = at->getPrevNode()) {
          if (at == left) {
            unchanged = true;
            break;
          }
          if (llvm::isa<llvm::StoreInst>(at) ||
              (llvm::isa<llvm::CallBase>(at) &&
               !isPureAllocOrReadOnlyCall(llvm::cast<llvm::CallBase>(at)))) {
            break;
          }
        }
        if (!unchanged) {
          continue;
        }
      }
      if (llvm::any_of(appends, [&](const Append& a) -> bool { return a.concat == concat; })) {
        continue;
      }
      appends.push_back({.concat = concat, .release = release});
    }
  }
  if (appends.empty()) {
    return false;
  }
  llvm::Module& mod = *fn.getParent();
  llvm::LLVMContext& ctx = fn.getContext();
  auto* ptrTy = llvm::PointerType::getUnqual(ctx);
  llvm::FunctionCallee appendFn = mod.getOrInsertFunction(
      "__lesma_rt_str_append_unique", llvm::FunctionType::get(ptrTy, {ptrTy, ptrTy}, false));
  if (auto* decl = llvm::dyn_cast<llvm::Function>(appendFn.getCallee())) {
    decl->addFnAttr(llvm::Attribute::NoUnwind);
    decl->addFnAttr(llvm::Attribute::WillReturn);
  }
  for (const Append& append : appends) {
    llvm::CallBase* concat = append.concat;
    llvm::Value* left = concat->getArgOperand(0);
    llvm::IRBuilder<> builder(concat);
    llvm::Value* countSlot =
        builder.CreateInBoundsGEP(builder.getInt8Ty(), left, builder.getInt64(-ARC_HEADER_BYTES));
    llvm::Value* unique = builder.CreateICmpEQ(builder.CreateLoad(builder.getInt64Ty(), countSlot),
                                               builder.getInt64(1), "str.append.unique");
    llvm::Instruction* thenTerm = nullptr;
    llvm::Instruction* elseTerm = nullptr;
    llvm::SplitBlockAndInsertIfThenElse(unique, concat->getIterator(), &thenTerm, &elseTerm);
    builder.SetInsertPoint(thenTerm);
    llvm::CallInst* appended =
        builder.CreateCall(appendFn, {left, concat->getArgOperand(1)}, "str.appended");
    llvm::BasicBlock* tail = concat->getParent();
    concat->moveBefore(elseTerm->getIterator());
    append.release->moveBefore(elseTerm->getIterator());
    append.release->setArgOperand(0, left);
    auto* merged = llvm::PHINode::Create(ptrTy, 2U, "str.concat", tail->begin());
    concat->replaceAllUsesWith(merged);
    merged->addIncoming(appended, thenTerm->getParent());
    merged->addIncoming(concat, elseTerm->getParent());
  }
  return true;
}

auto LesmaArcCallOptPass::run(llvm::Module& mod, llvm::ModuleAnalysisManager& /*mam*/)
    -> llvm::PreservedAnalyses {
  // Only functions that call a retain/release helper have anything to do here.
  // In address order they would differ from run to run, and with them the IR.
  llvm::SmallVector<llvm::Function*, 16> targetFns;
  bool const hasRuntime = !llvm::Triple(mod.getTargetTriple()).isWasm();
  for (llvm::Function& fn : mod) {
    if (fn.isDeclaration() || fn.getName().starts_with("__lesma_arc_")) {
      continue;
    }
    // Directly or through a variable's `__lesma_arc_{retain,release}_storage_*` wrapper, which
    // is how most functions do (the wrappers are inlined below).
    bool const usesArc = llvm::any_of(llvm::instructions(fn), [](const llvm::Instruction& inst) {
      const auto* call = llvm::dyn_cast<llvm::CallBase>(&inst);
      const llvm::Function* callee = call != nullptr ? call->getCalledFunction() : nullptr;
      return callee != nullptr && (callee->getName().starts_with("__lesma_arc_retain") ||
                                   callee->getName().starts_with("__lesma_arc_release"));
    });
    if (usesArc) {
      targetFns.push_back(&fn);
    }
  }
  if (targetFns.empty()) {
    return llvm::PreservedAnalyses::all();
  }

  bool changed = false;
  for (llvm::Function* fn : targetFns) {
    // 1. Inline tiny `__lesma_arc_{retain,release}_storage_*` wrappers inside this function so local ARC
    //    variable allocas become promotable to SSA registers before O3 inlines retain/release.
    llvm::SmallVector<llvm::CallBase*, 16> storageCalls;
    for (llvm::BasicBlock& bb : *fn) {
      for (llvm::Instruction& inst : bb) {
        if (auto* cb = llvm::dyn_cast<llvm::CallBase>(&inst)) {
          llvm::Function* callee = cb->getCalledFunction();
          if (callee != nullptr && !callee->isDeclaration() &&
              (callee->getName().starts_with("__lesma_arc_release_storage_") ||
               callee->getName().starts_with("__lesma_arc_retain_storage_"))) {
            unsigned count = 0U;
            for (const llvm::BasicBlock& cbb : *callee) {
              count += static_cast<unsigned>(cbb.size());
            }
            if (count <= 8U) {
              storageCalls.push_back(cb);
            }
          }
        }
      }
    }
    bool inlinedAny = false;
    for (llvm::CallBase* cb : storageCalls) {
      llvm::InlineFunctionInfo ifi;
      if (llvm::InlineFunction(*cb, ifi).isSuccess()) {
        inlinedAny = true;
        changed = true;
      }
    }
    // 2. Promote promotable allocas in this function directly via Mem2Reg (far cheaper than full
    //    SROA + SimplifyCFG + module analysis invalidation).
    llvm::SmallVector<llvm::AllocaInst*, 16> allocas;
    for (llvm::Instruction& inst : fn->getEntryBlock()) {
      if (auto* ai = llvm::dyn_cast<llvm::AllocaInst>(&inst);
          ai != nullptr && llvm::isAllocaPromotable(ai)) {
        allocas.push_back(ai);
      }
    }
    if (!allocas.empty()) {
      llvm::DominatorTree dt(*fn);
      llvm::PromoteMemToReg(allocas, dt);
      changed = true;
    } else if (!inlinedAny) {
      // Proceed to local pair / loop checks even if no allocas were promoted.
    }
    // 3. Eliminate redundant retain/release pairs and read-only for-in loop ARC traffic.
    if (hasRuntime && appendToUniqueStrings(*fn)) {
      changed = true;
    }
    if (eliminateLocalArcPairs(*fn)) {
      changed = true;
    }
    if (borrowLoopCarriedReferences(*fn)) {
      changed = true;
    }
  }
  return changed ? llvm::PreservedAnalyses::none() : llvm::PreservedAnalyses::all();
}

auto LesmaArcOptPass::run(llvm::Module& mod, llvm::ModuleAnalysisManager& /*mam*/)
    -> llvm::PreservedAnalyses {
  const llvm::DataLayout& dl = mod.getDataLayout();
  bool changed = false;

  for (llvm::Function& fn : mod) {
    if (fn.isDeclaration()) {
      continue;
    }
    if (devirtualizeArcDestructors(fn, dl)) {
      changed = true;
    }
    if (promoteNonEscapingAllocs(fn, dl)) {
      changed = true;
    }
  }

  return changed ? llvm::PreservedAnalyses::none() : llvm::PreservedAnalyses::all();
}
