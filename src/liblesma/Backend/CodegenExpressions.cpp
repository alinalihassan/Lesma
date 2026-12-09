// Codegen: operators, member access, subscripts, literals and compound assignment.
#include <algorithm>
#include <array>
#include <cstddef>
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <string>
#include <utility>
#include <vector>

#include <llvm/ADT/APFloat.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DebugLoc.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalValue.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Value.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/SourceMgr.h>

#include "Codegen.h"
#include <nameof.hpp>

#include "liblesma/AST/AST.h"
#include "liblesma/Backend/CodegenError.h"
#include "liblesma/Backend/CodegenTypeUtils.h"
#include "liblesma/Backend/MangleUtils.h"
#include "liblesma/Common/IntegerLiteralParse.h"
#include "liblesma/Common/OperatorUtils.h"
#include "liblesma/Common/Utils.h"
#include "liblesma/Symbol/Type.h"
#include "liblesma/Symbol/TypeUtils.h"
#include "liblesma/Symbol/Value.h"
#include "liblesma/Token/TokenType.h"

using namespace lesma;

auto Codegen::makeBoolCompareResult(llvm::Value* cmpVal) -> std::unique_ptr<lesma::Value> {
  return std::make_unique<Value>("", types.primitive(BaseType::TY_BOOL, builder->getInt1Ty()),
                                 cmpVal);
}

auto Codegen::emitTrap() -> void {
  builder->CreateCall(
      llvm::Intrinsic::getOrInsertDeclaration(theModule.get(), llvm::Intrinsic::trap, {}), {});
  builder->CreateUnreachable();
}

auto Codegen::emitPromotedArithmetic(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                                     TokenType op, std::unique_ptr<lesma::Value>& left,
                                     std::unique_ptr<lesma::Value>& right, lesma::Type* finalType)
    -> std::unique_ptr<lesma::Value> {
  left = cast(result, span, left.get(), finalType);
  right = cast(result, span, right.get(), finalType);
  if (finalType == nullptr || (!finalType->isFloatingPoint() && !finalType->is(BaseType::TY_INT))) {
    return nullptr;
  }
  using BinaryOps = llvm::Instruction::BinaryOps;
  bool const isFloat = finalType->isFloatingPoint();
  bool const isSigned = finalType->isSigned();
  BinaryOps opcode{};
  switch (op) {
  case TokenType::MINUS:
    opcode = isFloat ? BinaryOps::FSub : BinaryOps::Sub;
    break;
  case TokenType::PLUS:
    opcode = isFloat ? BinaryOps::FAdd : BinaryOps::Add;
    break;
  case TokenType::STAR:
    opcode = isFloat ? BinaryOps::FMul : BinaryOps::Mul;
    break;
  case TokenType::SLASH:
    opcode = isFloat ? BinaryOps::FDiv : (isSigned ? BinaryOps::SDiv : BinaryOps::UDiv);
    break;
  case TokenType::MOD:
    opcode = isFloat ? BinaryOps::FRem : (isSigned ? BinaryOps::SRem : BinaryOps::URem);
    break;
  default:
    return nullptr;
  }
  return std::make_unique<Value>(
      "", finalType, builder->CreateBinOp(opcode, left->getLlvmValue(), right->getLlvmValue()));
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
  if (op == TokenType::AMPERSAND || op == TokenType::PIPE || op == TokenType::XOR) {
    right = cast(result, span, right.get(), finalType);
    auto const opcode = op == TokenType::AMPERSAND ? llvm::Instruction::And
                        : op == TokenType::PIPE    ? llvm::Instruction::Or
                                                   : llvm::Instruction::Xor;
    return std::make_unique<Value>("", finalType,
                                   builder->CreateBinOp(opcode, l, right->getLlvmValue()));
  }
  if (op != TokenType::SHIFT_LEFT && op != TokenType::SHIFT_RIGHT) {
    return nullptr;
  }
  // The shift amount is checked in its own type, before it is converted: shifting by the
  // width or more (or a negative amount) traps.
  llvm::Value* const originalR = right->getLlvmValue();
  lesma::Type* const originalRightType = right->getType();
  llvm::Type* const rangeType =
      originalRightType != nullptr ? originalRightType->getLlvmType() : nullptr;
  if (originalR == nullptr || rangeType == nullptr || !rangeType->isIntegerTy()) {
    return nullptr;
  }
  llvm::Function* parentFunction = builder->GetInsertBlock()->getParent();
  llvm::BasicBlock* const validBlock = createBlock("shift.valid", parentFunction);
  llvm::BasicBlock* const invalidBlock = createBlock("shift.invalid", parentFunction);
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
  emitTrap();
  builder->SetInsertPoint(validBlock);
  right = cast(result, span, right.get(), finalType);
  llvm::Value* const r = right->getLlvmValue();
  llvm::Value* shift =
      op == TokenType::SHIFT_LEFT
          ? builder->CreateShl(l, r)
          : (finalType->isSigned() ? builder->CreateAShr(l, r) : builder->CreateLShr(l, r));
  return std::make_unique<Value>("", finalType, shift);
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
  if (!finalType->is(BaseType::TY_INT)) {
    auto* powFn = llvm::Intrinsic::getOrInsertDeclaration(theModule.get(), llvm::Intrinsic::pow,
                                                          {finalType->getLlvmType()});
    return std::make_unique<Value>(
        "", finalType,
        builder->CreateCall(powFn, {left->getLlvmValue(), right->getLlvmValue()}, "pow.tmp"));
  }
  // Exponentiation by squaring; a negative exponent of a signed type traps.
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

  llvm::BasicBlock* const validateBlock = createBlock("pow.int.validate", parentFunction);
  llvm::BasicBlock* const invalidBlock = createBlock("pow.int.invalid", parentFunction);
  llvm::BasicBlock* const loopBlock = createBlock("pow.int.loop", parentFunction);
  llvm::BasicBlock* const maybeMultiplyBlock = createBlock("pow.int.maybe_mul", parentFunction);
  llvm::BasicBlock* const multiplyBlock = createBlock("pow.int.mul", parentFunction);
  llvm::BasicBlock* const updateBlock = createBlock("pow.int.update", parentFunction);
  llvm::BasicBlock* const doneBlock = createBlock("pow.int.done", parentFunction);
  builder->CreateBr(validateBlock);

  builder->SetInsertPoint(validateBlock);
  llvm::Value* exponentValue = builder->CreateLoad(llvmIntTy, expSlot, "pow.exp.cur");
  llvm::Value* exponentValid =
      finalType->isSigned() ? builder->CreateICmpSGE(exponentValue, zero) : builder->getTrue();
  builder->CreateCondBr(exponentValid, loopBlock, invalidBlock);

  builder->SetInsertPoint(invalidBlock);
  emitTrap();

  builder->SetInsertPoint(loopBlock);
  exponentValue = builder->CreateLoad(llvmIntTy, expSlot, "pow.exp.loop");
  builder->CreateCondBr(builder->CreateICmpEQ(exponentValue, zero, "pow.done"), doneBlock,
                        maybeMultiplyBlock);

  builder->SetInsertPoint(maybeMultiplyBlock);
  llvm::Value* multiplyNeeded =
      builder->CreateICmpNE(builder->CreateAnd(exponentValue, one), zero, "pow.odd");
  builder->CreateCondBr(multiplyNeeded, multiplyBlock, updateBlock);

  builder->SetInsertPoint(multiplyBlock);
  llvm::Value* resultValue = builder->CreateLoad(llvmIntTy, resultSlot, "pow.result.mul.cur");
  llvm::Value* baseValue = builder->CreateLoad(llvmIntTy, baseSlot, "pow.base.mul.cur");
  builder->CreateStore(builder->CreateMul(resultValue, baseValue, "pow.result.mul"), resultSlot);
  builder->CreateBr(updateBlock);

  builder->SetInsertPoint(updateBlock);
  baseValue = builder->CreateLoad(llvmIntTy, baseSlot, "pow.base.square.cur");
  builder->CreateStore(builder->CreateMul(baseValue, baseValue, "pow.base.square"), baseSlot);
  exponentValue = builder->CreateLoad(llvmIntTy, expSlot, "pow.exp.square.cur");
  builder->CreateStore(builder->CreateLShr(exponentValue, one, "pow.exp.shift"), expSlot);
  builder->CreateBr(loopBlock);

  builder->SetInsertPoint(doneBlock);
  return std::make_unique<Value>("", finalType,
                                 builder->CreateLoad(llvmIntTy, resultSlot, "pow.result.out"));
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
  if (!left->getType()->is(BaseType::TY_BOOL)) {
    throw CodegenError(node->getSpan(), "Cannot use non-booleans for {}: {}", isAnd ? "and" : "or",
                       node->getLeft()->toString(sourceManager.get(), "", true));
  }
  // `a and b` evaluates b only when a is true, `a or b` only when a is false: b may depend on
  // a (`i < n and xs[i] > 0`) or have side effects.
  llvm::Function* fn = builder->GetInsertBlock()->getParent();
  auto* rhsBlock = createBlock(isAnd ? "and.rhs" : "or.rhs", fn);
  auto* mergeBlock = createBlock(isAnd ? "and.end" : "or.end", fn);
  llvm::BasicBlock* lhsEnd = builder->GetInsertBlock();
  builder->CreateCondBr(left->getLlvmValue(), isAnd ? rhsBlock : mergeBlock,
                        isAnd ? mergeBlock : rhsBlock);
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
  phi->addIncoming(builder->getInt1(!isAnd), lhsEnd);
  if (rhsFallsThrough) {
    phi->addIncoming(right->getLlvmValue(), rhsEnd);
  }
  return makeBoolCompareResult(phi);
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
  return classDerivesFrom(l, r) || classDerivesFrom(r, l);
}
auto Codegen::constantIntegerExpression(const Expression* node) -> std::unique_ptr<lesma::Value> {
  // An expression of integer literals used as a sized integer: the typechecker computed it.
  Type* sized = node->getConstantIntegerType();
  if (sized == nullptr || sized->getIntWidth() == 0U) {
    return nullptr;
  }
  auto* llvmType = builder->getIntNTy(sized->getIntWidth());
  return std::make_unique<Value>("",
                                 types.integer(sized->getIntWidth(), sized->isSigned(), llvmType),
                                 ConstantInt::get(llvmType, node->getConstantIntegerBits(),
                                                  /*IsSigned=*/false, /*ImplicitTrunc=*/true));
}

auto Codegen::visit(const BinaryOp* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  setDebugLoc(node->getSpan());
  if (auto constant = constantIntegerExpression(node)) {
    return constant;
  }
  auto left = node->getLeft()->accept(*this);
  if (node->getOperator() == TokenType::NULL_COALESCE) {
    lesma::Type* optionalType = left != nullptr ? left->getType() : nullptr;
    lesma::Type* payloadType = getOptionalPayloadType(optionalType);
    if (optionalType == nullptr || payloadType == nullptr || left->getLlvmValue() == nullptr) {
      throw CodegenError(node->getSpan(), "Nil-coalescing requires an optional left operand");
    }
    llvm::Value* isNull =
        emitOptionalIsNullTag(node->getSpan(), optionalType, left->getLlvmValue(), "coalesce.left",
                              "coalesce.tag", "Nil-coalescing could not resolve null union arm");
    getOrCreateLlvmType(payloadType);
    llvm::Function* parentFunction = builder->GetInsertBlock()->getParent();
    auto* useDefaultBlock = createBlock("coalesce.default", parentFunction);
    auto* useLeftBlock = createBlock("coalesce.left", parentFunction);
    auto* mergeBlock = createBlock("coalesce.merge", parentFunction);
    builder->CreateCondBr(isNull, useDefaultBlock, useLeftBlock);

    builder->SetInsertPoint(useLeftBlock);
    auto leftPayload =
        materializeNarrowedUnionValue(left.get(), payloadType, "coalesce.left.payload.tmp");
    llvm::Value* leftValue = leftPayload->getLlvmValue();
    llvm::BasicBlock* leftIncoming = builder->GetInsertBlock();
    builder->CreateBr(mergeBlock);

    builder->SetInsertPoint(useDefaultBlock);
    auto right = node->getRight()->accept(*this);
    if (!right->getType()->isEqual(payloadType)) {
      right = cast(result, node->getSpan(), right.get(), payloadType);
    }
    bool const isPairPayload = payloadType->is(BaseType::TY_FUNCTION);
    if (isPairPayload && right->getStoresFuncValuePair() && right->getLlvmValue() != nullptr &&
        right->getLlvmValue()->getType()->isPointerTy()) {
      right->setLlvmValue(builder->CreateLoad(getFuncValuePairLlvmType(), right->getLlvmValue(),
                                              "coalesce.right.fn"));
      right->setCategory(ValueCategory::DIRECT_VALUE);
    }
    llvm::Type* phiType = leftValue->getType();
    llvm::Value* rightValue =
        coerceToStorageType(right->getLlvmValue(), phiType, /*isSigned=*/true, "coalesce");
    if (rightValue == nullptr) {
      throw CodegenError(node->getSpan(), "Nil-coalescing operands lower to incompatible values");
    }
    llvm::BasicBlock* rightIncoming = builder->GetInsertBlock();
    builder->CreateBr(mergeBlock);

    // Both arms must hand over the same ownership. The left payload comes out of the optional:
    // it is owned when the optional was (a call's +1 result). Retain whichever arm is borrowed so
    // the result is always +1 (it was +1 only when both were, so mixed cases leaked one).
    bool const leftOwned = leftPayload->getArcOwnedValue() || left->getArcOwnedValue();
    bool const rightOwned = right->getArcOwnedValue();
    bool const resultOwned =
        TypeUtils::containsArcManagedValue(payloadType) && (leftOwned || rightOwned);
    // The retain branches on null, so it ends in a new block: re-terminate the arm from there.
    auto retainArmValue = [&](llvm::BasicBlock*& incoming, llvm::Value* value) -> void {
      incoming->getTerminator()->eraseFromParent();
      builder->SetInsertPoint(incoming);
      emitRetainLoadedValue(payloadType, value, isPairPayload);
      incoming = builder->GetInsertBlock();
      builder->CreateBr(mergeBlock);
    };
    if (resultOwned && !leftOwned) {
      retainArmValue(leftIncoming, leftValue);
    }
    if (resultOwned && !rightOwned) {
      retainArmValue(rightIncoming, rightValue);
    }
    builder->SetInsertPoint(mergeBlock);
    auto* phi = builder->CreatePHI(phiType, 2U, "coalesce.result");
    phi->addIncoming(leftValue, leftIncoming);
    phi->addIncoming(rightValue, rightIncoming);
    result = std::make_unique<Value>("", payloadType, phi);
    result->setArcOwnedValue(resultOwned);
    if (isPairPayload) {
      result->setStoresFuncValuePair(true);
      result->setCategory(ValueCategory::DIRECT_VALUE);
      result->setClosureCalleeUsesEnvParameter(leftPayload->getClosureCalleeUsesEnvParameter() ||
                                               right->getClosureCalleeUsesEnvParameter());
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

auto Codegen::binaryOperandType(TokenType op, lesma::Type* left, lesma::Type* right)
    -> lesma::Type* {
  // A shift keeps its left operand's type; two values of one enum compare as that enum.
  if (op == TokenType::SHIFT_LEFT || op == TokenType::SHIFT_RIGHT) {
    return left;
  }
  lesma::Type* type = CodegenTypeUtils::getExtendedType(left, right);
  if (type == nullptr && left->is(BaseType::TY_ENUM) && right->is(BaseType::TY_ENUM) &&
      left->isEqual(right)) {
    return left;
  }
  return type;
}

auto Codegen::emitBinaryOpOnValues(const BinaryOp* node, std::unique_ptr<lesma::Value> left,
                                   std::unique_ptr<lesma::Value> right)
    -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  lesma::Type* finalType =
      binaryOperandType(node->getOperator(), left->getType(), right->getType());
  auto emitUnionScalarEquality = [this, node,
                                  &result](lesma::Value* unionValue, lesma::Value* scalarValue,
                                           bool isEqual) -> std::unique_ptr<lesma::Value> {
    // `u == 3` / `u == null` on a union holding a plain scalar arm of that type.
    lesma::Type* unionTy = unionValue->getType();
    auto memberIndex = unionVariantIndexOf(unionTy, scalarValue->getType());
    if (!memberIndex.has_value()) {
      return nullptr;
    }
    Type* memberTy = unionTy->getUnionMembers()[*memberIndex];
    bool const plainMember =
        memberTy->isFloatingPoint() || memberTy->isOneOf({BaseType::TY_NULL, BaseType::TY_INT,
                                                          BaseType::TY_BOOL, BaseType::TY_PTR});
    llvm::Function* parent = builder->GetInsertBlock()->getParent();
    llvm::Value* unionPtr =
        spillToSlot(unionValue->getLlvmValue(), getOrCreateLlvmType(unionTy), "union.cmp.slot");
    llvm::Value* tagVal = emitTagLoad(unionTy, unionPtr, "union.cmp.tag");
    llvm::Value* isActive = builder->CreateICmpEQ(
        tagVal, llvm::ConstantInt::get(tagVal->getType(), *memberIndex), "union.cmp.arm");
    if (memberTy->is(BaseType::TY_NULL)) {
      llvm::Value* isNull = isEqual ? isActive : builder->CreateNot(isActive, "union.cmp.ne");
      releaseOwnedTemporary(unionValue); // `f() == null`: the call's result is not kept
      return makeBoolCompareResult(isNull);
    }
    llvm::BasicBlock* const activeBlock = createBlock("union.cmp.active", parent);
    llvm::BasicBlock* const inactiveBlock = createBlock("union.cmp.inactive", parent);
    llvm::BasicBlock* const mergeBlock = createBlock("union.cmp.merge", parent);
    builder->CreateCondBr(isActive, activeBlock, inactiveBlock);

    builder->SetInsertPoint(activeBlock);
    llvm::Value* payload = emitUnionPayloadLoadFromSlot(unionPtr, unionTy, memberTy);
    if (!plainMember) {
      // `u == "x"`: the member's own `==` (a class's operator, an enum's variants, a tuple's
      // elements) on the payload, which both sides only borrow until the arms meet.
      auto lhs = std::make_unique<Value>("", memberTy, payload);
      auto rhs = std::make_unique<Value>(*scalarValue);
      rhs->setArcOwnedValue(false);
      auto cmp = emitBinaryOpOnValues(node, std::move(lhs), std::move(rhs));
      if (cmp == nullptr || cmp->getLlvmValue() == nullptr ||
          !cmp->getLlvmValue()->getType()->isIntegerTy(1)) {
        throw CodegenError(node->getSpan(), "Cannot compare {} with {}", memberTy->toString(),
                           scalarValue->getType()->toString());
      }
      llvm::BasicBlock* activeIncoming = builder->GetInsertBlock();
      builder->CreateBr(mergeBlock);
      builder->SetInsertPoint(inactiveBlock);
      builder->CreateBr(mergeBlock);
      builder->SetInsertPoint(mergeBlock);
      llvm::PHINode* phi = builder->CreatePHI(builder->getInt1Ty(), 2U, "union.cmp.member");
      phi->addIncoming(cmp->getLlvmValue(), activeIncoming);
      phi->addIncoming(builder->getInt1(!isEqual), inactiveBlock);
      releaseOwnedTemporary(scalarValue);
      releaseOwnedTemporary(unionValue);
      return makeBoolCompareResult(phi);
    }
    auto scalarCasted = cast(result, node->getSpan(), scalarValue, memberTy);
    llvm::Value* payloadEq = memberTy->isFloatingPoint()
                                 ? builder->CreateFCmpOEQ(payload, scalarCasted->getLlvmValue())
                                 : builder->CreateICmpEQ(payload, scalarCasted->getLlvmValue());
    llvm::BasicBlock* activeIncoming = builder->GetInsertBlock();
    builder->CreateBr(mergeBlock);

    builder->SetInsertPoint(inactiveBlock);
    builder->CreateBr(mergeBlock);

    builder->SetInsertPoint(mergeBlock);
    llvm::PHINode* eqPhi = builder->CreatePHI(builder->getInt1Ty(), 2U, "union.cmp.eq");
    eqPhi->addIncoming(payloadEq, activeIncoming);
    eqPhi->addIncoming(builder->getFalse(), inactiveBlock);
    return makeBoolCompareResult(isEqual ? eqPhi : builder->CreateNot(eqPhi, "union.cmp.ne"));
  };
  // `x == null` for a non-union `x`: a pointer is tested, anything else is never null.
  auto compareWithNull = [this](lesma::Value* nonNullSide, bool isEqual, const char* isNullName,
                                const char* notName) -> std::unique_ptr<lesma::Value> {
    llvm::Value* value = nonNullSide != nullptr ? nonNullSide->getLlvmValue() : nullptr;
    if (value == nullptr || !value->getType()->isPointerTy()) {
      return makeBoolCompareResult(builder->getInt1(!isEqual));
    }
    llvm::Value* isNullPtr = builder->CreateIsNull(value, isNullName);
    return makeBoolCompareResult(isEqual ? isNullPtr : builder->CreateNot(isNullPtr, notName));
  };
  auto emitNullEquality = [&](lesma::Value* lhs, lesma::Value* rhs,
                              bool isEqual) -> std::unique_ptr<lesma::Value> {
    bool const lhsNull = lhs->getType()->is(BaseType::TY_NULL);
    bool const rhsNull = rhs->getType()->is(BaseType::TY_NULL);
    if (lhsNull && rhsNull) {
      return makeBoolCompareResult(builder->getInt1(isEqual));
    }
    lesma::Value* other = lhsNull ? rhs : lhs;
    // A union compared with null tests its tag (emitUnionScalarEquality).
    if ((!lhsNull && !rhsNull) || other->getType()->is(BaseType::TY_UNION)) {
      return nullptr;
    }
    return compareWithNull(other, isEqual, isEqual ? "cmp.null.eq" : "cmp.null.ne.base",
                           "cmp.null.ne");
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
      if (lty->is(BaseType::TY_VOID) && rty->is(BaseType::TY_VOID)) {
        // There is one `void` value (`list<void>.contains`).
        return makeBoolCompareResult(builder->getInt1(isEqual));
      }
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
      if (auto tupleCmp = emitTupleEquality(node, left.get(), right.get())) {
        return tupleCmp;
      }
      // A raw pointer against an address. Not an object: its class's `==` taking an int, if any,
      // is found below (`big == 1` compared the object's address with 1).
      if (lty->is(BaseType::TY_PTR) && rty->is(BaseType::TY_INT) &&
          (lty->getElementType() == nullptr || !lty->getElementType()->is(BaseType::TY_CLASS))) {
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
    // In generic code too (`list<T>.contains` for a class `T` without `==`), but only for a class
    // that declares no `==`: one whose operator was not found here must not silently compare
    // identity.
    if (comparesByReference(finalType, left.get(), right.get()) &&
        (currentGenericTypes.empty() ||
         !classDeclaresOperator(pointeeOrSelf(left->getType()), "__operator_equal"))) {
      llvm::Value* same =
          builder->CreateICmp(identity, left->getLlvmValue(), right->getLlvmValue());
      // Only the addresses are compared: release temporaries (`C() == c` leaked the object).
      releaseOwnedTemporary(left.get());
      releaseOwnedTemporary(right.get());
      return makeBoolCompareResult(same);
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
      // The same variant holding equal payloads (comparing tags alone made
      // `Shape.Circle(1.0) == Shape.Circle(2.0)` true).
      llvm::Value* equal = emitEnumEquality(result, node->getSpan(), finalType,
                                            left->getLlvmValue(), right->getLlvmValue());
      // Only read: release temporaries (`Token.Word("a") == t` leaked the constructed value).
      releaseOwnedTemporary(left.get());
      releaseOwnedTemporary(right.get());
      return makeBoolCompareResult(isEqual ? equal : builder->CreateNot(equal, "enum.ne"));
    }
    if (finalType->isFloatingPoint() ||
        finalType->isOneOf({BaseType::TY_PTR, BaseType::TY_INT, BaseType::TY_BOOL})) {
      llvm::Value* compared = builder->CreateCmp(comparisonPredicate(op, finalType),
                                                 left->getLlvmValue(), right->getLlvmValue());
      // A list compared by identity with a call's result (`shared != same()`) leaked it.
      releaseOwnedTemporary(left.get());
      releaseOwnedTemporary(right.get());
      return makeBoolCompareResult(compared);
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
    return compareWithNull(leftIsNullLiteral ? right.get() : left.get(), isEqual,
                           isEqual ? "cmp.ast.null.eq" : "cmp.ast.null.ne", "cmp.ast.null.not");
  }

  if (auto operatorName = OperatorUtils::getBinaryOperatorName(op); operatorName.has_value()) {
    return callMethodByName(result, node->getSpan(), left.get(), std::string{*operatorName},
                            {right.get()});
  }

  throw CodegenError(node->getSpan(), "Operator {} is not supported for types {} and {}",
                     NAMEOF_ENUM(op), left->getType()->toString(), right->getType()->toString());
}

auto Codegen::emitTupleEquality(const BinaryOp* node, lesma::Value* left, lesma::Value* right)
    -> std::unique_ptr<lesma::Value> {
  if (left == nullptr || right == nullptr || left->getType() == nullptr ||
      right->getType() == nullptr || !left->getType()->is(BaseType::TY_TUPLE) ||
      !right->getType()->is(BaseType::TY_TUPLE) || left->getLlvmValue() == nullptr ||
      right->getLlvmValue() == nullptr) {
    return nullptr;
  }
  if (left->getType()->getFields().size() != right->getType()->getFields().size()) {
    throw CodegenError(node->getSpan(), "Cannot compare tuples of types {} and {}",
                       left->getType()->toString(), right->getType()->toString());
  }
  // Element by element, as `==` compares each, stopping at the first that decides.
  bool const isEqual = node->getOperator() == TokenType::EQUAL_EQUAL;
  auto aggregateOf = [this](lesma::Value* tuple) -> llvm::Value* {
    llvm::Value* value = tuple->getLlvmValue();
    return value->getType()->isPointerTy()
               ? builder->CreateLoad(getOrCreateLlvmType(tuple->getType()), value, "tuple.cmp")
               : value;
  };
  llvm::Value* leftTuple = aggregateOf(left);
  llvm::Value* rightTuple = aggregateOf(right);
  std::vector<Field*> const leftFields = left->getType()->getFields();
  std::vector<Field*> const rightFields = right->getType()->getFields();
  llvm::Function* parent = builder->GetInsertBlock()->getParent();
  llvm::BasicBlock* doneBlock = createBlock("tuple.cmp.done", parent);
  std::vector<std::pair<llvm::Value*, llvm::BasicBlock*>> incomings;
  for (unsigned i = 0; i < leftFields.size(); ++i) {
    auto element = [&](lesma::Type* type, llvm::Value* tuple) {
      type = substituteCurrentGenerics(type);
      getOrCreateLlvmType(type);
      return std::make_unique<Value>("", classAsPointerType(type),
                                     builder->CreateExtractValue(tuple, {i}, "tuple.cmp.elem"));
    };
    auto compared = emitBinaryOpOnValues(node, element(leftFields[i]->type, leftTuple),
                                         element(rightFields[i]->type, rightTuple));
    llvm::Value* outcome = compared != nullptr ? compared->getLlvmValue() : nullptr;
    if (outcome == nullptr || !outcome->getType()->isIntegerTy(1)) {
      throw CodegenError(node->getSpan(), "Cannot compare tuple elements of types {} and {}",
                         leftFields[i]->type->toString(), rightFields[i]->type->toString());
    }
    if (i + 1 == leftFields.size()) {
      incomings.emplace_back(outcome, builder->GetInsertBlock());
      builder->CreateBr(doneBlock);
      break;
    }
    // `==` goes on while elements are equal; `!=` while they are not different.
    llvm::BasicBlock* nextBlock = createBlock("tuple.cmp.next", parent);
    incomings.emplace_back(builder->getInt1(!isEqual), builder->GetInsertBlock());
    builder->CreateCondBr(outcome, isEqual ? nextBlock : doneBlock,
                          isEqual ? doneBlock : nextBlock);
    builder->SetInsertPoint(nextBlock);
  }
  builder->SetInsertPoint(doneBlock);
  llvm::PHINode* phi = builder->CreatePHI(builder->getInt1Ty(),
                                          static_cast<unsigned>(incomings.size()), "tuple.cmp");
  for (const auto& [value, block] : incomings) {
    phi->addIncoming(value, block);
  }
  releaseOwnedTemporary(left);
  releaseOwnedTemporary(right);
  return makeBoolCompareResult(phi);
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
    if (!isAssignment && listValue->getArcOwnedValue()) {
      // `pairs()[0][1]`: the tuple is a temporary. Keep the element, then release the tuple
      // (it leaked before), as for a field of a temporary object.
      if (TypeUtils::containsArcManagedValue(result->getType())) {
        emitRetainLoadedValue(result->getType(), ev, false);
        result->setArcOwnedValue(true);
      }
      releaseOwnedTemporary(listValue.get());
    }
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
      // A raw pointer into the container's storage: the container lives until the statement ends.
      deferOwnedTemporary(container);
      return;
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
  llvm::scope_exit const releaseHeld(
      [this, mark = heldArguments.size()] { releaseArgumentsHeldSince(mark); });
  // As for a plain call (visit(const FuncCall*)): `obj.f(1, 2)` was gathered into `obj.f([1, 2])`.
  std::optional<SymbolTable::VariadicCall> resolving;
  if (const auto* call = llvm::dyn_cast_if_present<FuncCall>(node->getRight())) {
    resolving.emplace(call->getName(), call->passesVariadicList());
  }
  if (const auto* call = llvm::dyn_cast_if_present<FuncCall>(node->getRight());
      call != nullptr && call->isFromAsyncSyntax() && call->isAwaitedOperation()) {
    // `await ch.recv()` at the top level: the operation, which waits by itself.
    return node->getLeft()->accept(*this);
  }
  if (llvm::isa_and_present<SuperExpr>(node->getLeft())) {
    lowerDotOpSuperMethodCall(result, node);
    return result;
  }

  // Only the outermost member of an assignment target is an address: in `a.core.n = 5` the
  // receiver `a.core` is read (the store went into `a`'s `core` slot, as if it were the object).
  bool const assigningMember = isAssignment;
  isAssignment = false;
  auto leftValue = node->getLeft()->accept(*this);
  isAssignment = assigningMember;
  const auto* left = llvm::dyn_cast_if_present<Literal>(node->getLeft());
  // A name that is both an import and a class or enum of this scope (`from m import Kind`) is
  // the type: its members are handled below as for any other type name.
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
      const Literal* field = dotMember(node, true).first;
      if (field == nullptr) {
        throw CodegenError(node->getSpan(), "Expected field name or method call after dot");
      }
      result = emitUnionClassFieldAccess(result, node->getSpan(), leftValue.get(),
                                         field->getValue(), node->getRight()->getSpan());
      if (!isAssignment && leftValue->getArcOwnedValue() && !result->getStoresFuncValuePair()) {
        // `pick().name`: keep the field's value, then release the temporary object.
        if (TypeUtils::containsArcManagedValue(result->getType())) {
          emitRetainLoadedValue(result->getType(), result->getLlvmValue(), false);
          result->setArcOwnedValue(true);
        }
        releaseOwnedTemporary(leftValue.get());
      }
      applyFlowNarrowing(result, node->getLspFlowSensitiveType(), "dot.union.narrow.tmp");
      return result;
    }
    if (method->getName() == "str" && method->getArguments().empty() &&
        !llvm::all_of(leftType->getUnionMembers(), [](lesma::Type* member) -> bool {
          return pointeeOrSelf(member)->is(BaseType::TY_CLASS);
        })) {
      // `value.str()` in generic code whose `T: Display` is a union (`int | str`): the text of
      // the member it holds.
      return callMethodByName(result, node->getSpan(), leftValue.get(), "str", {});
    }
    auto args = evaluateCallArgs(result, method);
    setDebugLoc(node->getSpan());
    result = emitUnionClassMethodDispatch(result, node->getSpan(), leftValue.get(),
                                          method->getName(), args.values, args.explicitTypes);
    applyFlowNarrowing(result, node->getLspFlowSensitiveType(), "dot.union.narrow.tmp");
    return result;
  }

  if (leftType != nullptr && leftType->is(BaseType::TY_TUPLE)) {
    // `value.str()` in generic code whose `T: Display` is a tuple.
    auto* call = llvm::dyn_cast_if_present<FuncCall>(node->getRight());
    if (call == nullptr || call->getName() != "str" || !call->getArguments().empty()) {
      throw CodegenError(node->getSpan(), "Tuples have no members; index them with `t[0]`");
    }
    return callMethodByName(result, node->getSpan(), leftValue.get(), "str", {});
  }

  if (leftType != nullptr) {
    lesma::Type* receiverType = leftType;
    if (pointeeOrSelf(leftType)->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
      auto* call = llvm::dyn_cast_if_present<FuncCall>(node->getRight());
      if (call == nullptr) {
        throw CodegenError(node->getSpan(), "Expected method call after dot on trait value");
      }
      auto args = evaluateCallArgs(result, call);
      setDebugLoc(node->getSpan());
      result = callMethodByName(result, node->getSpan(), leftValue.get(), call->getName(),
                                args.values, args.explicitTypes, call->getResolvedSymbol());
      // The implementation borrows its arguments, as every method does.
      for (lesma::Value* arg : args.values) {
        releaseOwnedTemporary(arg);
      }
      return result;
    }
    bool const isTypeSymbol = leftValue->getCategory() == ValueCategory::TYPE_SYMBOL;
    if (receiverType->is(BaseType::TY_GENERIC) && isTypeSymbol) {
      auto it = currentGenericTypes.find(receiverType->getGenericName());
      if (it != currentGenericTypes.end()) {
        receiverType = it->second;
        receiverType = pointeeOrSelf(receiverType);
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
        EnumVariant* variant = typeSym->getEnumVariants().size() > static_cast<size_t>(val)
                                   ? typeSym->getEnumVariants()[static_cast<size_t>(val)]
                                   : nullptr;
        if (variant != nullptr && variant->payloadTypes.empty()) {
          return std::make_unique<Value>(
              "", structVal->getType(),
              enumVariantConstant(structVal->getType(), static_cast<unsigned>(val)));
        }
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
          // A variable the module re-exports (`export counter`) lives in the module declaring it.
          std::string storageModule = modulePath;
          std::string storageName = name;
          for (size_t i = 0; i < importedModules->size(); ++i) {
            if (normalizeResolvedFilesystemPath(importedModules->at(i)) == modulePath) {
              Value* vs = importedScopes->at(i)->lookup(name);
              if (vs != nullptr && vs->getDeclarationKind() == ValueDeclarationKind::VARIABLE &&
                  vs->isExported()) {
                memTy = vs->getType();
                if (!vs->getDeclarationFilePath().empty()) {
                  storageModule = normalizeResolvedFilesystemPath(vs->getDeclarationFilePath());
                }
                storageName = vs->getDeclaredName();
                break;
              }
            }
          }
          if (memTy != nullptr) {
            getOrCreateLlvmType(memTy);
            if (!isAssignment) {
              if (llvm::Constant* platformValue =
                      targetPlatformValue(storageModule, storageName, memTy)) {
                return std::make_unique<Value>("", memTy, platformValue);
              }
            }
            bool const isClassReference = memTy->is(BaseType::TY_CLASS) || isLesmaPtrToClass(memTy);
            llvm::Type* storageTy = isClassReference ? builder->getPtrTy() : memTy->getLlvmType();
            std::string const mangled = MangleUtils::getGlobalVariableSymbolName(
                storageModule, storageName, packageGraph());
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
  if (auto constant = constantIntegerExpression(node)) {
    return constant;
  }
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
  // A specialization's methods first: its destroy function calls its `deinit`, which must be
  // known when that function is made. `var d: dict<int, C> = {}` allocated the dict before
  // anything had emitted `dict<int, C>`, so its deinit never ran and the values `remove` had
  // taken out were released again with the buffer.
  if (!specializedClassSymbolsByType.contains(classType) &&
      specializedClassTypeEnvs.contains(classType)) {
    std::unique_ptr<lesma::Value> scratch;
    lookupClassStructSymbol(scratch, classType);
  }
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
  uint64_t const elementSize = getListElementAllocSize(storedType);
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
  listType = substituteCurrentGenerics(listType);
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
  dictType = substituteCurrentGenerics(dictType);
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
  tupleType = substituteCurrentGenerics(tupleType);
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
    // The element as the tuple holds it (a union member wrapped, an object boxed as a trait, a
    // number widened): the typechecker gives the literal the tuple type it is assigned to.
    if (lesma::Type* fieldTy = fields[i]->type;
        fieldTy != nullptr && result->getType() != nullptr &&
        !classAsPointerType(result->getType())->isEqual(classAsPointerType(fieldTy))) {
      std::unique_ptr<lesma::Value> castResult;
      auto converted = cast(castResult, elements[i]->getSpan(), result.get(), fieldTy);
      if (converted->getLlvmValue() != result->getLlvmValue()) {
        result = std::move(converted);
      }
    }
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
  Type* floatType = node->getFloatLiteralType();
  if (node->getType() == TokenType::DOUBLE ||
      (node->getType() == TokenType::INTEGER && floatType != nullptr)) {
    // A float literal, or a number literal used as a `float` / `float32` (`area(2)`): a constant
    // of that type, rounded once from the literal to the nearest value (subnormals and overflow to
    // infinity included: std::stod threw on both, which ended the compiler).
    bool const single = floatType != nullptr && floatType->is(BaseType::TY_FLOAT32);
    auto* type = single ? types.primitive(BaseType::TY_FLOAT32, builder->getFloatTy())
                        : types.primitive(BaseType::TY_FLOAT, builder->getDoubleTy());
    APFloat value(single ? APFloat::IEEEsingle() : APFloat::IEEEdouble());
    if (node->getType() == TokenType::DOUBLE) {
      if (!value.convertFromString(node->getValue(), APFloat::rmNearestTiesToEven)) {
        throw CodegenError(node->getSpan(), "Invalid float literal {}", node->getValue());
      }
    } else if (auto bits = parseLesmaIntegerLiteralBits(node->getValue())) {
      value.convertFromAPInt(llvm::APInt(64U, *bits),
                             !integerLiteralNeedsUnsigned64(node->getValue()),
                             APFloat::rmNearestTiesToEven);
    } else {
      throw CodegenError(node->getSpan(), "Invalid integer literal {}", node->getValue());
    }
    result = std::make_unique<Value>("", type, ConstantFP::get(theModule->getContext(), value));
  } else if (node->getType() == TokenType::INTEGER) {
    // Above INT64_MAX a literal is a `uint64` (see the typechecker); the bits are the same.
    bool const isSigned = !integerLiteralNeedsUnsigned64(node->getValue());
    auto* type = types.integer(64, isSigned, builder->getInt64Ty());
    // A sized integer where one is expected (`return 0` for a `uint8`): the typechecker checked
    // that the value fits.
    if (Type* sized = node->getIntegerLiteralType();
        sized != nullptr && sized->getIntWidth() > 0U) {
      type = types.integer(sized->getIntWidth(), sized->isSigned(),
                           builder->getIntNTy(sized->getIntWidth()));
    }
    if (auto bits = parseLesmaIntegerLiteralBits(node->getValue())) {
      result = std::make_unique<Value>("", type,
                                       ConstantInt::get(builder->getIntNTy(type->getIntWidth()),
                                                        *bits, /*IsSigned=*/false,
                                                        /*ImplicitTrunc=*/true));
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
      result = emitBoxedStrLiteralText(node->getSpan(), node->getValue(), strClass);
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
      Type* enumTy = pointeeOrSelf(rs->getType());
      int const vidx = enumTy != nullptr && enumTy->is(BaseType::TY_ENUM)
                           ? TypeUtils::findIndexInEnumVariants(enumTy, rs->getName())
                           : -1;
      EnumVariant* variant =
          vidx >= 0 ? enumTy->getEnumVariants()[static_cast<size_t>(vidx)] : nullptr;
      if (variant != nullptr && variant->payloadTypes.empty()) {
        return emitEnumConstructValue(result, node->getSpan(), enumTy, static_cast<unsigned>(vidx),
                                      {});
      }
    }
    // Prefer scope lookup here: resolvedSymbol may be ENUM_MEMBER (e.g. from dot on a payload
    // variant); we only handle zero-payload ENUM_MEMBER above. Lookup finds the variant ctor.
    auto* val = scope->lookup(node->getValue());
    if (val == nullptr) {
      throw CodegenError(node->getSpan(), "Unknown variable name {}", node->getValue());
    }
    // `let Box = Box.make()`: the local is in scope (without storage yet) while its own
    // initializer runs, where the typechecker resolved the name to the type.
    if (Value* rs = node->getResolvedSymbol();
        rs != nullptr && rs->getCategory() == ValueCategory::TYPE_SYMBOL &&
        val->getCategory() != ValueCategory::TYPE_SYMBOL && val->getLlvmValue() == nullptr) {
      val = rs;
    }
    if (val->getType() != nullptr && val->getType()->is(BaseType::TY_FUNCTION) &&
        val->getCategory() == ValueCategory::CALLABLE_SYMBOL &&
        val->getDeclarationKind() == ValueDeclarationKind::FUNCTION &&
        val->getLlvmValue() != nullptr && !val->getStoresFuncValuePair()) {
      // A named function as a value: a closure pair without an environment.
      llvm::AllocaInst* pairSlot =
          createAllocaInEntry(builder->GetInsertBlock()->getParent(), getFuncValuePairLlvmType(),
                              val->getName() + ".fnval");
      emitStoreFuncValuePair(pairSlot, val->getLlvmValue(),
                             llvm::ConstantPointerNull::get(builder->getPtrTy()), false);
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
  // std::array's iterator is a pointer only in some standard libraries.
  // NOLINTNEXTLINE(readability-qualified-auto)
  const auto found =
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
  auto const operatorName = OperatorUtils::getBinaryOperatorName(binOp);
  if (binOp == TokenType::NULL_TOKEN || !operatorName.has_value()) {
    throw CodegenError(span, "Invalid compound operator: {}", NAMEOF_ENUM(compoundOp));
  }
  bool const isShift = binOp == TokenType::SHIFT_LEFT || binOp == TokenType::SHIFT_RIGHT;
  bool const isBitwise = isShift || binOp == TokenType::AMPERSAND || binOp == TokenType::PIPE ||
                         binOp == TokenType::XOR;

  lesma::Type* finalType = binaryOperandType(binOp, currentElem->getType(), rhs->getType());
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
  // Every compound operator has an overloadable operator method (`v[i] += x` on a class).
  return callMethodByName(result, span, left.get(), std::string{*operatorName}, {right.get()});
}

auto Codegen::emitCompoundAssign(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                                 TokenType op, lesma::Value* lhs, lesma::Value* value) -> void {
  lesma::Type* targetType = lhs->getType();
  targetType = pointeeOrSelf(targetType);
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
