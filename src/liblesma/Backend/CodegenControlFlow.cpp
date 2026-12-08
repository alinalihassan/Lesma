// Codegen: if/while/for-in, match, blocks, break/continue/return and defer.
#include <functional>
#include <memory>
#include <stack>
#include <string>
#include <utility>
#include <vector>

#include <llvm/ADT/STLExtras.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/Instructions.h>
#include <llvm/Support/Casting.h>

#include "Codegen.h"

#include "liblesma/AST/AST.h"
#include "liblesma/Backend/CodegenError.h"
#include "liblesma/Common/Stdlib.h"
#include "liblesma/Common/Utils.h"
#include "liblesma/Symbol/Type.h"
#include "liblesma/Symbol/TypeUtils.h"
#include "liblesma/Symbol/Value.h"

using namespace lesma;

auto Codegen::releaseLoopSlotBeforeReinit(llvm::Value* slot, lesma::Type* type,
                                          bool storesFuncValuePair) -> void {
  // A declaration inside a loop reuses one entry-block slot every iteration: release what the
  // previous iteration stored (null the first time) before the new value replaces it. Otherwise
  // only the last iteration's value was released, at function exit.
  if (breakBlocks.empty()) {
    return;
  }
  emitReleaseTrackedSlot(ArcTrackedSlot{slot, type, storesFuncValuePair});
}

auto Codegen::createBlock(const llvm::Twine& name, llvm::Function* parent) -> llvm::BasicBlock* {
  return llvm::BasicBlock::Create(theModule->getContext(), name, parent);
}

auto Codegen::makeVoidValue() -> std::unique_ptr<lesma::Value> {
  return std::make_unique<Value>("", types.primitive(BaseType::TY_VOID, builder->getVoidTy()),
                                 nullptr);
}

void Codegen::emitForInLoopIteration(llvm::Function* parentFct, const ForIn* node,
                                     SymbolTable* outerScope, SymbolTable* loopBodyScope,
                                     llvm::BasicBlock* bLoop, llvm::BasicBlock* bInc,
                                     const std::function<void()>& loadElementIntoLoopVar) {
  bLoop->insertInto(parentFct);
  builder->SetInsertPoint(bLoop);
  loadElementIntoLoopVar();
  scope = loopBodyScope;
  if (VarDecl* destructure = node->getDestructure()) {
    destructure->accept(*this); // `for k, v in xs`: `let k, v = item`
  }
  deferStack.emplace_back();
  loopBodyStarting = node->getBlock();
  node->getBlock()->accept(*this);
  scope = outerScope;
  finishLoopBody(bInc);
  bInc->insertInto(parentFct);
  builder->SetInsertPoint(bInc);
}

auto Codegen::finishLoopBody(llvm::BasicBlock* next) -> void {
  // Fall-through paths (e.g. an if's false branch followed by i++) jump to \p next; the body ran
  // their defers where it ended (visit(Compound)), break/continue terminated their block.
  if (builder->GetInsertBlock() != nullptr && !builder->GetInsertBlock()->hasTerminator()) {
    builder->CreateBr(next);
  }
  isBreak = false;
}

auto Codegen::visit(const If* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  setDebugLoc(node->getSpan());
  auto* parentFct = builder->GetInsertBlock()->getParent();
  auto* bEnd = createBlock("if.end");
  auto* bStart = createBlock("if.start", parentFct);
  builder->CreateBr(bStart);
  builder->SetInsertPoint(bStart);

  auto const conds = node->getConds();
  auto const blocks = node->getBlocks();
  bool taken = false;
  for (unsigned i = 0; i < conds.size(); i++) {
    result = conds[i]->accept(*this);
    // A condition known while compiling (`platform.os == OS.Linux`, `true`): only a branch that
    // can run is compiled, so it may call what exists only on its platform. Every branch is still
    // typechecked.
    auto* known = llvm::dyn_cast<llvm::ConstantInt>(result->getLlvmValue());
    if (known != nullptr && known->isZero()) {
      continue;
    }
    auto* bIfTrue = createBlock("if.true", parentFct);
    llvm::BasicBlock* bIfFalse = nullptr;
    if (known != nullptr) {
      builder->CreateBr(bIfTrue);
    } else {
      bIfFalse = i + 1 < conds.size() ? createBlock("if.false", parentFct) : bEnd;
      builder->CreateCondBr(result->getLlvmValue(), bIfTrue, bIfFalse);
    }
    builder->SetInsertPoint(bIfTrue);

    UnionNarrowingScope::MapTy narrowMap;
    fillCodegenUnionNarrowVariantMap(node, i, narrowMap);
    UnionNarrowingScope const unionNarrowScope{unionNarrowVariantStack, std::move(narrowMap)};
    result = blocks.at(i)->accept(*this);

    // Each branch decides for itself: one ending in `break`/`return` must not stop the others
    // from reaching the end of the `if`.
    if (!builder->GetInsertBlock()->hasTerminator()) {
      builder->CreateBr(bEnd);
    }
    if (known != nullptr) {
      taken = true; // the branches after it never run
      break;
    }
    builder->SetInsertPoint(bIfFalse);
  }
  // No branch ran: the code after the `if` follows the last condition that could be false.
  if (!taken && builder->GetInsertBlock() != bEnd && !builder->GetInsertBlock()->hasTerminator()) {
    builder->CreateBr(bEnd);
  }

  bEnd->insertInto(parentFct);
  // When every branch left (break/continue/return), `if.end` has no predecessors; code after the
  // `if` lands in it as dead code and the enclosing body terminates it.
  builder->SetInsertPoint(bEnd);
  return result;
}

auto Codegen::visit(const While* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  setDebugLoc(node->getSpan());
  llvm::Function* parentFct = builder->GetInsertBlock()->getParent();
  llvm::BasicBlock* bCond = createBlock("while.cond", parentFct);
  llvm::BasicBlock* bLoop = createBlock("while");
  llvm::BasicBlock* bEnd = createBlock("while.end");
  breakBlocks.push(bEnd);
  continueBlocks.push(bCond);

  builder->CreateBr(bCond);
  builder->SetInsertPoint(bCond);
  result = node->getCond()->accept(*this);
  builder->CreateCondBr(result->getLlvmValue(), bLoop, bEnd);

  bLoop->insertInto(parentFct);
  builder->SetInsertPoint(bLoop);
  size_t const deferDepthBeforeLoop = deferStack.size();
  deferStack.emplace_back();
  loopBodyStarting = node->getBlock();
  result = node->getBlock()->accept(*this);
  finishLoopBody(bCond);

  bEnd->insertInto(parentFct);
  builder->SetInsertPoint(bEnd);
  breakBlocks.pop();
  continueBlocks.pop();
  deferStack.resize(deferDepthBeforeLoop);
  return result;
}

auto Codegen::visit(const ForIn* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  setDebugLoc(node->getSpan());

  // Direct zero-allocation lowering for `for i in range(stop | start, stop [, step])`: avoids
  // heap-allocating `range_values` + `range_iter` and boxing each element into `int?`, turning
  // range loops into plain integer loops LLVM can unroll and auto-vectorize.
  bool useDirectRange = false;
  llvm::Value* rangeStartVal = nullptr;
  llvm::Value* rangeStopVal = nullptr;
  llvm::Value* rangeStepVal = nullptr;
  if (!node->iteratesDictEntries()) {
    if (const auto* rangeCall = dynamic_cast<const FuncCall*>(node->getIterable());
        rangeCall != nullptr && rangeCall->getName() == "range" &&
        !rangeCall->spreadsLastArgument() && !rangeCall->gathersVariadicArguments() &&
        rangeCall->getArguments().size() >= 1U && rangeCall->getArguments().size() <= 3U) {
      Value* resolvedRange = rangeCall->getResolvedSymbol();
      lesma::Type* fnTy = resolvedRange != nullptr ? resolvedRange->getType() : nullptr;
      lesma::Type* retTy = (fnTy != nullptr && fnTy->is(BaseType::TY_FUNCTION))
                               ? pointeeOrSelf(fnTy->getReturnType())
                               : nullptr;
      if (retTy != nullptr && retTy->is(BaseType::TY_CLASS) &&
          retTy->getDisplayName() == "range_values" &&
          (Stdlib::contains(resolvedRange->getDeclarationFilePath()) ||
           Stdlib::contains(retTy->getDeclarationFilePath()))) {
        auto evalIntArg = [&](const Expression* argExpr) -> llvm::Value* {
          auto val = argExpr->accept(*this);
          llvm::Value* v = val != nullptr ? val->getLlvmValue() : nullptr;
          if (v == nullptr) {
            return nullptr;
          }
          if (!v->getType()->isIntegerTy(64)) {
            bool const isSigned = val->getType() == nullptr || val->getType()->isSigned();
            v = builder->CreateIntCast(v, builder->getInt64Ty(), isSigned, "range.arg.i64");
          }
          return v;
        };
        const auto& args = rangeCall->getArguments();
        if (args.size() == 1U) {
          rangeStartVal = builder->getInt64(0);
          rangeStopVal = evalIntArg(args[0]);
          rangeStepVal = builder->getInt64(1);
        } else if (args.size() == 2U) {
          rangeStartVal = evalIntArg(args[0]);
          rangeStopVal = evalIntArg(args[1]);
          rangeStepVal = builder->getInt64(1);
        } else {
          rangeStartVal = evalIntArg(args[0]);
          rangeStopVal = evalIntArg(args[1]);
          rangeStepVal = evalIntArg(args[2]);
        }
        useDirectRange = rangeStartVal != nullptr && rangeStopVal != nullptr &&
                         rangeStepVal != nullptr;
      }
    }
  }

  std::unique_ptr<lesma::Value> iterable;
  lesma::Type* listType = nullptr;
  llvm::Value* listHandle = nullptr;
  if (!useDirectRange) {
    iterable = node->getIterable()->accept(*this);
    if (node->iteratesDictEntries()) {
      // `for key, value in d`: the entries, as `d.items()` lists them (a snapshot, as the keys are
      // for `for key in d`).
      auto entries = callMethodByName(result, node->getSpan(), iterable.get(), "items", {});
      releaseOwnedTemporary(iterable.get());
      iterable = std::move(entries);
    }
    listType = iterable->getType();
    listHandle = iterable->getLlvmValue();
    if (isLesmaPtrToClass(listType)) {
      listType = listType->getElementType();
    }
    if (listType != nullptr && listType->is(BaseType::TY_CLASS) &&
        classTypeDeclaresIterable(listType) && classHasSingleBufferStorageField(listType)) {
      // A list-like class: iterate its buffer by index.
      auto fields = listType->getFields();
      if (!fields.empty() && fields.front()->type != nullptr &&
          fields.front()->type->is(BaseType::TY_ARRAY)) {
        unsigned const bufIdx = TypeUtils::classDataFieldStructIndex(listType, 0U);
        auto* storagePtr =
            builder->CreateStructGEP(cast<llvm::StructType>(getOrCreateLlvmType(listType)),
                                     iterable->getLlvmValue(), bufIdx, "list.storage.ptr");
        listHandle = builder->CreateLoad(getOrCreateLlvmType(fields.front()->type), storagePtr,
                                         "list.storage");
        listType = fields.front()->type;
      }
    }
  }
  SymbolTable* savedScope = scope;
  SymbolTable* forBodyScope = node->getBodyScope() != nullptr
                                  ? remapCodegenTemplateBodyScope(node->getBodyScope())
                                  : savedScope->createChildBlock();
  scope = forBodyScope;
  Value* loopVar = scope->lookup(node->getIdentifier()->getValue());
  if (loopVar == nullptr) {
    throw CodegenError(node->getSpan(), "Missing loop variable symbol for for-in");
  }
  lesma::Type* loopVarType = loopVar->getType();
  if (loopVar->getLlvmValue() == nullptr && !currentGenericTypes.empty() &&
      typeContainsUnboundGeneric(loopVarType)) {
    // A specialized generic body: the cloned symbol still has the template's type (`T`).
    loopVarType = substituteTypeForSpecializationEnv(loopVarType, currentGenericTypes);
    loopVar->setType(loopVarType);
  }
  getOrCreateLlvmType(loopVarType);
  if (loopVarType->is(BaseType::TY_FUNCTION)) {
    // Elements of a list of functions are closure pairs, held as a function variable holds one.
    loopVar->setStoresFuncValuePair(true);
  }
  llvm::Function* parentFct = builder->GetInsertBlock()->getParent();
  bool const useArrayIndex = listType != nullptr && listType->is(BaseType::TY_ARRAY) &&
                             listType->getElementType() != nullptr;
  if (loopVar->getLlvmValue() == nullptr) {
    lesma::Type* storedType = classAsPointerType(loopVarType);
    loopVar->setType(storedType);
    llvm::Type* allocaTy = llvmStorageTypeForVarSlot(storedType, loopVar);
    llvm::AllocaInst* elemPtr = createAllocaInEntry(parentFct, allocaTy, loopVar->getName());
    loopVar->setLlvmValue(elemPtr);
    loopVar->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
    // Null once, at function entry: a loop entered again (nested in another loop) still holds
    // the last item of its previous run, which its first iteration releases.
    emitEntryNullInit(elemPtr, allocaTy);
    registerArcOwnedSlot(elemPtr, storedType, loopVar->getStoresFuncValuePair());
  }
  scope = savedScope;

  llvm::BasicBlock* bCond = createBlock("for.cond");
  llvm::BasicBlock* bLoop = createBlock("for");
  llvm::BasicBlock* bInc = createBlock("for.inc");
  llvm::BasicBlock* bEnd = createBlock("for.end");
  // An ARC reference the loop keeps alive in a tracked slot, so a `return` inside the loop
  // releases it too; released (and the slot cleared) after the loop.
  auto holdInTrackedSlot = [&](lesma::Value* value, const std::string& name) -> llvm::AllocaInst* {
    llvm::AllocaInst* slot = createAllocaInEntry(parentFct, builder->getPtrTy(), name);
    emitEntryNullInit(slot, builder->getPtrTy());
    builder->CreateStore(value->getLlvmValue(), slot);
    registerArcOwnedSlot(slot, value->getType(), false);
    return slot;
  };
  auto releaseTrackedSlot = [&](llvm::AllocaInst* slot, const char* name) -> void {
    if (slot != nullptr) {
      emitArcReleaseNullable(builder->CreateLoad(builder->getPtrTy(), slot, name));
      builder->CreateStore(llvm::ConstantPointerNull::get(builder->getPtrTy()), slot);
    }
  };
  std::unique_ptr<lesma::Value> iteratorValue;
  llvm::AllocaInst* iteratorSlot = nullptr;
  llvm::AllocaInst* indexPtr = nullptr;
  if (useDirectRange) {
    indexPtr = createAllocaInEntry(parentFct, builder->getInt64Ty(), "for.range.cur");
    builder->CreateStore(rangeStartVal, indexPtr);
  } else if (!useArrayIndex) {
    iteratorValue = callMethodByName(result, node->getSpan(), iterable.get(), "iter");
    if (iteratorValue != nullptr && TypeUtils::isArcReferenceType(iteratorValue->getType())) {
      iteratorSlot = holdInTrackedSlot(iteratorValue.get(), "for.iter.slot");
    } else if (iteratorValue != nullptr && iteratorValue->getArcOwnedValue() &&
               iteratorValue->getType()->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
      // `iter() -> Iterator<int>`: the trait value holds the iterator object.
      iteratorSlot = createAllocaInEntry(parentFct, builder->getPtrTy(), "for.iter.slot");
      registerArcObjectPointerSlot(iteratorSlot);
      builder->CreateStore(
          builder->CreateExtractValue(iteratorValue->getLlvmValue(), {0U}, "for.iter.object"),
          iteratorSlot);
    }
    // `next()` is called on this value every iteration: it must not count as an owned
    // temporary (the slot owns the iterator and releases it after the loop).
    if (iteratorValue != nullptr) {
      iteratorValue->setArcOwnedValue(false);
    }
  } else {
    getOrCreateLlvmType(listType);
    indexPtr = createAllocaInEntry(parentFct, builder->getInt64Ty(), "for.index");
    builder->CreateStore(builder->getInt64(0), indexPtr);
  }

  // A temporary iterable (`for x in [1, 2]`, `for c in "ab"`) stays alive for the whole loop: the
  // indexed path reads the list directly and a str iterator borrows the string's bytes.
  llvm::AllocaInst* iterableSlot = nullptr;
  if (iterable != nullptr && iterable->getArcOwnedValue() && iterable->getLlvmValue() != nullptr &&
      iterable->getLlvmValue()->getType()->isPointerTy() &&
      TypeUtils::isArcReferenceType(iterable->getType())) {
    iterableSlot = holdInTrackedSlot(iterable.get(), "for.iterable.slot");
    iterable->setArcOwnedValue(false);
  }

  breakBlocks.push(bEnd);
  continueBlocks.push(bInc);
  builder->CreateBr(bCond);
  size_t const deferDepthBeforeLoop = deferStack.size();
  bCond->insertInto(parentFct);
  builder->SetInsertPoint(bCond);

  if (useDirectRange) {
    auto* curVal = builder->CreateLoad(builder->getInt64Ty(), indexPtr, "for.range.val");
    llvm::Value* cond = nullptr;
    if (auto* constStep = llvm::dyn_cast<llvm::ConstantInt>(rangeStepVal)) {
      const int64_t stepInt = constStep->getSExtValue();
      if (stepInt > 0) {
        cond = builder->CreateICmpSLT(curVal, rangeStopVal, "for.range.cond");
      } else if (stepInt < 0) {
        cond = builder->CreateICmpSGT(curVal, rangeStopVal, "for.range.cond");
      } else {
        cond = builder->getFalse();
      }
    } else {
      auto* posStep = builder->CreateICmpSGT(rangeStepVal, builder->getInt64(0));
      auto* negStep = builder->CreateICmpSLT(rangeStepVal, builder->getInt64(0));
      auto* posCond = builder->CreateAnd(posStep, builder->CreateICmpSLT(curVal, rangeStopVal));
      auto* negCond = builder->CreateAnd(negStep, builder->CreateICmpSGT(curVal, rangeStopVal));
      cond = builder->CreateOr(posCond, negCond, "for.range.cond");
    }
    builder->CreateCondBr(cond, bLoop, bEnd);

    emitForInLoopIteration(parentFct, node, savedScope, forBodyScope, bLoop, bInc, [&] {
      builder->CreateStore(curVal, loopVar->getLlvmValue());
    });

    auto* nextVal =
        builder->CreateAdd(builder->CreateLoad(builder->getInt64Ty(), indexPtr), rangeStepVal);
    builder->CreateStore(nextVal, indexPtr);
  } else if (useArrayIndex) {
    auto* idxVal = builder->CreateLoad(builder->getInt64Ty(), indexPtr);
    auto* lenVal = emitListLength(listType, listHandle);
    builder->CreateCondBr(builder->CreateICmpSLT(idxVal, lenVal), bLoop, bEnd);

    emitForInLoopIteration(parentFct, node, savedScope, forBodyScope, bLoop, bInc, [&] {
      // `idxVal` is strictly in [0, lenVal) from the loop condition check right above.
      auto* elemPtr = emitListElementPointerUnchecked(listType, listHandle, idxVal);
      auto* elemVal = builder->CreateLoad(getListStoredElementType(listType), elemPtr);
      elemVal->setMetadata(llvm::LLVMContext::MD_tbaa, getTbaaListElemTag());
      if (TypeUtils::containsArcManagedValue(loopVar->getType())) {
        llvm::Type* loopStorageTy = loopVar->getStoresFuncValuePair()
                                        ? static_cast<llvm::Type*>(getFuncValuePairLlvmType())
                                        : getStoredAggregateFieldLlvmType(loopVar->getType());
        emitReleaseLoadedValue(
            loopVar->getType(),
            builder->CreateLoad(loopStorageTy, loopVar->getLlvmValue(), "for.loopvar.old"),
            loopVar->getStoresFuncValuePair());
        emitRetainLoadedValue(loopVar->getType(), elemVal, loopVar->getStoresFuncValuePair());
      }
      builder->CreateStore(elemVal, loopVar->getLlvmValue());
    });

    auto* nextIdx = builder->CreateAdd(builder->CreateLoad(builder->getInt64Ty(), indexPtr),
                                       builder->getInt64(1));
    builder->CreateStore(nextIdx, indexPtr);
  } else {
    auto nextValue = callMethodByName(result, node->getSpan(), iteratorValue.get(), "next");
    if (nextValue == nullptr || nextValue->getType() == nullptr) {
      throw CodegenError(node->getSpan(), "For-in iterator next() produced no value");
    }
    lesma::Type* nextType = nextValue->getType();
    lesma::Type* payloadType = getOptionalPayloadType(nextType);
    if (payloadType == nullptr) {
      throw CodegenError(node->getSpan(), "For-in iterator next() must return an optional item");
    }
    auto nullIndex = unionNullMemberIndex(nextType);
    if (!nullIndex.has_value()) {
      throw CodegenError(node->getSpan(), "For-in iterator next() missing null union arm");
    }
    llvm::Value* nextAgg = nextValue->getLlvmValue();
    if (nextAgg == nullptr) {
      throw CodegenError(node->getSpan(), "For-in iterator next() has no lowered LLVM value");
    }
    if (llvm::isa<llvm::PointerType>(nextAgg->getType())) {
      nextAgg = builder->CreateLoad(getOrCreateLlvmType(nextType), nextAgg, "for.next.load");
    }
    llvm::Value* tagVal = builder->CreateExtractValue(nextAgg, {0U}, "for.next.tag");
    llvm::Value* hasValue =
        builder->CreateICmpNE(tagVal, llvm::ConstantInt::get(tagVal->getType(), *nullIndex));
    builder->CreateCondBr(hasValue, bLoop, bEnd);

    emitForInLoopIteration(parentFct, node, savedScope, forBodyScope, bLoop, bInc, [&] {
      auto unwrapped =
          materializeNarrowedUnionValue(nextValue.get(), payloadType, "for.next.unwrap");
      if (unwrapped == nullptr) {
        throw CodegenError(node->getSpan(), "For-in iterator item could not be unwrapped");
      }
      // next() returns its item +1 (`return self.one` retains): the loop variable takes that
      // reference instead of retaining again, which leaked one reference per item.
      unwrapped->setArcOwnedValue(nextValue->getArcOwnedValue());
      emitSimpleClassPtrOrCastStore(result, node->getSpan(), loopVar->getLlvmValue(), unwrapped,
                                    loopVar->getType(), true, loopVar->getStoresFuncValuePair());
    });
  }
  builder->CreateBr(bCond);

  bEnd->insertInto(parentFct);
  builder->SetInsertPoint(bEnd);
  releaseTrackedSlot(iteratorSlot, "for.iter");
  releaseTrackedSlot(iterableSlot, "for.iterable");
  // Any other owned temporary iterable (no-op when `iter()` already released it).
  releaseOwnedTemporary(iterable.get());
  breakBlocks.pop();
  continueBlocks.pop();
  deferStack.resize(deferDepthBeforeLoop);
  return result;
}

auto Codegen::emitLoopJump(llvm::SMRange span, const std::stack<llvm::BasicBlock*>& targets,
                           const char* outsideLoopMessage) -> void {
  setDebugLoc(span);
  if (targets.empty()) {
    throw CodegenError(span, outsideLoopMessage);
  }
  isBreak = true;
  finishLoopDeferFrameIfAny();
  builder->CreateBr(targets.top());
}

auto Codegen::visit(const Break* node) -> std::unique_ptr<lesma::Value> {
  emitLoopJump(node->getSpan(), breakBlocks, "Cannot break without being in a loop");
  return nullptr;
}

auto Codegen::visit(const Continue* node) -> std::unique_ptr<lesma::Value> {
  emitLoopJump(node->getSpan(), continueBlocks, "Cannot continue without being in a loop");
  return nullptr;
}

auto Codegen::visit(const Return* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  setDebugLoc(node->getSpan());
  if (builder->GetInsertBlock()->getParent() == topLevelFunc) {
    throw CodegenError(node->getSpan(), "Return statements are not allowed at top-level");
  }
  isReturn = true;
  if (builder->GetInsertBlock()->hasTerminator()) {
    // After another `return`: unreachable (the typechecker warns), and its value may emit code
    // (an async function's `__task.__set(...)`).
    return result;
  }
  // Runs the exit cleanups, then returns \p value (nothing when null).
  auto emitRet = [this](llvm::Value* value) -> void {
    emitReturnExitCleanups();
    if (builder->GetInsertBlock()->hasTerminator()) {
      return;
    }
    if (value != nullptr) {
      builder->CreateRet(value);
    } else {
      builder->CreateRetVoid();
    }
  };
  lesma::Type* declaredReturnType = currentFunction->getType()->getReturnType();
  if (node->getValue() == nullptr) {
    if (!declaredReturnType->is(BaseType::TY_VOID)) {
      throw CodegenError(node->getSpan(),
                         "Return type does not match the function return type, expected {}, "
                         "actual void",
                         declaredReturnType->toString());
    }
    emitRet(nullptr);
    return result;
  }
  size_t const temporaries = statementTemporaryMark();
  result = node->getValue()->accept(*this);
  finishReturnTemporaries(temporaries, declaredReturnType);
  if (result->getType() != nullptr && result->getType()->is(BaseType::TY_VOID) &&
      builder->getCurrentFunctionReturnType()->isVoidTy()) {
    // `return f()` with a `void` result (`return self.items[0]` in `Box<void>`): evaluated
    // above, nothing to return.
    emitRet(nullptr);
    return result;
  }
  getOrCreateLlvmType(result->getType());
  lesma::Type* actualType = result->getType();
  // Into a union, or an object into the trait value the function returns.
  if (declaredReturnType != nullptr &&
      declaredReturnType->isOneOf({BaseType::TY_UNION, BaseType::TY_TRAIT_EXISTENTIAL}) &&
      actualType != nullptr && !actualType->isEqual(declaredReturnType)) {
    result = cast(result, node->getSpan(), result.get(), declaredReturnType);
    actualType = result != nullptr ? result->getType() : actualType;
  }
  // A number of another width or kind the typechecker accepted (`return 0` for a `uint8`,
  // `return x + 1`): converted as a store into a variable of the declared type would be.
  auto isNumber = [](lesma::Type* type) -> bool {
    return type != nullptr &&
           type->isOneOf({BaseType::TY_INT, BaseType::TY_FLOAT, BaseType::TY_FLOAT32});
  };
  if (isNumber(declaredReturnType) && isNumber(actualType) &&
      !actualType->isEqual(declaredReturnType)) {
    result = cast(result, node->getSpan(), result.get(), declaredReturnType);
    actualType = result->getType();
  }
  if (result != nullptr && result->getStoresFuncValuePair() && result->getLlvmValue() != nullptr) {
    llvm::Value* toRet = result->getLlvmValue();
    if (result->getCategory() == ValueCategory::ADDRESSABLE_STORAGE) {
      toRet = builder->CreateLoad(getFuncValuePairLlvmType(), toRet, "ret.fnval");
    }
    if (!result->getArcOwnedValue()) {
      emitRetainLoadedValue(actualType, toRet, true);
    }
    emitRet(toRet);
    return result;
  }
  if (isLesmaPtrToClass(actualType)) {
    actualType = actualType->getElementType();
  }
  llvm::Type* actualReturnType = actualType != nullptr && actualType->is(BaseType::TY_CLASS)
                                     ? builder->getPtrTy()
                                     : result->getType()->getLlvmType();
  bool const returnsClass =
      declaredReturnType != nullptr &&
      (declaredReturnType->is(BaseType::TY_CLASS) || isLesmaPtrToClass(declaredReturnType));
  llvm::Type* expectedReturnType =
      returnsClass ? builder->getPtrTy() : builder->getCurrentFunctionReturnType();
  // The value has the function's LLVM return type, or (equal Lesma types lowered differently)
  // one of the same size, which is reinterpreted through memory.
  bool const sameLlvmType = actualReturnType == expectedReturnType;
  bool const coercible = !sameLlvmType && declaredReturnType != nullptr && actualType != nullptr &&
                         actualType->isEqual(declaredReturnType) &&
                         !actualReturnType->isPointerTy() && !expectedReturnType->isPointerTy() &&
                         theModule->getDataLayout().getTypeAllocSize(actualReturnType) ==
                             theModule->getDataLayout().getTypeAllocSize(expectedReturnType);
  if (!sameLlvmType && !coercible) {
    throw CodegenError(node->getSpan(),
                       "Return type does not match the function return type, expected {}, "
                       "actual {}",
                       declaredReturnType->toString(), result->getType()->toString());
  }
  if (!result->getArcOwnedValue() && TypeUtils::containsArcManagedValue(actualType)) {
    emitRetainLoadedValue(actualType, result->getLlvmValue(), false);
  }
  llvm::Value* retValue = result->getLlvmValue();
  if (coercible) {
    llvm::AllocaInst* retSlot =
        createAllocaInEntry(builder->GetInsertBlock()->getParent(), actualReturnType, "ret.coerce");
    builder->CreateStore(retValue, retSlot);
    retValue = builder->CreateLoad(expectedReturnType, retSlot, "ret.coerced");
  }
  if (sameLlvmType && coroutine.has_value() && coroutine->handle != nullptr) {
    emitReturnExitCleanups();
    if (!builder->GetInsertBlock()->hasTerminator()) {
      emitCoroutineReturn(node->getSpan(), result.get(), retValue);
    }
    return result;
  }
  emitRet(retValue);
  return result;
}

auto Codegen::visit(const Defer* node) -> std::unique_ptr<lesma::Value> {
  deferStack.back().push_back(node->getStatement());
  return nullptr;
}

auto Codegen::runDeferredStatements(std::vector<Statement*> const& stmts) -> void {
  for (Statement* stmt : llvm::reverse(stmts)) {
    stmt->accept(*this);
  }
}

auto Codegen::finishReturnTemporaries(size_t mark, lesma::Type* returnType) -> void {
  // `return "${x}".cstr()`: the result may point into a temporary of the statement, which must
  // then outlive the function; it is given up (as before), not released at the return.
  if (TypeUtils::mayBorrowRawStorage(returnType)) {
    abandonStatementTemporaries(mark);
  } else {
    releaseStatementTemporaries(mark);
  }
}

auto Codegen::emitReturnExitCleanups() -> void {
  // The returned value is computed (and retained) before this runs, so a deferred statement cannot
  // change or free it.
  flushDeferredFramesForReturn();
  emitReleaseCurrentArcOwnedSlots();
}

auto Codegen::pushDeferBaseline() -> void { deferBaselineStack.push(deferStack.size()); }

auto Codegen::flushDeferredFramesForReturn() -> void {
  runDeferredFramesDownTo(deferBaselineStack.empty() || deferBaselineStack.top() == 0U
                              ? deferStack.size() - 1U
                              : deferBaselineStack.top() - 1U);
}

auto Codegen::runDeferredFramesDownTo(size_t lowestFrame) -> void {
  // Innermost frame first. Frames stay on the stack: a `return` or `throw` inside a loop only
  // leaves one path, and the loop still pops its own frame (and runs it on the other paths).
  // Frames are copied because running a deferred loop pushes frames of its own.
  for (size_t i = deferStack.size(); i-- > lowestFrame;) {
    std::vector<Statement*> const frame = deferStack[i];
    runDeferredStatements(frame);
  }
}

auto Codegen::finishLoopDeferFrameIfAny() -> void {
  if (!deferBaselineStack.empty() && deferStack.size() > deferBaselineStack.top()) {
    // Loop defer vectors are registered once during codegen but must run after every dynamic
    // iteration; the frame is popped when leaving visit(While)/visit(ForIn).
    std::vector<Statement*> const frame = deferStack.back();
    runDeferredStatements(frame);
  }
}

auto Codegen::mergeMatchPhiArmMetadataIntoResult(std::vector<std::unique_ptr<Value>> sources,
                                                 Value* out) -> void {
  if (out == nullptr || sources.empty() || sources.front() == nullptr) {
    return;
  }
  // A flag any arm sets is set on the result; an origin or closure slot only when all agree.
  Value* const first = sources.front().get();
  bool anyStores = false;
  bool anyArc = false;
  bool anyClosureEnv = false;
  bool allSameOrigin = true;
  bool allSameSlot = true;
  out->clearClosureCaptureOuters();
  for (const std::unique_ptr<Value>& source : sources) {
    if (source == nullptr) {
      continue;
    }
    anyStores = anyStores || source->getStoresFuncValuePair();
    anyArc = anyArc || source->getArcOwnedValue();
    anyClosureEnv = anyClosureEnv || source->getClosureCalleeUsesEnvParameter();
    allSameOrigin = allSameOrigin && source->getOriginLambdaExpr() == first->getOriginLambdaExpr();
    allSameSlot = allSameSlot && source->getClosureSlotOuter() == first->getClosureSlotOuter();
    for (Value* outer : source->getClosureCaptureOuters()) {
      out->pushClosureCaptureOuterIfNew(outer);
    }
  }
  out->setStoresFuncValuePair(anyStores);
  out->setArcOwnedValue(anyArc);
  out->setClosureCalleeUsesEnvParameter(anyClosureEnv);
  out->setOriginLambdaExpr(allSameOrigin ? first->getOriginLambdaExpr() : nullptr);
  out->setClosureSlotOuter(allSameSlot ? first->getClosureSlotOuter() : nullptr);
}

auto Codegen::visit(const MatchExpr* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  setDebugLoc(node->getSpan());
  auto scrutinee = node->getScrutinee()->accept(*this);
  Type* scrutineeType = scrutinee != nullptr ? scrutinee->getType() : nullptr;
  if (scrutineeType == nullptr) {
    throw CodegenError(node->getSpan(), "match requires a scrutinee with a known type");
  }

  llvm::Function* parentFn = builder->GetInsertBlock()->getParent();
  auto specializeMatchType = [this, scrutineeType, &result](Type* type) -> Type* {
    if (type == nullptr) {
      return nullptr;
    }
    if (!currentGenericTypes.empty()) {
      return substituteTypeForSpecializationEnv(type, currentGenericTypes);
    }
    if (const auto* env = specializedNominalEnvFor(result, scrutineeType); env != nullptr) {
      return substituteTypeForSpecializationEnv(type, *env);
    }
    return type;
  };

  Type* matchType = specializeMatchType(node->getResolvedType());
  if (matchType != nullptr) {
    getOrCreateLlvmType(matchType);
  }
  bool const yieldsValue = matchType != nullptr && !matchType->is(BaseType::TY_VOID);
  llvm::BasicBlock* mergeBlock = createBlock("match.merge", parentFn);
  std::vector<std::pair<llvm::Value*, llvm::BasicBlock*>> incomings;
  std::vector<std::unique_ptr<Value>> matchIncomingValues;
  auto isCatchAll = [](const MatchArm& arm) -> bool {
    return arm.pattern.kind == MatchPatternKind::WILDCARD ||
           arm.pattern.kind == MatchPatternKind::ELSE_;
  };

  auto emitArmBody = [&](const MatchArm& arm, llvm::BasicBlock* armBlock,
                         llvm::Value* enumSlot) -> void {
    builder->SetInsertPoint(armBlock);
    SymbolTable* savedScope = scope;
    // Use the typechecker's arm scope, as `for` bodies do: names inside the arm (a `for` body's
    // scope chain included) resolve to its symbols, so bindings and locals must be filled in there.
    scope = arm.bodyScope != nullptr ? remapCodegenTemplateBodyScope(arm.bodyScope)
                                     : scope->createChildBlock();
    auto bindPayload = [this](const std::string& name, Type* payloadType, llvm::Value* llvmValue) {
      // A class payload is a reference: typed like a class local, so a lambda capturing it
      // stores the pointer rather than copying the object.
      Type* bindingType = classAsPointerType(payloadType);
      auto symbols = scope->getSymbols();
      auto existing = llvm::find_if(
          symbols, [&name](Value* symbol) -> bool { return symbol->getName() == name; });
      Value* binding = existing != symbols.end() ? *existing : nullptr;
      if (binding == nullptr) {
        auto owned = std::make_unique<Value>(name, bindingType, llvmValue);
        binding = owned.get();
        scope->insertSymbol(std::move(owned));
      }
      binding->setType(bindingType);
      binding->setLlvmValue(llvmValue);
      binding->setCategory(ValueCategory::DIRECT_VALUE);
      binding->setStoresFuncValuePair(bindingType != nullptr &&
                                      bindingType->is(BaseType::TY_FUNCTION));
    };
    if (arm.pattern.kind == MatchPatternKind::VARIANT && enumSlot != nullptr) {
      const auto& bindings = arm.pattern.bindings;
      EnumVariant* variant = scrutineeType->getEnumVariants()[arm.pattern.resolvedVariantIndex];
      if (variant != nullptr && !variant->payloadTypes.empty()) {
        llvm::Value* payload =
            emitEnumPayloadLoadFromSlot(enumSlot, scrutineeType, arm.pattern.resolvedVariantIndex);
        if (variant->payloadTypes.size() == 1U) {
          if (!bindings.empty() && bindings.front() != "_") {
            bindPayload(bindings.front(), specializeMatchType(variant->payloadTypes.front()),
                        payload);
          }
        } else {
          for (size_t i = 0; i < bindings.size() && i < variant->payloadTypes.size(); ++i) {
            if (bindings[i] == "_") {
              continue;
            }
            llvm::Value* elem =
                builder->CreateExtractValue(payload, {static_cast<unsigned>(i)}, "match.bind");
            bindPayload(bindings[i], specializeMatchType(variant->payloadTypes[i]), elem);
          }
        }
      }
    }
    auto armValue = arm.body->accept(*this);
    scope = savedScope;
    if (llvm::BasicBlock* currentBlock = builder->GetInsertBlock();
        currentBlock != nullptr && currentBlock->hasTerminator()) {
      return;
    }
    if (!arm.fallsThrough) {
      // The arm always leaves (`exit(...)`, or a block whose every path returns or breaks): it
      // yields no value, and the code after it cannot run.
      builder->CreateUnreachable();
      return;
    }
    if (yieldsValue) {
      auto casted = cast(result, node->getSpan(), armValue.get(), matchType);
      // Every arm yields an owned value, so the result is owned whichever arm ran (a binding
      // borrowed from the scrutinee's payload outlives the scrutinee, released below).
      if (!casted->getArcOwnedValue() && !casted->getStoresFuncValuePair() &&
          casted->getLlvmValue() != nullptr && TypeUtils::containsArcManagedValue(matchType)) {
        emitRetainLoadedValue(matchType, casted->getLlvmValue(), false);
        casted->setArcOwnedValue(true);
      }
      incomings.emplace_back(casted->getLlvmValue(), builder->GetInsertBlock());
      matchIncomingValues.push_back(std::move(casted));
    }
    builder->CreateBr(mergeBlock);
  };

  if (node->getUsesEnumDispatch()) {
    llvm::AllocaInst* enumSlot =
        createAllocaInEntry(parentFn, getOrCreateLlvmType(scrutineeType), "match.enum.slot");
    builder->CreateStore(scrutinee->getLlvmValue(), enumSlot);
    bool const hasCatchAll = llvm::any_of(node->getArms(), isCatchAll);

    // A scrutinee known while compiling (`match platform.os`): only its arm is compiled, as for
    // an `if` on a constant. Catch-all arms come last, so the first arm that fits is the one.
    llvm::ConstantInt* knownTag = nullptr;
    if (auto* constant = llvm::dyn_cast<llvm::Constant>(scrutinee->getLlvmValue())) {
      knownTag = llvm::dyn_cast_if_present<llvm::ConstantInt>(constant->getAggregateElement(0U));
    }
    if (knownTag != nullptr) {
      const auto& arms = node->getArms();
      auto chosen = llvm::find_if(arms, [&](const MatchArm& arm) -> bool {
        return isCatchAll(arm) || arm.pattern.resolvedVariantIndex == knownTag->getZExtValue();
      });
      if (chosen != arms.end()) {
        llvm::BasicBlock* armBlock = createBlock("match.case", parentFn);
        builder->CreateBr(armBlock);
        emitArmBody(*chosen, armBlock, enumSlot);
      } else {
        builder->CreateUnreachable();
      }
    } else {
      llvm::Value* tagVal = emitTagLoad(scrutineeType, enumSlot, "match.tag");
      llvm::BasicBlock* defaultBlock =
          createBlock(hasCatchAll ? "match.default" : "match.unreachable", parentFn);
      auto* sw = builder->CreateSwitch(tagVal, defaultBlock,
                                       static_cast<unsigned>(node->getArms().size()));

      for (const MatchArm& arm : node->getArms()) {
        llvm::BasicBlock* armBlock = defaultBlock;
        if (!isCatchAll(arm)) {
          armBlock = createBlock("match.case." + arm.pattern.variantName, parentFn);
          sw->addCase(llvm::cast<llvm::ConstantInt>(llvm::ConstantInt::get(
                          tagVal->getType(), arm.pattern.resolvedVariantIndex)),
                      armBlock);
        }
        emitArmBody(arm, armBlock, enumSlot);
      }

      if (!hasCatchAll) {
        builder->SetInsertPoint(defaultBlock);
        builder->CreateUnreachable();
      }
    }
  } else {
    // Whether the scrutinee equals a pattern's value: exactly `scrutinee == pattern` (the
    // typechecker checks the pattern as that comparison), so every type `==` takes matches by
    // value: unions, optionals, tuples, enums, classes through their `==` operator.
    auto emitValueMatchEquals = [&](const MatchArm& arm,
                                    std::unique_ptr<Value> patternValue) -> llvm::Value* {
      if (patternValue == nullptr || patternValue->getType() == nullptr) {
        throw CodegenError(arm.pattern.span, "Invalid value match comparison");
      }
      BinaryOp const equality(arm.pattern.span, nullptr, TokenType::EQUAL_EQUAL, nullptr);
      // Each arm borrows the scrutinee; it is released once an arm has run.
      auto borrowedScrutinee = std::make_unique<Value>(*scrutinee);
      borrowedScrutinee->setArcOwnedValue(false);
      auto equal =
          emitBinaryOpOnValues(&equality, std::move(borrowedScrutinee), std::move(patternValue));
      if (equal == nullptr || equal->getLlvmValue() == nullptr ||
          !equal->getLlvmValue()->getType()->isIntegerTy(1)) {
        throw CodegenError(arm.pattern.span, "Cannot compare {} with this pattern",
                           scrutineeType->toString());
      }
      return equal->getLlvmValue();
    };

    llvm::BasicBlock* currentTestBlock = builder->GetInsertBlock();
    for (const MatchArm& arm : node->getArms()) {
      llvm::BasicBlock* armBlock = createBlock("match.case", parentFn);
      if (isCatchAll(arm)) {
        builder->SetInsertPoint(currentTestBlock);
        builder->CreateBr(armBlock);
      } else {
        llvm::BasicBlock* nextBlock = createBlock("match.next", parentFn);
        builder->SetInsertPoint(currentTestBlock);
        auto patternValue = arm.pattern.valueExpr->accept(*this);
        builder->CreateCondBr(emitValueMatchEquals(arm, std::move(patternValue)), armBlock,
                              nextBlock);
        currentTestBlock = nextBlock;
      }
      emitArmBody(arm, armBlock, nullptr);
    }

    if (builder->GetInsertBlock() == currentTestBlock && !currentTestBlock->hasTerminator()) {
      builder->CreateUnreachable();
    }
  }

  builder->SetInsertPoint(mergeBlock);
  if (!yieldsValue) {
    result = makeVoidValue();
  } else {
    llvm::Type* phiType = incomings.empty() ? getStoredAggregateFieldLlvmType(matchType)
                                            : incomings.front().first->getType();
    llvm::PHINode* phi =
        builder->CreatePHI(phiType, static_cast<unsigned>(incomings.size()), "match.result");
    for (const auto& [value, block] : incomings) {
      if (phiType != value->getType()) {
        throw CodegenError(
            node->getSpan(), "Internal error: match PHI type mismatch in function {}",
            currentFunction != nullptr ? std::string(currentFunction->getName()) : "<none>");
      }
      phi->addIncoming(value, block);
    }
    result = std::make_unique<Value>("", matchType, phi);
    if (!matchIncomingValues.empty()) {
      Codegen::mergeMatchPhiArmMetadataIntoResult(std::move(matchIncomingValues), result.get());
    } else if (TypeUtils::containsArcManagedValue(matchType)) {
      result->setArcOwnedValue(true);
    }
  }
  // `match make() { ... }`: the temporary scrutinee is done once an arm has run.
  releaseOwnedTemporary(scrutinee.get());
  return result;
}

auto Codegen::visit(const BlockExpr* node) -> std::unique_ptr<lesma::Value> {
  setDebugLoc(node->getSpan());
  // A block expression is a match arm's body: its locals live in the arm's scope (the
  // typechecker declares them there), so it opens no scope of its own.
  if (node->getBody() != nullptr) {
    node->getBody()->accept(*this);
  }
  if (llvm::BasicBlock* currentBlock = builder->GetInsertBlock();
      (currentBlock != nullptr && currentBlock->hasTerminator()) ||
      node->getTailExpr() == nullptr) {
    return makeVoidValue();
  }
  return node->getTailExpr()->accept(*this);
}

auto Codegen::visit(const Else* /*node*/) -> std::unique_ptr<lesma::Value> {
  return makeBoolCompareResult(builder->getTrue());
}
