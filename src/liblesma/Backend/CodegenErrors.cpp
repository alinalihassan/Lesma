// try / catch / finally / throw.
//
// Errors are values: `throw v` boxes `v` as `any` (so `catch e: T` can test its type at run time)
// and a function declared `throws` takes a hidden last parameter, a pointer to the caller's error
// slot. A throwing function stores the error there and returns early (running its defers and
// releasing its locals like a `return`); every call to a throwing function is followed by a
// check of that slot. Nothing is unwound and nothing is registered with the runtime, so the
// happy path costs one predictable branch per call to a throwing function, and calls to
// functions that do not throw cost nothing.
//
// Inside a callable, `errorState.tryFrames` lists the enclosing `try` statements. An error raised
// in a `try` body jumps to that statement's dispatch block, which picks the first matching
// `catch`; an error raised in a `catch` (or not matched) runs the statement's `finally` and
// continues outwards. With no enclosing `try`, a `throws` function returns the error to its
// caller and top-level code reports it and exits.

#include <string>
#include <utility>
#include <vector>

#include <llvm/IR/Constants.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/MDBuilder.h>

#include "Codegen.h"

#include "liblesma/AST/AST.h"
#include "liblesma/Backend/CodegenError.h"
#include "liblesma/Symbol/TypeUtils.h"

namespace lesma {

auto Codegen::getAnyLesmaType() -> lesma::Type* {
  if (anyLesmaType == nullptr) {
    anyLesmaType = cacheType(std::make_unique<Type>(BaseType::TY_ANY));
    getOrCreateLlvmType(anyLesmaType);
  }
  return anyLesmaType;
}

auto Codegen::getOrCreateErrorSlot() -> llvm::Value* {
  if (errorState.errorSlot == nullptr) {
    llvm::Type* anyTy = getAnyLesmaType()->getLlvmType();
    llvm::Function* fn = builder->GetInsertBlock()->getParent();
    errorState.errorSlot = createAllocaInEntry(fn, anyTy, "err.slot");
    emitEntryNullInit(errorState.errorSlot, anyTy);
  }
  return errorState.errorSlot;
}

auto Codegen::emitCallErrorCheck() -> void {
  // The callee left a non-null type info in the slot iff it threw.
  llvm::Value* slot = getOrCreateErrorSlot();
  auto* anyTy = llvm::cast<llvm::StructType>(getAnyLesmaType()->getLlvmType());
  llvm::Value* typeInfo = builder->CreateLoad(
      builder->getPtrTy(), builder->CreateStructGEP(anyTy, slot, 0U), "err.typeinfo");
  llvm::Value* failed = builder->CreateICmpNE(
      typeInfo, llvm::ConstantPointerNull::get(builder->getPtrTy()), "err.thrown");
  llvm::Function* fn = builder->GetInsertBlock()->getParent();
  auto* errorBlock = llvm::BasicBlock::Create(theModule->getContext(), "call.threw", fn);
  auto* okBlock = llvm::BasicBlock::Create(theModule->getContext(), "call.ok", fn);
  llvm::MDBuilder md(theModule->getContext());
  builder->CreateCondBr(failed, errorBlock, okBlock, md.createUnlikelyBranchWeights());
  builder->SetInsertPoint(errorBlock);
  emitPropagateError();
  builder->SetInsertPoint(okBlock);
}

auto Codegen::emitFinallyOfFrame(size_t frameIndex) -> void {
  // While a `finally` runs, it and the `try` statements inside it are no longer active: an error
  // raised in it goes to the enclosing ones.
  const Compound* body = errorState.tryFrames[frameIndex].finallyBody;
  if (body == nullptr) {
    return;
  }
  std::vector<CodegenTryFrame> inner(errorState.tryFrames.begin() + static_cast<long>(frameIndex),
                                     errorState.tryFrames.end());
  errorState.tryFrames.resize(frameIndex);
  body->accept(*this);
  errorState.tryFrames.insert(errorState.tryFrames.end(), inner.begin(), inner.end());
}

auto Codegen::emitFinallyBlocksForExit(size_t loopDepth) -> void {
  // Leaving through `return` (loopDepth 0: every enclosing `try`) or `break`/`continue` (only the
  // `try` statements inside the innermost loop), innermost first.
  for (size_t i = errorState.tryFrames.size(); i-- > 0;) {
    if (errorState.tryFrames[i].loopDepth < loopDepth) {
      break;
    }
    if (builder->GetInsertBlock()->hasTerminator()) {
      return; // the finally left on its own (it threw)
    }
    emitFinallyOfFrame(i);
  }
}

auto Codegen::emitPropagateError() -> void {
  // The error is in this callable's error slot. Find who handles it.
  for (size_t i = errorState.tryFrames.size(); i-- > 0;) {
    CodegenTryFrame const& frame = errorState.tryFrames[i];
    if (frame.dispatch != nullptr) {
      // Raised in this `try`'s body: loops entered inside the body are left, so their defers run.
      if (deferStack.size() > frame.deferDepth) {
        runDeferredFramesDownTo(frame.deferDepth);
      }
      builder->CreateBr(frame.dispatch);
      return;
    }
    // Raised in one of its catch clauses: run its `finally` on the way out.
    emitFinallyOfFrame(i);
    if (builder->GetInsertBlock()->hasTerminator()) {
      return;
    }
  }

  llvm::Value* slot = getOrCreateErrorSlot();
  llvm::Type* anyTy = getAnyLesmaType()->getLlvmType();
  if (errorState.errorOut != nullptr) {
    // Leave this `throws` function: hand the error to the caller, then clean up as `return` does.
    builder->CreateStore(builder->CreateLoad(anyTy, slot, "err.value"), errorState.errorOut);
    builder->CreateStore(llvm::Constant::getNullValue(anyTy), slot);
    emitReturnExitCleanups(/*runFinallyBlocks=*/false); // the loop above ran them
    llvm::Type* retTy = builder->GetInsertBlock()->getParent()->getReturnType();
    if (retTy->isVoidTy()) {
      builder->CreateRetVoid();
    } else {
      builder->CreateRet(llvm::Constant::getNullValue(retTy));
    }
    return;
  }
  // Top-level code (the typechecker rejects unhandled errors anywhere else).
  emitUncaughtErrorReport(builder->CreateLoad(anyTy, slot, "err.uncaught"));
}

auto Codegen::emitUncaughtErrorReport(llvm::Value* error) -> void {
  // `__lesma_uncaught(error: any)` in base.les prints the error (and the message of an `Error`)
  // and exits with status 1.
  Value* reporter = scope->lookup("__lesma_uncaught");
  for (size_t i = 0; reporter == nullptr && i < importedScopes->size(); ++i) {
    if (importedScopes->at(i) != nullptr) {
      reporter = importedScopes->at(i)->lookup("__lesma_uncaught");
    }
  }
  llvm::Value* reporterFn = reporter != nullptr ? reporter->getLlvmValue() : nullptr;
  if (reporterFn == nullptr && reporter != nullptr && !reporter->getMangledName().empty()) {
    reporterFn = theModule->getFunction(reporter->getMangledName());
  }
  if (auto* fn = llvm::dyn_cast_or_null<llvm::Function>(localizeFunctionValue(reporterFn))) {
    llvm::Value* arg = error;
    if (fn->getFunctionType()->getNumParams() == 1U &&
        fn->getFunctionType()->getParamType(0U)->isPointerTy()) {
      llvm::AllocaInst* tmp =
          createAllocaInEntry(builder->GetInsertBlock()->getParent(), error->getType(), "err.arg");
      builder->CreateStore(error, tmp);
      arg = tmp;
    }
    builder->CreateCall(fn, {arg});
  } else {
    emitRuntimeStderrMessage("error: uncaught error\n");
  }
  emitExit(1);
  builder->CreateUnreachable();
}

auto Codegen::visit(const Throw* node) -> void {
  setDebugLoc(node->getSpan());
  node->getValue()->accept(*this);
  std::unique_ptr<Value> thrown = std::move(result);
  if (thrown == nullptr || thrown->getType() == nullptr) {
    throw CodegenError(node->getSpan(), "Cannot throw a value without a type");
  }
  lesma::Type* anyType = getAnyLesmaType();
  std::unique_ptr<Value> boxed = cast(node->getSpan(), thrown.get(), anyType);
  llvm::Value* errorValue = boxed->getLlvmValue();
  if (errorValue->getType()->isPointerTy()) {
    errorValue = builder->CreateLoad(anyType->getLlvmType(), errorValue, "throw.value");
  }
  if (!boxed->getArcOwnedValue()) {
    emitRetainLoadedValue(anyType, errorValue, false); // the slot owns the error
  }
  builder->CreateStore(errorValue, getOrCreateErrorSlot());
  emitPropagateError();
  // Statements after a `throw` are dead; give them a block of their own.
  builder->SetInsertPoint(llvm::BasicBlock::Create(theModule->getContext(), "after.throw",
                                                   builder->GetInsertBlock()->getParent()));
}

auto Codegen::emitCatchBinding(const CatchClause& clause, SymbolTable* clauseScope,
                               llvm::Value* errorValue) -> void {
  lesma::Type* anyType = getAnyLesmaType();
  Value* binding = clause.name.empty() || clauseScope == nullptr
                       ? nullptr
                       : clauseScope->lookupShallow(clause.name);
  if (binding == nullptr) {
    emitReleaseLoadedValue(anyType, errorValue, false); // `catch { ... }`: the error is dropped
    return;
  }
  lesma::Type* caught = clause.resolvedType != nullptr ? clause.resolvedType : anyType;
  if (!currentGenericTypes.empty()) {
    caught = substituteTypeForSpecializationEnv(caught, currentGenericTypes);
  }
  getOrCreateLlvmType(caught);
  lesma::Type* storedType = caught;
  if (caught->is(BaseType::TY_CLASS)) {
    storedType = cacheType(std::make_unique<Type>(BaseType::TY_PTR, builder->getPtrTy(), caught));
  }
  llvm::Type* storageTy = getStoredAggregateFieldLlvmType(storedType);
  llvm::Function* fn = builder->GetInsertBlock()->getParent();
  // One slot per clause for the whole callable (a clause in a loop reuses it): ARC-owned like
  // any local, released when the callable returns or the clause runs again.
  llvm::AllocaInst* slot = createAllocaInEntry(fn, storageTy, clause.name);
  emitEntryNullInit(slot, storageTy);
  registerArcOwnedSlot(slot, storedType, false);
  binding->setType(storedType);
  binding->setLlvmValue(slot);
  binding->setCategory(ValueCategory::ADDRESSABLE_STORAGE);

  llvm::Value* value = errorValue;
  if (!caught->is(BaseType::TY_ANY)) {
    // The box keeps the payload alive while we take our own reference, then goes away.
    Value boxedError("", anyType, errorValue);
    std::unique_ptr<Value> unboxed = emitUnboxFromAny(clause.span, &boxedError, storedType);
    value = unboxed->getLlvmValue();
    if (value->getType() != storageTy && value->getType()->isPointerTy() &&
        !storageTy->isPointerTy()) {
      value = builder->CreateLoad(storageTy, value, "catch.value");
    }
    if (!unboxed->getArcOwnedValue()) {
      emitRetainLoadedValue(storedType, value, false);
    }
    emitReleaseLoadedValue(anyType, errorValue, false);
  }
  emitReleaseLoadedValue(storedType, builder->CreateLoad(storageTy, slot, "catch.old"), false);
  builder->CreateStore(value, slot);
}

auto Codegen::visit(const Try* node) -> void {
  setDebugLoc(node->getSpan());
  llvm::Function* fn = builder->GetInsertBlock()->getParent();
  auto& ctx = theModule->getContext();
  auto* dispatch = llvm::BasicBlock::Create(ctx, "try.dispatch", fn);
  auto* normalExit = llvm::BasicBlock::Create(ctx, "try.done", fn);
  auto* end = llvm::BasicBlock::Create(ctx, "try.end", fn);

  size_t const frameIndex = errorState.tryFrames.size();
  errorState.tryFrames.push_back(CodegenTryFrame{.dispatch = dispatch,
                                                 .finallyBody = node->getFinally(),
                                                 .deferDepth = deferStack.size(),
                                                 .loopDepth = breakBlocks.size()});
  node->getBody()->accept(*this);
  if (!builder->GetInsertBlock()->hasTerminator()) {
    builder->CreateBr(normalExit);
  }
  // From here on errors come from the catch clauses: they leave the statement (after `finally`).
  errorState.tryFrames[frameIndex].dispatch = nullptr;

  builder->SetInsertPoint(dispatch);
  lesma::Type* anyType = getAnyLesmaType();
  llvm::Type* anyTy = anyType->getLlvmType();
  llvm::Value* slot = getOrCreateErrorSlot();
  llvm::Value* errorValue = builder->CreateLoad(anyTy, slot, "caught");
  builder->CreateStore(llvm::Constant::getNullValue(anyTy), slot);
  llvm::Value* typeInfo = builder->CreateExtractValue(errorValue, {0U}, "caught.typeinfo");
  bool caughtAll = false;
  for (const CatchClause& clause : node->getCatches()) {
    auto* body = llvm::BasicBlock::Create(ctx, "catch", fn);
    if (clause.type != nullptr) {
      lesma::Type* caught = clause.resolvedType;
      if (caught != nullptr && !currentGenericTypes.empty()) {
        caught = substituteTypeForSpecializationEnv(caught, currentGenericTypes);
      }
      auto* next = llvm::BasicBlock::Create(ctx, "catch.next", fn);
      builder->CreateCondBr(emitAnyTypeInfoMatches(typeInfo, caught, "catch.match"), body, next);
      builder->SetInsertPoint(body);
      SymbolTable* savedScope = scope;
      SymbolTable* clauseScope = remapCodegenTemplateBodyScope(clause.bodyScope);
      if (clauseScope != nullptr) {
        scope = clauseScope;
      }
      emitCatchBinding(clause, clauseScope, errorValue);
      clause.body->accept(*this);
      scope = savedScope;
      if (!builder->GetInsertBlock()->hasTerminator()) {
        builder->CreateBr(normalExit);
      }
      builder->SetInsertPoint(next);
      continue;
    }
    builder->CreateBr(body);
    builder->SetInsertPoint(body);
    SymbolTable* savedScope = scope;
    SymbolTable* clauseScope = remapCodegenTemplateBodyScope(clause.bodyScope);
    if (clauseScope != nullptr) {
      scope = clauseScope;
    }
    emitCatchBinding(clause, clauseScope, errorValue);
    clause.body->accept(*this);
    scope = savedScope;
    if (!builder->GetInsertBlock()->hasTerminator()) {
      builder->CreateBr(normalExit);
    }
    caughtAll = true;
    break;
  }
  if (!caughtAll) {
    // No clause matched: the error continues outwards, through this statement's `finally`.
    builder->CreateStore(errorValue, slot);
    emitPropagateError();
  }

  // Normal completion (body or a catch clause finished): run `finally` once, then continue.
  builder->SetInsertPoint(normalExit);
  errorState.tryFrames.resize(frameIndex);
  if (node->getFinally() != nullptr) {
    node->getFinally()->accept(*this);
  }
  if (!builder->GetInsertBlock()->hasTerminator()) {
    builder->CreateBr(end);
  }
  builder->SetInsertPoint(end);
}

} // namespace lesma
