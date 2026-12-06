// Codegen: operators, member access, subscripts, literals and compound assignment.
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

auto Codegen::makeBoolCompareResult(llvm::Value* cmpVal) -> std::unique_ptr<lesma::Value> {
  return std::make_unique<Value>("", types.primitive(BaseType::TY_BOOL, builder->getInt1Ty()),
                                 cmpVal);
}

auto Codegen::emitPromotedArithmetic(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                                     TokenType op, std::unique_ptr<lesma::Value>& left,
                                     std::unique_ptr<lesma::Value>& right, lesma::Type* finalType)
    -> std::unique_ptr<lesma::Value> {
  left = cast(result, span, left.get(), finalType);
  right = cast(result, span, right.get(), finalType);
  if (finalType == nullptr) {
    return nullptr;
  }
  llvm::Value* const l = left->getLlvmValue();
  llvm::Value* const r = right->getLlvmValue();
  if (finalType->isFloatingPoint()) {
    switch (op) {
    case TokenType::MINUS:
      return std::make_unique<Value>("", finalType, builder->CreateFSub(l, r));
    case TokenType::PLUS:
      return std::make_unique<Value>("", finalType, builder->CreateFAdd(l, r));
    case TokenType::STAR:
      return std::make_unique<Value>("", finalType, builder->CreateFMul(l, r));
    case TokenType::SLASH:
      return std::make_unique<Value>("", finalType, builder->CreateFDiv(l, r));
    case TokenType::MOD:
      return std::make_unique<Value>("", finalType, builder->CreateFRem(l, r));
    default:
      return nullptr;
    }
  }
  if (finalType->is(BaseType::TY_INT)) {
    switch (op) {
    case TokenType::MINUS:
      return std::make_unique<Value>("", finalType, builder->CreateSub(l, r));
    case TokenType::PLUS:
      return std::make_unique<Value>("", finalType, builder->CreateAdd(l, r));
    case TokenType::STAR:
      return std::make_unique<Value>("", finalType, builder->CreateMul(l, r));
    case TokenType::SLASH: {
      llvm::Value* const div =
          finalType->isSigned() ? builder->CreateSDiv(l, r) : builder->CreateUDiv(l, r);
      return std::make_unique<Value>("", finalType, div);
    }
    case TokenType::MOD: {
      llvm::Value* const rem =
          finalType->isSigned() ? builder->CreateSRem(l, r) : builder->CreateURem(l, r);
      return std::make_unique<Value>("", finalType, rem);
    }
    default:
      return nullptr;
    }
  }
  return nullptr;
}

auto Codegen::emitPromotedBitwise(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                                  TokenType op, std::unique_ptr<lesma::Value>& left,
                                  std::unique_ptr<lesma::Value>& right, lesma::Type* finalType)
    -> std::unique_ptr<lesma::Value> {
  left = cast(result, span, left.get(), finalType);
  if (finalType == nullptr || !finalType->is(BaseType::TY_INT)) {
    return nullptr;
  }
  llvm::Value* const l = left->getLlvmValue();
  switch (op) {
  case TokenType::AMPERSAND:
    right = cast(result, span, right.get(), finalType);
    return std::make_unique<Value>("", finalType, builder->CreateAnd(l, right->getLlvmValue()));
  case TokenType::PIPE:
    right = cast(result, span, right.get(), finalType);
    return std::make_unique<Value>("", finalType, builder->CreateOr(l, right->getLlvmValue()));
  case TokenType::XOR:
    right = cast(result, span, right.get(), finalType);
    return std::make_unique<Value>("", finalType, builder->CreateXor(l, right->getLlvmValue()));
  case TokenType::SHIFT_LEFT:
  case TokenType::SHIFT_RIGHT: {
    llvm::Value* const originalR = right->getLlvmValue();
    lesma::Type* const originalRightType = right->getType();
    llvm::Type* const rangeType =
        originalRightType != nullptr ? originalRightType->getLlvmType() : nullptr;
    if (originalR == nullptr || rangeType == nullptr || !rangeType->isIntegerTy()) {
      return nullptr;
    }
    llvm::Function* parentFunction = builder->GetInsertBlock()->getParent();
    llvm::BasicBlock* const validBlock =
        llvm::BasicBlock::Create(theModule->getContext(), "shift.valid", parentFunction);
    llvm::BasicBlock* const invalidBlock =
        llvm::BasicBlock::Create(theModule->getContext(), "shift.invalid", parentFunction);
    llvm::Value* inRange = nullptr;
    llvm::Value* const bitWidth = llvm::ConstantInt::get(rangeType, finalType->getIntWidth());
    if (originalRightType->isSigned()) {
      llvm::Value* const nonNegative =
          builder->CreateICmpSGE(originalR, llvm::ConstantInt::get(rangeType, 0));
      llvm::Value* const belowWidth = builder->CreateICmpSLT(originalR, bitWidth);
      inRange = builder->CreateAnd(nonNegative, belowWidth, "shift.in.range");
    } else {
      inRange = builder->CreateICmpULT(originalR, bitWidth, "shift.in.range");
    }
    builder->CreateCondBr(inRange, validBlock, invalidBlock);

    builder->SetInsertPoint(invalidBlock);
    auto* trapFn =
        llvm::Intrinsic::getOrInsertDeclaration(theModule.get(), llvm::Intrinsic::trap, {});
    builder->CreateCall(trapFn, {});
    builder->CreateUnreachable();

    builder->SetInsertPoint(validBlock);
    right = cast(result, span, right.get(), finalType);
    llvm::Value* const r = right->getLlvmValue();
    llvm::Value* shift =
        op == TokenType::SHIFT_LEFT
            ? builder->CreateShl(l, r)
            : (finalType->isSigned() ? builder->CreateAShr(l, r) : builder->CreateLShr(l, r));
    return std::make_unique<Value>("", finalType, shift);
  }
  default:
    return nullptr;
  }
}

auto Codegen::emitPowerOperation(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                                 std::unique_ptr<lesma::Value>& left,
                                 std::unique_ptr<lesma::Value>& right, lesma::Type* finalType)
    -> std::unique_ptr<lesma::Value> {
  left = cast(result, span, left.get(), finalType);
  right = cast(result, span, right.get(), finalType);
  if (finalType == nullptr || (!finalType->is(BaseType::TY_INT) && !finalType->isFloatingPoint())) {
    return nullptr;
  }
  if (finalType->is(BaseType::TY_INT)) {
    llvm::Function* parentFunction = builder->GetInsertBlock()->getParent();
    llvm::Type* llvmIntTy = finalType->getLlvmType();
    llvm::Value* const zero = llvm::ConstantInt::get(llvmIntTy, 0);
    llvm::Value* const one = llvm::ConstantInt::get(llvmIntTy, 1);
    llvm::AllocaInst* resultSlot = createAllocaInEntry(parentFunction, llvmIntTy, "pow.result");
    llvm::AllocaInst* baseSlot = createAllocaInEntry(parentFunction, llvmIntTy, "pow.base");
    llvm::AllocaInst* expSlot = createAllocaInEntry(parentFunction, llvmIntTy, "pow.exp");
    builder->CreateStore(one, resultSlot);
    builder->CreateStore(left->getLlvmValue(), baseSlot);
    builder->CreateStore(right->getLlvmValue(), expSlot);

    llvm::BasicBlock* const validateBlock =
        llvm::BasicBlock::Create(theModule->getContext(), "pow.int.validate", parentFunction);
    llvm::BasicBlock* const invalidBlock =
        llvm::BasicBlock::Create(theModule->getContext(), "pow.int.invalid", parentFunction);
    llvm::BasicBlock* const loopBlock =
        llvm::BasicBlock::Create(theModule->getContext(), "pow.int.loop", parentFunction);
    llvm::BasicBlock* const maybeMultiplyBlock =
        llvm::BasicBlock::Create(theModule->getContext(), "pow.int.maybe_mul", parentFunction);
    llvm::BasicBlock* const multiplyBlock =
        llvm::BasicBlock::Create(theModule->getContext(), "pow.int.mul", parentFunction);
    llvm::BasicBlock* const updateBlock =
        llvm::BasicBlock::Create(theModule->getContext(), "pow.int.update", parentFunction);
    llvm::BasicBlock* const doneBlock =
        llvm::BasicBlock::Create(theModule->getContext(), "pow.int.done", parentFunction);
    builder->CreateBr(validateBlock);

    builder->SetInsertPoint(validateBlock);
    llvm::Value* exponentValue = builder->CreateLoad(llvmIntTy, expSlot, "pow.exp.cur");
    llvm::Value* exponentValid =
        finalType->isSigned() ? builder->CreateICmpSGE(exponentValue, zero) : builder->getTrue();
    builder->CreateCondBr(exponentValid, loopBlock, invalidBlock);

    builder->SetInsertPoint(invalidBlock);
    auto* trapFn =
        llvm::Intrinsic::getOrInsertDeclaration(theModule.get(), llvm::Intrinsic::trap, {});
    builder->CreateCall(trapFn, {});
    builder->CreateUnreachable();

    builder->SetInsertPoint(loopBlock);
    exponentValue = builder->CreateLoad(llvmIntTy, expSlot, "pow.exp.loop");
    llvm::Value* isDone = builder->CreateICmpEQ(exponentValue, zero, "pow.done");
    builder->CreateCondBr(isDone, doneBlock, maybeMultiplyBlock);

    builder->SetInsertPoint(maybeMultiplyBlock);
    llvm::Value* multiplyNeeded =
        builder->CreateICmpNE(builder->CreateAnd(exponentValue, one), zero, "pow.odd");
    builder->CreateCondBr(multiplyNeeded, multiplyBlock, updateBlock);

    builder->SetInsertPoint(multiplyBlock);
    llvm::Value* resultValue = builder->CreateLoad(llvmIntTy, resultSlot, "pow.result.mul.cur");
    llvm::Value* baseValue = builder->CreateLoad(llvmIntTy, baseSlot, "pow.base.mul.cur");
    llvm::Value* multiplied = builder->CreateMul(resultValue, baseValue, "pow.result.mul");
    builder->CreateStore(multiplied, resultSlot);
    builder->CreateBr(updateBlock);

    builder->SetInsertPoint(updateBlock);
    baseValue = builder->CreateLoad(llvmIntTy, baseSlot, "pow.base.square.cur");
    llvm::Value* squared = builder->CreateMul(baseValue, baseValue, "pow.base.square");
    builder->CreateStore(squared, baseSlot);
    exponentValue = builder->CreateLoad(llvmIntTy, expSlot, "pow.exp.square.cur");
    llvm::Value* shifted = builder->CreateLShr(exponentValue, one, "pow.exp.shift");
    builder->CreateStore(shifted, expSlot);
    builder->CreateBr(loopBlock);

    builder->SetInsertPoint(doneBlock);
    llvm::Value* finalResult = builder->CreateLoad(llvmIntTy, resultSlot, "pow.result.out");
    return std::make_unique<Value>("", finalType, finalResult);
  }
  llvm::Type* intrinsicType = finalType->getLlvmType();
  llvm::Value* base = left->getLlvmValue();
  llvm::Value* exponent = right->getLlvmValue();
  auto* powFn = llvm::Intrinsic::getOrInsertDeclaration(theModule.get(), llvm::Intrinsic::pow,
                                                        {intrinsicType});
  llvm::Value* powVal = builder->CreateCall(powFn, {base, exponent}, "pow.tmp");
  return std::make_unique<Value>("", finalType, powVal);
}

auto Codegen::emitPromotedBinary(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                                 TokenType op, std::unique_ptr<lesma::Value>& left,
                                 std::unique_ptr<lesma::Value>& right, lesma::Type* finalType)
    -> std::unique_ptr<lesma::Value> {
  switch (op) {
  case TokenType::POWER:
    return emitPowerOperation(result, span, left, right, finalType);
  case TokenType::AMPERSAND:
  case TokenType::PIPE:
  case TokenType::XOR:
  case TokenType::SHIFT_LEFT:
  case TokenType::SHIFT_RIGHT:
    return emitPromotedBitwise(result, span, op, left, right, finalType);
  default:
    return emitPromotedArithmetic(result, span, op, left, right, finalType);
  }
}

auto Codegen::emitShortCircuitLogical(const BinaryOp* node, lesma::Value* left)
    -> std::unique_ptr<lesma::Value> {
  bool const isAnd = node->getOperator() == TokenType::AND;
  lesma::Type* boolType = types.primitive(BaseType::TY_BOOL, builder->getInt1Ty());
  if (!left->getType()->is(BaseType::TY_BOOL)) {
    throw CodegenError(node->getSpan(), "Cannot use non-booleans for {}: {}", isAnd ? "and" : "or",
                       node->getLeft()->toString(sourceManager.get(), "", true));
  }
  // `a and b` evaluates b only when a is true, `a or b` only when a is false: b may depend on
  // a (`i < n and xs[i] > 0`) or have side effects.
  llvm::Function* fn = builder->GetInsertBlock()->getParent();
  auto* rhsBlock =
      llvm::BasicBlock::Create(theModule->getContext(), isAnd ? "and.rhs" : "or.rhs", fn);
  auto* mergeBlock =
      llvm::BasicBlock::Create(theModule->getContext(), isAnd ? "and.end" : "or.end", fn);
  llvm::BasicBlock* lhsEnd = builder->GetInsertBlock();
  if (isAnd) {
    builder->CreateCondBr(left->getLlvmValue(), rhsBlock, mergeBlock);
  } else {
    builder->CreateCondBr(left->getLlvmValue(), mergeBlock, rhsBlock);
  }
  builder->SetInsertPoint(rhsBlock);
  auto right = node->getRight()->accept(*this);
  setDebugLoc(node->getSpan());
  if (right == nullptr || !right->getType()->is(BaseType::TY_BOOL)) {
    throw CodegenError(node->getSpan(), "Cannot use non-booleans for {}: {}", isAnd ? "and" : "or",
                       node->getRight()->toString(sourceManager.get(), "", true));
  }
  llvm::BasicBlock* rhsEnd = builder->GetInsertBlock();
  bool const rhsFallsThrough = !rhsEnd->hasTerminator();
  if (rhsFallsThrough) {
    builder->CreateBr(mergeBlock);
  }
  builder->SetInsertPoint(mergeBlock);
  auto* phi = builder->CreatePHI(builder->getInt1Ty(), 2U, isAnd ? "and.result" : "or.result");
  phi->addIncoming(isAnd ? builder->getFalse() : builder->getTrue(), lhsEnd);
  if (rhsFallsThrough) {
    phi->addIncoming(right->getLlvmValue(), rhsEnd);
  }
  return std::make_unique<Value>("", boolType, phi);
}

auto Codegen::comparesByReference(lesma::Type* finalType, lesma::Value* left, lesma::Value* right)
    -> bool {
  if (finalType != nullptr && finalType->is(BaseType::TY_PTR)) {
    return false; // compared as pointers once cast to finalType
  }
  auto classOf = [](lesma::Value* v) -> lesma::Type* {
    lesma::Type* t = v != nullptr ? v->getType() : nullptr;
    if (t != nullptr && t->is(BaseType::TY_PTR)) {
      t = t->getElementType();
    }
    bool const heldByPointer =
        v != nullptr && v->getLlvmValue() != nullptr && v->getLlvmValue()->getType()->isPointerTy();
    return t != nullptr && t->is(BaseType::TY_CLASS) && heldByPointer ? t : nullptr;
  };
  lesma::Type* l = classOf(left);
  lesma::Type* r = classOf(right);
  if (l == nullptr || r == nullptr) {
    return false;
  }
  auto derivesFrom = [](lesma::Type* sub, lesma::Type* base) -> bool {
    for (lesma::Type* t = sub; t != nullptr; t = t->getClassSuperclass()) {
      if (t->isEqual(base)) {
        return true;
      }
    }
    return false;
  };
  return derivesFrom(l, r) || derivesFrom(r, l);
}

auto Codegen::visit(const BinaryOp* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  setDebugLoc(node->getSpan());
  auto left = node->getLeft()->accept(*this);
  if (node->getOperator() == TokenType::NULL_COALESCE) {
    lesma::Type* optionalType = left != nullptr ? left->getType() : nullptr;
    lesma::Type* payloadType = getOptionalPayloadType(optionalType);
    if (optionalType == nullptr || payloadType == nullptr || left->getLlvmValue() == nullptr) {
      throw CodegenError(node->getSpan(), "Nil-coalescing requires an optional left operand");
    }
    auto nullIndex = unionNullMemberIndex(optionalType);
    if (nullIndex == std::nullopt) {
      throw CodegenError(node->getSpan(), "Nil-coalescing could not resolve null union arm");
    }

    getOrCreateLlvmType(optionalType);
    getOrCreateLlvmType(payloadType);

    llvm::Value* leftAgg = left->getLlvmValue();
    if (llvm::isa<llvm::PointerType>(leftAgg->getType())) {
      leftAgg = builder->CreateLoad(optionalType->getLlvmType(), leftAgg, "coalesce.left");
    }
    llvm::Value* tagVal = builder->CreateExtractValue(leftAgg, {0U}, "coalesce.tag");
    llvm::Value* isNull =
        builder->CreateICmpEQ(tagVal, llvm::ConstantInt::get(tagVal->getType(), *nullIndex));

    llvm::Function* parentFunction = builder->GetInsertBlock()->getParent();
    auto* useDefaultBlock =
        llvm::BasicBlock::Create(theModule->getContext(), "coalesce.default", parentFunction);
    auto* useLeftBlock =
        llvm::BasicBlock::Create(theModule->getContext(), "coalesce.left", parentFunction);
    auto* mergeBlock =
        llvm::BasicBlock::Create(theModule->getContext(), "coalesce.merge", parentFunction);
    builder->CreateCondBr(isNull, useDefaultBlock, useLeftBlock);

    builder->SetInsertPoint(useLeftBlock);
    auto leftPayload =
        materializeNarrowedUnionValue(left.get(), payloadType, "coalesce.left.payload.tmp");
    llvm::Value* leftValue = leftPayload->getLlvmValue();
    llvm::BasicBlock* leftIncoming = builder->GetInsertBlock();
    builder->CreateBr(mergeBlock);

    builder->SetInsertPoint(useDefaultBlock);
    auto right = node->getRight()->accept(*this);
    if (right != nullptr && !right->getType()->isEqual(payloadType)) {
      right = cast(result, node->getSpan(), right.get(), payloadType);
    }
    if (payloadType->is(BaseType::TY_FUNCTION) && right != nullptr &&
        right->getStoresFuncValuePair() && right->getLlvmValue() != nullptr &&
        right->getLlvmValue()->getType()->isPointerTy()) {
      llvm::StructType* pairTy = getFuncValuePairLlvmType();
      right->setLlvmValue(builder->CreateLoad(pairTy, right->getLlvmValue(), "coalesce.right.fn"));
      right->setCategory(ValueCategory::DIRECT_VALUE);
    }
    llvm::Value* rightValue = right->getLlvmValue();
    llvm::Type* phiType = leftValue->getType();
    if (rightValue->getType() != phiType) {
      if (rightValue->getType()->isIntegerTy() && phiType->isIntegerTy()) {
        rightValue = builder->CreateIntCast(rightValue, phiType, /*isSigned=*/true, "coalesce.ic");
      } else if (rightValue->getType()->isFloatingPointTy() && phiType->isFloatingPointTy()) {
        rightValue = builder->CreateFPCast(rightValue, phiType, "coalesce.fc");
      } else if (rightValue->getType()->isPointerTy() && phiType->isPointerTy()) {
        rightValue = builder->CreateBitCast(rightValue, phiType, "coalesce.ptr.cast");
      } else if (theModule->getDataLayout().getTypeSizeInBits(rightValue->getType()) ==
                 theModule->getDataLayout().getTypeSizeInBits(phiType)) {
        rightValue = builder->CreateBitCast(rightValue, phiType, "coalesce.cast");
      } else {
        throw CodegenError(node->getSpan(), "Nil-coalescing operands lower to incompatible values");
      }
    }
    llvm::BasicBlock* rightIncoming = builder->GetInsertBlock();
    builder->CreateBr(mergeBlock);

    // Both arms must hand over the same ownership. The left payload comes out of the optional:
    // it is owned when the optional was (a call's +1 result). Retain whichever arm is borrowed so
    // the result is always +1 (it was +1 only when both were, so mixed cases leaked one).
    bool const arcPayload = TypeUtils::containsArcManagedValue(payloadType);
    bool const leftOwned = leftPayload->getArcOwnedValue() || left->getArcOwnedValue();
    bool const rightOwned = right != nullptr && right->getArcOwnedValue();
    bool const isPairPayload = payloadType->is(BaseType::TY_FUNCTION);
    // The retain branches on null, so it ends in a new block: re-terminate the arm from there.
    auto retainArmValue = [&](llvm::BasicBlock*& incoming, llvm::Value* value) -> void {
      incoming->getTerminator()->eraseFromParent();
      builder->SetInsertPoint(incoming);
      emitRetainLoadedValue(payloadType, value, isPairPayload);
      incoming = builder->GetInsertBlock();
      builder->CreateBr(mergeBlock);
    };
    if (arcPayload && (leftOwned || rightOwned)) {
      if (!leftOwned) {
        retainArmValue(leftIncoming, leftValue);
      }
      if (!rightOwned) {
        retainArmValue(rightIncoming, rightValue);
      }
    }
    builder->SetInsertPoint(mergeBlock);
    auto* phi = builder->CreatePHI(phiType, 2U, "coalesce.result");
    phi->addIncoming(leftValue, leftIncoming);
    phi->addIncoming(rightValue, rightIncoming);
    result = std::make_unique<Value>("", payloadType, phi);
    if (arcPayload && (leftOwned || rightOwned)) {
      result->setArcOwnedValue(true);
    }
    if (payloadType->is(BaseType::TY_FUNCTION)) {
      result->setStoresFuncValuePair(true);
      result->setCategory(ValueCategory::DIRECT_VALUE);
      result->setClosureCalleeUsesEnvParameter(
          leftPayload->getClosureCalleeUsesEnvParameter() ||
          (right != nullptr && right->getClosureCalleeUsesEnvParameter()));
    }
    return result;
  }
  if (node->getOperator() == TokenType::AND || node->getOperator() == TokenType::OR) {
    return emitShortCircuitLogical(node, left.get());
  }
  auto right = node->getRight()->accept(*this);
  setDebugLoc(node->getSpan());
  return emitBinaryOpOnValues(node, std::move(left), std::move(right));
}

auto Codegen::emitBinaryOpOnValues(const BinaryOp* node, std::unique_ptr<lesma::Value> left,
                                   std::unique_ptr<lesma::Value> right)
    -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  lesma::Type* finalType =
      (node->getOperator() == TokenType::SHIFT_LEFT ||
       node->getOperator() == TokenType::SHIFT_RIGHT)
          ? left->getType()
          : CodegenTypeUtils::getExtendedType(left->getType(), right->getType());
  if (finalType == nullptr && left->getType()->is(BaseType::TY_ENUM) &&
      right->getType()->is(BaseType::TY_ENUM) && left->getType()->isEqual(right->getType())) {
    finalType = left->getType();
  }
  auto emitUnionScalarEquality = [this, node,
                                  &result](lesma::Value* unionValue, lesma::Value* scalarValue,
                                           bool isEqual) -> std::unique_ptr<lesma::Value> {
    lesma::Type* unionTy = unionValue != nullptr ? unionValue->getType() : nullptr;
    lesma::Type* scalarTy = scalarValue != nullptr ? scalarValue->getType() : nullptr;
    if (unionTy == nullptr || scalarTy == nullptr || !unionTy->is(BaseType::TY_UNION)) {
      return nullptr;
    }
    std::optional<unsigned> memberIndex;
    for (unsigned i = 0; i < unionTy->getUnionMembers().size(); ++i) {
      Type* memberTy = unionTy->getUnionMembers()[i];
      if (memberTy != nullptr && memberTy->isEqual(scalarTy)) {
        memberIndex = i;
        break;
      }
    }
    if (!memberIndex.has_value()) {
      return nullptr;
    }

    Type* memberTy = unionTy->getUnionMembers().at(*memberIndex);
    if (!(memberTy->is(BaseType::TY_NULL) || memberTy->isFloatingPoint() ||
          memberTy->is(BaseType::TY_INT) || memberTy->is(BaseType::TY_BOOL) ||
          memberTy->is(BaseType::TY_PTR))) {
      return nullptr;
    }
    llvm::Function* parent = builder->GetInsertBlock()->getParent();
    auto* unionStructTy = llvm::cast<llvm::StructType>(getOrCreateLlvmType(unionTy));
    llvm::Value* unionStorage = unionValue->getLlvmValue();
    llvm::Value* unionPtr = unionStorage;
    if (!unionStorage->getType()->isPointerTy()) {
      llvm::AllocaInst* tmpSlot = createAllocaInEntry(parent, unionStructTy, "union.cmp.slot");
      builder->CreateStore(unionStorage, tmpSlot);
      unionPtr = tmpSlot;
    }

    llvm::Value* tagPtr =
        builder->CreateStructGEP(unionStructTy, unionPtr, 0U, "union.cmp.tag.ptr");
    llvm::Type* tagTy = getOrCreateUnionTagLlvmType(unionTy);
    llvm::Value* tagVal = builder->CreateLoad(tagTy, tagPtr, "union.cmp.tag");
    llvm::Value* isActive =
        builder->CreateICmpEQ(tagVal, llvm::ConstantInt::get(tagTy, *memberIndex), "union.cmp.arm");
    if (memberTy->is(BaseType::TY_NULL)) {
      llvm::Value* isNull = isEqual ? isActive : builder->CreateNot(isActive, "union.cmp.ne");
      releaseOwnedTemporary(unionValue); // `f() == null`: the call's result is not kept
      return makeBoolCompareResult(isNull);
    }
    llvm::BasicBlock* const activeBlock =
        llvm::BasicBlock::Create(theModule->getContext(), "union.cmp.active", parent);
    llvm::BasicBlock* const inactiveBlock =
        llvm::BasicBlock::Create(theModule->getContext(), "union.cmp.inactive", parent);
    llvm::BasicBlock* const mergeBlock =
        llvm::BasicBlock::Create(theModule->getContext(), "union.cmp.merge", parent);
    builder->CreateCondBr(isActive, activeBlock, inactiveBlock);

    builder->SetInsertPoint(activeBlock);
    llvm::Value* payload = emitUnionPayloadLoadFromSlot(unionPtr, unionTy, memberTy);
    auto scalarCasted = cast(result, node->getSpan(), scalarValue, memberTy);
    llvm::Value* payloadEq = nullptr;
    if (memberTy->isFloatingPoint()) {
      payloadEq = builder->CreateFCmpOEQ(payload, scalarCasted->getLlvmValue());
    } else {
      payloadEq = builder->CreateICmpEQ(payload, scalarCasted->getLlvmValue());
    }
    llvm::BasicBlock* activeIncoming = builder->GetInsertBlock();
    builder->CreateBr(mergeBlock);

    builder->SetInsertPoint(inactiveBlock);
    llvm::BasicBlock* inactiveIncoming = builder->GetInsertBlock();
    builder->CreateBr(mergeBlock);

    builder->SetInsertPoint(mergeBlock);
    llvm::PHINode* eqPhi = builder->CreatePHI(builder->getInt1Ty(), 2U, "union.cmp.eq");
    eqPhi->addIncoming(payloadEq, activeIncoming);
    eqPhi->addIncoming(builder->getFalse(), inactiveIncoming);
    return makeBoolCompareResult(isEqual ? eqPhi : builder->CreateNot(eqPhi, "union.cmp.ne"));
  };
  auto emitNullEquality = [this](lesma::Value* lhs, lesma::Value* rhs,
                                 bool isEqual) -> std::unique_ptr<lesma::Value> {
    Type* lhsTy = lhs != nullptr ? lhs->getType() : nullptr;
    Type* rhsTy = rhs != nullptr ? rhs->getType() : nullptr;
    if (lhsTy == nullptr || rhsTy == nullptr) {
      return nullptr;
    }
    bool lhsNull = lhsTy->is(BaseType::TY_NULL);
    bool rhsNull = rhsTy->is(BaseType::TY_NULL);
    if ((lhsTy->is(BaseType::TY_UNION) && rhsNull) || (rhsTy->is(BaseType::TY_UNION) && lhsNull)) {
      return nullptr;
    }
    if (!lhsNull && !rhsNull) {
      return nullptr;
    }
    if (lhsNull && rhsNull) {
      return makeBoolCompareResult(isEqual ? builder->getTrue() : builder->getFalse());
    }

    lesma::Value* nonNullSide = lhsNull ? rhs : lhs;
    llvm::Value* nonNullValue = nonNullSide != nullptr ? nonNullSide->getLlvmValue() : nullptr;
    if (nonNullValue != nullptr && nonNullValue->getType()->isPointerTy()) {
      llvm::Value* isNullPtr =
          builder->CreateIsNull(nonNullValue, isEqual ? "cmp.null.eq" : "cmp.null.ne.base");
      return makeBoolCompareResult(isEqual ? isNullPtr
                                           : builder->CreateNot(isNullPtr, "cmp.null.ne"));
    }
    return makeBoolCompareResult(isEqual ? builder->getFalse() : builder->getTrue());
  };

  TokenType const op = node->getOperator();
  bool const isEqual = op == TokenType::EQUAL_EQUAL;
  switch (op) {
  case TokenType::MINUS:
  case TokenType::PLUS:
  case TokenType::STAR:
  case TokenType::SLASH:
  case TokenType::MOD:
  case TokenType::POWER:
  case TokenType::AMPERSAND:
  case TokenType::PIPE:
  case TokenType::XOR:
  case TokenType::SHIFT_LEFT:
  case TokenType::SHIFT_RIGHT:
    if (auto value = emitPromotedBinary(result, node->getSpan(), op, left, right, finalType)) {
      return value;
    }
    break;
  case TokenType::EQUAL_EQUAL:
  case TokenType::BANG_EQUAL: {
    auto const identity = isEqual ? llvm::CmpInst::ICMP_EQ : llvm::CmpInst::ICMP_NE;
    Type* lty = left->getType();
    Type* rty = right->getType();
    if (lty != nullptr && rty != nullptr) {
      if (auto nullCmp = emitNullEquality(left.get(), right.get(), isEqual)) {
        return nullCmp;
      }
      if (auto unionCmp = emitUnionScalarEquality(left.get(), right.get(), isEqual)) {
        return unionCmp;
      }
      if (auto unionCmp = emitUnionScalarEquality(right.get(), left.get(), isEqual)) {
        return unionCmp;
      }
      if (auto optionalCmp = emitOptionalEquality(node, left.get(), right.get())) {
        return optionalCmp;
      }
      if (auto unionCmp = emitUnionEquality(node, left.get(), right.get())) {
        return unionCmp;
      }
      if (lty->is(BaseType::TY_PTR) && rty->is(BaseType::TY_INT)) {
        llvm::Value* lv = builder->CreatePtrToInt(left->getLlvmValue(), builder->getInt64Ty());
        return makeBoolCompareResult(builder->CreateICmp(identity, lv, right->getLlvmValue()));
      }
      if (rty->is(BaseType::TY_PTR) && lty->is(BaseType::TY_INT)) {
        llvm::Value* rv = builder->CreatePtrToInt(right->getLlvmValue(), builder->getInt64Ty());
        return makeBoolCompareResult(builder->CreateICmp(identity, left->getLlvmValue(), rv));
      }
    }
    if (auto overloaded = callClassComparisonOverload(result, node, left.get(), right.get())) {
      return overloaded;
    }
    if (currentGenericTypes.empty() && comparesByReference(finalType, left.get(), right.get())) {
      return makeBoolCompareResult(
          builder->CreateICmp(identity, left->getLlvmValue(), right->getLlvmValue()));
    }
    left = cast(result, node->getSpan(), left.get(), finalType);
    right = cast(result, node->getSpan(), right.get(), finalType);
    if (finalType == nullptr) {
      break;
    }
    if (finalType->is(BaseType::TY_ENUM)) {
      auto leftName = left->getType()->getLlvmType()->getStructName().str();
      auto rightName = right->getType()->getLlvmType()->getStructName().str();
      if (leftName != rightName) {
        throw CodegenError(node->getSpan(), "Illegal comparison of two different enums: {} and {}",
                           leftName, rightName);
      }
      llvm::Value* leftVal = builder->CreateExtractValue(left->getLlvmValue(), {0});
      llvm::Value* rightVal = builder->CreateExtractValue(right->getLlvmValue(), {0});
      return makeBoolCompareResult(builder->CreateICmp(identity, leftVal, rightVal));
    }
    if (finalType->isFloatingPoint() ||
        finalType->isOneOf({BaseType::TY_PTR, BaseType::TY_INT, BaseType::TY_BOOL})) {
      return makeBoolCompareResult(builder->CreateCmp(comparisonPredicate(op, finalType),
                                                      left->getLlvmValue(), right->getLlvmValue()));
    }
    break;
  }
  case TokenType::GREATER:
  case TokenType::GREATER_EQUAL:
  case TokenType::LESS:
  case TokenType::LESS_EQUAL:
    if (auto overloaded = callClassComparisonOverload(result, node, left.get(), right.get())) {
      return overloaded;
    }
    left = cast(result, node->getSpan(), left.get(), finalType);
    right = cast(result, node->getSpan(), right.get(), finalType);
    if (finalType != nullptr && (finalType->isFloatingPoint() || finalType->is(BaseType::TY_INT))) {
      return makeBoolCompareResult(builder->CreateCmp(comparisonPredicate(op, finalType),
                                                      left->getLlvmValue(), right->getLlvmValue()));
    }
    break;
  default:
    throw CodegenError(node->getSpan(), "Unimplemented binary operator: {}", NAMEOF_ENUM(op));
  }

  auto isNullLiteralExpr = [](const Expression* expr) -> bool {
    const auto* literal = llvm::dyn_cast_if_present<Literal>(expr);
    return literal != nullptr && literal->getType() == TokenType::NIL;
  };
  bool const leftIsNullLiteral = isNullLiteralExpr(node->getLeft());
  bool const rightIsNullLiteral = isNullLiteralExpr(node->getRight());
  if ((isEqual || op == TokenType::BANG_EQUAL) && (leftIsNullLiteral || rightIsNullLiteral)) {
    if (leftIsNullLiteral && rightIsNullLiteral) {
      return makeBoolCompareResult(builder->getInt1(isEqual));
    }
    lesma::Value* nonNullSide = leftIsNullLiteral ? right.get() : left.get();
    llvm::Value* nonNullValue = nonNullSide != nullptr ? nonNullSide->getLlvmValue() : nullptr;
    if (nonNullValue != nullptr && nonNullValue->getType()->isPointerTy()) {
      llvm::Value* isNullPtr =
          builder->CreateIsNull(nonNullValue, isEqual ? "cmp.ast.null.eq" : "cmp.ast.null.ne");
      return makeBoolCompareResult(isEqual ? isNullPtr
                                           : builder->CreateNot(isNullPtr, "cmp.ast.null.not"));
    }
    return makeBoolCompareResult(builder->getInt1(!isEqual));
  }

  if (auto operatorName = OperatorUtils::getBinaryOperatorName(op); operatorName.has_value()) {
    return callMethodByName(result, node->getSpan(), left.get(), std::string{*operatorName},
                            {right.get()});
  }

  throw CodegenError(node->getSpan(), "Operator {} is not supported for types {} and {}",
                     NAMEOF_ENUM(op), left->getType()->toString(), right->getType()->toString());
}

auto Codegen::comparisonPredicate(TokenType op, lesma::Type* type) -> llvm::CmpInst::Predicate {
  using Predicate = llvm::CmpInst::Predicate;
  bool const isFloat = type->isFloatingPoint();
  bool const isSigned = type->isSigned();
  switch (op) {
  case TokenType::EQUAL_EQUAL:
    return isFloat ? Predicate::FCMP_OEQ : Predicate::ICMP_EQ;
  case TokenType::BANG_EQUAL:
    return isFloat ? Predicate::FCMP_UNE : Predicate::ICMP_NE;
  case TokenType::GREATER:
    return isFloat ? Predicate::FCMP_OGT : (isSigned ? Predicate::ICMP_SGT : Predicate::ICMP_UGT);
  case TokenType::GREATER_EQUAL:
    return isFloat ? Predicate::FCMP_OGE : (isSigned ? Predicate::ICMP_SGE : Predicate::ICMP_UGE);
  case TokenType::LESS:
    return isFloat ? Predicate::FCMP_OLT : (isSigned ? Predicate::ICMP_SLT : Predicate::ICMP_ULT);
  default:
    return isFloat ? Predicate::FCMP_OLE : (isSigned ? Predicate::ICMP_SLE : Predicate::ICMP_ULE);
  }
}

auto Codegen::applyFlowNarrowing(std::unique_ptr<lesma::Value>& result, lesma::Type* flowType,
                                 const char* name) -> void {
  if (flowType != nullptr && result != nullptr && result->getType() != nullptr &&
      result->getType()->is(BaseType::TY_UNION) && !flowType->isEqual(result->getType())) {
    result = materializeNarrowedUnionValue(result.get(), flowType, name);
  }
}

auto Codegen::visit(const SubscriptOp* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  setDebugLoc(node->getSpan());
  auto listValue = node->getLeft()->accept(*this);
  auto indexValue = node->getIndex()->accept(*this);
  setDebugLoc(node->getSpan());
  lesma::Type* listType = listValue != nullptr ? listValue->getType() : nullptr;
  if (listType != nullptr && listType->is(BaseType::TY_TUPLE)) {
    auto* idxLit = llvm::dyn_cast_if_present<Literal>(node->getIndex());
    if (idxLit == nullptr || idxLit->getType() != TokenType::INTEGER) {
      throw CodegenError(node->getIndex()->getSpan(),
                         "Tuple index must be a non-negative integer literal");
    }
    auto idxOpt = parseLesmaIntegerLiteral(idxLit->getValue());
    if (!idxOpt) {
      throw CodegenError(node->getIndex()->getSpan(), "Invalid tuple index literal");
    }
    if (*idxOpt < 0) {
      throw CodegenError(node->getIndex()->getSpan(), "Tuple index must be non-negative");
    }
    if (static_cast<unsigned long long>(*idxOpt) > std::numeric_limits<unsigned>::max()) {
      throw CodegenError(node->getIndex()->getSpan(), "Tuple index is too large");
    }
    auto const idx = static_cast<unsigned>(*idxOpt);
    std::vector<Field*> const tf = listType->getFields();
    if (idx >= tf.size()) {
      throw CodegenError(node->getSpan(), "Invalid index on tuple");
    }
    llvm::Value* ev = builder->CreateExtractValue(listValue->getLlvmValue(), idx, "tuple.sub");
    result = std::make_unique<Value>("", tf[idx]->type, ev);
  } else {
    if (isAssignment) {
      throw CodegenError(node->getSpan(), "Operator [] assignment requires operator []=");
    }
    result = callMethodByName(result, node->getSpan(), listValue.get(),
                              std::string{OperatorUtils::SUBSCRIPT_GET_NAME}, {indexValue.get()});
    if (listType == nullptr || !listType->is(BaseType::TY_ARRAY)) {
      releaseSubscriptedTemporary(result, listValue.get());
    }
  }
  applyFlowNarrowing(result, node->getLspFlowSensitiveType(), "subscript.union.narrow.tmp");
  return result;
}

auto Codegen::releaseSubscriptedTemporary(std::unique_ptr<lesma::Value>& result,
                                          lesma::Value* container) -> void {
  // `mk()[0]`, `d["k"][1]`: the element is borrowed from a temporary container that nothing else
  // holds. Take a reference to the element, then release the container (it leaked whole).
  if (container == nullptr || !container->getArcOwnedValue() || result == nullptr ||
      result->getType() == nullptr || result->getLlvmValue() == nullptr ||
      result->getStoresFuncValuePair() || builder->GetInsertBlock() == nullptr ||
      builder->GetInsertBlock()->hasTerminator()) {
    return;
  }
  if (TypeUtils::containsArcManagedValue(result->getType()) && !result->getArcOwnedValue()) {
    if (TypeUtils::mayBorrowRawStorage(result->getType())) {
      return; // a raw pointer into the container's storage: keep the container alive
    }
    emitRetainLoadedValue(result->getType(), result->getLlvmValue(), false);
    result->setArcOwnedValue(true);
  }
  releaseOwnedTemporary(container);
}

auto Codegen::dotMember(const DotOp* node, bool describeFound) const
    -> std::pair<const Literal*, const FuncCall*> {
  const auto* field = llvm::dyn_cast_if_present<Literal>(node->getRight());
  const auto* method = llvm::dyn_cast_if_present<FuncCall>(node->getRight());
  if (field == nullptr && method == nullptr) {
    if (!describeFound) {
      throw CodegenError(node->getRight()->getSpan(),
                         "Expected identifier or method call right-hand of dot operator");
    }
    throw CodegenError(node->getRight()->getSpan(),
                       "Expected identifier or method call right-hand of dot operator, found {}",
                       node->getRight()->toString(sourceManager.get(), "", true));
  }
  if (field != nullptr && field->getType() != TokenType::IDENTIFIER) {
    field = nullptr;
  }
  return {field, method};
}

auto Codegen::evaluateCallArgs(std::unique_ptr<lesma::Value>& result, const FuncCall* call)
    -> EvaluatedCallArgs {
  EvaluatedCallArgs args;
  evaluateCallArgValues(result, call, args.storage, args.values);
  evaluateCallExplicitTypeArgs(result, call, args.explicitTypes);
  return args;
}

auto Codegen::emitPayloadlessEnumVariant(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                                         lesma::Type* enumType, const std::string& name)
    -> std::unique_ptr<lesma::Value> {
  int const variantIndex = TypeUtils::findIndexInEnumVariants(enumType, name);
  if (variantIndex < 0) {
    throw CodegenError(span, "Unknown enum variant {}", name);
  }
  EnumVariant* variant = enumType->getEnumVariants()[static_cast<size_t>(variantIndex)];
  if (variant == nullptr || !variant->payloadTypes.empty()) {
    throw CodegenError(span, "Payload-bearing enum variant {} must be called with arguments", name);
  }
  return emitEnumConstructValue(result, span, enumType, static_cast<unsigned>(variantIndex), {});
}

auto Codegen::visit(const DotOp* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  setDebugLoc(node->getSpan());
  if (llvm::isa_and_present<SuperExpr>(node->getLeft())) {
    lowerDotOpSuperMethodCall(result, node);
    return result;
  }

  auto leftValue = node->getLeft()->accept(*this);
  const auto* left = llvm::dyn_cast_if_present<Literal>(node->getLeft());
  if (leftValue != nullptr && leftValue->getType() != nullptr &&
      leftValue->getType()->is(BaseType::TY_IMPORT) && left != nullptr &&
      left->getType() == TokenType::IDENTIFIER) {
    if (Value* nominalSym = scope->lookupStruct(left->getValue());
        nominalSym != nullptr && nominalSym->getType() != nullptr &&
        nominalSym->getType()->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM})) {
      leftValue = std::make_unique<Value>(*nominalSym);
      leftValue->setCategory(ValueCategory::TYPE_SYMBOL);
      leftValue->setLlvmValue(nullptr);
    }
  }
  setDebugLoc(node->getSpan());
  lesma::Type* const leftType = leftValue != nullptr ? leftValue->getType() : nullptr;
  auto callEnumMethod = [&](lesma::Value* receiver, const FuncCall* call) {
    auto args = evaluateCallArgs(result, call);
    return callMethodByName(result, node->getSpan(), receiver, call->getName(), args.values,
                            args.explicitTypes, call->getResolvedSymbol(), call);
  };
  if (leftType != nullptr && leftType->is(BaseType::TY_ARRAY)) {
    auto* call = llvm::dyn_cast_if_present<FuncCall>(node->getRight());
    if (call == nullptr) {
      throw CodegenError(node->getSpan(), "Expected list method call after dot");
    }
    auto args = evaluateCallArgs(result, call);
    setDebugLoc(node->getSpan());
    return callMethodByName(result, node->getSpan(), leftValue.get(), call->getName(), args.values,
                            args.explicitTypes);
  }

  if (leftType != nullptr && leftType->is(BaseType::TY_UNION)) {
    auto* method = llvm::dyn_cast_if_present<FuncCall>(node->getRight());
    if (method == nullptr) {
      throw CodegenError(node->getSpan(), "Dot on a union requires a method call");
    }
    auto args = evaluateCallArgs(result, method);
    setDebugLoc(node->getSpan());
    result = emitUnionClassMethodDispatch(result, node->getSpan(), leftValue.get(),
                                          method->getName(), args.values, args.explicitTypes);
    applyFlowNarrowing(result, node->getLspFlowSensitiveType(), "dot.union.narrow.tmp");
    return result;
  }

  if (leftType != nullptr) {
    lesma::Type* receiverType = leftType;
    bool const isPointer = leftType->is(BaseType::TY_PTR) && leftType->getElementType() != nullptr;
    if ((isPointer ? leftType->getElementType() : leftType)->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
      auto* call = llvm::dyn_cast_if_present<FuncCall>(node->getRight());
      if (call == nullptr) {
        throw CodegenError(node->getSpan(), "Expected method call after dot on trait value");
      }
      auto args = evaluateCallArgs(result, call);
      setDebugLoc(node->getSpan());
      return callMethodByName(result, node->getSpan(), leftValue.get(), call->getName(),
                              args.values, args.explicitTypes, call->getResolvedSymbol());
    }
    bool const isTypeSymbol = leftValue->getCategory() == ValueCategory::TYPE_SYMBOL;
    if (receiverType->is(BaseType::TY_GENERIC) && isTypeSymbol) {
      auto it = currentGenericTypes.find(receiverType->getGenericName());
      if (it != currentGenericTypes.end()) {
        receiverType = it->second;
        if (receiverType->is(BaseType::TY_PTR) && receiverType->getElementType() != nullptr) {
          receiverType = receiverType->getElementType();
        }
        if (auto* method = llvm::dyn_cast_if_present<FuncCall>(node->getRight());
            method != nullptr && receiverType->is(BaseType::TY_CLASS)) {
          emitClassStaticMethodCall(result, node, receiverType, method);
          return result;
        }
      }
    }
    if (isLesmaPtrToClass(receiverType)) {
      receiverType = receiverType->getElementType();
    }
    if (receiverType->is(BaseType::TY_ENUM)) {
      auto [field, method] = dotMember(node, false);
      if (field != nullptr && isTypeSymbol) {
        return emitPayloadlessEnumVariant(result, node->getSpan(), receiverType, field->getValue());
      }
      if (method != nullptr) {
        return callEnumMethod(leftValue.get(), method);
      }
      throw CodegenError(node->getSpan(), "Enums do not expose fields via dot access");
    }
    if (receiverType->is(BaseType::TY_CLASS)) {
      auto [field, method] = dotMember(node, true);
      auto* cls = lookupClassStructSymbol(result, receiverType);
      if (cls == nullptr) {
        throw CodegenError(node->getLeft()->getSpan(), "Cannot find related class {}",
                           receiverType->getDisplayName().empty() ? "(unknown)"
                                                                  : receiverType->getDisplayName());
      }
      if (field != nullptr && isTypeSymbol) {
        return emitClassStaticFieldValue(receiverType, field->getValue(),
                                         node->getRight()->getSpan(), node->getSpan());
      }
      if (field != nullptr) {
        result = emitClassInstanceDataField(cls, leftValue->getLlvmValue(), field->getValue(),
                                            node->getRight()->getSpan(), true);
        if (!isAssignment && leftValue->getArcOwnedValue() && !result->getStoresFuncValuePair()) {
          // `getUser().name`: the object is a temporary. Keep the field's value, then release
          // the object (it leaked before). A function field stays inside the object, which
          // therefore stays too.
          if (TypeUtils::containsArcManagedValue(result->getType())) {
            emitRetainLoadedValue(result->getType(), result->getLlvmValue(), false);
            result->setArcOwnedValue(true);
          }
          releaseOwnedTemporary(leftValue.get());
        }
        applyFlowNarrowing(result, node->getLspFlowSensitiveType(), "dot.union.narrow.tmp");
        return result;
      }
      if (method != nullptr && isTypeSymbol) {
        emitClassStaticMethodCall(result, node, receiverType, method);
        return result;
      }
      if (method != nullptr) {
        emitClassInstanceMethodCall(result, node, leftValue.get(), method);
        return result;
      }
    }
  }

  if (left != nullptr) {
    if (left->getType() != TokenType::IDENTIFIER) {
      throw CodegenError(node->getLeft()->getSpan(),
                         "Expected identifier left-hand of dot operator, found {}",
                         node->getRight()->toString(sourceManager.get(), "", true));
    }
    auto* typeSym = scope->lookupType(left->getValue());
    if (typeSym == nullptr) {
      // A class instance returned above, unless the right-hand side names no member.
      if (leftType == nullptr ||
          (!leftType->is(BaseType::TY_CLASS) && !isLesmaPtrToClass(leftType))) {
        throw CodegenError(node->getLeft()->getSpan(), "Cannot apply dot accessor on {}",
                           left->getValue());
      }
    } else {
      if (typeSym->is(BaseType::TY_IMPORT)) {
        if (Value* nominalSym = scope->lookupStruct(left->getValue());
            nominalSym != nullptr && nominalSym->getType() != nullptr &&
            nominalSym->getType()->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM})) {
          lesma::Type* nominalType = nominalSym->getType();
          bool const isEnum = nominalType->is(BaseType::TY_ENUM);
          auto [field, method] = dotMember(node, !isEnum);
          if (field != nullptr && isEnum) {
            return emitPayloadlessEnumVariant(result, node->getSpan(), nominalType,
                                              field->getValue());
          }
          if (field != nullptr) {
            return emitClassStaticFieldValue(nominalType, field->getValue(),
                                             node->getRight()->getSpan(), node->getSpan());
          }
          if (method != nullptr && isEnum) {
            return callEnumMethod(nominalSym, method);
          }
          if (method != nullptr) {
            emitClassStaticMethodCall(result, node, nominalType, method);
            return result;
          }
        }
      }
      // Assuming it's an enum or statically accessed class
      if (!typeSym->isOneOf({BaseType::TY_ENUM, BaseType::TY_CLASS, BaseType::TY_IMPORT})) {
        throw CodegenError(node->getLeft()->getSpan(), "Cannot apply dot accessor on {}",
                           left->getValue());
      }

      if (typeSym->is(BaseType::TY_ENUM)) {
        auto* right = llvm::dyn_cast_if_present<Literal>(node->getRight());
        if (right == nullptr || right->getType() != TokenType::IDENTIFIER) {
          throw CodegenError(node->getRight()->getSpan(),
                             "Expected identifier right-hand of dot operator, found {}",
                             node->getRight()->toString(sourceManager.get(), "", true));
        }
        auto val = TypeUtils::findIndexInFields(typeSym, right->getValue());
        if (val == -1) {
          throw CodegenError(node->getLeft()->getSpan(), "Identifier {} not in {}",
                             right->getValue(), left->getValue());
        }

        auto* structVal = scope->lookupStruct(left->getValue());
        llvm::Type* enumLlvmType = structVal->getType()->getLlvmType();
        auto* enumPtr = builder->CreateAlloca(enumLlvmType);
        auto* tagPtr = builder->CreateStructGEP(enumLlvmType, enumPtr, 0);
        builder->CreateStore(builder->getInt8(val), tagPtr);
        // Enum variant literals are returned by value (not pointer).
        return std::make_unique<Value>("", structVal->getType(),
                                       builder->CreateLoad(enumLlvmType, enumPtr));
      }

      if (typeSym->is(BaseType::TY_IMPORT)) {
        auto [field, method] = dotMember(node, true);
        auto pathIt = importAliasToModulePath.find(left->getValue());
        bool const knownModule = pathIt != importAliasToModulePath.end();
        std::string const modulePath =
            knownModule ? normalizeResolvedFilesystemPath(pathIt->second) : std::string();
        if (field != nullptr && knownModule) {
          std::string const name = field->getValue();
          lesma::Type* memTy = nullptr;
          for (size_t i = 0; i < importedModules->size(); ++i) {
            if (normalizeResolvedFilesystemPath(importedModules->at(i)) == modulePath) {
              Value* vs = importedScopes->at(i)->lookup(name);
              if (vs != nullptr && vs->getDeclarationKind() == ValueDeclarationKind::VARIABLE &&
                  vs->isExported()) {
                memTy = vs->getType();
                break;
              }
            }
          }
          if (memTy != nullptr) {
            getOrCreateLlvmType(memTy);
            bool const isClassReference = memTy->is(BaseType::TY_CLASS) || isLesmaPtrToClass(memTy);
            llvm::Type* storageTy = isClassReference ? builder->getPtrTy() : memTy->getLlvmType();
            std::string const mangled = MangleUtils::getGlobalVariableSymbolName(modulePath, name);
            llvm::GlobalVariable* gv = theModule->getGlobalVariable(mangled, true);
            if (gv == nullptr) {
              gv = new llvm::GlobalVariable(*theModule, storageTy, false,
                                            llvm::GlobalValue::ExternalLinkage, nullptr, mangled);
            }
            if (!isAssignment) {
              return std::make_unique<Value>("", memTy, builder->CreateLoad(storageTy, gv));
            }
            return std::make_unique<Value>(
                "", isClassReference ? types.pointerTo(memTy, builder->getPtrTy()) : memTy, gv);
          }
          // `module.Type` as the receiver of a static call or an enum variant.
          if (auto* resolvedType = field->getResolvedSymbol();
              resolvedType != nullptr && resolvedType->getType() != nullptr &&
              resolvedType->getCategory() == ValueCategory::TYPE_SYMBOL &&
              resolvedType->getType()->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM})) {
            getOrCreateLlvmType(resolvedType->getType());
            result = std::make_unique<Value>(*resolvedType);
            result->setLlvmValue(nullptr);
            result->setCategory(ValueCategory::TYPE_SYMBOL);
            return result;
          }
        }
        if (field != nullptr) {
          throw CodegenError(node->getRight()->getSpan(), "Unknown module member '{}'",
                             field->getValue());
        }

        if (method != nullptr) {
          auto tmpAlias = alias;
          alias = left->getValue();
          size_t const moduleCount = std::min(importedModules->size(), importedScopes->size());
          for (size_t i = 0; knownModule && i < moduleCount; ++i) {
            if (normalizeResolvedFilesystemPath(importedModules->at(i)) == modulePath) {
              moduleQualifiedCallScope = importedScopes->at(i).get();
              break;
            }
          }
          result = genFuncCall(result, method, {});
          alias = tmpAlias;
          return result;
        }
      }
    }
  }
  throw CodegenError(node->getSpan(), "Unimplemented dot accessor: {}",
                     node->toString(sourceManager.get(), "", true));
}

auto Codegen::addressOfScalarVariable(const Expression* expr) -> std::unique_ptr<lesma::Value> {
  const auto* literal = llvm::dyn_cast_if_present<Literal>(expr);
  if (literal == nullptr || literal->getType() != TokenType::IDENTIFIER) {
    return nullptr;
  }
  lesma::Value* symbol = scope->lookup(literal->getValue());
  if (symbol == nullptr || symbol->getCategory() != ValueCategory::ADDRESSABLE_STORAGE ||
      symbol->getType() == nullptr || symbol->getLlvmValue() == nullptr ||
      !symbol->getLlvmValue()->getType()->isPointerTy()) {
    return nullptr;
  }
  // Plain data only (`var n: int` for a C out-parameter): ARC-managed values, unions and
  // closures have storage the program must not see through a raw pointer.
  lesma::Type* type = symbol->getType();
  bool const scalar = type->isOneOf({BaseType::TY_INT, BaseType::TY_FLOAT, BaseType::TY_FLOAT32,
                                     BaseType::TY_BOOL, BaseType::TY_STRING}) ||
                      type->isRawPointer();
  if (!scalar) {
    return nullptr;
  }
  auto pointer =
      std::make_unique<Value>(std::make_unique<Type>(BaseType::TY_PTR, builder->getPtrTy(), type));
  pointer->setLlvmValue(symbol->getLlvmValue());
  return pointer;
}

auto Codegen::visit(const UnaryOp* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  setDebugLoc(node->getSpan());
  TokenType const op = node->getOperator();
  if (op == TokenType::AMPERSAND) {
    if (auto address = addressOfScalarVariable(node->getExpression())) {
      return address;
    }
  }
  auto operand = node->getExpression()->accept(*this);
  setDebugLoc(node->getSpan());
  lesma::Type* const type = operand->getType();
  llvm::Value* const value = operand->getLlvmValue();
  switch (op) {
  case TokenType::MINUS:
    if (type->is(BaseType::TY_INT)) {
      return std::make_unique<Value>(
          "",
          node->isNegatedInt64MinLiteral() ? types.integer(64, true, builder->getInt64Ty()) : type,
          builder->CreateNeg(value));
    }
    if (type->isFloatingPoint()) {
      return std::make_unique<Value>("", type, builder->CreateFNeg(value));
    }
    break;
  case TokenType::NOT:
  case TokenType::BANG:
  case TokenType::TILDE:
    if (type->is(op == TokenType::TILDE ? BaseType::TY_INT : BaseType::TY_BOOL)) {
      return std::make_unique<Value>("", type, builder->CreateNot(value));
    }
    break;
  case TokenType::STAR:
    if (!type->is(BaseType::TY_PTR)) {
      throw CodegenError(node->getSpan(), "Cannot apply {} to {}", NAMEOF_ENUM(op),
                         node->getExpression()->toString(sourceManager.get(), "", true));
    }
    return std::make_unique<Value>(
        "", type->getElementType(),
        builder->CreateLoad(type->getElementType()->getLlvmType(), value));
  case TokenType::AMPERSAND: {
    // Not a variable (`&f()`): the address of a copy.
    llvm::Value* slot = createAllocaInEntry(builder->GetInsertBlock()->getParent(),
                                            type->getLlvmType(), "addr.tmp");
    builder->CreateStore(value, slot);
    result = std::make_unique<Value>(
        std::make_unique<Type>(BaseType::TY_PTR, builder->getPtrTy(), type));
    result->setLlvmValue(slot);
    return result;
  }
  default:
    throw CodegenError(node->getSpan(), "Unknown unary operator, cannot apply {} to {}",
                       NAMEOF_ENUM(op),
                       node->getExpression()->toString(sourceManager.get(), "", true));
  }
  return callMethodByName(result, node->getSpan(), operand.get(),
                          std::string{*OperatorUtils::getUnaryOperatorName(op)});
}

auto Codegen::emitClassObjectAlloc(lesma::Type* classType, const llvm::Twine& name)
    -> llvm::Value* {
  llvm::Type* structType = getOrCreateLlvmType(classType);
  auto* size =
      builder->getInt64(theModule->getDataLayout().getTypeAllocSize(structType).getFixedValue());
  llvm::Value* handle = emitArcAlloc(size, getOrCreateArcDestroyFunction(classType), name);
  emitInitClassVtablePointer(classType, handle);
  return handle;
}

auto Codegen::emitBufferHeaderAlloc(lesma::Type* bufferType, const llvm::Twine& name)
    -> llvm::Value* {
  auto* headerSize = builder->getInt64(theModule->getDataLayout()
                                           .getTypeAllocSize(getOrCreateListStructType(bufferType))
                                           .getFixedValue());
  return emitArcAlloc(headerSize, getOrCreateArcDestroyFunction(bufferType), name);
}

auto Codegen::emitBufferLiteralData(llvm::Type* storedType, size_t count, const llvm::Twine& name)
    -> llvm::Value* {
  if (count == 0U) {
    return llvm::ConstantPointerNull::get(builder->getPtrTy());
  }
  uint64_t const elementSize =
      theModule->getDataLayout().getTypeAllocSize(storedType).getFixedValue();
  return emitMalloc(builder->getInt64(elementSize * count), name);
}

auto Codegen::emitStoreLiteralElement(const Expression* element, llvm::SMRange literalSpan,
                                      llvm::SMRange elementSpan, lesma::Type* elementType,
                                      llvm::Type* storedType, llvm::Value* dataPtr, size_t index,
                                      const char* slotName) -> void {
  std::unique_ptr<lesma::Value> value = element->accept(*this);
  setDebugLoc(literalSpan);
  auto* elementPtr = builder->CreateGEP(storedType, dataPtr, builder->getInt64(index), slotName);
  bool elementOwned = false;
  auto* stored =
      getListStoredElementValue(value, elementSpan, value.get(), elementType, elementOwned);
  if (!elementOwned && TypeUtils::containsArcManagedValue(elementType)) {
    emitRetainLoadedValue(elementType, stored, value->getStoresFuncValuePair());
  }
  builder->CreateStore(stored, elementPtr);
}

auto Codegen::emitInitBufferHeader(lesma::Type* bufferType, llvm::Value* header,
                                   llvm::Value* dataPtr, size_t count) -> void {
  auto* length = builder->getInt64(count);
  emitStoreListDataPtr(bufferType, header, dataPtr);
  emitStoreListLength(bufferType, header, length);
  emitStoreListCapacity(bufferType, header, length);
}

auto Codegen::visit(const ListLiteral* node) -> std::unique_ptr<lesma::Value> {
  setDebugLoc(node->getSpan());
  lesma::Type* listType = node->getResolvedType();
  if (listType != nullptr && !currentGenericTypes.empty() && typeContainsUnboundGeneric(listType)) {
    listType = substituteTypeForSpecializationEnv(listType, currentGenericTypes);
  }
  // A `list<T>` is a class around one `__buffer<T>` field; a buffer literal is the buffer itself.
  bool const isClass = listType != nullptr && listType->is(BaseType::TY_CLASS);
  lesma::Type* bufferType = listType;
  llvm::Value* classHandle = nullptr;
  llvm::Value* storagePtr = nullptr;
  if (isClass) {
    auto fields = listType->getFields();
    if (fields.empty() || fields.front()->type == nullptr ||
        !fields.front()->type->is(BaseType::TY_ARRAY) ||
        fields.front()->type->getElementType() == nullptr) {
      throw CodegenError(node->getSpan(),
                         "List literal resolved to invalid class (expected __buffer<T> field)");
    }
    bufferType = fields.front()->type;
    classHandle = emitClassObjectAlloc(listType, "list.obj");
    storagePtr = builder->CreateStructGEP(getOrCreateLlvmType(listType), classHandle,
                                          TypeUtils::classDataFieldStructIndex(listType, 0U),
                                          "list.storage.ptr");
  } else {
    if (listType == nullptr || !listType->is(BaseType::TY_ARRAY) ||
        listType->getElementType() == nullptr) {
      throw CodegenError(node->getSpan(), "List literal has no resolved list/buffer type");
    }
    getOrCreateLlvmType(listType);
  }

  std::vector<Expression*> const elements = node->getElements();
  llvm::Type* const storedType = getListStoredElementType(bufferType);
  llvm::Value* header = emitBufferHeaderAlloc(bufferType, "list.header");
  llvm::Value* dataPtr = emitBufferLiteralData(storedType, elements.size(), "list.data");
  for (size_t i = 0; i < elements.size(); ++i) {
    emitStoreLiteralElement(elements[i], node->getSpan(),
                            isClass ? node->getSpan() : elements[i]->getSpan(),
                            bufferType->getElementType(), storedType, dataPtr, i, "list.elem.ptr");
  }
  emitInitBufferHeader(bufferType, header, dataPtr, elements.size());
  if (isClass) {
    builder->CreateStore(header, storagePtr);
  }
  auto result = std::make_unique<Value>("", listType, isClass ? classHandle : header);
  result->setArcOwnedValue(true);
  return result;
}

auto Codegen::visit(const DictLiteral* node) -> std::unique_ptr<lesma::Value> {
  setDebugLoc(node->getSpan());
  lesma::Type* dictType = node->getResolvedType();
  if (dictType != nullptr && !currentGenericTypes.empty() && typeContainsUnboundGeneric(dictType)) {
    dictType = substituteTypeForSpecializationEnv(dictType, currentGenericTypes);
  }
  if (dictType == nullptr || !dictType->is(BaseType::TY_CLASS)) {
    throw CodegenError(node->getSpan(), "Dict literal has no resolved dict type");
  }
  auto fields = dictType->getFields();
  if (fields.size() < 2 || fields[0]->type == nullptr || fields[1]->type == nullptr ||
      !fields[0]->type->is(BaseType::TY_ARRAY) || !fields[1]->type->is(BaseType::TY_ARRAY) ||
      fields[0]->type->getElementType() == nullptr ||
      fields[1]->type->getElementType() == nullptr) {
    throw CodegenError(node->getSpan(),
                       "Dict literal resolved to invalid class (expected two __buffer fields)");
  }
  lesma::Type* keysBufferType = fields[0]->type;
  lesma::Type* valsBufferType = fields[1]->type;

  llvm::Value* classHandle = emitClassObjectAlloc(dictType, "dict.obj");
  llvm::Type* structType = getOrCreateLlvmType(dictType);
  unsigned const keysIdx = TypeUtils::classDataFieldStructIndex(dictType, 0U);
  unsigned const valsIdx = TypeUtils::classDataFieldStructIndex(dictType, 1U);
  auto* keysFieldPtr = builder->CreateStructGEP(structType, classHandle, keysIdx, "dict.keys.ptr");
  auto* valsFieldPtr = builder->CreateStructGEP(structType, classHandle, valsIdx, "dict.vals.ptr");

  std::vector<Expression*> const keys = node->getKeys();
  std::vector<Expression*> const values = node->getValues();
  if (keys.size() != values.size()) {
    throw CodegenError(node->getSpan(), "Dict literal key/value count mismatch");
  }
  const size_t pairCount = keys.size();

  llvm::Value* keysHeader = emitBufferHeaderAlloc(keysBufferType, "dict.keys.header");
  llvm::Value* valsHeader = emitBufferHeaderAlloc(valsBufferType, "dict.vals.header");
  llvm::Type* const keyStoredType = getListStoredElementType(keysBufferType);
  llvm::Type* const valStoredType = getListStoredElementType(valsBufferType);
  llvm::Value* keysDataPtr = emitBufferLiteralData(keyStoredType, pairCount, "dict.keys.data");
  llvm::Value* valsDataPtr = emitBufferLiteralData(valStoredType, pairCount, "dict.vals.data");
  for (size_t i = 0; i < pairCount; ++i) {
    emitStoreLiteralElement(keys[i], node->getSpan(), keys[i]->getSpan(),
                            keysBufferType->getElementType(), keyStoredType, keysDataPtr, i,
                            "dict.key.elem.ptr");
    emitStoreLiteralElement(values[i], node->getSpan(), values[i]->getSpan(),
                            valsBufferType->getElementType(), valStoredType, valsDataPtr, i,
                            "dict.val.elem.ptr");
  }
  emitInitBufferHeader(keysBufferType, keysHeader, keysDataPtr, pairCount);
  emitInitBufferHeader(valsBufferType, valsHeader, valsDataPtr, pairCount);
  builder->CreateStore(keysHeader, keysFieldPtr);
  builder->CreateStore(valsHeader, valsFieldPtr);
  auto result = std::make_unique<Value>("", dictType, classHandle);
  result->setArcOwnedValue(true);
  return result;
}

auto Codegen::visit(const TupleLiteral* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  setDebugLoc(node->getSpan());
  lesma::Type* tupleType = node->getResolvedType();
  if (tupleType != nullptr && !currentGenericTypes.empty() &&
      typeContainsUnboundGeneric(tupleType)) {
    tupleType = substituteTypeForSpecializationEnv(tupleType, currentGenericTypes);
  }
  if (tupleType == nullptr || !tupleType->is(BaseType::TY_TUPLE)) {
    throw CodegenError(node->getSpan(), "Tuple literal has no resolved tuple type");
  }
  getOrCreateLlvmType(tupleType);
  llvm::Type* structTy = tupleType->getLlvmType();
  auto* st = llvm::cast<llvm::StructType>(structTy);
  llvm::Value* agg = llvm::UndefValue::get(st);
  std::vector<Expression*> const elements = node->getElements();
  std::vector<Field*> const fields = tupleType->getFields();
  bool tupleOwnsArcValue = false;
  if (elements.size() != fields.size()) {
    throw CodegenError(node->getSpan(), "Tuple literal element count mismatch");
  }
  for (size_t i = 0; i < elements.size(); ++i) {
    result = elements[i]->accept(*this);
    setDebugLoc(node->getSpan());
    llvm::Value* ev = result->getLlvmValue();
    bool const elementOwned = result != nullptr && result->getArcOwnedValue();
    bool const elementNeedsArc =
        fields[i]->type != nullptr && TypeUtils::containsArcManagedValue(fields[i]->type);
    if (elementNeedsArc) {
      if (!elementOwned) {
        emitRetainLoadedValue(fields[i]->type, ev, false);
      }
      tupleOwnsArcValue = true;
    }
    agg = builder->CreateInsertValue(agg, ev, static_cast<unsigned>(i), "tuple");
  }
  result = std::make_unique<Value>("", tupleType, agg);
  result->setArcOwnedValue(tupleOwnsArcValue);
  return result;
}

auto Codegen::visit(const Literal* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  setDebugLoc(node->getSpan());
  // Cache Types to prevent dangling pointers when result is reassigned
  if (node->getType() == TokenType::DOUBLE) {
    auto* type = types.primitive(BaseType::TY_FLOAT, builder->getDoubleTy());
    result = std::make_unique<Value>(
        "", type, ConstantFP::get(theModule->getContext(), APFloat(std::stod(node->getValue()))));
  } else if (node->getType() == TokenType::INTEGER) {
    // Above INT64_MAX a literal is a `uint64` (see the typechecker); the bits are the same.
    bool const isSigned = !integerLiteralNeedsUnsigned64(node->getValue());
    auto* type = types.integer(64, isSigned, builder->getInt64Ty());
    if (auto bits = parseLesmaIntegerLiteralBits(node->getValue())) {
      result = std::make_unique<Value>("", type, ConstantInt::get(builder->getInt64Ty(), *bits));
    } else {
      throw CodegenError(node->getSpan(), "Invalid integer literal {}", node->getValue());
    }
  } else if (node->getType() == TokenType::BOOL) {
    auto* type = types.primitive(BaseType::TY_BOOL, builder->getInt1Ty());
    result = std::make_unique<Value>(
        "", type, node->getValue() == "true" ? builder->getTrue() : builder->getFalse());
  } else if (node->getType() == TokenType::STRING) {
    lesma::Type* strClass = node->getResolvedStrClassType();
    if (strClass != nullptr && strClass->is(BaseType::TY_CLASS)) {
      result = emitBoxedStrWithCstrField(node->getSpan(),
                                         builder->CreateGlobalString(node->getValue()), strClass);
    } else {
      auto* type = types.primitive(BaseType::TY_STRING, builder->getPtrTy());
      result = std::make_unique<Value>("", type, builder->CreateGlobalString(node->getValue()));
    }
  } else if (node->getType() == TokenType::NIL) {
    auto* type = types.primitive(BaseType::TY_NULL, builder->getPtrTy());
    result =
        std::make_unique<Value>("", type, ConstantPointerNull::getNullValue(builder->getPtrTy()));
  } else if (node->getType() == TokenType::IDENTIFIER) {
    // Typechecker may resolve bare enum variant names (e.g. `return ErrMsg`) to ENUM_MEMBER.
    if (Value* rs = node->getResolvedSymbol();
        rs != nullptr && rs->getDeclarationKind() == ValueDeclarationKind::ENUM_MEMBER) {
      Type* enumTy = rs->getType();
      if (enumTy != nullptr && enumTy->is(BaseType::TY_PTR) &&
          enumTy->getElementType() != nullptr) {
        enumTy = enumTy->getElementType();
      }
      if (enumTy != nullptr && enumTy->is(BaseType::TY_ENUM)) {
        int const vidx = TypeUtils::findIndexInEnumVariants(enumTy, rs->getName());
        if (vidx >= 0) {
          EnumVariant* variant = enumTy->getEnumVariants()[static_cast<size_t>(vidx)];
          if (variant != nullptr && variant->payloadTypes.empty()) {
            result = emitEnumConstructValue(result, node->getSpan(), enumTy,
                                            static_cast<unsigned>(vidx), {});
            return result;
          }
        }
      }
    }
    // Prefer scope lookup here: resolvedSymbol may be ENUM_MEMBER (e.g. from dot on a payload
    // variant); we only handle zero-payload ENUM_MEMBER above. Lookup finds the variant ctor.
    auto* val = scope->lookup(node->getValue());
    if (val == nullptr) {
      throw CodegenError(node->getSpan(), "Unknown variable name {}", node->getValue());
    }
    if (val->getType() != nullptr && val->getType()->is(BaseType::TY_FUNCTION) &&
        val->getCategory() == ValueCategory::CALLABLE_SYMBOL &&
        val->getDeclarationKind() == ValueDeclarationKind::FUNCTION &&
        val->getLlvmValue() != nullptr && !val->getStoresFuncValuePair()) {
      llvm::StructType* pairTy = getFuncValuePairLlvmType();
      llvm::Function* parentFct = builder->GetInsertBlock()->getParent();
      llvm::AllocaInst* pairSlot =
          createAllocaInEntry(parentFct, pairTy, val->getName() + ".fnval");
      llvm::Value* fnVal = val->getLlvmValue();
      llvm::Value* codePtr = llvm::isa<llvm::Function>(fnVal)
                                 ? builder->CreateBitCast(fnVal, builder->getPtrTy())
                                 : fnVal;
      builder->CreateStore(codePtr, builder->CreateStructGEP(pairTy, pairSlot, 0U));
      builder->CreateStore(llvm::ConstantPointerNull::get(builder->getPtrTy()),
                           builder->CreateStructGEP(pairTy, pairSlot, 1U));
      builder->CreateStore(llvm::ConstantInt::getFalse(theModule->getContext()),
                           builder->CreateStructGEP(pairTy, pairSlot, 2U));
      auto wrapped = std::make_unique<Value>("", val->getType(), pairSlot);
      wrapped->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
      wrapped->setStoresFuncValuePair(true);
      wrapped->setClosureCalleeUsesEnvParameter(false);
      result = std::move(wrapped);
    } else if (val->getCategory() == ValueCategory::TYPE_SYMBOL) {
      // Type names in value position (`Cell.method`, `Foo.bar`) are not storage; avoid lowering a
      // generic class template to LLVM when materializing.
      result = std::make_unique<Value>(val->getName(), val->getType(), nullptr);
      result->setCategory(ValueCategory::TYPE_SYMBOL);
    } else {
      Type* flowType = node->getLspFlowSensitiveType();
      if (flowType != nullptr && !currentGenericTypes.empty()) {
        // Narrowed in a generic body: the typechecker's type names the template's parameters.
        flowType = substituteTypeForSpecializationEnv(flowType, currentGenericTypes);
      }
      if (flowType != nullptr && val->getType() != nullptr &&
          val->getType()->is(BaseType::TY_UNION) && !flowType->isEqual(val->getType())) {
        if (auto narrowedValue =
                materializeNarrowedUnionValue(val, flowType, "literal.union.narrow.tmp");
            narrowedValue != nullptr) {
          result = std::move(narrowedValue);
          return result;
        }
      }
      result = materializeSymbolValue(val);
    }
  } else {
    throw CodegenError(node->getSpan(), "Unknown literal {}", node->getValue());
  }
  return result;
}

auto Codegen::compoundAssignBinaryOperator(TokenType compoundOp) -> TokenType {
  static constexpr std::array<std::pair<TokenType, TokenType>, 11> OPERATORS{{
      {TokenType::PLUS_EQUAL, TokenType::PLUS},
      {TokenType::MINUS_EQUAL, TokenType::MINUS},
      {TokenType::STAR_EQUAL, TokenType::STAR},
      {TokenType::SLASH_EQUAL, TokenType::SLASH},
      {TokenType::MOD_EQUAL, TokenType::MOD},
      {TokenType::POWER_EQUAL, TokenType::POWER},
      {TokenType::AMPERSAND_EQUAL, TokenType::AMPERSAND},
      {TokenType::PIPE_EQUAL, TokenType::PIPE},
      {TokenType::XOR_EQUAL, TokenType::XOR},
      {TokenType::SHIFT_LEFT_EQUAL, TokenType::SHIFT_LEFT},
      {TokenType::SHIFT_RIGHT_EQUAL, TokenType::SHIFT_RIGHT},
  }};
  const auto* found =
      std::ranges::find(OPERATORS, compoundOp, &std::pair<TokenType, TokenType>::first);
  return found != OPERATORS.end() ? found->second : TokenType::NULL_TOKEN;
}

auto Codegen::emitCompoundAssignArithmetic(std::unique_ptr<lesma::Value>& result,
                                           llvm::SMRange span, TokenType compoundOp,
                                           lesma::Value* loaded, lesma::Value* rhs)
    -> std::unique_ptr<lesma::Value> {
  lesma::Type* targetType = loaded->getType();
  if (targetType == nullptr) {
    throw CodegenError(span, "Invalid operator: {}", NAMEOF_ENUM(compoundOp));
  }
  auto left = std::make_unique<Value>("", targetType, loaded->getLlvmValue());
  auto right = cast(result, span, rhs, targetType);
  TokenType const op = compoundAssignBinaryOperator(compoundOp);
  auto value = op != TokenType::NULL_TOKEN
                   ? emitPromotedBinary(result, span, op, left, right, targetType)
                   : nullptr;
  if (value == nullptr) {
    throw CodegenError(span, "Invalid compound operator: {}", NAMEOF_ENUM(compoundOp));
  }
  return value;
}

auto Codegen::emitCompoundSubscriptNewValue(std::unique_ptr<lesma::Value>& result,
                                            llvm::SMRange span, TokenType compoundOp,
                                            lesma::Value* currentElem, lesma::Value* rhs)
    -> std::unique_ptr<lesma::Value> {
  TokenType const binOp = compoundAssignBinaryOperator(compoundOp);
  if (binOp == TokenType::NULL_TOKEN) {
    throw CodegenError(span, "Invalid compound operator: {}", NAMEOF_ENUM(compoundOp));
  }
  bool const isShift = binOp == TokenType::SHIFT_LEFT || binOp == TokenType::SHIFT_RIGHT;
  bool const isBitwise = isShift || binOp == TokenType::AMPERSAND || binOp == TokenType::PIPE ||
                         binOp == TokenType::XOR;

  lesma::Type* lhsTy = currentElem->getType();
  lesma::Type* rhsTy = rhs->getType();
  lesma::Type* finalType = isShift ? lhsTy : CodegenTypeUtils::getExtendedType(lhsTy, rhsTy);
  if (finalType == nullptr && lhsTy->is(BaseType::TY_ENUM) && rhsTy->is(BaseType::TY_ENUM) &&
      lhsTy->isEqual(rhsTy)) {
    finalType = lhsTy;
  }
  auto left = cast(result, span, currentElem, finalType);
  auto right = std::make_unique<Value>(*rhs);
  if (binOp == TokenType::POWER) {
    right = cast(result, span, right.get(), finalType);
    if (auto power = emitPowerOperation(result, span, left, right, finalType)) {
      return power;
    }
  } else if (finalType != nullptr &&
             (finalType->is(BaseType::TY_INT) || finalType->isFloatingPoint())) {
    if (!isBitwise) {
      right = cast(result, span, right.get(), finalType);
      return emitCompoundAssignArithmetic(result, span, compoundOp, left.get(), right.get());
    }
    if (auto bitwise = emitPromotedBitwise(result, span, binOp, left, right, finalType)) {
      return bitwise;
    }
  }
  if (auto operatorName = OperatorUtils::getBinaryOperatorName(binOp); operatorName.has_value()) {
    return callMethodByName(result, span, left.get(), std::string{*operatorName}, {right.get()});
  }
  throw CodegenError(span, "Operator {} is not supported for compound subscript assignment",
                     NAMEOF_ENUM(compoundOp));
}

auto Codegen::emitCompoundAssign(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                                 TokenType op, lesma::Value* lhs, lesma::Value* value) -> void {
  lesma::Type* targetType = lhs->getType();
  if (targetType != nullptr && targetType->is(BaseType::TY_PTR) &&
      targetType->getElementType() != nullptr) {
    targetType = targetType->getElementType();
  }
  if (targetType == nullptr) {
    throw CodegenError(span, "Invalid operator: {}", NAMEOF_ENUM(op));
  }
  std::unique_ptr<lesma::Value> newVal;
  if (targetType->isFloatingPoint() || targetType->is(BaseType::TY_INT)) {
    Value loaded("", targetType,
                 builder->CreateLoad(targetType->getLlvmType(), lhs->getLlvmValue()));
    newVal = emitCompoundAssignArithmetic(result, span, op, &loaded, value);
  } else {
    auto operatorName = OperatorUtils::getBinaryOperatorName(compoundAssignBinaryOperator(op));
    if (!operatorName.has_value()) {
      throw CodegenError(span, "Invalid operator: {}", NAMEOF_ENUM(op));
    }
    // A class variable holds a pointer to the object, which is the operator's receiver.
    bool const isClass = targetType->is(BaseType::TY_CLASS);
    lesma::Type* receiverType =
        isClass ? types.pointerTo(targetType, builder->getPtrTy()) : targetType;
    Value receiver("", receiverType,
                   builder->CreateLoad(isClass ? builder->getPtrTy() : targetType->getLlvmType(),
                                       lhs->getLlvmValue()));
    newVal = callMethodByName(result, span, &receiver, std::string{*operatorName}, {value});
    // `a op= b` replaces a's value with the operator's (+1) result: release the old value the
    // call borrowed (it leaked; also right when the operator returns `self`, retained).
    if (newVal != nullptr && newVal->getArcOwnedValue() &&
        TypeUtils::containsArcManagedValue(receiverType)) {
      emitReleaseLoadedValue(receiverType, receiver.getLlvmValue(), false);
    }
  }
  builder->CreateStore(newVal->getLlvmValue(), lhs->getLlvmValue());
}
