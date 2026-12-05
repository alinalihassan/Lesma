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
    lesma::Type* nullType = nullptr;
    for (lesma::Type* member : optionalType->getUnionMembers()) {
      if (member != nullptr && member->is(BaseType::TY_NULL)) {
        nullType = member;
        break;
      }
    }
    auto nullIndex = unionVariantIndexOf(optionalType, nullType);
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
    result = emitShortCircuitLogical(node, left.get());
    return result;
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

  switch (node->getOperator()) {
  case TokenType::MINUS:
  case TokenType::PLUS:
  case TokenType::STAR:
  case TokenType::SLASH:
  case TokenType::MOD:
  case TokenType::POWER: {
    TokenType const arithOp = node->getOperator();
    std::unique_ptr<lesma::Value> arith =
        arithOp == TokenType::POWER
            ? emitPowerOperation(result, node->getSpan(), left, right, finalType)
            : emitPromotedArithmetic(result, node->getSpan(), arithOp, left, right, finalType);
    if (arith) {
      result = std::move(arith);
      return result;
    }
    break;
  }
  case TokenType::AMPERSAND:
  case TokenType::PIPE:
  case TokenType::XOR:
  case TokenType::SHIFT_LEFT:
  case TokenType::SHIFT_RIGHT:
    if (auto bitwise = emitPromotedBitwise(result, node->getSpan(), node->getOperator(), left,
                                           right, finalType)) {
      result = std::move(bitwise);
      return result;
    }
    break;
  case TokenType::EQUAL_EQUAL: {
    Type* ltyEq = left->getType();
    Type* rtyEq = right->getType();
    if (ltyEq != nullptr && rtyEq != nullptr) {
      if (auto nullCmp = emitNullEquality(left.get(), right.get(), true); nullCmp != nullptr) {
        result = std::move(nullCmp);
        return result;
      }
      if (auto unionCmp = emitUnionScalarEquality(left.get(), right.get(), true);
          unionCmp != nullptr) {
        result = std::move(unionCmp);
        return result;
      }
      if (auto unionCmp = emitUnionScalarEquality(right.get(), left.get(), true);
          unionCmp != nullptr) {
        result = std::move(unionCmp);
        return result;
      }
      if (auto optionalCmp = emitOptionalEquality(node, left.get(), right.get());
          optionalCmp != nullptr) {
        result = std::move(optionalCmp);
        return result;
      }
      if (auto unionCmp = emitUnionEquality(node, left.get(), right.get()); unionCmp != nullptr) {
        result = std::move(unionCmp);
        return result;
      }
    }
    if (ltyEq != nullptr && rtyEq != nullptr) {
      if (ltyEq->is(BaseType::TY_PTR) && rtyEq->is(BaseType::TY_INT)) {
        llvm::Value* lv = builder->CreatePtrToInt(left->getLlvmValue(), builder->getInt64Ty());
        llvm::Value* rv = right->getLlvmValue();
        result =
            std::make_unique<Value>("", types.primitive(BaseType::TY_BOOL, builder->getInt1Ty()),
                                    builder->CreateICmpEQ(lv, rv));
        return result;
      }
      if (rtyEq->is(BaseType::TY_PTR) && ltyEq->is(BaseType::TY_INT)) {
        llvm::Value* rv = builder->CreatePtrToInt(right->getLlvmValue(), builder->getInt64Ty());
        llvm::Value* lv = left->getLlvmValue();
        result =
            std::make_unique<Value>("", types.primitive(BaseType::TY_BOOL, builder->getInt1Ty()),
                                    builder->CreateICmpEQ(lv, rv));
        return result;
      }
    }
    if (auto overloaded = callClassComparisonOverload(result, node, left.get(), right.get())) {
      result = std::move(overloaded);
      return result;
    }
    if (currentGenericTypes.empty() && comparesByReference(finalType, left.get(), right.get())) {
      result = std::make_unique<Value>(
          "", types.primitive(BaseType::TY_BOOL, builder->getInt1Ty()),
          builder->CreateICmpEQ(left->getLlvmValue(), right->getLlvmValue()));
      return result;
    }
    left = cast(result, node->getSpan(), left.get(), finalType);
    right = cast(result, node->getSpan(), right.get(), finalType);

    if (finalType == nullptr) {
      break;
    }

    // Enum comparison
    if (finalType->is(BaseType::TY_ENUM)) {
      // Both are pointers to structs
      auto leftName = left->getType()->getLlvmType()->getStructName().str();
      auto rightName = right->getType()->getLlvmType()->getStructName().str();

      if (leftName != rightName) {
        throw CodegenError(node->getSpan(), "Illegal comparison of two different enums: {} and {}",
                           leftName, rightName);
      }

      llvm::Value* leftVal = builder->CreateExtractValue(left->getLlvmValue(), {0});
      llvm::Value* rightVal = builder->CreateExtractValue(right->getLlvmValue(), {0});
      result = std::make_unique<Value>("", types.primitive(BaseType::TY_BOOL, builder->getInt1Ty()),
                                       builder->CreateICmpEQ(leftVal, rightVal));
      return result;
    }

    if (finalType->is(BaseType::TY_PTR)) {
      result = std::make_unique<Value>(
          "", types.primitive(BaseType::TY_BOOL, builder->getInt1Ty()),
          builder->CreateICmpEQ(left->getLlvmValue(), right->getLlvmValue()));
      return result;
    }

    if (finalType->isFloatingPoint()) {
      result = std::make_unique<Value>(
          "", types.primitive(BaseType::TY_BOOL, builder->getInt1Ty()),
          builder->CreateFCmpOEQ(left->getLlvmValue(), right->getLlvmValue()));
      return result;
    }

    if (finalType->is(BaseType::TY_INT)) {
      result = std::make_unique<Value>(
          "", types.primitive(BaseType::TY_BOOL, builder->getInt1Ty()),
          builder->CreateICmpEQ(left->getLlvmValue(), right->getLlvmValue()));
      return result;
    }

    if (finalType->is(BaseType::TY_BOOL)) {
      result = std::make_unique<Value>(
          "", types.primitive(BaseType::TY_BOOL, builder->getInt1Ty()),
          builder->CreateICmpEQ(left->getLlvmValue(), right->getLlvmValue()));
      return result;
    }

    break;
  }
  case TokenType::BANG_EQUAL: {
    Type* ltyNe = left->getType();
    Type* rtyNe = right->getType();
    if (ltyNe != nullptr && rtyNe != nullptr) {
      if (auto nullCmp = emitNullEquality(left.get(), right.get(), false); nullCmp != nullptr) {
        result = std::move(nullCmp);
        return result;
      }
      if (auto unionCmp = emitUnionScalarEquality(left.get(), right.get(), false);
          unionCmp != nullptr) {
        result = std::move(unionCmp);
        return result;
      }
      if (auto unionCmp = emitUnionScalarEquality(right.get(), left.get(), false);
          unionCmp != nullptr) {
        result = std::move(unionCmp);
        return result;
      }
      if (auto optionalCmp = emitOptionalEquality(node, left.get(), right.get());
          optionalCmp != nullptr) {
        result = std::move(optionalCmp);
        return result;
      }
      if (auto unionCmp = emitUnionEquality(node, left.get(), right.get()); unionCmp != nullptr) {
        result = std::move(unionCmp);
        return result;
      }
    }
    if (ltyNe != nullptr && rtyNe != nullptr) {
      if (ltyNe->is(BaseType::TY_PTR) && rtyNe->is(BaseType::TY_INT)) {
        llvm::Value* lv = builder->CreatePtrToInt(left->getLlvmValue(), builder->getInt64Ty());
        llvm::Value* rv = right->getLlvmValue();
        result =
            std::make_unique<Value>("", types.primitive(BaseType::TY_BOOL, builder->getInt1Ty()),
                                    builder->CreateICmpNE(lv, rv));
        return result;
      }
      if (rtyNe->is(BaseType::TY_PTR) && ltyNe->is(BaseType::TY_INT)) {
        llvm::Value* rv = builder->CreatePtrToInt(right->getLlvmValue(), builder->getInt64Ty());
        llvm::Value* lv = left->getLlvmValue();
        result =
            std::make_unique<Value>("", types.primitive(BaseType::TY_BOOL, builder->getInt1Ty()),
                                    builder->CreateICmpNE(lv, rv));
        return result;
      }
    }
    if (auto overloaded = callClassComparisonOverload(result, node, left.get(), right.get())) {
      result = std::move(overloaded);
      return result;
    }
    if (currentGenericTypes.empty() && comparesByReference(finalType, left.get(), right.get())) {
      result = std::make_unique<Value>(
          "", types.primitive(BaseType::TY_BOOL, builder->getInt1Ty()),
          builder->CreateICmpNE(left->getLlvmValue(), right->getLlvmValue()));
      return result;
    }
    left = cast(result, node->getSpan(), left.get(), finalType);
    right = cast(result, node->getSpan(), right.get(), finalType);

    if (finalType == nullptr) {
      break;
    }

    // Enum comparison
    if (finalType->is(BaseType::TY_ENUM)) {
      // Both are pointers to structs
      auto leftName = left->getType()->getLlvmType()->getStructName().str();
      auto rightName = right->getType()->getLlvmType()->getStructName().str();

      if (leftName != rightName) {
        throw CodegenError(node->getSpan(), "Illegal comparison of two different enums: {} and {}",
                           leftName, rightName);
      }

      llvm::Value* leftVal = builder->CreateExtractValue(left->getLlvmValue(), {0});
      llvm::Value* rightVal = builder->CreateExtractValue(right->getLlvmValue(), {0});
      result = std::make_unique<Value>("", types.primitive(BaseType::TY_BOOL, builder->getInt1Ty()),
                                       builder->CreateICmpNE(leftVal, rightVal));
      return result;
    }

    if (finalType->is(BaseType::TY_PTR)) {
      result = std::make_unique<Value>(
          "", types.primitive(BaseType::TY_BOOL, builder->getInt1Ty()),
          builder->CreateICmpNE(left->getLlvmValue(), right->getLlvmValue()));
      return result;
    }

    if (finalType->isFloatingPoint()) {
      result = std::make_unique<Value>(
          "", types.primitive(BaseType::TY_BOOL, builder->getInt1Ty()),
          builder->CreateFCmpUNE(left->getLlvmValue(), right->getLlvmValue()));
      return result;
    }

    if (finalType->is(BaseType::TY_INT)) {
      result = std::make_unique<Value>(
          "", types.primitive(BaseType::TY_BOOL, builder->getInt1Ty()),
          builder->CreateICmpNE(left->getLlvmValue(), right->getLlvmValue()));
      return result;
    }

    if (finalType->is(BaseType::TY_BOOL)) {
      result = std::make_unique<Value>(
          "", types.primitive(BaseType::TY_BOOL, builder->getInt1Ty()),
          builder->CreateICmpNE(left->getLlvmValue(), right->getLlvmValue()));
      return result;
    }
    break;
  }
  case TokenType::GREATER:
    if (auto overloaded = callClassComparisonOverload(result, node, left.get(), right.get())) {
      result = std::move(overloaded);
      return result;
    }
    left = cast(result, node->getSpan(), left.get(), finalType);
    right = cast(result, node->getSpan(), right.get(), finalType);

    if (finalType == nullptr) {
      break;
    }

    if (finalType->isFloatingPoint()) {
      result = std::make_unique<Value>(
          "", types.primitive(BaseType::TY_BOOL, builder->getInt1Ty()),
          builder->CreateFCmpOGT(left->getLlvmValue(), right->getLlvmValue()));
      return result;
    }

    if (finalType->is(BaseType::TY_INT)) {
      llvm::Value* cmp = finalType->isSigned()
                             ? builder->CreateICmpSGT(left->getLlvmValue(), right->getLlvmValue())
                             : builder->CreateICmpUGT(left->getLlvmValue(), right->getLlvmValue());
      result = std::make_unique<Value>("", types.primitive(BaseType::TY_BOOL, builder->getInt1Ty()),
                                       cmp);
      return result;
    }

    break;
  case TokenType::GREATER_EQUAL:
    if (auto overloaded = callClassComparisonOverload(result, node, left.get(), right.get())) {
      result = std::move(overloaded);
      return result;
    }
    left = cast(result, node->getSpan(), left.get(), finalType);
    right = cast(result, node->getSpan(), right.get(), finalType);

    if (finalType == nullptr) {
      break;
    }

    if (finalType->isFloatingPoint()) {
      result = std::make_unique<Value>(
          "", types.primitive(BaseType::TY_BOOL, builder->getInt1Ty()),
          builder->CreateFCmpOGE(left->getLlvmValue(), right->getLlvmValue()));
      return result;
    }

    if (finalType->is(BaseType::TY_INT)) {
      llvm::Value* cmp = finalType->isSigned()
                             ? builder->CreateICmpSGE(left->getLlvmValue(), right->getLlvmValue())
                             : builder->CreateICmpUGE(left->getLlvmValue(), right->getLlvmValue());
      result = std::make_unique<Value>("", types.primitive(BaseType::TY_BOOL, builder->getInt1Ty()),
                                       cmp);
      return result;
    }

    break;
  case TokenType::LESS:
    if (auto overloaded = callClassComparisonOverload(result, node, left.get(), right.get())) {
      result = std::move(overloaded);
      return result;
    }
    left = cast(result, node->getSpan(), left.get(), finalType);
    right = cast(result, node->getSpan(), right.get(), finalType);

    if (finalType == nullptr) {
      break;
    }

    if (finalType->isFloatingPoint()) {
      result = std::make_unique<Value>(
          "", types.primitive(BaseType::TY_BOOL, builder->getInt1Ty()),
          builder->CreateFCmpOLT(left->getLlvmValue(), right->getLlvmValue()));
      return result;
    }

    if (finalType->is(BaseType::TY_INT)) {
      llvm::Value* cmp = finalType->isSigned()
                             ? builder->CreateICmpSLT(left->getLlvmValue(), right->getLlvmValue())
                             : builder->CreateICmpULT(left->getLlvmValue(), right->getLlvmValue());
      result = std::make_unique<Value>("", types.primitive(BaseType::TY_BOOL, builder->getInt1Ty()),
                                       cmp);
      return result;
    }

    break;
  case TokenType::LESS_EQUAL:
    if (auto overloaded = callClassComparisonOverload(result, node, left.get(), right.get())) {
      result = std::move(overloaded);
      return result;
    }
    left = cast(result, node->getSpan(), left.get(), finalType);
    right = cast(result, node->getSpan(), right.get(), finalType);

    if (finalType == nullptr) {
      break;
    }

    if (finalType->isFloatingPoint()) {
      result = std::make_unique<Value>(
          "", types.primitive(BaseType::TY_BOOL, builder->getInt1Ty()),
          builder->CreateFCmpOLE(left->getLlvmValue(), right->getLlvmValue()));
      return result;
    }

    if (finalType->is(BaseType::TY_INT)) {
      llvm::Value* cmp = finalType->isSigned()
                             ? builder->CreateICmpSLE(left->getLlvmValue(), right->getLlvmValue())
                             : builder->CreateICmpULE(left->getLlvmValue(), right->getLlvmValue());
      result = std::make_unique<Value>("", types.primitive(BaseType::TY_BOOL, builder->getInt1Ty()),
                                       cmp);
      return result;
    }

    break;
  default:
    throw CodegenError(node->getSpan(), "Unimplemented binary operator: {}",
                       NAMEOF_ENUM(node->getOperator()));
  }

  auto isNullLiteralExpr = [](const Expression* expr) -> bool {
    const auto* literal = llvm::dyn_cast_if_present<Literal>(expr);
    return literal != nullptr && literal->getType() == TokenType::NIL;
  };
  if ((node->getOperator() == TokenType::EQUAL_EQUAL ||
       node->getOperator() == TokenType::BANG_EQUAL) &&
      (isNullLiteralExpr(node->getLeft()) || isNullLiteralExpr(node->getRight()))) {
    bool const isEqual = node->getOperator() == TokenType::EQUAL_EQUAL;
    bool const leftIsNullLiteral = isNullLiteralExpr(node->getLeft());
    bool const rightIsNullLiteral = isNullLiteralExpr(node->getRight());
    if (leftIsNullLiteral && rightIsNullLiteral) {
      result = makeBoolCompareResult(isEqual ? builder->getTrue() : builder->getFalse());
      return result;
    }
    lesma::Value* nonNullSide = leftIsNullLiteral ? right.get() : left.get();
    llvm::Value* nonNullValue = nonNullSide != nullptr ? nonNullSide->getLlvmValue() : nullptr;
    if (nonNullValue != nullptr && nonNullValue->getType()->isPointerTy()) {
      llvm::Value* isNullPtr =
          builder->CreateIsNull(nonNullValue, isEqual ? "cmp.ast.null.eq" : "cmp.ast.null.ne");
      result = makeBoolCompareResult(isEqual ? isNullPtr
                                             : builder->CreateNot(isNullPtr, "cmp.ast.null.not"));
      return result;
    }
    result = makeBoolCompareResult(isEqual ? builder->getFalse() : builder->getTrue());
    return result;
  }

  if (auto operatorName = OperatorUtils::getBinaryOperatorName(node->getOperator());
      operatorName.has_value()) {
    result = callMethodByName(result, node->getSpan(), left.get(), std::string{*operatorName},
                              {right.get()});
    return result;
  }

  throw CodegenError(node->getSpan(), "Operator {} is not supported for types {} and {}",
                     NAMEOF_ENUM(node->getOperator()), left->getType()->toString(),
                     right->getType()->toString());
}

auto Codegen::visit(const SubscriptOp* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  auto applyFlowNarrowing = [this, node, &result]() {
    if (Type* flowType = node->getLspFlowSensitiveType();
        flowType != nullptr && result != nullptr && result->getType() != nullptr &&
        result->getType()->is(BaseType::TY_UNION) && !flowType->isEqual(result->getType())) {
      result = materializeNarrowedUnionValue(result.get(), flowType, "subscript.union.narrow.tmp");
    }
  };
  setDebugLoc(node->getSpan());
  auto listValue = node->getLeft()->accept(*this);
  auto indexValue = node->getIndex()->accept(*this);
  setDebugLoc(node->getSpan());
  if (listValue != nullptr && listValue->getType() != nullptr &&
      listValue->getType()->is(BaseType::TY_TUPLE)) {
    auto* idxLit = llvm::dyn_cast_if_present<Literal>(node->getIndex());
    if (idxLit == nullptr || idxLit->getType() != TokenType::INTEGER) {
      throw CodegenError(node->getIndex()->getSpan(),
                         "Tuple index must be a non-negative integer literal");
    }
    std::size_t idx = 0;
    if (auto idxOpt = parseLesmaIntegerLiteral(idxLit->getValue())) {
      if (*idxOpt < 0) {
        throw CodegenError(node->getIndex()->getSpan(), "Tuple index must be non-negative");
      }
      if (static_cast<unsigned long long>(*idxOpt) > std::numeric_limits<std::size_t>::max()) {
        throw CodegenError(node->getIndex()->getSpan(), "Tuple index is too large");
      }
      idx = static_cast<std::size_t>(*idxOpt);
    } else {
      throw CodegenError(node->getIndex()->getSpan(), "Invalid tuple index literal");
    }
    std::vector<Field*> const tf = listValue->getType()->getFields();
    if (idx > static_cast<std::size_t>(std::numeric_limits<unsigned>::max())) {
      throw CodegenError(node->getIndex()->getSpan(), "Tuple index is too large");
    }
    if (idx >= tf.size()) {
      throw CodegenError(node->getSpan(), "Invalid index on tuple");
    }
    llvm::Value* agg = listValue->getLlvmValue();
    llvm::Value* ev = builder->CreateExtractValue(agg, static_cast<unsigned>(idx), "tuple.sub");
    result = std::make_unique<Value>("", tf[idx]->type, ev);
    applyFlowNarrowing();
    return result;
  }
  if (listValue != nullptr && listValue->getType() != nullptr &&
      listValue->getType()->is(BaseType::TY_ARRAY)) {
    if (isAssignment) {
      throw CodegenError(node->getSpan(), "Operator [] assignment requires operator []=");
    }
    result = callMethodByName(result, node->getSpan(), listValue.get(),
                              std::string{OperatorUtils::SUBSCRIPT_GET_NAME}, {indexValue.get()});
    applyFlowNarrowing();
    return result;
  }
  if (isAssignment) {
    throw CodegenError(node->getSpan(), "Operator [] assignment requires operator []=");
  }
  result = callMethodByName(result, node->getSpan(), listValue.get(),
                            std::string{OperatorUtils::SUBSCRIPT_GET_NAME}, {indexValue.get()});
  releaseSubscriptedTemporary(result, listValue.get());
  applyFlowNarrowing();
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

auto Codegen::visit(const DotOp* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  auto applyFlowNarrowing = [this, node, &result]() {
    if (Type* flowType = node->getLspFlowSensitiveType();
        flowType != nullptr && result != nullptr && result->getType() != nullptr &&
        result->getType()->is(BaseType::TY_UNION) && !flowType->isEqual(result->getType())) {
      result = materializeNarrowedUnionValue(result.get(), flowType, "dot.union.narrow.tmp");
    }
  };
  setDebugLoc(node->getSpan());
  if (llvm::dyn_cast_if_present<SuperExpr>(node->getLeft()) != nullptr) {
    lowerDotOpSuperMethodCall(result, node);
    return result;
  }

  auto leftValue = node->getLeft()->accept(*this);
  if (leftValue != nullptr && leftValue->getType() != nullptr &&
      leftValue->getType()->is(BaseType::TY_IMPORT)) {
    if (auto* leftIdent = llvm::dyn_cast_if_present<Literal>(node->getLeft());
        leftIdent != nullptr && leftIdent->getType() == TokenType::IDENTIFIER) {
      if (Value* nominalSym = scope->lookupStruct(leftIdent->getValue());
          nominalSym != nullptr && nominalSym->getType() != nullptr &&
          nominalSym->getType()->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM})) {
        auto nominalValue = std::make_unique<Value>(*nominalSym);
        nominalValue->setCategory(ValueCategory::TYPE_SYMBOL);
        nominalValue->setLlvmValue(nullptr);
        leftValue = std::move(nominalValue);
      }
    }
  }
  setDebugLoc(node->getSpan());
  if (leftValue != nullptr && leftValue->getType() != nullptr &&
      leftValue->getType()->is(BaseType::TY_ARRAY)) {
    auto* call = llvm::dyn_cast_if_present<FuncCall>(node->getRight());
    if (call == nullptr) {
      throw CodegenError(node->getSpan(), "Expected list method call after dot");
    }
    std::vector<std::unique_ptr<lesma::Value>> argStorage;
    std::vector<lesma::Value*> args;
    evaluateCallArgValues(result, call, argStorage, args);
    std::vector<lesma::Type*> explicitTypeArgs;
    evaluateCallExplicitTypeArgs(result, call, explicitTypeArgs);
    setDebugLoc(node->getSpan());
    result = callMethodByName(result, node->getSpan(), leftValue.get(), call->getName(), args,
                              explicitTypeArgs);
    return result;
  }

  if (leftValue != nullptr && leftValue->getType() != nullptr &&
      leftValue->getType()->is(BaseType::TY_UNION)) {
    auto* method = llvm::dyn_cast_if_present<FuncCall>(node->getRight());
    if (method == nullptr) {
      throw CodegenError(node->getSpan(), "Dot on a union requires a method call");
    }
    std::vector<std::unique_ptr<lesma::Value>> argStorage;
    std::vector<lesma::Value*> args;
    evaluateCallArgValues(result, method, argStorage, args);
    std::vector<lesma::Type*> explicitTypeArgs;
    evaluateCallExplicitTypeArgs(result, method, explicitTypeArgs);
    setDebugLoc(node->getSpan());
    result = emitUnionClassMethodDispatch(result, node->getSpan(), leftValue.get(),
                                          method->getName(), args, explicitTypeArgs);
    applyFlowNarrowing();
    return result;
  }

  if (leftValue != nullptr && leftValue->getType() != nullptr) {
    lesma::Type* forTrait = leftValue->getType();
    if (forTrait->is(BaseType::TY_PTR) && forTrait->getElementType() != nullptr) {
      forTrait = forTrait->getElementType();
    }
    if (forTrait->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
      auto* call = llvm::dyn_cast_if_present<FuncCall>(node->getRight());
      if (call == nullptr) {
        throw CodegenError(node->getSpan(), "Expected method call after dot on trait value");
      }
      std::vector<std::unique_ptr<lesma::Value>> argStorage;
      std::vector<lesma::Value*> args;
      evaluateCallArgValues(result, call, argStorage, args);
      std::vector<lesma::Type*> explicitTypeArgs;
      evaluateCallExplicitTypeArgs(result, call, explicitTypeArgs);
      setDebugLoc(node->getSpan());
      result = callMethodByName(result, node->getSpan(), leftValue.get(), call->getName(), args,
                                explicitTypeArgs, call->getResolvedSymbol());
      return result;
    }
  }

  if (leftValue != nullptr && leftValue->getType() != nullptr) {
    lesma::Type* receiverType = leftValue->getType();
    if (receiverType->is(BaseType::TY_GENERIC) &&
        leftValue->getCategory() == ValueCategory::TYPE_SYMBOL) {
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
    if (receiverType->is(BaseType::TY_PTR) && receiverType->getElementType() != nullptr &&
        receiverType->getElementType()->is(BaseType::TY_CLASS)) {
      receiverType = receiverType->getElementType();
    }
    if (receiverType->is(BaseType::TY_ENUM)) {
      std::string field;
      FuncCall const* method = nullptr;
      if ((llvm::dyn_cast_if_present<Literal>(node->getRight()) == nullptr) &&
          (llvm::dyn_cast_if_present<FuncCall>(node->getRight()) == nullptr)) {
        throw CodegenError(node->getRight()->getSpan(),
                           "Expected identifier or method call right-hand of dot operator");
      }
      if ((llvm::dyn_cast_if_present<Literal>(node->getRight()) != nullptr) &&
          TokenType::IDENTIFIER ==
              llvm::dyn_cast_if_present<Literal>(node->getRight())->getType()) {
        field = llvm::dyn_cast_if_present<Literal>(node->getRight())->getValue();
      } else {
        method = llvm::dyn_cast_if_present<FuncCall>(node->getRight());
      }
      if (leftValue->getCategory() == ValueCategory::TYPE_SYMBOL) {
        if (!field.empty()) {
          int const variantIndex = TypeUtils::findIndexInEnumVariants(receiverType, field);
          if (variantIndex < 0) {
            throw CodegenError(node->getSpan(), "Unknown enum variant {}", field);
          }
          EnumVariant* variant = receiverType->getEnumVariants()[static_cast<size_t>(variantIndex)];
          if (variant == nullptr || !variant->payloadTypes.empty()) {
            throw CodegenError(node->getSpan(),
                               "Payload-bearing enum variant {} must be called with arguments",
                               field);
          }
          result = emitEnumConstructValue(result, node->getSpan(), receiverType,
                                          static_cast<unsigned>(variantIndex), {});
          return result;
        }
        if (method != nullptr) {
          std::vector<std::unique_ptr<lesma::Value>> argStorage;
          std::vector<lesma::Value*> args;
          evaluateCallArgValues(result, method, argStorage, args);
          std::vector<lesma::Type*> explicitTypeArgs;
          evaluateCallExplicitTypeArgs(result, method, explicitTypeArgs);
          result = callMethodByName(result, node->getSpan(), leftValue.get(), method->getName(),
                                    args, explicitTypeArgs, method->getResolvedSymbol(), method);
          return result;
        }
      }
      if (method != nullptr) {
        std::vector<std::unique_ptr<lesma::Value>> argStorage;
        std::vector<lesma::Value*> args;
        evaluateCallArgValues(result, method, argStorage, args);
        std::vector<lesma::Type*> explicitTypeArgs;
        evaluateCallExplicitTypeArgs(result, method, explicitTypeArgs);
        result = callMethodByName(result, node->getSpan(), leftValue.get(), method->getName(), args,
                                  explicitTypeArgs, method->getResolvedSymbol(), method);
        return result;
      }
      throw CodegenError(node->getSpan(), "Enums do not expose fields via dot access");
    }
    if (receiverType->is(BaseType::TY_CLASS)) {
      std::string field;
      FuncCall const* method = nullptr;

      if ((llvm::dyn_cast_if_present<Literal>(node->getRight()) == nullptr) &&
          (llvm::dyn_cast_if_present<FuncCall>(node->getRight()) == nullptr)) {
        throw CodegenError(node->getRight()->getSpan(),
                           "Expected identifier or method call right-hand of dot operator, "
                           "found {}",
                           node->getRight()->toString(sourceManager.get(), "", true));
      }

      if ((llvm::dyn_cast_if_present<Literal>(node->getRight()) != nullptr) &&
          TokenType::IDENTIFIER ==
              llvm::dyn_cast_if_present<Literal>(node->getRight())->getType()) {
        field = llvm::dyn_cast_if_present<Literal>(node->getRight())->getValue();
      } else {
        method = llvm::dyn_cast_if_present<FuncCall>(node->getRight());
      }

      auto* cls = lookupClassStructSymbol(result, receiverType);
      if (cls == nullptr) {
        throw CodegenError(node->getLeft()->getSpan(), "Cannot find related class {}",
                           receiverType->getDisplayName().empty() ? "(unknown)"
                                                                  : receiverType->getDisplayName());
      }
      if (leftValue->getCategory() == ValueCategory::TYPE_SYMBOL) {
        if (!field.empty()) {
          result = emitClassStaticFieldValue(receiverType, field, node->getRight()->getSpan(),
                                             node->getSpan());
          return result;
        }
        if (method != nullptr) {
          emitClassStaticMethodCall(result, node, receiverType, method);
          return result;
        }
      }
      if (!field.empty()) {
        result = emitClassInstanceDataField(cls, leftValue->getLlvmValue(), field,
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
        applyFlowNarrowing();
        return result;
      }
      if (method != nullptr) {
        emitClassInstanceMethodCall(result, node, leftValue.get(), method);
        return result;
      }
    }
  }

  if (auto* left = llvm::dyn_cast_if_present<Literal>(node->getLeft())) {
    if (left->getType() != TokenType::IDENTIFIER) {
      throw CodegenError(node->getLeft()->getSpan(),
                         "Expected identifier left-hand of dot operator, found {}",
                         node->getRight()->toString(sourceManager.get(), "", true));
    }

    auto* typeSym = scope->lookupType(left->getValue());
    if (typeSym != nullptr) {
      if (typeSym->is(BaseType::TY_IMPORT)) {
        if (Value* nominalSym = scope->lookupStruct(left->getValue());
            nominalSym != nullptr && nominalSym->getType() != nullptr &&
            nominalSym->getType()->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM})) {
          lesma::Type* nominalType = nominalSym->getType();
          if (nominalType->is(BaseType::TY_ENUM)) {
            std::string field;
            FuncCall const* method = nullptr;
            if ((llvm::dyn_cast_if_present<Literal>(node->getRight()) == nullptr) &&
                (llvm::dyn_cast_if_present<FuncCall>(node->getRight()) == nullptr)) {
              throw CodegenError(node->getRight()->getSpan(),
                                 "Expected identifier or method call right-hand of dot operator");
            }
            if ((llvm::dyn_cast_if_present<Literal>(node->getRight()) != nullptr) &&
                TokenType::IDENTIFIER ==
                    llvm::dyn_cast_if_present<Literal>(node->getRight())->getType()) {
              field = llvm::dyn_cast_if_present<Literal>(node->getRight())->getValue();
            } else {
              method = llvm::dyn_cast_if_present<FuncCall>(node->getRight());
            }
            if (!field.empty()) {
              int const variantIndex = TypeUtils::findIndexInEnumVariants(nominalType, field);
              if (variantIndex < 0) {
                throw CodegenError(node->getSpan(), "Unknown enum variant {}", field);
              }
              EnumVariant* variant =
                  nominalType->getEnumVariants()[static_cast<size_t>(variantIndex)];
              if (variant == nullptr || !variant->payloadTypes.empty()) {
                throw CodegenError(node->getSpan(),
                                   "Payload-bearing enum variant {} must be called with arguments",
                                   field);
              }
              result = emitEnumConstructValue(result, node->getSpan(), nominalType,
                                              static_cast<unsigned>(variantIndex), {});
              return result;
            }
            if (method != nullptr) {
              std::vector<std::unique_ptr<lesma::Value>> argStorage;
              std::vector<lesma::Value*> args;
              evaluateCallArgValues(result, method, argStorage, args);
              std::vector<lesma::Type*> explicitTypeArgs;
              evaluateCallExplicitTypeArgs(result, method, explicitTypeArgs);
              result =
                  callMethodByName(result, node->getSpan(), nominalSym, method->getName(), args,
                                   explicitTypeArgs, method->getResolvedSymbol(), method);
              return result;
            }
          } else if (nominalType->is(BaseType::TY_CLASS)) {
            std::string field;
            FuncCall const* method = nullptr;
            if ((llvm::dyn_cast_if_present<Literal>(node->getRight()) == nullptr) &&
                (llvm::dyn_cast_if_present<FuncCall>(node->getRight()) == nullptr)) {
              throw CodegenError(node->getRight()->getSpan(),
                                 "Expected identifier or method call right-hand of dot operator, "
                                 "found {}",
                                 node->getRight()->toString(sourceManager.get(), "", true));
            }
            if ((llvm::dyn_cast_if_present<Literal>(node->getRight()) != nullptr) &&
                TokenType::IDENTIFIER ==
                    llvm::dyn_cast_if_present<Literal>(node->getRight())->getType()) {
              field = llvm::dyn_cast_if_present<Literal>(node->getRight())->getValue();
            } else {
              method = llvm::dyn_cast_if_present<FuncCall>(node->getRight());
            }
            if (!field.empty()) {
              result = emitClassStaticFieldValue(nominalType, field, node->getRight()->getSpan(),
                                                 node->getSpan());
              return result;
            }
            if (method != nullptr) {
              emitClassStaticMethodCall(result, node, nominalType, method);
              return result;
            }
          }
        }
      }
      // Assuming it's an enum or statically accessed class
      if (!typeSym->isOneOf({BaseType::TY_ENUM, BaseType::TY_CLASS, BaseType::TY_IMPORT})) {
        throw CodegenError(node->getLeft()->getSpan(), "Cannot apply dot accessor on {}",
                           left->getValue());
      }

      auto* right = llvm::dyn_cast_if_present<Literal>(node->getRight());
      if (typeSym->is(BaseType::TY_ENUM)) {
        // Check if right-hand expression is an identifier expression
        if (llvm::dyn_cast_if_present<Literal>(node->getRight()) == nullptr) {
          throw CodegenError(node->getRight()->getSpan(),
                             "Expected identifier right-hand of dot operator, found {}",
                             node->getRight()->toString(sourceManager.get(), "", true));
        }

        if (right->getType() != TokenType::IDENTIFIER) {
          throw CodegenError(node->getRight()->getSpan(),
                             "Expected identifier right-hand of dot operator, found {}",
                             node->getRight()->toString(sourceManager.get(), "", true));
        }

        // Setting value to the enum
        auto val = TypeUtils::findIndexInFields(typeSym, right->getValue());
        // Field not found in enum
        if (val == -1) {
          throw CodegenError(node->getLeft()->getSpan(), "Identifier {} not in {}",
                             right->getValue(), left->getValue());
        }

        auto* structVal = scope->lookupStruct(left->getValue());
        auto* enumPtr = builder->CreateAlloca(structVal->getType()->getLlvmType());
        auto* field = builder->CreateStructGEP(structVal->getType()->getLlvmType(), enumPtr, 0);
        builder->CreateStore(builder->getInt8(val), field);
        // Enum variant literals are returned by value (not pointer).
        auto* enumVal = builder->CreateLoad(structVal->getType()->getLlvmType(), enumPtr);

        result = std::make_unique<Value>("", structVal->getType(), enumVal);
        return result;
      }

      if (typeSym->is(BaseType::TY_IMPORT)) {
        std::string field;
        FuncCall const* method = nullptr;

        if ((llvm::dyn_cast_if_present<Literal>(node->getRight()) == nullptr) &&
            (llvm::dyn_cast_if_present<FuncCall>(node->getRight()) == nullptr)) {
          throw CodegenError(node->getRight()->getSpan(),
                             "Expected identifier or method call right-hand of dot operator, "
                             "found {}",
                             node->getRight()->toString(sourceManager.get(), "", true));
        }

        if ((llvm::dyn_cast_if_present<Literal>(node->getRight()) != nullptr) &&
            llvm::dyn_cast_if_present<Literal>(node->getRight())->getType() ==
                TokenType::IDENTIFIER) {
          field = llvm::dyn_cast_if_present<Literal>(node->getRight())->getValue();
        } else {
          method = llvm::dyn_cast_if_present<FuncCall>(node->getRight());
        }

        if (!field.empty()) {
          auto pathIt = importAliasToModulePath.find(left->getValue());
          if (pathIt != importAliasToModulePath.end()) {
            lesma::Type* memTy = nullptr;
            for (size_t i = 0; i < importedModules->size(); ++i) {
              if (normalizeResolvedFilesystemPath(importedModules->at(i)) ==
                  normalizeResolvedFilesystemPath(pathIt->second)) {
                SymbolTable* isc = importedScopes->at(i).get();
                Value* vs = isc->lookup(field);
                if (vs != nullptr && vs->getDeclarationKind() == ValueDeclarationKind::VARIABLE &&
                    vs->isExported()) {
                  memTy = vs->getType();
                  break;
                }
              }
            }
            if (memTy != nullptr) {
              getOrCreateLlvmType(memTy);
              llvm::Type* storageTy = memTy->getLlvmType();
              if (memTy->is(BaseType::TY_CLASS)) {
                storageTy = builder->getPtrTy();
              } else if (memTy->is(BaseType::TY_PTR) && memTy->getElementType() != nullptr &&
                         memTy->getElementType()->is(BaseType::TY_CLASS)) {
                storageTy = builder->getPtrTy();
              }
              std::string const mangled = MangleUtils::getGlobalVariableSymbolName(
                  normalizeResolvedFilesystemPath(pathIt->second), field);
              llvm::GlobalVariable* gv = theModule->getGlobalVariable(mangled, true);
              if (gv == nullptr) {
                gv = new llvm::GlobalVariable(*theModule, storageTy, false,
                                              llvm::GlobalValue::ExternalLinkage, nullptr, mangled);
              }
              if (isAssignment) {
                lesma::Type* ptrToVal = memTy;
                if (memTy->is(BaseType::TY_CLASS)) {
                  ptrToVal = types.pointerTo(memTy, builder->getPtrTy());
                } else if (memTy->is(BaseType::TY_PTR) &&
                           memTy->getElementType()->is(BaseType::TY_CLASS)) {
                  ptrToVal = types.pointerTo(memTy, builder->getPtrTy());
                }
                result = std::make_unique<Value>("", ptrToVal, gv);
                return result;
              }
              result = std::make_unique<Value>("", memTy, builder->CreateLoad(storageTy, gv));
              return result;
            }
            // `module.Type` as the receiver of a static call or an enum variant.
            if (auto* resolvedType =
                    llvm::dyn_cast_if_present<Literal>(node->getRight())->getResolvedSymbol();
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
          throw CodegenError(node->getRight()->getSpan(), "Unknown module member '{}'", field);
        }

        if (method != nullptr) {
          auto tmpAlias = alias;
          alias = left->getValue();
          if (auto pathIt = importAliasToModulePath.find(left->getValue());
              pathIt != importAliasToModulePath.end()) {
            std::string const modulePath = normalizeResolvedFilesystemPath(pathIt->second);
            for (size_t i = 0; i < importedModules->size() && i < importedScopes->size(); ++i) {
              if (normalizeResolvedFilesystemPath(importedModules->at(i)) == modulePath) {
                moduleQualifiedCallScope = importedScopes->at(i).get();
                break;
              }
            }
          }
          result = genFuncCall(result, method, {});
          alias = tmpAlias;
          return result;
        }
      }
    } else {
      // Assuming it's a class instance
      result = left->accept(*this);
      setDebugLoc(node->getSpan());
      // We refer to the class type, if it's a pointer, we get the result
      lesma::Type* lesmaType = result->getType();
      if (result->getType()->is(BaseType::TY_PTR) &&
          result->getType()->getElementType()->is(BaseType::TY_CLASS)) {
        lesmaType = result->getType()->getElementType();
      }

      if (!lesmaType->is(BaseType::TY_CLASS)) {
        throw CodegenError(node->getLeft()->getSpan(), "Cannot apply dot accessor on {}",
                           left->getValue());
      }

      std::string field;
      FuncCall const* method = nullptr;

      if ((llvm::dyn_cast_if_present<Literal>(node->getRight()) == nullptr) &&
          (llvm::dyn_cast_if_present<FuncCall>(node->getRight()) == nullptr)) {
        throw CodegenError(node->getRight()->getSpan(),
                           "Expected identifier or method call right-hand of dot operator, "
                           "found {}",
                           node->getRight()->toString(sourceManager.get(), "", true));
      }

      if ((llvm::dyn_cast_if_present<Literal>(node->getRight()) != nullptr) &&
          TokenType::IDENTIFIER ==
              llvm::dyn_cast_if_present<Literal>(node->getRight())->getType()) {
        field = llvm::dyn_cast_if_present<Literal>(node->getRight())->getValue();
      } else {
        method = llvm::dyn_cast_if_present<FuncCall>(node->getRight());
      }

      auto* cls = lookupClassStructSymbol(result, lesmaType);
      if (cls == nullptr) {
        throw CodegenError(node->getLeft()->getSpan(), "Cannot find related class {}",
                           lesmaType->getDisplayName().empty() ? "(unknown)"
                                                               : lesmaType->getDisplayName());
      }
      cls->setName(lesmaType->getDisplayName().empty()
                       ? lesmaType->getLlvmType()->getStructName().str()
                       : lesmaType->getDisplayName());

      if (cls->getType()->is(BaseType::TY_CLASS)) {
        if (result->getCategory() == ValueCategory::TYPE_SYMBOL) {
          if (!field.empty()) {
            result = emitClassStaticFieldValue(lesmaType, field, node->getRight()->getSpan(),
                                               node->getSpan());
            return result;
          }
          if (method != nullptr) {
            emitClassStaticMethodCall(result, node, lesmaType, method);
            return result;
          }
        }
        if (!field.empty()) {
          result = emitClassInstanceDataField(cls, result->getLlvmValue(), field,
                                              node->getRight()->getSpan(), false);
          return result;
        }
        if (method != nullptr) {
          emitClassInstanceMethodCall(result, node, result.get(), method);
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
  if (node->getOperator() == TokenType::AMPERSAND) {
    if (auto address = addressOfScalarVariable(node->getExpression())) {
      return address;
    }
  }
  auto operand = node->getExpression()->accept(*this);
  setDebugLoc(node->getSpan());

  llvm::Value* val = nullptr;
  lesma::Type* type = operand->getType();
  std::unique_ptr<lesma::Type> ptrTypeHolder; // Keep owned type alive if created

  if (node->getOperator() == TokenType::MINUS) {
    if (operand->getType()->is(BaseType::TY_INT)) {
      val = builder->CreateNeg(operand->getLlvmValue());
      if (node->isNegatedInt64MinLiteral()) {
        type = types.integer(64, true, builder->getInt64Ty());
      }
    } else if (operand->getType()->isFloatingPoint()) {
      val = builder->CreateFNeg(operand->getLlvmValue());
    } else {
      result =
          callMethodByName(result, node->getSpan(), operand.get(),
                           std::string{*OperatorUtils::getUnaryOperatorName(node->getOperator())});
      return result;
    }
  } else if (node->getOperator() == TokenType::NOT || node->getOperator() == TokenType::BANG) {
    if (operand->getType()->is(BaseType::TY_BOOL)) {
      val = builder->CreateNot(operand->getLlvmValue());
    } else {
      result =
          callMethodByName(result, node->getSpan(), operand.get(),
                           std::string{*OperatorUtils::getUnaryOperatorName(node->getOperator())});
      return result;
    }
  } else if (node->getOperator() == TokenType::TILDE) {
    if (operand->getType()->is(BaseType::TY_INT)) {
      val = builder->CreateNot(operand->getLlvmValue());
    } else {
      result =
          callMethodByName(result, node->getSpan(), operand.get(),
                           std::string{*OperatorUtils::getUnaryOperatorName(node->getOperator())});
      return result;
    }
  } else if (node->getOperator() == TokenType::STAR) {
    if (operand->getType()->is(BaseType::TY_PTR)) {
      val = builder->CreateLoad(operand->getType()->getElementType()->getLlvmType(),
                                operand->getLlvmValue());
      type = operand->getType()->getElementType();
    } else {
      throw CodegenError(node->getSpan(), "Cannot apply {} to {}", NAMEOF_ENUM(node->getOperator()),
                         node->getExpression()->toString(sourceManager.get(), "", true));
    }
  } else if (node->getOperator() == TokenType::AMPERSAND) {
    // Not a variable (`&f()`): the address of a copy.
    val = createAllocaInEntry(builder->GetInsertBlock()->getParent(),
                              operand->getType()->getLlvmType(), "addr.tmp");
    ptrTypeHolder =
        std::make_unique<Type>(BaseType::TY_PTR, builder->getPtrTy(), operand->getType());
    type = ptrTypeHolder.get();
    builder->CreateStore(operand->getLlvmValue(), val);
  } else {
    throw CodegenError(node->getSpan(), "Unknown unary operator, cannot apply {} to {}",
                       NAMEOF_ENUM(node->getOperator()),
                       node->getExpression()->toString(sourceManager.get(), "", true));
  }

  // For AMPERSAND case, Value needs to own the Type since ptrTypeHolder will go
  // out of scope
  if (ptrTypeHolder) {
    result = std::make_unique<Value>(std::move(ptrTypeHolder));
    result->setLlvmValue(val);
  } else {
    result = std::make_unique<Value>("", type, val);
  }
  return result;
}

auto Codegen::visit(const ListLiteral* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  setDebugLoc(node->getSpan());
  lesma::Type* listType = node->getResolvedType();
  if (listType != nullptr && !currentGenericTypes.empty() && typeContainsUnboundGeneric(listType)) {
    listType = substituteTypeForSpecializationEnv(listType, currentGenericTypes);
  }
  if (listType != nullptr && listType->is(BaseType::TY_CLASS)) {
    auto fields = listType->getFields();
    if (fields.empty() || fields.front()->type == nullptr ||
        !fields.front()->type->is(BaseType::TY_ARRAY) ||
        fields.front()->type->getElementType() == nullptr) {
      throw CodegenError(node->getSpan(),
                         "List literal resolved to invalid class (expected __buffer<T> field)");
    }
    auto* bufferType = fields.front()->type;
    auto* structType = cast<llvm::StructType>(getOrCreateLlvmType(listType));
    auto* classSize =
        builder->getInt64(theModule->getDataLayout().getTypeAllocSize(structType).getFixedValue());
    auto* classHandle =
        emitArcAlloc(classSize, getOrCreateArcDestroyFunction(listType), "list.obj");
    emitInitClassVtablePointer(listType, classHandle);
    unsigned const bufIdx = TypeUtils::classDataFieldStructIndex(listType, 0U);
    auto* storagePtr =
        builder->CreateStructGEP(structType, classHandle, bufIdx, "list.storage.ptr");

    auto* listStructTy = getOrCreateListStructType(bufferType);
    auto* headerSize = builder->getInt64(
        theModule->getDataLayout().getTypeAllocSize(listStructTy).getFixedValue());
    auto* bufferHandle =
        emitArcAlloc(headerSize, getOrCreateArcDestroyFunction(bufferType), "list.header");
    llvm::Value* dataPtr = llvm::ConstantPointerNull::get(builder->getPtrTy());
    auto elements = node->getElements();
    if (!elements.empty()) {
      auto* elementLlvmType = getListStoredElementType(bufferType);
      auto* byteSize = builder->getInt64(
          theModule->getDataLayout().getTypeAllocSize(elementLlvmType).getFixedValue() *
          elements.size());
      dataPtr = emitMalloc(byteSize, "list.data");
      for (size_t i = 0; i < elements.size(); ++i) {
        result = elements[i]->accept(*this);
        setDebugLoc(node->getSpan());
        auto* elementPtr =
            builder->CreateGEP(elementLlvmType, dataPtr, builder->getInt64(i), "list.elem.ptr");
        bool elementOwned = false;
        auto* storedElement = getListStoredElementValue(result, node->getSpan(), result.get(),
                                                        bufferType->getElementType(), elementOwned);
        if (!elementOwned && TypeUtils::containsArcManagedValue(bufferType->getElementType())) {
          emitRetainLoadedValue(bufferType->getElementType(), storedElement,
                                result->getStoresFuncValuePair());
        }
        builder->CreateStore(storedElement, elementPtr);
      }
    }
    auto* count = builder->getInt64(elements.size());
    emitStoreListDataPtr(bufferType, bufferHandle, dataPtr);
    emitStoreListLength(bufferType, bufferHandle, count);
    emitStoreListCapacity(bufferType, bufferHandle, count);
    builder->CreateStore(bufferHandle, storagePtr);
    result = std::make_unique<Value>("", listType, classHandle);
    result->setArcOwnedValue(true);
    return result;
  }
  if (listType == nullptr || !listType->is(BaseType::TY_ARRAY) ||
      listType->getElementType() == nullptr) {
    throw CodegenError(node->getSpan(), "List literal has no resolved list/buffer type");
  }

  lesma::Type* elementType = listType->getElementType();
  llvm::Type* elementLlvmType = getListStoredElementType(listType);
  getOrCreateLlvmType(listType);
  auto* listStructTy = getOrCreateListStructType(listType);
  std::vector<Expression*> elements = node->getElements();
  auto* headerSize =
      builder->getInt64(theModule->getDataLayout().getTypeAllocSize(listStructTy).getFixedValue());
  auto* listHandle =
      emitArcAlloc(headerSize, getOrCreateArcDestroyFunction(listType), "list.header");

  llvm::Value* dataPtr = llvm::ConstantPointerNull::get(builder->getPtrTy());
  if (!elements.empty()) {
    uint64_t elementSize =
        theModule->getDataLayout().getTypeAllocSize(elementLlvmType).getFixedValue();
    auto* byteSize = builder->getInt64(elementSize * elements.size());
    dataPtr = emitMalloc(byteSize, "list.data");

    for (size_t i = 0; i < elements.size(); ++i) {
      result = elements[i]->accept(*this);
      setDebugLoc(node->getSpan());
      auto* elementPtr =
          builder->CreateGEP(elementLlvmType, dataPtr, builder->getInt64(i), "list.elem.ptr");
      bool elementOwned = false;
      auto* storedElement = getListStoredElementValue(result, elements[i]->getSpan(), result.get(),
                                                      elementType, elementOwned);
      if (!elementOwned && TypeUtils::containsArcManagedValue(elementType)) {
        emitRetainLoadedValue(elementType, storedElement, result->getStoresFuncValuePair());
      }
      builder->CreateStore(storedElement, elementPtr);
    }
  }

  auto* count = builder->getInt64(elements.size());
  emitStoreListDataPtr(listType, listHandle, dataPtr);
  emitStoreListLength(listType, listHandle, count);
  emitStoreListCapacity(listType, listHandle, count);
  result = std::make_unique<Value>("", listType, listHandle);
  result->setArcOwnedValue(true);
  return result;
}

auto Codegen::visit(const DictLiteral* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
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
  lesma::Type* keyElemType = keysBufferType->getElementType();
  lesma::Type* valElemType = valsBufferType->getElementType();

  auto* structType = cast<llvm::StructType>(getOrCreateLlvmType(dictType));
  auto* classSize =
      builder->getInt64(theModule->getDataLayout().getTypeAllocSize(structType).getFixedValue());
  auto* classHandle = emitArcAlloc(classSize, getOrCreateArcDestroyFunction(dictType), "dict.obj");
  emitInitClassVtablePointer(dictType, classHandle);
  unsigned const keysIdx = TypeUtils::classDataFieldStructIndex(dictType, 0U);
  unsigned const valsIdx = TypeUtils::classDataFieldStructIndex(dictType, 1U);
  auto* keysFieldPtr = builder->CreateStructGEP(structType, classHandle, keysIdx, "dict.keys.ptr");
  auto* valsFieldPtr = builder->CreateStructGEP(structType, classHandle, valsIdx, "dict.vals.ptr");

  std::vector<Expression*> keys = node->getKeys();
  std::vector<Expression*> values = node->getValues();
  if (keys.size() != values.size()) {
    throw CodegenError(node->getSpan(), "Dict literal key/value count mismatch");
  }
  const size_t pairCount = keys.size();

  auto* keysListStructTy = getOrCreateListStructType(keysBufferType);
  auto* valsListStructTy = getOrCreateListStructType(valsBufferType);
  auto* keysHeader = emitArcAlloc(
      builder->getInt64(
          theModule->getDataLayout().getTypeAllocSize(keysListStructTy).getFixedValue()),
      getOrCreateArcDestroyFunction(keysBufferType), "dict.keys.header");
  auto* valsHeader = emitArcAlloc(
      builder->getInt64(
          theModule->getDataLayout().getTypeAllocSize(valsListStructTy).getFixedValue()),
      getOrCreateArcDestroyFunction(valsBufferType), "dict.vals.header");

  llvm::Value* keysDataPtr = llvm::ConstantPointerNull::get(builder->getPtrTy());
  llvm::Value* valsDataPtr = llvm::ConstantPointerNull::get(builder->getPtrTy());
  if (pairCount != 0U) {
    auto* keysElementLlvmType = getListStoredElementType(keysBufferType);
    auto* valsElementLlvmType = getListStoredElementType(valsBufferType);
    keysDataPtr = emitMalloc(
        builder->getInt64(
            theModule->getDataLayout().getTypeAllocSize(keysElementLlvmType).getFixedValue() *
            pairCount),
        "dict.keys.data");
    valsDataPtr = emitMalloc(
        builder->getInt64(
            theModule->getDataLayout().getTypeAllocSize(valsElementLlvmType).getFixedValue() *
            pairCount),
        "dict.vals.data");

    for (size_t i = 0; i < pairCount; ++i) {
      result = keys[i]->accept(*this);
      setDebugLoc(node->getSpan());
      auto* keyPtr = builder->CreateGEP(keysElementLlvmType, keysDataPtr, builder->getInt64(i),
                                        "dict.key.elem.ptr");
      bool keyOwned = false;
      auto* storedKey = getListStoredElementValue(result, keys[i]->getSpan(), result.get(),
                                                  keyElemType, keyOwned);
      if (!keyOwned && TypeUtils::containsArcManagedValue(keyElemType)) {
        emitRetainLoadedValue(keyElemType, storedKey, result->getStoresFuncValuePair());
      }
      builder->CreateStore(storedKey, keyPtr);

      result = values[i]->accept(*this);
      setDebugLoc(node->getSpan());
      auto* valPtr = builder->CreateGEP(valsElementLlvmType, valsDataPtr, builder->getInt64(i),
                                        "dict.val.elem.ptr");
      bool valOwned = false;
      auto* storedVal = getListStoredElementValue(result, values[i]->getSpan(), result.get(),
                                                  valElemType, valOwned);
      if (!valOwned && TypeUtils::containsArcManagedValue(valElemType)) {
        emitRetainLoadedValue(valElemType, storedVal, result->getStoresFuncValuePair());
      }
      builder->CreateStore(storedVal, valPtr);
    }
  }

  auto* count = builder->getInt64(pairCount);
  emitStoreListDataPtr(keysBufferType, keysHeader, keysDataPtr);
  emitStoreListLength(keysBufferType, keysHeader, count);
  emitStoreListCapacity(keysBufferType, keysHeader, count);
  emitStoreListDataPtr(valsBufferType, valsHeader, valsDataPtr);
  emitStoreListLength(valsBufferType, valsHeader, count);
  emitStoreListCapacity(valsBufferType, valsHeader, count);
  builder->CreateStore(keysHeader, keysFieldPtr);
  builder->CreateStore(valsHeader, valsFieldPtr);
  result = std::make_unique<Value>("", dictType, classHandle);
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

  switch (compoundOp) {
  case TokenType::PLUS_EQUAL:
  case TokenType::MINUS_EQUAL:
  case TokenType::STAR_EQUAL:
  case TokenType::SLASH_EQUAL:
  case TokenType::MOD_EQUAL: {
    TokenType arithOp = TokenType::PLUS;
    switch (compoundOp) {
    case TokenType::PLUS_EQUAL:
      arithOp = TokenType::PLUS;
      break;
    case TokenType::MINUS_EQUAL:
      arithOp = TokenType::MINUS;
      break;
    case TokenType::STAR_EQUAL:
      arithOp = TokenType::STAR;
      break;
    case TokenType::SLASH_EQUAL:
      arithOp = TokenType::SLASH;
      break;
    case TokenType::MOD_EQUAL:
      arithOp = TokenType::MOD;
      break;
    default:
      break;
    }
    auto arith = emitPromotedArithmetic(result, span, arithOp, left, right, targetType);
    if (arith == nullptr) {
      throw CodegenError(span, "Invalid compound operator: {}", NAMEOF_ENUM(compoundOp));
    }
    return arith;
  }
  case TokenType::POWER_EQUAL: {
    auto power = emitPowerOperation(result, span, left, right, targetType);
    if (power == nullptr) {
      throw CodegenError(span, "Invalid compound operator: {}", NAMEOF_ENUM(compoundOp));
    }
    return power;
  }
  case TokenType::AMPERSAND_EQUAL:
  case TokenType::PIPE_EQUAL:
  case TokenType::XOR_EQUAL:
  case TokenType::SHIFT_LEFT_EQUAL:
  case TokenType::SHIFT_RIGHT_EQUAL: {
    TokenType bitwiseOp = TokenType::AMPERSAND;
    switch (compoundOp) {
    case TokenType::AMPERSAND_EQUAL:
      bitwiseOp = TokenType::AMPERSAND;
      break;
    case TokenType::PIPE_EQUAL:
      bitwiseOp = TokenType::PIPE;
      break;
    case TokenType::XOR_EQUAL:
      bitwiseOp = TokenType::XOR;
      break;
    case TokenType::SHIFT_LEFT_EQUAL:
      bitwiseOp = TokenType::SHIFT_LEFT;
      break;
    case TokenType::SHIFT_RIGHT_EQUAL:
      bitwiseOp = TokenType::SHIFT_RIGHT;
      break;
    default:
      break;
    }
    auto bitwise = emitPromotedBitwise(result, span, bitwiseOp, left, right, targetType);
    if (bitwise == nullptr) {
      throw CodegenError(span, "Invalid compound operator: {}", NAMEOF_ENUM(compoundOp));
    }
    return bitwise;
  }
  default:
    throw CodegenError(span, "Invalid compound operator: {}", NAMEOF_ENUM(compoundOp));
  }
}

auto Codegen::emitCompoundSubscriptNewValue(std::unique_ptr<lesma::Value>& result,
                                            llvm::SMRange span, TokenType compoundOp,
                                            lesma::Value* currentElem, lesma::Value* rhs)
    -> std::unique_ptr<lesma::Value> {
  TokenType binOp = TokenType::PLUS;
  switch (compoundOp) {
  case TokenType::PLUS_EQUAL:
    binOp = TokenType::PLUS;
    break;
  case TokenType::MINUS_EQUAL:
    binOp = TokenType::MINUS;
    break;
  case TokenType::STAR_EQUAL:
    binOp = TokenType::STAR;
    break;
  case TokenType::SLASH_EQUAL:
    binOp = TokenType::SLASH;
    break;
  case TokenType::MOD_EQUAL:
    binOp = TokenType::MOD;
    break;
  case TokenType::POWER_EQUAL:
    binOp = TokenType::POWER;
    break;
  case TokenType::AMPERSAND_EQUAL:
    binOp = TokenType::AMPERSAND;
    break;
  case TokenType::PIPE_EQUAL:
    binOp = TokenType::PIPE;
    break;
  case TokenType::XOR_EQUAL:
    binOp = TokenType::XOR;
    break;
  case TokenType::SHIFT_LEFT_EQUAL:
    binOp = TokenType::SHIFT_LEFT;
    break;
  case TokenType::SHIFT_RIGHT_EQUAL:
    binOp = TokenType::SHIFT_RIGHT;
    break;
  default:
    throw CodegenError(span, "Invalid compound operator: {}", NAMEOF_ENUM(compoundOp));
  }

  lesma::Type* lhsTy = currentElem->getType();
  lesma::Type* rhsTy = rhs->getType();
  lesma::Type* finalType = (binOp == TokenType::SHIFT_LEFT || binOp == TokenType::SHIFT_RIGHT)
                               ? lhsTy
                               : CodegenTypeUtils::getExtendedType(lhsTy, rhsTy);
  if (finalType == nullptr && lhsTy->is(BaseType::TY_ENUM) && rhsTy->is(BaseType::TY_ENUM) &&
      lhsTy->isEqual(rhsTy)) {
    finalType = lhsTy;
  }
  auto left = cast(result, span, currentElem, finalType);
  auto right = std::make_unique<Value>(*rhs);
  if (compoundOp == TokenType::POWER_EQUAL) {
    right = cast(result, span, right.get(), finalType);
    auto power = emitPowerOperation(result, span, left, right, finalType);
    if (power != nullptr) {
      return power;
    }
  }
  if (finalType != nullptr && (finalType->is(BaseType::TY_INT) || finalType->isFloatingPoint())) {
    switch (compoundOp) {
    case TokenType::PLUS_EQUAL:
    case TokenType::MINUS_EQUAL:
    case TokenType::STAR_EQUAL:
    case TokenType::SLASH_EQUAL:
    case TokenType::MOD_EQUAL:
      right = cast(result, span, right.get(), finalType);
      return emitCompoundAssignArithmetic(result, span, compoundOp, left.get(), right.get());
    case TokenType::AMPERSAND_EQUAL:
    case TokenType::PIPE_EQUAL:
    case TokenType::XOR_EQUAL:
    case TokenType::SHIFT_LEFT_EQUAL:
    case TokenType::SHIFT_RIGHT_EQUAL: {
      auto bitwise = emitPromotedBitwise(result, span, binOp, left, right, finalType);
      if (bitwise != nullptr) {
        return bitwise;
      }
      break;
    }
    default:
      break;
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
  lesma::Type* originalLhsType = lhs->getType();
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
    auto* varVal = builder->CreateLoad(targetType->getLlvmType(), lhs->getLlvmValue());
    auto loaded = std::make_unique<Value>("", targetType, varVal);
    newVal = emitCompoundAssignArithmetic(result, span, op, loaded.get(), value);
  } else {
    TokenType binOp = TokenType::NULL_TOKEN;
    switch (op) {
    case TokenType::PLUS_EQUAL:
      binOp = TokenType::PLUS;
      break;
    case TokenType::MINUS_EQUAL:
      binOp = TokenType::MINUS;
      break;
    case TokenType::STAR_EQUAL:
      binOp = TokenType::STAR;
      break;
    case TokenType::SLASH_EQUAL:
      binOp = TokenType::SLASH;
      break;
    case TokenType::MOD_EQUAL:
      binOp = TokenType::MOD;
      break;
    case TokenType::POWER_EQUAL:
      binOp = TokenType::POWER;
      break;
    case TokenType::AMPERSAND_EQUAL:
      binOp = TokenType::AMPERSAND;
      break;
    case TokenType::PIPE_EQUAL:
      binOp = TokenType::PIPE;
      break;
    case TokenType::XOR_EQUAL:
      binOp = TokenType::XOR;
      break;
    case TokenType::SHIFT_LEFT_EQUAL:
      binOp = TokenType::SHIFT_LEFT;
      break;
    case TokenType::SHIFT_RIGHT_EQUAL:
      binOp = TokenType::SHIFT_RIGHT;
      break;
    default:
      break;
    }
    auto operatorName = OperatorUtils::getBinaryOperatorName(binOp);
    if (!operatorName.has_value()) {
      throw CodegenError(span, "Invalid operator: {}", NAMEOF_ENUM(op));
    }
    lesma::Value* receiver = nullptr;
    std::unique_ptr<lesma::Value> receiverAdapter;
    if (targetType->is(BaseType::TY_CLASS)) {
      lesma::Type* ptrToClass = types.pointerTo(targetType, builder->getPtrTy());
      llvm::Value* currentPtr = builder->CreateLoad(builder->getPtrTy(), lhs->getLlvmValue());
      receiverAdapter = std::make_unique<lesma::Value>("", ptrToClass, currentPtr);
      receiver = receiverAdapter.get();
    } else if (originalLhsType != nullptr && originalLhsType->is(BaseType::TY_PTR) &&
               originalLhsType->getElementType() != nullptr &&
               originalLhsType->getElementType()->is(BaseType::TY_CLASS)) {
      receiverAdapter = std::make_unique<lesma::Value>(
          "", originalLhsType,
          builder->CreateLoad(originalLhsType->getLlvmType(), lhs->getLlvmValue()));
      receiver = receiverAdapter.get();
    } else {
      auto* varVal = builder->CreateLoad(targetType->getLlvmType(), lhs->getLlvmValue());
      receiverAdapter = std::make_unique<lesma::Value>("", targetType, varVal);
      receiver = receiverAdapter.get();
    }
    newVal = callMethodByName(result, span, receiver, std::string{*operatorName}, {value});
    // `a op= b` replaces a's value with the operator's (+1) result: release the old value the
    // call borrowed (it leaked; also right when the operator returns `self`, retained).
    if (newVal != nullptr && newVal->getArcOwnedValue() &&
        TypeUtils::containsArcManagedValue(receiver->getType())) {
      emitReleaseLoadedValue(receiver->getType(), receiver->getLlvmValue(), false);
    }
  }
  builder->CreateStore(newVal->getLlvmValue(), lhs->getLlvmValue());
}
