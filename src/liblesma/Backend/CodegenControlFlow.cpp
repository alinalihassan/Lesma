// Codegen: if/while/for-in, match, blocks, break/continue/return and defer.
#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <exception>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <llvm/ADT/APFloat.h>
#include <llvm/ADT/ScopeExit.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/ExecutionEngine/Orc/ExecutionUtils.h>
#include <llvm/ExecutionEngine/Orc/JITTargetMachineBuilder.h>
#include <llvm/ExecutionEngine/Orc/LLJIT.h>
#include <llvm/ExecutionEngine/Orc/ThreadSafeModule.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DIBuilder.h>
#include <llvm/IR/DebugLoc.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalValue.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Value.h>
#include <llvm/IR/Verifier.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/CodeGen.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/SourceMgr.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/Target/TargetOptions.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/Transforms/Utils/ModuleUtils.h>
#include <llvm/Transforms/Utils/ValueMapper.h>

#include "Codegen.h"
#include <nameof.hpp>

#include "liblesma/AST/AST.h"
#include "liblesma/Backend/CodegenError.h"
#include "liblesma/Backend/CodegenRuntimeNames.h"
#include "liblesma/Backend/CodegenTypeUtils.h"
#include "liblesma/Backend/MangleUtils.h"
#include "liblesma/Common/IntegerLiteralParse.h"
#include "liblesma/Common/OperatorUtils.h"
#include "liblesma/Common/Utils.h"
#include "liblesma/Frontend/Parser.h"
#include "liblesma/Symbol/Type.h"
#include "liblesma/Symbol/TypeUtils.h"
#include "liblesma/Symbol/Value.h"
#include "liblesma/Token/TokenType.h"
#include "liblesma/Typecheck/Typechecker.h"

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

void Codegen::emitForInLoopIteration(llvm::Function* parentFct, const ForIn* node,
                                     SymbolTable* outerScope, SymbolTable* loopBodyScope,
                                     llvm::BasicBlock* bLoop, llvm::BasicBlock* bInc,
                                     const std::function<void()>& loadElementIntoLoopVar) {
  bLoop->insertInto(parentFct);
  builder->SetInsertPoint(bLoop);
  loadElementIntoLoopVar();
  scope = loopBodyScope;
  deferStack.emplace_back();
  node->getBlock()->accept(*this);
  scope = outerScope;

  if (builder->GetInsertBlock() != nullptr && !builder->GetInsertBlock()->hasTerminator()) {
    finishLoopDeferFrameIfAny();
    builder->CreateBr(bInc);
  }
  isBreak = false;
}

auto Codegen::visit(const If* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  setDebugLoc(node->getSpan());
  auto* parentFct = builder->GetInsertBlock()->getParent();
  auto* bStart = llvm::BasicBlock::Create(theModule->getContext(), "if.start");
  auto* bEnd = llvm::BasicBlock::Create(theModule->getContext(), "if.end");

  builder->CreateBr(bStart);
  bStart->insertInto(parentFct);
  builder->SetInsertPoint(bStart);

  for (unsigned long i = 0; i < node->getConds().size(); i++) {
    auto* bIfTrue = llvm::BasicBlock::Create(theModule->getContext(), "if.true");
    bIfTrue->insertInto(parentFct);
    auto* bIfFalse = bEnd;
    if (i + 1 < node->getConds().size()) {
      bIfFalse = llvm::BasicBlock::Create(theModule->getContext(), "if.false");
      bIfFalse->insertInto(parentFct);
    }

    result = node->getConds().at(i)->accept(*this);
    builder->CreateCondBr(result->getLlvmValue(), bIfTrue, bIfFalse);
    builder->SetInsertPoint(bIfTrue);

    std::unordered_map<UnionNarrowingStableKey, unsigned, UnionNarrowingStableKeyHash,
                       UnionNarrowingStableKeyEq>
        narrowMap;
    fillCodegenUnionNarrowVariantMap(node, static_cast<unsigned>(i), narrowMap);
    UnionNarrowingScope const unionNarrowScope{unionNarrowVariantStack, std::move(narrowMap)};
    result = node->getBlocks().at(i)->accept(*this);

    // Each branch decides for itself: one ending in `break`/`return` must not stop the others
    // from reaching the end of the `if`.
    if (!builder->GetInsertBlock()->hasTerminator()) {
      builder->CreateBr(bEnd);
    }

    builder->SetInsertPoint(bIfFalse);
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

  // Create blocks
  llvm::BasicBlock* bCond = llvm::BasicBlock::Create(theModule->getContext(), "while.cond");
  llvm::BasicBlock* bLoop = llvm::BasicBlock::Create(theModule->getContext(), "while");
  llvm::BasicBlock* bEnd = llvm::BasicBlock::Create(theModule->getContext(), "while.end");

  breakBlocks.push(bEnd);
  continueBlocks.push(bCond);

  // Jump into condition block
  builder->CreateBr(bCond);

  // Fill condition block
  bCond->insertInto(parentFct);
  builder->SetInsertPoint(bCond);
  result = node->getCond()->accept(*this);
  builder->CreateCondBr(result->getLlvmValue(), bLoop, bEnd);

  // Fill while body block
  bLoop->insertInto(parentFct);
  builder->SetInsertPoint(bLoop);
  size_t const deferDepthBeforeLoop = deferStack.size();
  deferStack.emplace_back();
  result = node->getBlock()->accept(*this);

  // Fall-through paths (e.g. an if's false branch followed by i++) still need the per-iteration
  // defer flush and the back-edge; break/continue already terminated their block.
  if (builder->GetInsertBlock() != nullptr && !builder->GetInsertBlock()->hasTerminator()) {
    finishLoopDeferFrameIfAny();
    builder->CreateBr(bCond);
  }
  isBreak = false;

  // Fill loop end block
  bEnd->insertInto(parentFct);
  builder->SetInsertPoint(bEnd);

  breakBlocks.pop();
  continueBlocks.pop();

  while (deferStack.size() > deferDepthBeforeLoop) {
    deferStack.pop_back();
  }
  return result;
}

auto Codegen::visit(const ForIn* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  setDebugLoc(node->getSpan());
  result = node->getIterable()->accept(*this);
  std::unique_ptr<lesma::Value> iterable = std::move(result);
  lesma::Type* listType = iterable->getType();
  llvm::Value* listHandle = iterable->getLlvmValue();
  if (listType != nullptr && listType->is(BaseType::TY_PTR) &&
      listType->getElementType() != nullptr && listType->getElementType()->is(BaseType::TY_CLASS)) {
    listType = listType->getElementType();
  }
  if (listType != nullptr && listType->is(BaseType::TY_CLASS) &&
      classTypeDeclaresIterable(listType) && classHasSingleBufferStorageField(listType)) {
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
  SymbolTable* savedScope = scope;
  SymbolTable* forBodyScope = node->getBodyScope() != nullptr
                                  ? remapCodegenTemplateBodyScope(node->getBodyScope())
                                  : savedScope->createChildBlock("for");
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
    if (loopVarType->is(BaseType::TY_CLASS)) {
      lesma::Type* ptrType = types.pointerTo(loopVarType, builder->getPtrTy());
      loopVar->setType(ptrType);
    }
    lesma::Type* storedType = loopVar->getType();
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

  llvm::BasicBlock* bCond = llvm::BasicBlock::Create(theModule->getContext(), "for.cond");
  llvm::BasicBlock* bLoop = llvm::BasicBlock::Create(theModule->getContext(), "for");
  llvm::BasicBlock* bInc = llvm::BasicBlock::Create(theModule->getContext(), "for.inc");
  llvm::BasicBlock* bEnd = llvm::BasicBlock::Create(theModule->getContext(), "for.end");
  std::unique_ptr<lesma::Value> iteratorValue;
  llvm::AllocaInst* iteratorSlot = nullptr;
  llvm::AllocaInst* indexPtr = nullptr;
  if (!useArrayIndex) {
    iteratorValue = callMethodByName(result, node->getSpan(), iterable.get(), "iter");
    if (iteratorValue != nullptr && TypeUtils::isArcReferenceType(iteratorValue->getType())) {
      iteratorSlot = createAllocaInEntry(parentFct, builder->getPtrTy(), "for.iter.slot");
      emitEntryNullInit(iteratorSlot, builder->getPtrTy());
      builder->CreateStore(iteratorValue->getLlvmValue(), iteratorSlot);
      registerArcOwnedSlot(iteratorSlot, iteratorValue->getType(), false);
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
  // indexed path reads the list directly and a str iterator borrows the string's bytes. It is
  // held in a tracked slot, so a `return` inside the loop releases it too.
  llvm::AllocaInst* iterableSlot = nullptr;
  if (iterable->getArcOwnedValue() && iterable->getLlvmValue() != nullptr &&
      iterable->getLlvmValue()->getType()->isPointerTy() &&
      TypeUtils::isArcReferenceType(iterable->getType())) {
    iterableSlot = createAllocaInEntry(parentFct, builder->getPtrTy(), "for.iterable.slot");
    emitEntryNullInit(iterableSlot, builder->getPtrTy());
    builder->CreateStore(iterable->getLlvmValue(), iterableSlot);
    registerArcOwnedSlot(iterableSlot, iterable->getType(), false);
    iterable->setArcOwnedValue(false);
  }

  breakBlocks.push(bEnd);
  continueBlocks.push(bInc);
  builder->CreateBr(bCond);

  size_t const deferDepthBeforeLoop = deferStack.size();

  if (useArrayIndex) {
    bCond->insertInto(parentFct);
    builder->SetInsertPoint(bCond);
    auto* idxVal = builder->CreateLoad(builder->getInt64Ty(), indexPtr);
    auto* lenVal = emitListLength(listType, listHandle);
    builder->CreateCondBr(builder->CreateICmpSLT(idxVal, lenVal), bLoop, bEnd);

    emitForInLoopIteration(parentFct, node, savedScope, forBodyScope, bLoop, bInc, [&] {
      auto* elemPtr = emitListElementPointer(node->getSpan(), listType, listHandle, idxVal);
      auto* elemVal = builder->CreateLoad(getListStoredElementType(listType), elemPtr);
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

    bInc->insertInto(parentFct);
    builder->SetInsertPoint(bInc);
    auto* nextIdx = builder->CreateAdd(builder->CreateLoad(builder->getInt64Ty(), indexPtr),
                                       builder->getInt64(1));
    builder->CreateStore(nextIdx, indexPtr);
    builder->CreateBr(bCond);
  } else {
    bCond->insertInto(parentFct);
    builder->SetInsertPoint(bCond);
    auto nextValue = callMethodByName(result, node->getSpan(), iteratorValue.get(), "next");
    if (nextValue == nullptr || nextValue->getType() == nullptr) {
      throw CodegenError(node->getSpan(), "For-in iterator next() produced no value");
    }
    lesma::Type* nextType = nextValue->getType();
    lesma::Type* payloadType = getOptionalPayloadType(nextType);
    if (payloadType == nullptr) {
      throw CodegenError(node->getSpan(), "For-in iterator next() must return an optional item");
    }
    lesma::Type* nullType = nullptr;
    for (lesma::Type* member : nextType->getUnionMembers()) {
      if (member != nullptr && member->is(BaseType::TY_NULL)) {
        nullType = member;
        break;
      }
    }
    auto nullIndex = unionVariantIndexOf(nextType, nullType);
    if (nullIndex == std::nullopt) {
      throw CodegenError(node->getSpan(), "For-in iterator next() missing null union arm");
    }
    llvm::Value* nextAgg = nextValue->getLlvmValue();
    if (nextAgg == nullptr) {
      throw CodegenError(node->getSpan(), "For-in iterator next() has no lowered LLVM value");
    }
    if (llvm::isa<llvm::PointerType>(nextAgg->getType())) {
      getOrCreateLlvmType(nextType);
      nextAgg = builder->CreateLoad(nextType->getLlvmType(), nextAgg, "for.next.load");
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

    bInc->insertInto(parentFct);
    builder->SetInsertPoint(bInc);
    builder->CreateBr(bCond);
  }

  bEnd->insertInto(parentFct);
  builder->SetInsertPoint(bEnd);
  if (iteratorSlot != nullptr) {
    emitArcReleaseNullable(builder->CreateLoad(builder->getPtrTy(), iteratorSlot, "for.iter"));
    builder->CreateStore(llvm::ConstantPointerNull::get(builder->getPtrTy()), iteratorSlot);
  }
  if (iterableSlot != nullptr) {
    emitArcReleaseNullable(builder->CreateLoad(builder->getPtrTy(), iterableSlot, "for.iterable"));
    builder->CreateStore(llvm::ConstantPointerNull::get(builder->getPtrTy()), iterableSlot);
  }
  // Any other owned temporary iterable (no-op when `iter()` already released it).
  releaseOwnedTemporary(iterable.get());
  breakBlocks.pop();
  continueBlocks.pop();

  while (deferStack.size() > deferDepthBeforeLoop) {
    deferStack.pop_back();
  }
  return result;
}

auto Codegen::visit(const Break* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  setDebugLoc(node->getSpan());
  if (breakBlocks.empty()) {
    throw CodegenError(node->getSpan(), "Cannot break without being in a loop");
  }

  auto* block = breakBlocks.top();
  isBreak = true;

  finishLoopDeferFrameIfAny();
  builder->CreateBr(block);
  return result;
}

auto Codegen::visit(const Continue* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  setDebugLoc(node->getSpan());
  if (continueBlocks.empty()) {
    throw CodegenError(node->getSpan(), "Cannot continue without being in a loop");
  }

  auto* block = continueBlocks.top();
  isBreak = true;

  finishLoopDeferFrameIfAny();
  builder->CreateBr(block);
  return result;
}

auto Codegen::visit(const Return* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  setDebugLoc(node->getSpan());
  // Check if it's top-level
  if (builder->GetInsertBlock()->getParent() == topLevelFunc) {
    throw CodegenError(node->getSpan(), "Return statements are not allowed at top-level");
  }

  isReturn = true;

  if (node->getValue() == nullptr) {
    if (currentFunction->getType()->getReturnType()->is(BaseType::TY_VOID)) {
      emitReturnExitCleanups();
      if (!builder->GetInsertBlock()->hasTerminator()) {
        builder->CreateRetVoid();
      }
    } else {
      throw CodegenError(node->getSpan(),
                         "Return type does not match the function return type, expected {}, "
                         "actual void",
                         currentFunction->getType()->getReturnType()->toString());
    }
  } else {
    result = node->getValue()->accept(*this);
    getOrCreateLlvmType(result->getType());
    lesma::Type* actualType = result->getType();
    lesma::Type* declaredReturnType = currentFunction->getType()->getReturnType();
    if (declaredReturnType != nullptr && declaredReturnType->is(BaseType::TY_UNION) &&
        actualType != nullptr && !actualType->isEqual(declaredReturnType)) {
      result = cast(result, node->getSpan(), result.get(), declaredReturnType);
      actualType = result != nullptr ? result->getType() : actualType;
    }
    if (result != nullptr && result->getStoresFuncValuePair() &&
        result->getLlvmValue() != nullptr) {
      llvm::StructType* pt = getFuncValuePairLlvmType();
      llvm::Value* toRet = result->getLlvmValue();
      if (result->getCategory() == ValueCategory::ADDRESSABLE_STORAGE) {
        toRet = builder->CreateLoad(pt, toRet, "ret.fnval");
      }
      if (!result->getArcOwnedValue()) {
        emitRetainLoadedValue(actualType, toRet, true);
      }
      emitReturnExitCleanups();
      if (!builder->GetInsertBlock()->hasTerminator()) {
        builder->CreateRet(toRet);
      }
      return result;
    }
    if (actualType != nullptr && actualType->is(BaseType::TY_PTR) &&
        actualType->getElementType() != nullptr &&
        actualType->getElementType()->is(BaseType::TY_CLASS)) {
      actualType = actualType->getElementType();
    }
    llvm::Type* actualReturnType = actualType != nullptr && actualType->is(BaseType::TY_CLASS)
                                       ? builder->getPtrTy()
                                       : result->getType()->getLlvmType();
    lesma::Type* declaredClass = nullptr;
    if (declaredReturnType != nullptr && declaredReturnType->is(BaseType::TY_PTR) &&
        declaredReturnType->getElementType() != nullptr &&
        declaredReturnType->getElementType()->is(BaseType::TY_CLASS)) {
      declaredClass = declaredReturnType->getElementType();
    } else if (declaredReturnType != nullptr && declaredReturnType->is(BaseType::TY_CLASS)) {
      declaredClass = declaredReturnType;
    }
    llvm::Type* expectedReturnType =
        declaredClass != nullptr ? builder->getPtrTy() : builder->getCurrentFunctionReturnType();
    if (actualReturnType == expectedReturnType) {
      if (!result->getArcOwnedValue() && TypeUtils::containsArcManagedValue(actualType)) {
        emitRetainLoadedValue(actualType, result->getLlvmValue(), false);
      }
      llvm::Value* const retValue = result->getLlvmValue();
      emitReturnExitCleanups();
      if (!builder->GetInsertBlock()->hasTerminator()) {
        if (coroutine.has_value() && coroutine->handle != nullptr) {
          emitCoroutineReturn(node->getSpan(), result.get(), retValue);
        } else {
          builder->CreateRet(retValue);
        }
      }
    } else if (declaredReturnType != nullptr && actualType != nullptr &&
               actualType->isEqual(declaredReturnType) && !actualReturnType->isPointerTy() &&
               !expectedReturnType->isPointerTy() &&
               theModule->getDataLayout().getTypeAllocSize(actualReturnType) ==
                   theModule->getDataLayout().getTypeAllocSize(expectedReturnType)) {
      if (!result->getArcOwnedValue() && TypeUtils::containsArcManagedValue(actualType)) {
        emitRetainLoadedValue(actualType, result->getLlvmValue(), false);
      }
      llvm::Function* parentFct = builder->GetInsertBlock()->getParent();
      llvm::AllocaInst* retSlot = createAllocaInEntry(parentFct, actualReturnType, "ret.coerce");
      builder->CreateStore(result->getLlvmValue(), retSlot);
      llvm::Value* coerced = builder->CreateLoad(expectedReturnType, retSlot, "ret.coerced");
      emitReturnExitCleanups();
      if (!builder->GetInsertBlock()->hasTerminator()) {
        builder->CreateRet(coerced);
      }
    } else {
      throw CodegenError(node->getSpan(),
                         "Return type does not match the function return type, expected {}, "
                         "actual {}",
                         currentFunction->getType()->getReturnType()->toString(),
                         result->getType()->toString());
    }
  }
  return result;
}

auto Codegen::visit(const Defer* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  deferStack.back().push_back(node->getStatement());
  return result;
}

auto Codegen::runDeferredStatements(std::vector<Statement*> const& stmts) -> void {
  for (auto it = stmts.rbegin(); it != stmts.rend(); ++it) {
    (*it)->accept(*this);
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
  if (deferBaselineStack.empty()) {
    return;
  }
  size_t const baseline = deferBaselineStack.top();
  if (deferStack.size() > baseline) {
    // Loop defer vectors are registered once during codegen but must run after every dynamic
    // iteration; the frame is popped when leaving visit(While)/visit(ForIn).
    std::vector<Statement*> const frame = deferStack.back();
    runDeferredStatements(frame);
  }
}

auto Codegen::mergeMatchPhiArmMetadataIntoResult(std::vector<std::unique_ptr<Value>> sources,
                                                 Value* out) -> void {
  if (out == nullptr || sources.empty()) {
    return;
  }
  Value* const first = sources.front().get();
  if (first == nullptr) {
    return;
  }
  bool const firstStores = first->getStoresFuncValuePair();
  bool const firstArc = first->getArcOwnedValue();
  bool const firstClosureEnv = first->getClosureCalleeUsesEnvParameter();
  const LambdaExpr* const firstOrigin = first->getOriginLambdaExpr();
  Value* const firstSlot = first->getClosureSlotOuter();
  bool allSameStores = true;
  bool allSameArc = true;
  bool allSameClosureEnv = true;
  bool allSameOrigin = true;
  bool allSameSlot = true;
  bool anyStores = firstStores;
  bool anyArc = firstArc;
  bool anyClosureEnv = firstClosureEnv;
  for (size_t i = 1; i < sources.size(); ++i) {
    Value* s = sources[i].get();
    if (s == nullptr) {
      continue;
    }
    if (s->getStoresFuncValuePair() != firstStores) {
      allSameStores = false;
    }
    if (s->getArcOwnedValue() != firstArc) {
      allSameArc = false;
    }
    if (s->getClosureCalleeUsesEnvParameter() != firstClosureEnv) {
      allSameClosureEnv = false;
    }
    if (s->getOriginLambdaExpr() != firstOrigin) {
      allSameOrigin = false;
    }
    if (s->getClosureSlotOuter() != firstSlot) {
      allSameSlot = false;
    }
    if (s->getStoresFuncValuePair()) {
      anyStores = true;
    }
    if (s->getArcOwnedValue()) {
      anyArc = true;
    }
    if (s->getClosureCalleeUsesEnvParameter()) {
      anyClosureEnv = true;
    }
  }
  out->setStoresFuncValuePair(allSameStores ? firstStores : anyStores);
  out->setArcOwnedValue(allSameArc ? firstArc : anyArc);
  out->setClosureCalleeUsesEnvParameter(allSameClosureEnv ? firstClosureEnv : anyClosureEnv);
  if (allSameOrigin) {
    out->setOriginLambdaExpr(firstOrigin);
  } else {
    out->setOriginLambdaExpr(nullptr);
  }
  if (allSameSlot) {
    out->setClosureSlotOuter(firstSlot);
  } else {
    out->setClosureSlotOuter(nullptr);
  }
  out->clearClosureCaptureOuters();
  for (const std::unique_ptr<Value>& u : sources) {
    if (u == nullptr) {
      continue;
    }
    for (Value* outer : u->getClosureCaptureOuters()) {
      out->pushClosureCaptureOuterIfNew(outer);
    }
  }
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
  llvm::BasicBlock* mergeBlock =
      llvm::BasicBlock::Create(theModule->getContext(), "match.merge", parentFn);
  std::vector<std::pair<llvm::Value*, llvm::BasicBlock*>> incomings;
  std::vector<std::unique_ptr<Value>> matchIncomingValues;

  auto emitArmBody = [&](const MatchArm& arm, llvm::BasicBlock* armBlock,
                         llvm::Value* enumSlot) -> void {
    builder->SetInsertPoint(armBlock);
    SymbolTable* savedScope = scope;
    // Use the typechecker's arm scope, as `for` bodies do: names inside the arm (a `for` body's
    // scope chain included) resolve to its symbols, so bindings and locals must be filled in there.
    scope = arm.bodyScope != nullptr ? remapCodegenTemplateBodyScope(arm.bodyScope)
                                     : scope->createChildBlock("match_arm_codegen");
    auto bindPayload = [this](const std::string& name, Type* bindingType, llvm::Value* llvmValue) {
      if (bindingType != nullptr && bindingType->is(BaseType::TY_CLASS)) {
        // A class payload is a reference: typed like a class local, so a lambda capturing it
        // stores the pointer rather than copying the object.
        bindingType = types.pointerTo(bindingType, builder->getPtrTy());
      }
      Value* binding = nullptr;
      for (auto* symbol : scope->getSymbols()) {
        if (symbol->getName() == name) {
          binding = symbol;
          break;
        }
      }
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
      Type* enumType = scrutineeType;
      EnumVariant* variant = enumType->getEnumVariants()[arm.pattern.resolvedVariantIndex];
      if (variant != nullptr && !variant->payloadTypes.empty()) {
        llvm::Value* payload =
            emitEnumPayloadLoadFromSlot(enumSlot, enumType, arm.pattern.resolvedVariantIndex);
        if (variant->payloadTypes.size() == 1U) {
          if (!arm.pattern.bindings.empty() && arm.pattern.bindings.front() != "_") {
            bindPayload(arm.pattern.bindings.front(),
                        specializeMatchType(variant->payloadTypes.front()), payload);
          }
        } else {
          for (size_t i = 0; i < arm.pattern.bindings.size() && i < variant->payloadTypes.size();
               ++i) {
            if (arm.pattern.bindings[i] == "_") {
              continue;
            }
            llvm::Value* elem =
                builder->CreateExtractValue(payload, {static_cast<unsigned>(i)}, "match.bind");
            bindPayload(arm.pattern.bindings[i], specializeMatchType(variant->payloadTypes[i]),
                        elem);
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
    if (expressionCallsStdlibBaseLesExit(arm.body.get()) && currentFunction == nullptr) {
      // Top-level code: `exit` does not return, so the arm yields no value.
      builder->CreateUnreachable();
      return;
    }
    if (expressionCallsStdlibBaseLesExit(arm.body.get()) && currentFunction != nullptr) {
      lesma::Type* declaredReturnType = currentFunction->getType()->getReturnType();
      if (declaredReturnType == nullptr || declaredReturnType->is(BaseType::TY_VOID)) {
        builder->CreateRetVoid();
      } else {
        // The function's own return type: a function-typed result is a closure pair.
        builder->CreateRet(llvm::UndefValue::get(builder->getCurrentFunctionReturnType()));
      }
      return;
    }
    if (matchType != nullptr && !matchType->is(BaseType::TY_VOID)) {
      auto casted = cast(result, node->getSpan(), armValue.get(), matchType);
      // Every arm yields an owned value, so the result is owned whichever arm ran (a binding
      // borrowed from the scrutinee's payload outlives the scrutinee, released below).
      if (!casted->getArcOwnedValue() && !casted->getStoresFuncValuePair() &&
          casted->getLlvmValue() != nullptr && TypeUtils::containsArcManagedValue(matchType)) {
        emitRetainLoadedValue(matchType, casted->getLlvmValue(), false);
        casted->setArcOwnedValue(true);
      }
      llvm::BasicBlock* incomingBlock = builder->GetInsertBlock();
      builder->CreateBr(mergeBlock);
      incomings.emplace_back(casted->getLlvmValue(), incomingBlock);
      matchIncomingValues.push_back(std::move(casted));
    } else {
      builder->CreateBr(mergeBlock);
    }
  };

  if (node->getUsesEnumDispatch()) {
    Type* enumType = scrutineeType;
    getOrCreateLlvmType(enumType);
    auto* enumStructTy = llvm::cast<llvm::StructType>(enumType->getLlvmType());
    llvm::AllocaInst* enumSlot = createAllocaInEntry(parentFn, enumStructTy, "match.enum.slot");
    builder->CreateStore(scrutinee->getLlvmValue(), enumSlot);
    llvm::Value* tagPtr = builder->CreateStructGEP(enumStructTy, enumSlot, 0U, "match.tag.ptr");
    llvm::Type* tagTy = getOrCreateEnumTagLlvmType(enumType);
    llvm::Value* tagVal = builder->CreateLoad(tagTy, tagPtr, "match.tag");

    bool hasCatchAll = false;
    for (const MatchArm& arm : node->getArms()) {
      if (arm.pattern.kind == MatchPatternKind::WILDCARD ||
          arm.pattern.kind == MatchPatternKind::ELSE_) {
        hasCatchAll = true;
        break;
      }
    }
    llvm::BasicBlock* defaultBlock = llvm::BasicBlock::Create(
        theModule->getContext(), hasCatchAll ? "match.default" : "match.unreachable", parentFn);
    auto* sw =
        builder->CreateSwitch(tagVal, defaultBlock, static_cast<unsigned>(node->getArms().size()));

    for (const MatchArm& arm : node->getArms()) {
      llvm::BasicBlock* armBlock = nullptr;
      if (arm.pattern.kind == MatchPatternKind::WILDCARD ||
          arm.pattern.kind == MatchPatternKind::ELSE_) {
        armBlock = defaultBlock;
      } else {
        armBlock = llvm::BasicBlock::Create(theModule->getContext(),
                                            "match.case." + arm.pattern.variantName, parentFn);
        sw->addCase(llvm::cast<llvm::ConstantInt>(
                        llvm::ConstantInt::get(tagTy, arm.pattern.resolvedVariantIndex)),
                    armBlock);
      }
      emitArmBody(arm, armBlock, enumSlot);
    }

    if (!hasCatchAll) {
      builder->SetInsertPoint(defaultBlock);
      builder->CreateUnreachable();
    }
  } else {
    auto emitValueMatchEquals = [&](Value* leftValue, Value* rightValue,
                                    Type* rightType) -> llvm::Value* {
      if (leftValue == nullptr || rightValue == nullptr || leftValue->getType() == nullptr ||
          rightType == nullptr) {
        throw CodegenError(node->getSpan(), "Invalid value match comparison");
      }
      Type* compareType = leftValue->getType();
      auto rightCasted = cast(result, node->getSpan(), rightValue, compareType);
      if (compareType->is(BaseType::TY_ENUM)) {
        llvm::Value* leftTag = builder->CreateExtractValue(leftValue->getLlvmValue(), {0U});
        llvm::Value* rightTag = builder->CreateExtractValue(rightCasted->getLlvmValue(), {0U});
        return builder->CreateICmpEQ(leftTag, rightTag, "match.eq.enum");
      }
      if (compareType->is(BaseType::TY_PTR) || compareType->is(BaseType::TY_CLASS) ||
          compareType->is(BaseType::TY_STRING)) {
        return builder->CreateICmpEQ(leftValue->getLlvmValue(), rightCasted->getLlvmValue(),
                                     "match.eq.ptr");
      }
      if (compareType->isFloatingPoint()) {
        return builder->CreateFCmpOEQ(leftValue->getLlvmValue(), rightCasted->getLlvmValue(),
                                      "match.eq.float");
      }
      if (compareType->is(BaseType::TY_INT) || compareType->is(BaseType::TY_BOOL)) {
        return builder->CreateICmpEQ(leftValue->getLlvmValue(), rightCasted->getLlvmValue(),
                                     "match.eq.int");
      }
      throw CodegenError(node->getSpan(), "Value match is not yet supported for type {}",
                         compareType->toString());
    };

    llvm::BasicBlock* currentTestBlock = builder->GetInsertBlock();
    for (const MatchArm& arm : node->getArms()) {
      llvm::BasicBlock* armBlock =
          llvm::BasicBlock::Create(theModule->getContext(), "match.case", parentFn);
      bool const isCatchAll = arm.pattern.kind == MatchPatternKind::WILDCARD ||
                              arm.pattern.kind == MatchPatternKind::ELSE_;
      if (isCatchAll) {
        builder->SetInsertPoint(currentTestBlock);
        builder->CreateBr(armBlock);
      } else {
        llvm::BasicBlock* nextBlock =
            llvm::BasicBlock::Create(theModule->getContext(), "match.next", parentFn);
        builder->SetInsertPoint(currentTestBlock);
        auto patternValue = arm.pattern.valueExpr->accept(*this);
        llvm::Value* cmp =
            emitValueMatchEquals(scrutinee.get(), patternValue.get(), patternValue->getType());
        builder->CreateCondBr(cmp, armBlock, nextBlock);
        currentTestBlock = nextBlock;
      }
      emitArmBody(arm, armBlock, nullptr);
    }

    if (builder->GetInsertBlock() == currentTestBlock && !currentTestBlock->hasTerminator()) {
      builder->SetInsertPoint(currentTestBlock);
      builder->CreateUnreachable();
    }
  }

  builder->SetInsertPoint(mergeBlock);
  if (matchType != nullptr && !matchType->is(BaseType::TY_VOID)) {
    llvm::Type* phiType = nullptr;
    if (!incomings.empty()) {
      phiType = incomings.front().first->getType();
    } else {
      phiType = getStoredAggregateFieldLlvmType(matchType);
    }
    llvm::PHINode* phi =
        builder->CreatePHI(phiType, static_cast<unsigned>(incomings.size()), "match.result");
    for (const auto& incoming : incomings) {
      if (phi->getType() != incoming.first->getType()) {
        throw CodegenError(
            node->getSpan(), "Internal error: match PHI type mismatch in function {}",
            currentFunction != nullptr ? std::string(currentFunction->getName()) : "<none>");
      }
      phi->addIncoming(incoming.first, incoming.second);
    }
    result = std::make_unique<Value>("", matchType, phi);
    if (!matchIncomingValues.empty()) {
      Codegen::mergeMatchPhiArmMetadataIntoResult(std::move(matchIncomingValues), result.get());
    } else if (matchType != nullptr && TypeUtils::containsArcManagedValue(matchType)) {
      result->setArcOwnedValue(true);
    }
    // `match make() { ... }`: the temporary scrutinee is done once an arm has run.
    releaseOwnedTemporary(scrutinee.get());
    return result;
  }

  releaseOwnedTemporary(scrutinee.get());
  result = std::make_unique<Value>("", types.primitive(BaseType::TY_VOID, builder->getVoidTy()),
                                   nullptr);
  return result;
}

auto Codegen::visit(const BlockExpr* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  setDebugLoc(node->getSpan());
  // A block expression is a match arm's body: its locals live in the arm's scope (the
  // typechecker declares them there), so it opens no scope of its own.
  if (node->getBody() != nullptr) {
    result = node->getBody()->accept(*this);
  }
  if (llvm::BasicBlock* currentBlock = builder->GetInsertBlock();
      currentBlock != nullptr && currentBlock->hasTerminator()) {
    result = std::make_unique<Value>("", types.primitive(BaseType::TY_VOID, builder->getVoidTy()),
                                     nullptr);
    return result;
  }
  if (node->getTailExpr() != nullptr) {
    result = node->getTailExpr()->accept(*this);
    return result;
  }
  result = std::make_unique<Value>("", types.primitive(BaseType::TY_VOID, builder->getVoidTy()),
                                   nullptr);
  return result;
}

auto Codegen::visit(const Else* /*node*/) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  auto* type = types.primitive(BaseType::TY_BOOL, builder->getInt1Ty());
  result = std::make_unique<Value>("", type, llvm::ConstantInt::getTrue(theModule->getContext()));
  return result;
}
