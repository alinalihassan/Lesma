// Codegen: unions, optionals, `any`, `is`/`as` and value conversions (cast).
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

auto Codegen::cgUnionTryGetIsOpVarSymbol(const IsOp* is, SymbolTable* scope) -> lesma::Value* {
  if (is == nullptr) {
    return nullptr;
  }
  const auto* lit = llvm::dyn_cast_if_present<Literal>(is->getLeft());
  if (lit == nullptr || lit->getType() != TokenType::IDENTIFIER) {
    return nullptr;
  }
  if (lesma::Value* rs = lit->getResolvedSymbol()) {
    return rs;
  }
  return scope->lookup(lit->getValue());
}

auto Codegen::cgUnionComplementMemberIndex(lesma::Type* unionTy, lesma::Type* excluded)
    -> std::optional<unsigned> {
  if (unionTy == nullptr || !unionTy->is(BaseType::TY_UNION) || excluded == nullptr) {
    return std::nullopt;
  }
  const auto& mem = unionTy->getUnionMembers();
  if (mem.size() != 2U) {
    return std::nullopt;
  }
  for (unsigned i = 0; i < mem.size(); ++i) {
    if (!mem[i]->isEqual(excluded)) {
      return i;
    }
  }
  return std::nullopt;
}

auto Codegen::lookupUnionNarrowVariant(lesma::Value* sym) const -> std::optional<unsigned> {
  if (sym == nullptr) {
    return std::nullopt;
  }
  const UnionNarrowingStableKey key = unionNarrowingStableKeyForSymbol(sym);
  if (!key.declarationSpan.isValid() && key.fallbackAnchor == nullptr) {
    return std::nullopt;
  }
  for (auto it = unionNarrowVariantStack.rbegin(); it != unionNarrowVariantStack.rend(); ++it) {
    auto j = it->find(key);
    if (j != it->end()) {
      return j->second;
    }
  }
  return std::nullopt;
}

auto Codegen::unionVariantIndexOf(lesma::Type* unionTy, lesma::Type* memberTy) const
    -> std::optional<unsigned> {
  if (unionTy == nullptr || memberTy == nullptr || !unionTy->is(BaseType::TY_UNION)) {
    return std::nullopt;
  }
  const auto& mem = unionTy->getUnionMembers();
  for (unsigned i = 0; i < mem.size(); ++i) {
    if (mem[i]->isEqual(memberTy)) {
      return i;
    }
  }
  return std::nullopt;
}

auto Codegen::fillCodegenUnionNarrowVariantMap(
    const If* node, unsigned blockIndex,
    std::unordered_map<UnionNarrowingStableKey, unsigned, UnionNarrowingStableKeyHash,
                       UnionNarrowingStableKeyEq>& out) -> void {
  if (blockIndex >= node->getBlocks().size()) {
    return;
  }
  Expression* cond = node->getConds()[blockIndex];
  if (llvm::dyn_cast_if_present<Else>(cond) != nullptr) {
    if (blockIndex == 0U) {
      return;
    }
    const std::vector<Expression*> conds = node->getConds();
    lesma::Value* sym = nullptr;
    std::set<unsigned> possible;
    for (unsigned j = 0; j < blockIndex; ++j) {
      const auto* isJ = llvm::dyn_cast_if_present<IsOp>(conds[j]);
      if (isJ == nullptr) {
        continue;
      }
      lesma::Value* symJ = cgUnionTryGetIsOpVarSymbol(isJ, scope);
      if (symJ == nullptr || symJ->getType() == nullptr ||
          !symJ->getType()->is(BaseType::TY_UNION)) {
        continue;
      }
      if (sym == nullptr) {
        sym = symJ;
        const auto& mem = sym->getType()->getUnionMembers();
        for (unsigned vi = 0; vi < mem.size(); ++vi) {
          possible.insert(vi);
        }
      } else if (symJ != sym) {
        continue;
      }
      lesma::Type* unionTy = sym->getType();
      lesma::Type* rhsTy = isJ->getResolvedRhsType();
      if (rhsTy == nullptr) {
        continue;
      }
      if (isJ->getOperator() == TokenType::IS) {
        if (auto idx = unionVariantIndexOf(unionTy, rhsTy)) {
          possible.erase(*idx);
        }
      } else if (isJ->getOperator() == TokenType::IS_NOT) {
        if (auto idx = unionVariantIndexOf(unionTy, rhsTy)) {
          if (possible.contains(*idx)) {
            possible = {*idx};
          } else {
            possible.clear();
          }
        }
      }
    }
    if (sym == nullptr || possible.size() != 1U) {
      return;
    }
    const UnionNarrowingStableKey key = unionNarrowingStableKeyForSymbol(sym);
    if (key.declarationSpan.isValid() || key.fallbackAnchor != nullptr) {
      out[key] = *possible.begin();
    }
    return;
  }
  const auto* is = llvm::dyn_cast_if_present<IsOp>(cond);
  if (is == nullptr) {
    return;
  }
  lesma::Value* sym = cgUnionTryGetIsOpVarSymbol(is, scope);
  if (sym == nullptr || sym->getType() == nullptr || !sym->getType()->is(BaseType::TY_UNION)) {
    return;
  }
  lesma::Type* rhsTy = is->getResolvedRhsType();
  if (rhsTy == nullptr) {
    return;
  }
  if (is->getOperator() == TokenType::IS) {
    if (auto idx = unionVariantIndexOf(sym->getType(), rhsTy)) {
      const UnionNarrowingStableKey key = unionNarrowingStableKeyForSymbol(sym);
      if (key.declarationSpan.isValid() || key.fallbackAnchor != nullptr) {
        out[key] = *idx;
      }
    }
  } else if (is->getOperator() == TokenType::IS_NOT) {
    if (auto idx = cgUnionComplementMemberIndex(sym->getType(), rhsTy)) {
      const UnionNarrowingStableKey key = unionNarrowingStableKeyForSymbol(sym);
      if (key.declarationSpan.isValid() || key.fallbackAnchor != nullptr) {
        out[key] = *idx;
      }
    }
  }
}

auto Codegen::emitUnionPayloadLoadFromSlot(llvm::Value* unionAllocaPtr, lesma::Type* unionTy,
                                           lesma::Type* memberTy) -> llvm::Value* {
  getOrCreateLlvmType(unionTy);
  getOrCreateLlvmType(memberTy);
  auto* st = llvm::cast<llvm::StructType>(unionTy->getLlvmType());
  llvm::Value* payloadPtr = builder->CreateStructGEP(st, unionAllocaPtr, 1U, "union.payload.ptr");
  llvm::Type* memLt = getStoredAggregateFieldLlvmType(memberTy);
  llvm::Value* typedPtr =
      builder->CreateBitCast(payloadPtr, llvm::PointerType::get(theModule->getContext(), 0U));
  return builder->CreateLoad(memLt, typedPtr, "union.payload");
}

auto Codegen::emitEnumPayloadLoadFromSlot(llvm::Value* enumAllocaPtr, lesma::Type* enumTy,
                                          unsigned variantIndex) -> llvm::Value* {
  if (enumTy == nullptr || !enumTy->is(BaseType::TY_ENUM)) {
    throw CodegenError({}, "Internal error: emitEnumPayloadLoadFromSlot expects an enum type");
  }
  auto variants = enumTy->getEnumVariants();
  if (variantIndex >= variants.size() || variants[variantIndex] == nullptr) {
    throw CodegenError(enumTy->getDeclarationSpan(), "Invalid enum variant index");
  }
  EnumVariant* variant = variants[variantIndex];
  if (variant->payloadTypes.empty()) {
    return llvm::UndefValue::get(builder->getInt8Ty());
  }
  Type* payloadType = getEnumVariantAggregatePayloadType(enumTy, variantIndex);
  getOrCreateLlvmType(enumTy);
  getOrCreateLlvmType(payloadType);
  auto* st = llvm::cast<llvm::StructType>(enumTy->getLlvmType());
  llvm::Value* payloadPtr = builder->CreateStructGEP(st, enumAllocaPtr, 1U, "enum.payload.ptr");
  llvm::Type* payloadLt = getStoredAggregateFieldLlvmType(payloadType);
  llvm::Value* typedPtr =
      builder->CreateBitCast(payloadPtr, llvm::PointerType::get(theModule->getContext(), 0U));
  return builder->CreateLoad(payloadLt, typedPtr, "enum.payload");
}

auto Codegen::emitEnumConstructValue(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                                     lesma::Type* enumTy, unsigned variantIndex,
                                     const std::vector<lesma::Value*>& payloadValues)
    -> std::unique_ptr<lesma::Value> {
  if (enumTy == nullptr || !enumTy->is(BaseType::TY_ENUM)) {
    throw CodegenError(span, "Enum construction expects an enum type");
  }
  auto variants = enumTy->getEnumVariants();
  if (variantIndex >= variants.size() || variants[variantIndex] == nullptr) {
    throw CodegenError(span, "Invalid enum variant index");
  }
  EnumVariant* variant = variants[variantIndex];
  if (payloadValues.size() != variant->payloadTypes.size()) {
    throw CodegenError(span, "Enum constructor payload arity mismatch");
  }
  getOrCreateLlvmType(enumTy);
  auto* st = llvm::cast<llvm::StructType>(enumTy->getLlvmType());
  llvm::Function* parent = builder->GetInsertBlock()->getParent();
  llvm::AllocaInst* slot = createAllocaInEntry(parent, st, "enum.wrap.slot");
  llvm::Value* tagPtr = builder->CreateStructGEP(st, slot, 0U, "enum.tag.ptr");
  llvm::Type* tagTy = getOrCreateEnumTagLlvmType(enumTy);
  builder->CreateStore(llvm::ConstantInt::get(tagTy, variantIndex), tagPtr);
  bool ownsPayload = false;
  if (!variant->payloadTypes.empty()) {
    llvm::Value* payPtr = builder->CreateStructGEP(st, slot, 1U, "enum.pay.ptr");
    Type* aggregatePayloadType = getEnumVariantAggregatePayloadType(enumTy, variantIndex);
    llvm::Value* payloadValue = nullptr;
    if (variant->payloadTypes.size() == 1U) {
      auto casted = cast(result, span, payloadValues.front(), aggregatePayloadType);
      payloadValue = casted->getLlvmValue();
      if (TypeUtils::containsArcManagedValue(aggregatePayloadType) && !casted->getArcOwnedValue()) {
        emitRetainLoadedValue(aggregatePayloadType, payloadValue, casted->getStoresFuncValuePair());
        ownsPayload = true;
      } else {
        ownsPayload = casted->getArcOwnedValue();
      }
    } else {
      getOrCreateLlvmType(aggregatePayloadType);
      payloadValue = llvm::UndefValue::get(aggregatePayloadType->getLlvmType());
      for (size_t i = 0; i < payloadValues.size(); ++i) {
        auto casted = cast(result, span, payloadValues[i], variant->payloadTypes[i]);
        if (TypeUtils::containsArcManagedValue(variant->payloadTypes[i]) &&
            !casted->getArcOwnedValue()) {
          emitRetainLoadedValue(variant->payloadTypes[i], casted->getLlvmValue(),
                                casted->getStoresFuncValuePair());
          ownsPayload = true;
        } else {
          ownsPayload = ownsPayload || casted->getArcOwnedValue();
        }
        payloadValue = builder->CreateInsertValue(payloadValue, casted->getLlvmValue(),
                                                  {static_cast<unsigned>(i)}, "enum.tuple.ins");
      }
    }
    llvm::Type* payloadStoredTy = getStoredAggregateFieldLlvmType(aggregatePayloadType);
    if (payloadStoredTy == getFuncValuePairLlvmType() &&
        payloadValue->getType() != payloadStoredTy) {
      payloadValue = emitClosurePairValue(payloadValue); // a function payload is its pair
    }
    if (payloadValue->getType() != payloadStoredTy) {
      if (theModule->getDataLayout().getTypeSizeInBits(payloadValue->getType()) ==
          theModule->getDataLayout().getTypeSizeInBits(payloadStoredTy)) {
        payloadValue = builder->CreateBitCast(payloadValue, payloadStoredTy, "enum.pay.cast");
      } else {
        throw CodegenError(span, "Internal error: enum payload store type mismatch");
      }
    }
    llvm::Value* typedPayPtr =
        builder->CreateBitCast(payPtr, llvm::PointerType::get(theModule->getContext(), 0U));
    builder->CreateStore(payloadValue, typedPayPtr);
  }
  llvm::Value* enumValue = builder->CreateLoad(st, slot, "enum.val");
  auto out = std::make_unique<lesma::Value>("", enumTy, enumValue);
  out->setArcOwnedValue(ownsPayload);
  return out;
}

auto Codegen::getOptionalPayloadType(lesma::Type* type) const -> lesma::Type* {
  auto payloadMembers = TypeUtils::computeOptionalPayloadMembers(type);
  if (!payloadMembers.has_value()) {
    return nullptr;
  }
  auto& canonical = payloadMembers->members;
  auto& displayName = payloadMembers->displayName;
  if (canonical.size() == 1U) {
    return canonical.front();
  }
  auto payload = std::make_unique<Type>(BaseType::TY_UNION);
  payload->setDisplayName(displayName);
  payload->setUnionMembers(std::move(canonical));
  return const_cast<Codegen*>(this)->cacheType(std::move(payload));
}

auto Codegen::emitOptionalIsNull(lesma::Value* optional) -> llvm::Value* {
  lesma::Type* optionalType = optional->getType();
  std::optional<unsigned> nullIndex;
  for (unsigned i = 0; i < optionalType->getUnionMembers().size(); ++i) {
    lesma::Type* member = optionalType->getUnionMembers()[i];
    if (member != nullptr && member->is(BaseType::TY_NULL)) {
      nullIndex = i;
      break;
    }
  }
  if (!nullIndex.has_value()) {
    return builder->getFalse();
  }
  auto* unionStructTy = llvm::cast<llvm::StructType>(getOrCreateLlvmType(optionalType));
  llvm::Value* storage = optional->getLlvmValue();
  if (!storage->getType()->isPointerTy()) {
    llvm::AllocaInst* slot =
        createAllocaInEntry(builder->GetInsertBlock()->getParent(), unionStructTy, "opt.cmp.slot");
    builder->CreateStore(storage, slot);
    storage = slot;
  }
  llvm::Type* tagTy = getOrCreateUnionTagLlvmType(optionalType);
  llvm::Value* tag = builder->CreateLoad(
      tagTy, builder->CreateStructGEP(unionStructTy, storage, 0U, "opt.cmp.tag.ptr"),
      "opt.cmp.tag");
  return builder->CreateICmpEQ(tag, llvm::ConstantInt::get(tagTy, *nullIndex), "opt.cmp.isnull");
}

auto Codegen::emitOptionalEquality(const BinaryOp* node, lesma::Value* left, lesma::Value* right)
    -> std::unique_ptr<lesma::Value> {
  if (left == nullptr || right == nullptr || left->getType() == nullptr ||
      right->getType() == nullptr || left->getType()->is(BaseType::TY_NULL) ||
      right->getType()->is(BaseType::TY_NULL) || left->getLlvmValue() == nullptr ||
      right->getLlvmValue() == nullptr) {
    return nullptr;
  }
  // Only `T?` with a single payload type; wider unions compare through their members.
  auto payloadOf = [this](lesma::Type* t) -> lesma::Type* {
    lesma::Type* payload = getOptionalPayloadType(t);
    return payload != nullptr && !payload->is(BaseType::TY_UNION) ? payload : nullptr;
  };
  lesma::Type* leftPayload = payloadOf(left->getType());
  lesma::Type* rightPayload = payloadOf(right->getType());
  if (leftPayload == nullptr && rightPayload == nullptr) {
    return nullptr;
  }
  // A side that is not `T?` must not be another union either.
  if ((leftPayload == nullptr && left->getType()->is(BaseType::TY_UNION)) ||
      (rightPayload == nullptr && right->getType()->is(BaseType::TY_UNION))) {
    return nullptr;
  }
  bool const isEqual = node->getOperator() == TokenType::EQUAL_EQUAL;
  llvm::Value* leftNull = leftPayload != nullptr ? emitOptionalIsNull(left) : builder->getFalse();
  llvm::Value* rightNull =
      rightPayload != nullptr ? emitOptionalIsNull(right) : builder->getFalse();
  llvm::Value* anyNull = builder->CreateOr(leftNull, rightNull, "opt.cmp.anynull");

  llvm::Function* parent = builder->GetInsertBlock()->getParent();
  auto* payloadBlock = llvm::BasicBlock::Create(theModule->getContext(), "opt.cmp.payload", parent);
  auto* nullBlock = llvm::BasicBlock::Create(theModule->getContext(), "opt.cmp.null", parent);
  auto* mergeBlock = llvm::BasicBlock::Create(theModule->getContext(), "opt.cmp.merge", parent);
  builder->CreateCondBr(anyNull, nullBlock, payloadBlock);

  // Both present: the payloads' own comparison (operator overloads included).
  builder->SetInsertPoint(payloadBlock);
  auto leftValue = leftPayload != nullptr
                       ? materializeNarrowedUnionValue(left, leftPayload, "opt.cmp.left")
                       : std::make_unique<Value>(*left);
  auto rightValue = rightPayload != nullptr
                        ? materializeNarrowedUnionValue(right, rightPayload, "opt.cmp.right")
                        : std::make_unique<Value>(*right);
  // The comparison borrows both sides; owned operands are released once both paths merge.
  leftValue->setArcOwnedValue(false);
  rightValue->setArcOwnedValue(false);
  auto payloadCmp = emitBinaryOpOnValues(node, std::move(leftValue), std::move(rightValue));
  llvm::Value* payloadResult = payloadCmp != nullptr ? payloadCmp->getLlvmValue() : nullptr;
  if (payloadResult == nullptr || !payloadResult->getType()->isIntegerTy(1)) {
    throw CodegenError(node->getSpan(), "Cannot compare optional payloads of types {} and {}",
                       (leftPayload != nullptr ? leftPayload : left->getType())->toString(),
                       (rightPayload != nullptr ? rightPayload : right->getType())->toString());
  }
  llvm::BasicBlock* payloadIncoming = builder->GetInsertBlock();
  builder->CreateBr(mergeBlock);

  // At least one is null: equal exactly when both are.
  builder->SetInsertPoint(nullBlock);
  llvm::Value* nullResult = isEqual ? builder->CreateICmpEQ(leftNull, rightNull, "opt.cmp.nulleq")
                                    : builder->CreateICmpNE(leftNull, rightNull, "opt.cmp.nullne");
  llvm::BasicBlock* nullIncoming = builder->GetInsertBlock();
  builder->CreateBr(mergeBlock);

  builder->SetInsertPoint(mergeBlock);
  llvm::PHINode* phi = builder->CreatePHI(builder->getInt1Ty(), 2U, "opt.cmp.result");
  phi->addIncoming(payloadResult, payloadIncoming);
  phi->addIncoming(nullResult, nullIncoming);
  releaseOwnedTemporary(left);
  releaseOwnedTemporary(right);
  return makeBoolCompareResult(phi);
}

auto Codegen::classDeclaresOperator(lesma::Type* classTy, const std::string& operatorName) -> bool {
  lesma::Type* templateTy = classTy;
  if (auto it = specializedClassTemplateOf.find(classTy); it != specializedClassTemplateOf.end()) {
    templateTy = it->second;
  }
  auto declaredIn = [&](SymbolTable* table) -> bool {
    if (table == nullptr) {
      return false;
    }
    for (Value* fn : table->functionsNamedInChain(operatorName)) {
      Type* owner = fn->getMemberDeclaredInClass();
      if (owner != nullptr && (owner->isEqual(classTy) || owner->isEqual(templateTy) ||
                               owner->getDisplayName() == templateTy->getDisplayName())) {
        return true;
      }
    }
    return false;
  };
  if (declaredIn(scope)) {
    return true;
  }
  for (const auto& imported : *importedScopes) {
    if (declaredIn(imported.get())) {
      return true;
    }
  }
  return false;
}

auto Codegen::emitUnionEquality(const BinaryOp* node, lesma::Value* left, lesma::Value* right)
    -> std::unique_ptr<lesma::Value> {
  if (left == nullptr || right == nullptr || left->getType() == nullptr ||
      right->getType() == nullptr || left->getLlvmValue() == nullptr ||
      right->getLlvmValue() == nullptr) {
    return nullptr;
  }
  lesma::Type* unionTy = left->getType();
  if (!unionTy->is(BaseType::TY_UNION) || !right->getType()->is(BaseType::TY_UNION) ||
      !unionTy->isEqual(right->getType())) {
    return nullptr;
  }
  // Equal when both hold the same member type and those values are equal (`1 == 1`, `"a" ==
  // "a"`, null and null); classes without `==` compare by identity.
  getOrCreateLlvmType(unionTy);
  llvm::Function* parent = builder->GetInsertBlock()->getParent();
  auto* structTy = llvm::cast<llvm::StructType>(unionTy->getLlvmType());
  auto slotOf = [&](lesma::Value* value, const char* name) -> llvm::Value* {
    llvm::Value* storage = value->getLlvmValue();
    if (!storage->getType()->isPointerTy()) {
      llvm::AllocaInst* slot = createAllocaInEntry(parent, structTy, name);
      builder->CreateStore(storage, slot);
      return slot;
    }
    return storage;
  };
  llvm::Value* leftSlot = slotOf(left, "union.cmp.left");
  llvm::Value* rightSlot = slotOf(right, "union.cmp.right");
  llvm::Type* tagTy = getOrCreateUnionTagLlvmType(unionTy);
  llvm::Value* leftTag = builder->CreateLoad(
      tagTy, builder->CreateStructGEP(structTy, leftSlot, 0U, "union.cmp.ltag.ptr"),
      "union.cmp.ltag");
  llvm::Value* rightTag = builder->CreateLoad(
      tagTy, builder->CreateStructGEP(structTy, rightSlot, 0U, "union.cmp.rtag.ptr"),
      "union.cmp.rtag");
  bool const isEqual = node->getOperator() == TokenType::EQUAL_EQUAL;

  auto* sameBlock = llvm::BasicBlock::Create(theModule->getContext(), "union.cmp.same", parent);
  auto* differBlock = llvm::BasicBlock::Create(theModule->getContext(), "union.cmp.differ", parent);
  auto* invalidBlock =
      llvm::BasicBlock::Create(theModule->getContext(), "union.cmp.invalid", parent);
  auto* mergeBlock = llvm::BasicBlock::Create(theModule->getContext(), "union.cmp.merge", parent);
  builder->CreateCondBr(builder->CreateICmpEQ(leftTag, rightTag, "union.cmp.sametag"), sameBlock,
                        differBlock);
  std::vector<std::pair<llvm::Value*, llvm::BasicBlock*>> incoming;

  builder->SetInsertPoint(differBlock);
  incoming.emplace_back(builder->getInt1(!isEqual), differBlock);
  builder->CreateBr(mergeBlock);

  builder->SetInsertPoint(sameBlock);
  const std::vector<Type*>& members = unionTy->getUnionMembers();
  auto* switchInst = builder->CreateSwitch(leftTag, invalidBlock, members.size());
  for (Type* memberTy : members) {
    std::optional<unsigned> const index =
        memberTy != nullptr ? unionVariantIndexOf(unionTy, memberTy) : std::nullopt;
    if (!index.has_value()) {
      continue;
    }
    auto* caseBlock = llvm::BasicBlock::Create(theModule->getContext(), "union.cmp.case", parent);
    switchInst->addCase(llvm::cast<llvm::ConstantInt>(llvm::ConstantInt::get(tagTy, *index)),
                        caseBlock);
    builder->SetInsertPoint(caseBlock);
    llvm::Value* caseResult = builder->getInt1(isEqual);
    lesma::Type* memberClass =
        memberTy->is(BaseType::TY_PTR) ? memberTy->getElementType() : memberTy;
    bool const comparesIdentity = memberClass != nullptr && memberClass->is(BaseType::TY_CLASS) &&
                                  !classDeclaresOperator(memberClass, "__operator_equal");
    if (comparesIdentity) {
      // A list or dict member (`JsonValue`), or a class without `==`: the same object.
      llvm::Value* lhs = emitUnionPayloadLoadFromSlot(leftSlot, unionTy, memberTy);
      llvm::Value* rhs = emitUnionPayloadLoadFromSlot(rightSlot, unionTy, memberTy);
      caseResult = isEqual ? builder->CreateICmpEQ(lhs, rhs, "union.cmp.same.object")
                           : builder->CreateICmpNE(lhs, rhs, "union.cmp.other.object");
    } else if (!memberTy->is(BaseType::TY_NULL)) {
      auto lhs = std::make_unique<Value>("", memberTy,
                                         emitUnionPayloadLoadFromSlot(leftSlot, unionTy, memberTy));
      auto rhs = std::make_unique<Value>(
          "", memberTy, emitUnionPayloadLoadFromSlot(rightSlot, unionTy, memberTy));
      auto cmp = emitBinaryOpOnValues(node, std::move(lhs), std::move(rhs));
      if (cmp == nullptr || cmp->getLlvmValue() == nullptr ||
          !cmp->getLlvmValue()->getType()->isIntegerTy(1)) {
        throw CodegenError(node->getSpan(), "Cannot compare {} values of union {}",
                           memberTy->toString(), unionTy->toString());
      }
      caseResult = cmp->getLlvmValue();
    }
    incoming.emplace_back(caseResult, builder->GetInsertBlock());
    builder->CreateBr(mergeBlock);
  }
  builder->SetInsertPoint(invalidBlock);
  builder->CreateUnreachable();

  builder->SetInsertPoint(mergeBlock);
  llvm::PHINode* phi = builder->CreatePHI(
      builder->getInt1Ty(), static_cast<unsigned>(incoming.size()), "union.cmp.result");
  for (auto& [value, block] : incoming) {
    phi->addIncoming(value, block);
  }
  releaseOwnedTemporary(left);
  releaseOwnedTemporary(right);
  return makeBoolCompareResult(phi);
}

auto Codegen::materializeNarrowedUnionValue(lesma::Value* value, lesma::Type* narrowedType,
                                            const std::string& tempName)
    -> std::unique_ptr<lesma::Value> {
  if (value == nullptr || narrowedType == nullptr || value->getType() == nullptr ||
      !value->getType()->is(BaseType::TY_UNION) || value->getType()->isEqual(narrowedType)) {
    return value != nullptr ? std::make_unique<Value>(*value) : nullptr;
  }
  getOrCreateLlvmType(value->getType());
  getOrCreateLlvmType(narrowedType);
  llvm::Value* storage = value->getLlvmValue();
  if (storage == nullptr) {
    throw CodegenError({}, "Cannot narrow union value without lowered storage");
  }
  if (!llvm::isa<llvm::PointerType>(storage->getType())) {
    auto* parentFn = builder->GetInsertBlock()->getParent();
    auto* tempAlloca = createAllocaInEntry(parentFn, value->getType()->getLlvmType(), tempName);
    builder->CreateStore(storage, tempAlloca);
    storage = tempAlloca;
  }
  if (narrowedType->is(BaseType::TY_UNION)) {
    auto* parentFn = builder->GetInsertBlock()->getParent();
    auto* narrowedStructTy = llvm::cast<llvm::StructType>(narrowedType->getLlvmType());
    auto* narrowedSlot = createAllocaInEntry(parentFn, narrowedStructTy, tempName + ".slot");
    auto* sourceStructTy = llvm::cast<llvm::StructType>(value->getType()->getLlvmType());
    llvm::Value* tagPtr =
        builder->CreateStructGEP(sourceStructTy, storage, 0U, tempName + ".tag.ptr");
    llvm::Type* tagTy = getOrCreateUnionTagLlvmType(value->getType());
    llvm::Value* tagVal = builder->CreateLoad(tagTy, tagPtr, tempName + ".tag");
    auto* invalidBlock =
        llvm::BasicBlock::Create(theModule->getContext(), tempName + ".invalid", parentFn);
    auto* mergeBlock =
        llvm::BasicBlock::Create(theModule->getContext(), tempName + ".merge", parentFn);
    auto* switchInst =
        builder->CreateSwitch(tagVal, invalidBlock, narrowedType->getUnionMembers().size());
    for (Type* memberTy : narrowedType->getUnionMembers()) {
      if (memberTy == nullptr) {
        continue;
      }
      auto sourceIndex = unionVariantIndexOf(value->getType(), memberTy);
      auto narrowedIndex = unionVariantIndexOf(narrowedType, memberTy);
      if (!sourceIndex.has_value() || !narrowedIndex.has_value()) {
        continue;
      }
      auto* caseBlock =
          llvm::BasicBlock::Create(theModule->getContext(), tempName + ".case", parentFn);
      switchInst->addCase(
          llvm::cast<llvm::ConstantInt>(llvm::ConstantInt::get(tagTy, *sourceIndex)), caseBlock);
      builder->SetInsertPoint(caseBlock);
      llvm::Value* payload = emitUnionPayloadLoadFromSlot(storage, value->getType(), memberTy);
      auto memberValue = std::make_unique<Value>("", memberTy, payload);
      if (memberTy->is(BaseType::TY_FUNCTION)) {
        memberValue->setStoresFuncValuePair(true);
        memberValue->setCategory(ValueCategory::DIRECT_VALUE);
        memberValue->setClosureCalleeUsesEnvParameter(value->getClosureCalleeUsesEnvParameter());
      }
      emitUnionWrapValueToSlot({}, memberValue.get(), narrowedType, *narrowedIndex, narrowedSlot);
      builder->CreateBr(mergeBlock);
    }
    builder->SetInsertPoint(invalidBlock);
    builder->CreateUnreachable();
    builder->SetInsertPoint(mergeBlock);
    llvm::Value* narrowedValue = builder->CreateLoad(narrowedStructTy, narrowedSlot, tempName);
    return std::make_unique<Value>("", narrowedType, narrowedValue);
  }
  llvm::Value* narrowedValue =
      emitUnionPayloadLoadFromSlot(storage, value->getType(), narrowedType);
  auto narrowed = std::make_unique<Value>("", narrowedType, narrowedValue);
  if (narrowedType->is(BaseType::TY_FUNCTION)) {
    narrowed->setStoresFuncValuePair(true);
    narrowed->setCategory(ValueCategory::DIRECT_VALUE);
    narrowed->setClosureCalleeUsesEnvParameter(value->getClosureCalleeUsesEnvParameter());
  }
  return narrowed;
}

auto Codegen::emitUnionWrapValueToSlot(llvm::SMRange /*span*/, lesma::Value* val,
                                       lesma::Type* unionTy, unsigned variantIndex,
                                       llvm::Value* destSlot, bool retainBorrowedPayload)
    -> std::unique_ptr<lesma::Value> {
  getOrCreateLlvmType(unionTy);
  getOrCreateLlvmType(val->getType());
  auto* st = llvm::cast<llvm::StructType>(unionTy->getLlvmType());
  llvm::Value* tagPtr = builder->CreateStructGEP(st, destSlot, 0U, "union.tag.ptr");
  llvm::Type* tagTy = getOrCreateUnionTagLlvmType(unionTy);
  builder->CreateStore(llvm::ConstantInt::get(tagTy, variantIndex), tagPtr);
  llvm::Value* payPtr = builder->CreateStructGEP(st, destSlot, 1U, "union.pay.ptr");
  llvm::Type* payStoredTy = getStoredAggregateFieldLlvmType(val->getType());
  llvm::Value* v = val->getLlvmValue();
  if (v->getType() != payStoredTy) {
    if (v->getType()->isIntegerTy() && payStoredTy->isIntegerTy()) {
      v = builder->CreateIntCast(v, payStoredTy, /*isSigned=*/true, "union.pay.ic");
    } else if (v->getType()->isFloatingPointTy() && payStoredTy->isFloatingPointTy()) {
      v = builder->CreateFPCast(v, payStoredTy, "union.pay.fc");
    } else if (theModule->getDataLayout().getTypeSizeInBits(v->getType()) ==
               theModule->getDataLayout().getTypeSizeInBits(payStoredTy)) {
      v = builder->CreateBitCast(v, payStoredTy, "union.pay.cast");
    } else {
      throw CodegenError({}, "Internal error: union payload store type mismatch");
    }
  }
  llvm::Value* typedPayPtr = builder->CreateBitCast(
      payPtr, llvm::PointerType::get(theModule->getContext(), 0U), "union.pay.tptr");
  builder->CreateStore(v, typedPayPtr);
  bool ownsWrappedPayload = val != nullptr && val->getArcOwnedValue();
  if (retainBorrowedPayload && !ownsWrappedPayload && val->getType() != nullptr &&
      TypeUtils::containsArcManagedValue(val->getType())) {
    emitRetainLoadedValue(val->getType(), v, false);
    ownsWrappedPayload = true;
  }
  llvm::Value* agg = builder->CreateLoad(st, destSlot, "union.val");
  auto out = std::make_unique<lesma::Value>("", unionTy, agg);
  out->setArcOwnedValue(ownsWrappedPayload);
  return out;
}

auto Codegen::emitUnionWrapValue(llvm::SMRange span, lesma::Value* val, lesma::Type* unionTy,
                                 unsigned variantIndex) -> std::unique_ptr<lesma::Value> {
  getOrCreateLlvmType(unionTy);
  getOrCreateLlvmType(val->getType());
  auto* st = llvm::cast<llvm::StructType>(unionTy->getLlvmType());
  llvm::Function* f = builder->GetInsertBlock()->getParent();
  llvm::AllocaInst* slot = createAllocaInEntry(f, st, "union.wrap.slot");
  return emitUnionWrapValueToSlot(span, val, unionTy, variantIndex, slot);
}

auto Codegen::getOrCreateAnyTypeInfoGlobal(lesma::Type* type) -> llvm::GlobalVariable* {
  if (type == nullptr) {
    throw CodegenError({}, "Cannot create type info for null type");
  }
  getOrCreateLlvmType(type);
  std::string const typeName = MangleUtils::getTypeMangledName({}, type);
  if (auto it = anyTypeInfoGlobals.find(typeName); it != anyTypeInfoGlobals.end()) {
    return it->second;
  }
  std::string globalName = "__lesma_any_ti_";
  for (char ch : typeName) {
    globalName.push_back((std::isalnum(static_cast<unsigned char>(ch)) != 0) ? ch : '_');
  }
  if (llvm::GlobalVariable* existing = theModule->getGlobalVariable(globalName, true);
      existing != nullptr) {
    anyTypeInfoGlobals[typeName] = existing;
    return existing;
  }
  auto* typeInfoTy = llvm::StructType::getTypeByName(theModule->getContext(), "lesma.any.typeinfo");
  if (typeInfoTy == nullptr) {
    typeInfoTy = llvm::StructType::create(
        theModule->getContext(), {builder->getPtrTy(), builder->getPtrTy()}, "lesma.any.typeinfo");
  }
  llvm::Constant* retainFn = llvm::ConstantExpr::getBitCast(
      getOrCreateArcStorageRetainFunction(type), builder->getPtrTy());
  llvm::Constant* releaseFn = llvm::ConstantExpr::getBitCast(
      getOrCreateArcStorageReleaseFunction(type), builder->getPtrTy());
  auto* init = llvm::ConstantStruct::get(typeInfoTy, {retainFn, releaseFn});
  auto* gv = new llvm::GlobalVariable(*theModule, typeInfoTy, true,
                                      llvm::GlobalValue::LinkOnceODRLinkage, init, globalName);
  gv->setAlignment(theModule->getDataLayout().getABITypeAlign(typeInfoTy));
  anyTypeInfoGlobals[typeName] = gv;
  return gv;
}

auto Codegen::emitAnyTypeInfoPtr(lesma::Type* type) -> llvm::Value* {
  lesma::Type* canonicalType = isLesmaPtrToClass(type) ? type->getElementType() : type;
  if (canonicalType != nullptr && canonicalType->isBuiltinStringClass()) {
    auto resolveBuiltinStr = [](SymbolTable* table) -> lesma::Type* {
      if (table == nullptr) {
        return nullptr;
      }
      Value* strSymbol = table->lookupStruct("str");
      if (strSymbol == nullptr || strSymbol->getType() == nullptr ||
          !strSymbol->getType()->isBuiltinStringClass() ||
          strSymbol->getType()->getLlvmType() == nullptr) {
        return nullptr;
      }
      return strSymbol->getType();
    };
    if (lesma::Type* resolved = resolveBuiltinStr(scope); resolved != nullptr) {
      canonicalType = resolved;
    } else {
      for (const auto& importedScope : *importedScopes) {
        if (lesma::Type* resolved = resolveBuiltinStr(importedScope.get()); resolved != nullptr) {
          canonicalType = resolved;
          break;
        }
      }
    }
  }
  return builder->CreateBitCast(getOrCreateAnyTypeInfoGlobal(canonicalType), builder->getPtrTy(),
                                "any.typeinfo");
}

auto Codegen::emitAnyTypeInfoMatches(llvm::Value* typeInfo, lesma::Type* candidate,
                                     const llvm::Twine& name) -> llvm::Value* {
  if (candidate == nullptr) {
    return builder->getFalse();
  }
  if (candidate->is(BaseType::TY_UNION)) {
    llvm::Value* match = builder->getFalse();
    for (Type* member : candidate->getUnionMembers()) {
      if (member == nullptr) {
        continue;
      }
      match =
          builder->CreateOr(match, emitAnyTypeInfoMatches(typeInfo, member, name), name + ".union");
    }
    return match;
  }
  llvm::Value* match = builder->CreateICmpEQ(typeInfo, emitAnyTypeInfoPtr(candidate), name);
  lesma::Type* canonicalCandidate = candidate;
  if (canonicalCandidate->is(BaseType::TY_PTR) && canonicalCandidate->getElementType() != nullptr &&
      canonicalCandidate->getElementType()->is(BaseType::TY_CLASS)) {
    canonicalCandidate = canonicalCandidate->getElementType();
  }
  if (canonicalCandidate->isBuiltinStringClass()) {
    auto* cstrType = types.primitive(BaseType::TY_STRING, builder->getPtrTy());
    match = builder->CreateOr(
        match,
        builder->CreateICmpEQ(typeInfo, emitAnyTypeInfoPtr(cstrType), name + ".string.compat"),
        name + ".string.box");
    auto addBuiltinStringCompat = [this, &match, typeInfo, &name](Value* strSymbol) {
      if (strSymbol == nullptr || strSymbol->getType() == nullptr ||
          !strSymbol->getType()->isBuiltinStringClass()) {
        return;
      }
      match = builder->CreateOr(match,
                                builder->CreateICmpEQ(typeInfo,
                                                      emitAnyTypeInfoPtr(strSymbol->getType()),
                                                      name + ".string.import.compat"),
                                name + ".string.import");
    };
    addBuiltinStringCompat(scope->lookupStruct("str"));
    for (const auto& importedScope : *importedScopes) {
      if (importedScope == nullptr) {
        continue;
      }
      addBuiltinStringCompat(importedScope->lookupStruct("str"));
    }
  } else if (canonicalCandidate->is(BaseType::TY_STRING)) {
    Value* strSymbol = scope->lookupStruct("str");
    if (strSymbol == nullptr) {
      for (const auto& importedScope : *importedScopes) {
        if (importedScope == nullptr) {
          continue;
        }
        strSymbol = importedScope->lookupStruct("str");
        if (strSymbol != nullptr) {
          break;
        }
      }
    }
    if (strSymbol != nullptr && strSymbol->getType() != nullptr &&
        strSymbol->getType()->isBuiltinStringClass()) {
      match = builder->CreateOr(match,
                                builder->CreateICmpEQ(typeInfo,
                                                      emitAnyTypeInfoPtr(strSymbol->getType()),
                                                      name + ".string.class.compat"),
                                name + ".string.class");
    }
  }
  return match;
}

auto Codegen::emitBoxToAny(llvm::SMRange span, lesma::Value* value, lesma::Type* anyType)
    -> std::unique_ptr<lesma::Value> {
  if (value == nullptr || value->getType() == nullptr || anyType == nullptr) {
    throw CodegenError(span, "Cannot box invalid value as any");
  }
  if (value->getType()->is(BaseType::TY_ANY)) {
    return std::make_unique<Value>(*value);
  }

  getOrCreateLlvmType(anyType);

  llvm::Type* storageTy = nullptr;
  llvm::Value* storageValue = value->getLlvmValue();
  if (value->getType()->is(BaseType::TY_FUNCTION)) {
    auto* pairTy = getFuncValuePairLlvmType();
    storageTy = pairTy;
    if (value->getStoresFuncValuePair()) {
      if (storageValue != nullptr && storageValue->getType()->isPointerTy()) {
        storageValue = builder->CreateLoad(pairTy, storageValue, "any.fnpair.load");
      }
    } else {
      llvm::Value* codePtr = storageValue != nullptr
                                 ? builder->CreateBitCast(storageValue, builder->getPtrTy())
                                 : llvm::ConstantPointerNull::get(builder->getPtrTy());
      llvm::Value* pair = llvm::UndefValue::get(pairTy);
      pair = builder->CreateInsertValue(pair, codePtr, {0U}, "any.fnpair.code");
      pair = builder->CreateInsertValue(pair, llvm::ConstantPointerNull::get(builder->getPtrTy()),
                                        {1U}, "any.fnpair.env");
      pair = builder->CreateInsertValue(pair, llvm::ConstantInt::getFalse(theModule->getContext()),
                                        {2U}, "any.fnpair.uses_env");
      storageValue = pair;
    }
  } else {
    storageTy = getStoredAggregateFieldLlvmType(value->getType());
  }

  if (storageTy == nullptr || storageValue == nullptr) {
    throw CodegenError(span, "Cannot box value of type {} as any", value->getType()->toString());
  }

  if (storageValue->getType() != storageTy) {
    if (storageValue->getType()->isIntegerTy() && storageTy->isIntegerTy()) {
      storageValue = builder->CreateIntCast(storageValue, storageTy, value->getType()->isSigned(),
                                            "any.box.ic");
    } else if (storageValue->getType()->isFloatingPointTy() && storageTy->isFloatingPointTy()) {
      storageValue = builder->CreateFPCast(storageValue, storageTy, "any.box.fc");
    } else if (theModule->getDataLayout().getTypeSizeInBits(storageValue->getType()) ==
               theModule->getDataLayout().getTypeSizeInBits(storageTy)) {
      storageValue = builder->CreateBitCast(storageValue, storageTy, "any.box.cast");
    } else {
      throw CodegenError(span, "Cannot box value of type {} as any", value->getType()->toString());
    }
  }

  auto* allocSize =
      builder->getInt64(theModule->getDataLayout().getTypeAllocSize(storageTy).getFixedValue());
  llvm::Value* payloadPtr = emitArcAlloc(
      allocSize, getOrCreateArcPayloadDestroyFunction(value->getType()), "any.payload");
  llvm::Value* typedPayloadPtr = builder->CreateBitCast(
      payloadPtr, llvm::PointerType::get(theModule->getContext(), 0U), "any.payload.typed");
  builder->CreateStore(storageValue, typedPayloadPtr);
  if (!value->getArcOwnedValue() && TypeUtils::containsArcManagedValue(value->getType())) {
    auto* retainFn = getOrCreateArcStorageRetainFunction(value->getType());
    auto* retainTy = llvm::FunctionType::get(builder->getVoidTy(), {builder->getPtrTy()}, false);
    builder->CreateCall(retainTy, retainFn, {payloadPtr});
  }

  llvm::Value* anyAgg = llvm::UndefValue::get(anyType->getLlvmType());
  anyAgg = builder->CreateInsertValue(anyAgg, emitAnyTypeInfoPtr(value->getType()), {0U},
                                      "any.box.typeinfo");
  anyAgg = builder->CreateInsertValue(anyAgg, payloadPtr, {1U}, "any.box.payload");
  auto out = std::make_unique<Value>("", anyType, anyAgg);
  out->setArcOwnedValue(true);
  return out;
}

auto Codegen::emitUnboxFromAny(llvm::SMRange span, lesma::Value* value, lesma::Type* targetType)
    -> std::unique_ptr<lesma::Value> {
  if (value == nullptr || value->getType() == nullptr || !value->getType()->is(BaseType::TY_ANY) ||
      targetType == nullptr) {
    throw CodegenError(span, "Cannot unbox invalid any value");
  }
  if (targetType->is(BaseType::TY_ANY)) {
    return std::make_unique<Value>(*value);
  }

  llvm::Value* anyValue = value->getLlvmValue();
  if (anyValue == nullptr) {
    throw CodegenError(span, "Cannot unbox any without lowered value");
  }
  if (anyValue->getType()->isPointerTy()) {
    anyValue = builder->CreateLoad(value->getType()->getLlvmType(), anyValue, "any.load");
  }

  llvm::Value* typeInfo = builder->CreateExtractValue(anyValue, {0U}, "any.unbox.typeinfo");
  llvm::Value* payloadPtr = builder->CreateExtractValue(anyValue, {1U}, "any.unbox.payload");
  Type* canonicalTargetType = targetType;
  if (canonicalTargetType->is(BaseType::TY_PTR) &&
      canonicalTargetType->getElementType() != nullptr &&
      canonicalTargetType->getElementType()->is(BaseType::TY_CLASS)) {
    canonicalTargetType = canonicalTargetType->getElementType();
  }
  if (canonicalTargetType->isBuiltinStringClass()) {
    Value* strSymbol = scope->lookupStruct("str");
    if (strSymbol == nullptr || strSymbol->getType() == nullptr ||
        !strSymbol->getType()->isBuiltinStringClass() ||
        strSymbol->getType()->getLlvmType() == nullptr) {
      strSymbol = nullptr;
      for (const auto& importedScope : *importedScopes) {
        if (importedScope == nullptr) {
          continue;
        }
        Value* importedStr = importedScope->lookupStruct("str");
        if (importedStr != nullptr && importedStr->getType() != nullptr &&
            importedStr->getType()->isBuiltinStringClass() &&
            importedStr->getType()->getLlvmType() != nullptr) {
          strSymbol = importedStr;
          break;
        }
      }
    }
    if (strSymbol != nullptr) {
      canonicalTargetType = strSymbol->getType();
    }
  }
  if (canonicalTargetType->isBuiltinStringClass()) {
    auto* cstrType = types.primitive(BaseType::TY_STRING, builder->getPtrTy());
    llvm::Value* stringCompatMatch =
        emitAnyTypeInfoMatches(typeInfo, canonicalTargetType, "any.str.compat");
    llvm::Value* cstrMatch =
        builder->CreateICmpEQ(typeInfo, emitAnyTypeInfoPtr(cstrType), "any.str.cstr");
    llvm::Value* exactStringMatch =
        builder->CreateAnd(stringCompatMatch, builder->CreateNot(cstrMatch), "any.str.exact");
    llvm::Function* parentFn = builder->GetInsertBlock()->getParent();
    auto* exactBlock = llvm::BasicBlock::Create(theModule->getContext(), "any.str.exact", parentFn);
    auto* cstrBlock = llvm::BasicBlock::Create(theModule->getContext(), "any.str.cstr", parentFn);
    auto* failBlock = llvm::BasicBlock::Create(theModule->getContext(), "any.str.fail", parentFn);
    auto* mergeBlock = llvm::BasicBlock::Create(theModule->getContext(), "any.str.merge", parentFn);
    builder->CreateCondBr(exactStringMatch, exactBlock, cstrBlock);

    builder->SetInsertPoint(exactBlock);
    llvm::Value* exactPayloadPtr = builder->CreateBitCast(
        payloadPtr, llvm::PointerType::get(theModule->getContext(), 0U), "any.str.exact.typed");
    llvm::Value* exactLoaded =
        builder->CreateLoad(builder->getPtrTy(), exactPayloadPtr, "any.str.exact.value");
    builder->CreateBr(mergeBlock);
    llvm::BasicBlock* exactDone = builder->GetInsertBlock();

    builder->SetInsertPoint(cstrBlock);
    auto* cstrOkBlock =
        llvm::BasicBlock::Create(theModule->getContext(), "any.str.cstr.ok", parentFn);
    builder->CreateCondBr(cstrMatch, cstrOkBlock, failBlock);

    builder->SetInsertPoint(cstrOkBlock);
    llvm::Value* cstrPayloadPtr = builder->CreateBitCast(
        payloadPtr, llvm::PointerType::get(theModule->getContext(), 0U), "any.str.cstr.typed");
    llvm::Value* loadedCstr =
        builder->CreateLoad(builder->getPtrTy(), cstrPayloadPtr, "any.str.cstr.value");
    auto boxedString = emitBoxedStrWithCstrField(span, loadedCstr, canonicalTargetType);
    builder->CreateBr(mergeBlock);
    llvm::BasicBlock* cstrDone = builder->GetInsertBlock();

    builder->SetInsertPoint(failBlock);
    emitRuntimeStderrMessage("Runtime cast from any failed\n");
    emitExit(1);
    builder->CreateUnreachable();

    builder->SetInsertPoint(mergeBlock);
    llvm::PHINode* phi = builder->CreatePHI(builder->getPtrTy(), 2U, "any.str.value");
    phi->addIncoming(exactLoaded, exactDone);
    phi->addIncoming(boxedString->getLlvmValue(), cstrDone);
    return std::make_unique<Value>("", canonicalTargetType, phi);
  }
  if (targetType->is(BaseType::TY_UNION)) {
    getOrCreateLlvmType(targetType);
    llvm::Function* parentFn = builder->GetInsertBlock()->getParent();
    auto* unionStructTy = llvm::cast<llvm::StructType>(targetType->getLlvmType());
    auto* unionSlot = createAllocaInEntry(parentFn, unionStructTy, "any.union.slot");
    llvm::BasicBlock* failBlock =
        llvm::BasicBlock::Create(theModule->getContext(), "any.unbox.fail", parentFn);
    llvm::BasicBlock* mergeBlock =
        llvm::BasicBlock::Create(theModule->getContext(), "any.unbox.merge", parentFn);

    llvm::BasicBlock* currentBlock = builder->GetInsertBlock();
    const auto& members = targetType->getUnionMembers();
    for (unsigned idx = 0; idx < members.size(); ++idx) {
      Type* member = members[idx];
      if (member == nullptr) {
        continue;
      }
      llvm::BasicBlock* matchBlock =
          llvm::BasicBlock::Create(theModule->getContext(), "any.unbox.match", parentFn);
      llvm::BasicBlock* nextBlock =
          llvm::BasicBlock::Create(theModule->getContext(), "any.unbox.next", parentFn);
      builder->SetInsertPoint(currentBlock);
      llvm::Value* memberMatch = emitAnyTypeInfoMatches(typeInfo, member, "any.union.match");
      builder->CreateCondBr(memberMatch, matchBlock, nextBlock);

      builder->SetInsertPoint(matchBlock);
      llvm::Type* storageTy = member->is(BaseType::TY_FUNCTION)
                                  ? static_cast<llvm::Type*>(getFuncValuePairLlvmType())
                                  : getStoredAggregateFieldLlvmType(member);
      llvm::Value* typedPayloadPtr = builder->CreateBitCast(
          payloadPtr, llvm::PointerType::get(theModule->getContext(), 0U), "any.unbox.typed");
      llvm::Value* loaded = builder->CreateLoad(storageTy, typedPayloadPtr, "any.unbox.value");
      auto memberValue = std::make_unique<Value>("", member, loaded);
      if (member->is(BaseType::TY_FUNCTION)) {
        memberValue->setStoresFuncValuePair(true);
        memberValue->setCategory(ValueCategory::DIRECT_VALUE);
      }
      emitUnionWrapValueToSlot(span, memberValue.get(), targetType, idx, unionSlot);
      builder->CreateBr(mergeBlock);
      currentBlock = nextBlock;
    }

    builder->SetInsertPoint(currentBlock);
    builder->CreateBr(failBlock);

    builder->SetInsertPoint(failBlock);
    emitRuntimeStderrMessage("Runtime cast from any failed\n");
    emitExit(1);
    builder->CreateUnreachable();

    builder->SetInsertPoint(mergeBlock);
    llvm::Value* unionValue = builder->CreateLoad(unionStructTy, unionSlot, "any.union.value");
    return std::make_unique<Value>("", targetType, unionValue);
  }

  llvm::Value* typeMatch = emitAnyTypeInfoMatches(typeInfo, targetType, "any.is");

  llvm::Function* parentFn = builder->GetInsertBlock()->getParent();
  auto* okBlock = llvm::BasicBlock::Create(theModule->getContext(), "any.unbox.ok", parentFn);
  auto* failBlock = llvm::BasicBlock::Create(theModule->getContext(), "any.unbox.fail", parentFn);
  builder->CreateCondBr(typeMatch, okBlock, failBlock);

  builder->SetInsertPoint(failBlock);
  emitRuntimeStderrMessage("Runtime cast from any failed\n");
  emitExit(1);
  builder->CreateUnreachable();

  builder->SetInsertPoint(okBlock);
  llvm::Type* storageTy = targetType->is(BaseType::TY_FUNCTION)
                              ? static_cast<llvm::Type*>(getFuncValuePairLlvmType())
                              : getStoredAggregateFieldLlvmType(targetType);
  llvm::Value* typedPayloadPtr = builder->CreateBitCast(
      payloadPtr, llvm::PointerType::get(theModule->getContext(), 0U), "any.unbox.typed");
  llvm::Value* loaded = builder->CreateLoad(storageTy, typedPayloadPtr, "any.unbox.value");
  auto out = std::make_unique<Value>("", targetType, loaded);
  if (targetType->is(BaseType::TY_FUNCTION)) {
    out->setStoresFuncValuePair(true);
    out->setCategory(ValueCategory::DIRECT_VALUE);
    if (auto* flag = llvm::dyn_cast<llvm::ConstantInt>(
            builder->CreateExtractValue(loaded, {2U}, "any.unbox.fn.uses_env"));
        flag != nullptr) {
      out->setClosureCalleeUsesEnvParameter(flag->isOne());
    }
  }
  return out;
}

auto Codegen::emitAnyIsCheck(llvm::SMRange span, lesma::Value* value, lesma::Type* testType,
                             bool negate) -> std::unique_ptr<lesma::Value> {
  if (value == nullptr || value->getType() == nullptr || !value->getType()->is(BaseType::TY_ANY) ||
      testType == nullptr) {
    throw CodegenError(span, "Cannot evaluate `is` on invalid any value");
  }
  llvm::Value* cmp = nullptr;
  if (testType->is(BaseType::TY_ANY)) {
    cmp = negate ? builder->getFalse() : builder->getTrue();
  } else {
    llvm::Value* anyValue = value->getLlvmValue();
    if (anyValue == nullptr) {
      throw CodegenError(span, "Cannot evaluate `is` on any without lowered value");
    }
    if (anyValue->getType()->isPointerTy()) {
      anyValue = builder->CreateLoad(value->getType()->getLlvmType(), anyValue, "any.is.load");
    }
    llvm::Value* typeInfo = builder->CreateExtractValue(anyValue, {0U}, "any.is.typeinfo");
    cmp = emitAnyTypeInfoMatches(typeInfo, testType, "any.is.cmp");
    if (negate) {
      cmp = builder->CreateNot(cmp);
    }
  }
  return makeBoolCompareResult(cmp);
}

auto Codegen::visit(const CastOp* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  setDebugLoc(node->getSpan());
  auto expr = node->getExpression()->accept(*this);
  auto* castType = (result = node->getType()->accept(*this))->getType();
  setDebugLoc(node->getSpan());
  result = cast(result, node->getSpan(), expr.get(), castType);
  return result;
}

auto Codegen::visit(const IsOp* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  setDebugLoc(node->getSpan());
  auto leftOwner = node->getLeft()->accept(*this);
  // `make() is str` only reads the temporary's tag: release it once the check is emitted.
  auto releaseLeft = llvm::scope_exit([this, &leftOwner]() -> void {
    if (std::uncaught_exceptions() == 0) {
      releaseOwnedTemporary(leftOwner.get());
    }
  });
  Type* leftType = leftOwner->getType();
  Type* rightType = node->getResolvedRhsType();
  if (rightType == nullptr) {
    throw CodegenError(node->getSpan(), "Internal: `is` expression missing resolved RHS type");
  }

  if (leftType != nullptr && leftType->is(BaseType::TY_ANY)) {
    result = emitAnyIsCheck(node->getSpan(), leftOwner.get(), rightType,
                            node->getOperator() == TokenType::IS_NOT);
    return result;
  }

  if (leftType != nullptr && leftType->is(BaseType::TY_UNION)) {
    auto idxOpt = unionVariantIndexOf(leftType, rightType);
    const auto& members = leftType->getUnionMembers();
    std::optional<unsigned> anyIdxOpt = std::nullopt;
    for (unsigned i = 0; i < members.size(); ++i) {
      if (members[i] != nullptr &&
          (members[i]->is(BaseType::TY_ANY) || members[i]->toString() == "any")) {
        anyIdxOpt = i;
        break;
      }
    }
    if (!idxOpt.has_value() && !anyIdxOpt.has_value()) {
      throw CodegenError(node->getSpan(), "`is` type is not a member of the union value type");
    }
    getOrCreateLlvmType(leftType);
    llvm::Function* parent = builder->GetInsertBlock()->getParent();
    auto* unionStructTy = llvm::cast<llvm::StructType>(leftType->getLlvmType());
    llvm::Value* unionStorage = leftOwner->getLlvmValue();
    llvm::Value* unionPtr = unionStorage;
    if (!unionStorage->getType()->isPointerTy()) {
      llvm::AllocaInst* tmpSlot = createAllocaInEntry(parent, unionStructTy, "union.is.slot");
      builder->CreateStore(unionStorage, tmpSlot);
      unionPtr = tmpSlot;
    }
    llvm::Value* tagPtr = builder->CreateStructGEP(unionStructTy, unionPtr, 0U, "union.is.tag.ptr");
    llvm::Type* tagTy = getOrCreateUnionTagLlvmType(leftType);
    llvm::Value* tagVal = builder->CreateLoad(tagTy, tagPtr, "union.is.tag");
    llvm::Value* cmp =
        idxOpt.has_value()
            ? builder->CreateICmpEQ(tagVal,
                                    llvm::ConstantInt::get(tagTy, static_cast<uint64_t>(*idxOpt)))
            : builder->getFalse();
    if (anyIdxOpt.has_value()) {
      llvm::Value* anyTagCmp = builder->CreateICmpEQ(
          tagVal, llvm::ConstantInt::get(tagTy, static_cast<uint64_t>(*anyIdxOpt)));
      llvm::Value* anyCmp = nullptr;
      if (rightType->is(BaseType::TY_ANY)) {
        anyCmp = anyTagCmp;
      } else {
        llvm::BasicBlock* activeBlock =
            llvm::BasicBlock::Create(theModule->getContext(), "union.is.any.active", parent);
        llvm::BasicBlock* inactiveBlock =
            llvm::BasicBlock::Create(theModule->getContext(), "union.is.any.inactive", parent);
        llvm::BasicBlock* mergeBlock =
            llvm::BasicBlock::Create(theModule->getContext(), "union.is.any.merge", parent);
        builder->CreateCondBr(anyTagCmp, activeBlock, inactiveBlock);

        builder->SetInsertPoint(activeBlock);
        llvm::Value* anyPayload =
            emitUnionPayloadLoadFromSlot(unionPtr, leftType, members[*anyIdxOpt]);
        auto anyValue = std::make_unique<lesma::Value>("", members[*anyIdxOpt], anyPayload);
        auto anyCheck = emitAnyIsCheck(node->getSpan(), anyValue.get(), rightType, false);
        llvm::BasicBlock* activeIncoming = builder->GetInsertBlock();
        builder->CreateBr(mergeBlock);

        builder->SetInsertPoint(inactiveBlock);
        llvm::BasicBlock* inactiveIncoming = builder->GetInsertBlock();
        builder->CreateBr(mergeBlock);

        builder->SetInsertPoint(mergeBlock);
        auto* phi = builder->CreatePHI(builder->getInt1Ty(), 2U, "union.is.any.phi");
        phi->addIncoming(anyCheck->getLlvmValue(), activeIncoming);
        phi->addIncoming(builder->getFalse(), inactiveIncoming);
        anyCmp = phi;
      }
      cmp = idxOpt.has_value() ? builder->CreateOr(cmp, anyCmp, "union.is.any.or") : anyCmp;
    }
    llvm::Value* val = nullptr;
    if (node->getOperator() == TokenType::IS) {
      val = cmp;
    } else {
      val = builder->CreateNot(cmp);
    }
    result =
        std::make_unique<Value>("", types.primitive(BaseType::TY_BOOL, builder->getInt1Ty()), val);
    return result;
  }

  if (leftType != nullptr && leftType->is(BaseType::TY_PTR) &&
      leftType->getElementType() != nullptr && leftType->getElementType()->is(BaseType::TY_CLASS)) {
    leftType = leftType->getElementType();
  }
  if (rightType != nullptr && rightType->is(BaseType::TY_PTR) &&
      rightType->getElementType() != nullptr &&
      rightType->getElementType()->is(BaseType::TY_CLASS)) {
    rightType = rightType->getElementType();
  }

  setDebugLoc(node->getSpan());
  llvm::Value* val = nullptr;
  bool typesEqual = leftType != nullptr && leftType->isEqual(rightType);
  if (!typesEqual && leftType != nullptr && rightType != nullptr &&
      leftType->getBaseType() == rightType->getBaseType() &&
      TypeUtils::isNominalTypeForIdentity(leftType)) {
    typesEqual = leftType->toString() == rightType->toString();
  }

  if (node->getOperator() == TokenType::IS) {
    val = typesEqual ? builder->getTrue() : builder->getFalse();
  } else {
    val = typesEqual ? builder->getFalse() : builder->getTrue();
  }

  result =
      std::make_unique<Value>("", types.primitive(BaseType::TY_BOOL, builder->getInt1Ty()), val);
  return result;
}

auto Codegen::cast(std::unique_ptr<lesma::Value>& result, llvm::SMRange span, lesma::Value* val,
                   lesma::Type* type) -> std::unique_ptr<lesma::Value> {
  // Every function value is the same closure pair at run time, so converting between function
  // types the typechecker accepted (e.g. `func() -> *str` for `func() -> T`, T = str) is free.
  if (type != nullptr && type->is(BaseType::TY_FUNCTION) && val != nullptr &&
      val->getType() != nullptr && val->getType()->is(BaseType::TY_FUNCTION) &&
      val->getType() != type) {
    auto out = std::make_unique<lesma::Value>(*val);
    out->setType(type);
    return out;
  }
  if (type != nullptr && type->is(BaseType::TY_ANY) && val != nullptr &&
      val->getType() != nullptr) {
    return emitBoxToAny(span, val, type);
  }
  if (type != nullptr && type->is(BaseType::TY_TRAIT_EXISTENTIAL) && val != nullptr &&
      val->getType() != nullptr) {
    lesma::Type* actualType = val->getType();
    llvm::Value* actualValue = val->getLlvmValue();
    if (actualType->is(BaseType::TY_CLASS)) {
      actualType = types.pointerTo(actualType, builder->getPtrTy());
    }
    if (actualType->is(BaseType::TY_PTR) && actualType->getElementType() != nullptr &&
        actualType->getElementType()->is(BaseType::TY_CLASS)) {
      auto out = std::make_unique<lesma::Value>(
          "", type, emitBoxClassToExistential(type, actualType, actualValue));
      out->setArcOwnedValue(val->getArcOwnedValue());
      return out;
    }
  }
  if (type != nullptr && type->is(BaseType::TY_UNION) && val != nullptr &&
      val->getType() != nullptr) {
    auto nominalTemplateName = [this](lesma::Type* nominal) -> std::string {
      if (nominal == nullptr) {
        return {};
      }
      if (auto it = specializedClassTemplateOf.find(nominal);
          it != specializedClassTemplateOf.end()) {
        nominal = it->second;
      }
      std::string displayName = nominal->getDisplayName();
      if (displayName.empty()) {
        return {};
      }
      if (size_t genericStart = displayName.find('<'); genericStart != std::string::npos) {
        displayName.resize(genericStart);
      }
      return displayName;
    };
    auto unionArmAccepts = [this, &nominalTemplateName, &result](auto&& self, lesma::Type* from,
                                                                 lesma::Type* to) -> bool {
      if (from == nullptr || to == nullptr) {
        return false;
      }
      if (from->is(BaseType::TY_PTR) && from->getElementType() != nullptr &&
          from->getElementType()->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM})) {
        if (to->is(BaseType::TY_PTR) && to->getElementType() != nullptr) {
          return self(self, from->getElementType(), to->getElementType());
        }
        return self(self, from->getElementType(), to);
      }
      if (to->is(BaseType::TY_PTR) && to->getElementType() != nullptr &&
          to->getElementType()->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM})) {
        if (from->is(BaseType::TY_PTR) && from->getElementType() != nullptr) {
          return self(self, from->getElementType(), to->getElementType());
        }
        return self(self, from, to->getElementType());
      }
      if (from->isEqual(to)) {
        return true;
      }
      if (to->is(BaseType::TY_UNION)) {
        return std::ranges::any_of(to->getUnionMembers(), [&self, &from](Type* member) -> bool {
          return self(self, from, member);
        });
      }
      if (from->is(BaseType::TY_UNION)) {
        return std::ranges::all_of(from->getUnionMembers(), [&self, &to](Type* member) -> bool {
          return self(self, member, to);
        });
      }
      if (from->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM}) &&
          to->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM})) {
        Type* fromTemplate = from;
        if (auto it = specializedClassTemplateOf.find(from);
            it != specializedClassTemplateOf.end()) {
          fromTemplate = it->second;
        }
        Type* toTemplate = to;
        if (auto it = specializedClassTemplateOf.find(to); it != specializedClassTemplateOf.end()) {
          toTemplate = it->second;
        }
        if (!fromTemplate->isEqual(toTemplate)) {
          std::string fromTemplateName = nominalTemplateName(fromTemplate);
          std::string toTemplateName = nominalTemplateName(toTemplate);
          if (fromTemplateName.empty() || toTemplateName.empty() ||
              fromTemplateName != toTemplateName) {
            return false;
          }
        }
        const auto& genericNames = fromTemplate->getGenericParams();
        if (genericNames.empty()) {
          return true;
        }
        const auto* fromEnv = specializedNominalEnvFor(result, from);
        const auto* toEnv = specializedNominalEnvFor(result, to);
        if (fromEnv == nullptr || toEnv == nullptr) {
          return true;
        }
        for (const auto& genericName : genericNames) {
          auto fromArgIt = fromEnv->find(genericName);
          auto toArgIt = toEnv->find(genericName);
          if (fromArgIt == fromEnv->end() || toArgIt == toEnv->end()) {
            return false;
          }
          if (!self(self, fromArgIt->second, toArgIt->second)) {
            return false;
          }
        }
        return true;
      }
      return false;
    };
    const auto& mem = type->getUnionMembers();
    if (val->getType()->is(BaseType::TY_UNION)) {
      lesma::Type* fromU = val->getType();
      const auto& fromMembers = fromU->getUnionMembers();
      std::vector<unsigned> destIdxPerFrom;
      destIdxPerFrom.reserve(fromMembers.size());
      bool canWidenWithMatchingArms = !fromMembers.empty();
      for (Type* fm : fromMembers) {
        std::optional<unsigned> dest;
        for (unsigned j = 0; j < mem.size(); ++j) {
          if (mem[j] != nullptr && mem[j]->isEqual(fm)) {
            dest = j;
            break;
          }
        }
        if (!dest.has_value()) {
          canWidenWithMatchingArms = false;
          break;
        }
        destIdxPerFrom.push_back(*dest);
      }
      if (canWidenWithMatchingArms) {
        getOrCreateLlvmType(fromU);
        getOrCreateLlvmType(type);
        llvm::Value* agg = val->getLlvmValue();
        llvm::Function* func = builder->GetInsertBlock()->getParent();
        auto* fromSt = llvm::cast<llvm::StructType>(fromU->getLlvmType());
        llvm::AllocaInst* srcSlot = createAllocaInEntry(func, fromSt, "union.widen.src");
        builder->CreateStore(agg, srcSlot);
        auto* destSt = llvm::cast<llvm::StructType>(type->getLlvmType());
        llvm::AllocaInst* wrapSlot = createAllocaInEntry(func, destSt, "union.widen.wrap");

        llvm::BasicBlock* mergeBB =
            llvm::BasicBlock::Create(theModule->getContext(), "union.widen.merge", func);
        llvm::BasicBlock* defaultBB =
            llvm::BasicBlock::Create(theModule->getContext(), "union.widen.badtag", func);

        llvm::Value* tagVal = builder->CreateExtractValue(agg, {0U}, "union.widen.tag");
        llvm::Type* fromTagTy = getOrCreateUnionTagLlvmType(fromU);
        auto* sw =
            builder->CreateSwitch(tagVal, defaultBB, static_cast<unsigned>(fromMembers.size()));
        std::vector<std::pair<llvm::Value*, llvm::BasicBlock*>> phiIncomings;
        phiIncomings.reserve(fromMembers.size());
        bool allSameWrappedArc = true;
        bool anyWrappedArc = false;
        bool firstWrappedArc = false;
        bool sawWrappedArc = false;

        for (unsigned i = 0; i < fromMembers.size(); ++i) {
          llvm::BasicBlock* caseBB = llvm::BasicBlock::Create(
              theModule->getContext(), "union.widen.case." + std::to_string(i), func);
          sw->addCase(llvm::cast<llvm::ConstantInt>(llvm::ConstantInt::get(fromTagTy, i)), caseBB);
          builder->SetInsertPoint(caseBB);
          Type* memTy = fromMembers[i];
          llvm::Value* loaded = emitUnionPayloadLoadFromSlot(srcSlot, fromU, memTy);
          auto tmp = std::make_unique<lesma::Value>("", memTy, loaded);
          std::unique_ptr<lesma::Value> wrapped =
              emitUnionWrapValueToSlot(span, tmp.get(), type, destIdxPerFrom[i], wrapSlot, false);
          if (!sawWrappedArc) {
            firstWrappedArc = wrapped->getArcOwnedValue();
            sawWrappedArc = true;
          } else if (wrapped->getArcOwnedValue() != firstWrappedArc) {
            allSameWrappedArc = false;
          }
          if (wrapped->getArcOwnedValue()) {
            anyWrappedArc = true;
          }
          llvm::Value* outAgg = wrapped->getLlvmValue();
          builder->CreateBr(mergeBB);
          phiIncomings.emplace_back(outAgg, caseBB);
        }

        builder->SetInsertPoint(defaultBB);
        builder->CreateUnreachable();

        builder->SetInsertPoint(mergeBB);
        llvm::PHINode* phi = builder->CreatePHI(
            type->getLlvmType(), static_cast<unsigned>(phiIncomings.size()), "union.widen.out");
        for (auto const& pr : phiIncomings) {
          if (phi->getType() != pr.first->getType()) {
            throw CodegenError(span, "Internal error: union widen PHI type mismatch in function {}",
                               currentFunction != nullptr ? std::string(currentFunction->getName())
                                                          : "<none>");
          }
          phi->addIncoming(pr.first, pr.second);
        }
        auto out = std::make_unique<lesma::Value>("", type, phi);
        // The arms move the source's payload references into the widened union without retaining
        // them, so it owns them exactly when the source did (e.g. a call's +1 result). Dropping
        // that made the store retain once more and leak.
        bool const wrappedOwns =
            sawWrappedArc && (allSameWrappedArc ? firstWrappedArc : anyWrappedArc);
        out->setArcOwnedValue(wrappedOwns || (!anyWrappedArc && val->getArcOwnedValue()));
        return out;
      }
    }
    for (unsigned i = 0; i < mem.size(); ++i) {
      Type* memI = mem[i];
      if (memI == nullptr) {
        continue;
      }
      if (val->getType()->isEqual(memI)) {
        return emitUnionWrapValue(span, val, type, i);
      }
      if (unionArmAccepts(unionArmAccepts, val->getType(), memI)) {
        // Nominal values use pointer ABI; reuse the existing handle and retag it with the
        // destination union arm type that type-checking already proved assignable.
        getOrCreateLlvmType(memI);
        auto tmp = std::make_unique<lesma::Value>("", memI, val->getLlvmValue());
        // Same handle, same ownership: dropping it made `return a + b` (a `str | int` return)
        // retain the concatenation again and leak it.
        tmp->setArcOwnedValue(val->getArcOwnedValue());
        return emitUnionWrapValue(span, tmp.get(), type, i);
      }
      if (memI->is(BaseType::TY_ANY) && val->getType() != nullptr &&
          !val->getType()->is(BaseType::TY_NULL)) {
        auto boxed = emitBoxToAny(span, val, memI);
        return emitUnionWrapValue(span, boxed.get(), type, i);
      }
    }
  }
  if (val != nullptr && val->getType() != nullptr && val->getType()->is(BaseType::TY_ANY) &&
      type != nullptr && !type->is(BaseType::TY_ANY)) {
    return emitUnboxFromAny(span, val, type);
  }
  return CodegenTypeUtils::cast(span, val, type, builder.get());
}
