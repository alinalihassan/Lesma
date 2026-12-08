// Codegen: unions, optionals, `any`, `is`/`as` and value conversions (cast).
#include <algorithm>
#include <cctype>
#include <exception>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <llvm/ADT/STLExtras.h>
#include <llvm/ADT/ScopeExit.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/Instructions.h>
#include <llvm/Support/Casting.h>

#include "Codegen.h"

#include "liblesma/AST/AST.h"
#include "liblesma/Backend/CodegenError.h"
#include "liblesma/Backend/CodegenTypeUtils.h"
#include "liblesma/Backend/MangleUtils.h"
#include "liblesma/Common/OperatorUtils.h"
#include "liblesma/Symbol/Type.h"
#include "liblesma/Symbol/TypeUtils.h"
#include "liblesma/Symbol/Value.h"
#include "liblesma/Token/TokenType.h"

using namespace lesma;

auto Codegen::cgUnionTryGetIsOpVarSymbol(const IsOp* is, SymbolTable* scope) -> lesma::Value* {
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
  for (const auto& frame : llvm::reverse(unionNarrowVariantStack)) {
    if (auto j = frame.find(key); j != frame.end()) {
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

auto Codegen::unionNullMemberIndex(lesma::Type* unionTy) -> std::optional<unsigned> {
  const auto& mem = unionTy->getUnionMembers();
  auto it = llvm::find_if(
      mem, [](lesma::Type* m) -> bool { return m != nullptr && m->is(BaseType::TY_NULL); });
  return it != mem.end() ? std::optional<unsigned>(it - mem.begin()) : std::nullopt;
}

auto Codegen::fillCodegenUnionNarrowVariantMap(
    const If* node, unsigned blockIndex,
    std::unordered_map<UnionNarrowingStableKey, unsigned, UnionNarrowingStableKeyHash,
                       UnionNarrowingStableKeyEq>& out) -> void {
  const std::vector<Expression*> conds = node->getConds();
  // The union-typed variable `x` that an `x is T` / `x is not T` condition tests.
  auto testedUnionVariable = [this](const IsOp* is) -> lesma::Value* {
    lesma::Value* sym = is != nullptr ? cgUnionTryGetIsOpVarSymbol(is, scope) : nullptr;
    return sym != nullptr && sym->getType() != nullptr && sym->getType()->is(BaseType::TY_UNION)
               ? sym
               : nullptr;
  };
  auto narrow = [&out](lesma::Value* sym, unsigned variant) -> void {
    const UnionNarrowingStableKey key = unionNarrowingStableKeyForSymbol(sym);
    if (key.declarationSpan.isValid() || key.fallbackAnchor != nullptr) {
      out[key] = variant;
    }
  };
  if (!llvm::isa_and_present<Else>(conds[blockIndex])) {
    const auto* is = llvm::dyn_cast_if_present<IsOp>(conds[blockIndex]);
    lesma::Value* sym = testedUnionVariable(is);
    if (sym == nullptr) {
      return;
    }
    auto idx = is->getOperator() == TokenType::IS
                   ? unionVariantIndexOf(sym->getType(), is->getResolvedRhsType())
                   : cgUnionComplementMemberIndex(sym->getType(), is->getResolvedRhsType());
    if (idx.has_value()) {
      narrow(sym, *idx);
    }
    return;
  }
  // `else`: narrowed when the earlier `is` tests of one variable leave a single member.
  lesma::Value* sym = nullptr;
  std::set<unsigned> possible;
  for (unsigned j = 0; j < blockIndex; ++j) {
    const auto* isJ = llvm::dyn_cast_if_present<IsOp>(conds[j]);
    lesma::Value* symJ = testedUnionVariable(isJ);
    if (symJ == nullptr) {
      continue;
    }
    if (sym == nullptr) {
      sym = symJ;
      for (unsigned vi = 0; vi < sym->getType()->getUnionMembers().size(); ++vi) {
        possible.insert(vi);
      }
    } else if (symJ != sym) {
      continue;
    }
    auto idx = unionVariantIndexOf(sym->getType(), isJ->getResolvedRhsType());
    if (!idx.has_value()) {
      continue;
    }
    if (isJ->getOperator() == TokenType::IS) {
      possible.erase(*idx);
    } else if (possible.contains(*idx)) {
      possible = {*idx};
    } else {
      possible.clear();
    }
  }
  if (sym != nullptr && possible.size() == 1U) {
    narrow(sym, *possible.begin());
  }
}

auto Codegen::spillToSlot(llvm::Value* value, llvm::Type* type, const std::string& name)
    -> llvm::Value* {
  if (value->getType()->isPointerTy()) {
    return value;
  }
  llvm::AllocaInst* slot = createAllocaInEntry(builder->GetInsertBlock()->getParent(), type, name);
  builder->CreateStore(value, slot);
  return slot;
}

auto Codegen::isNonNullPointerRepresentation(lesma::Type* type) -> bool {
  // Objects (`str` and `dict` included) and lists are references that always point at a live
  // allocation. Raw pointers (`cstr`, `*int8`) may be null, closures are pairs, enums, tuples,
  // trait values and `any` are stored inline.
  return type != nullptr && (type->isOneOf({BaseType::TY_CLASS, BaseType::TY_ARRAY}) ||
                             (type->is(BaseType::TY_PTR) && type->getElementType() != nullptr &&
                              type->getElementType()->is(BaseType::TY_CLASS)));
}

auto Codegen::nullablePointerUnionMember(lesma::Type* type) -> lesma::Type* {
  if (type == nullptr || !type->is(BaseType::TY_UNION)) {
    return nullptr;
  }
  const auto& members = type->getUnionMembers();
  if (members.size() != 2U || members[0] == nullptr || members[1] == nullptr) {
    return nullptr;
  }
  bool const firstIsNull = members[0]->is(BaseType::TY_NULL);
  if (firstIsNull == members[1]->is(BaseType::TY_NULL)) {
    return nullptr;
  }
  lesma::Type* member = firstIsNull ? members[1] : members[0];
  // `T?` in generic code takes the layout of the specialization being emitted.
  lesma::Type* concrete =
      member->is(BaseType::TY_GENERIC) ? substituteCurrentGenerics(member) : member;
  return isNonNullPointerRepresentation(concrete) ? member : nullptr;
}

auto Codegen::getNullablePointerUnionLlvmType() -> llvm::StructType* {
  llvm::Type* pointerTy = builder->getPtrTy();
  return llvm::StructType::get(theModule->getContext(), llvm::ArrayRef<llvm::Type*>(pointerTy));
}

auto Codegen::taggedUnionLlvmType(lesma::Type* unionTy) -> llvm::StructType* {
  llvm::SmallVector<llvm::Type*, 16> payloadTypes;
  for (Type* member : unionTy->getUnionMembers()) {
    payloadTypes.push_back(getStoredAggregateFieldLlvmType(member));
  }
  auto [tagTy, payloadTy] = taggedUnionLayout(unionTy->getUnionMembers().size(), payloadTypes);
  return llvm::StructType::get(theModule->getContext(), {tagTy, payloadTy});
}

auto Codegen::emitNullablePointerUnionTag(lesma::Type* unionTy, llvm::Value* pointer,
                                          const llvm::Twine& name) -> llvm::Value* {
  unsigned const nullIndex = unionNullMemberIndex(unionTy).value_or(1U);
  llvm::Type* tagTy = builder->getInt8Ty();
  return builder->CreateSelect(builder->CreateIsNull(pointer, name + ".isnull"),
                               llvm::ConstantInt::get(tagTy, nullIndex),
                               llvm::ConstantInt::get(tagTy, 1U - nullIndex), name);
}

auto Codegen::emitUnionTagFromValue(lesma::Type* unionTy, llvm::Value* aggregate,
                                    const llvm::Twine& name) -> llvm::Value* {
  if (nullablePointerUnionMember(unionTy) != nullptr) {
    return emitNullablePointerUnionTag(
        unionTy, builder->CreateExtractValue(aggregate, {0U}, name + ".ptr"), name);
  }
  return builder->CreateExtractValue(aggregate, {0U}, name);
}

auto Codegen::emitTagLoad(lesma::Type* taggedTy, llvm::Value* slot, const llvm::Twine& name)
    -> llvm::Value* {
  if (nullablePointerUnionMember(taggedTy) != nullptr) {
    return emitNullablePointerUnionTag(
        taggedTy, builder->CreateLoad(builder->getPtrTy(), slot, name + ".ptr"), name);
  }
  auto* st = llvm::cast<llvm::StructType>(getOrCreateLlvmType(taggedTy));
  return builder->CreateLoad(st->getElementType(0U),
                             builder->CreateStructGEP(st, slot, 0U, name + ".ptr"), name);
}

auto Codegen::coerceToStorageType(llvm::Value* value, llvm::Type* storedTy, bool isSigned,
                                  const llvm::Twine& name) -> llvm::Value* {
  llvm::Type* valueTy = value->getType();
  if (valueTy == storedTy) {
    return value;
  }
  if (valueTy->isIntegerTy() && storedTy->isIntegerTy()) {
    return builder->CreateIntCast(value, storedTy, isSigned, name + ".ic");
  }
  if (valueTy->isFloatingPointTy() && storedTy->isFloatingPointTy()) {
    return builder->CreateFPCast(value, storedTy, name + ".fc");
  }
  const llvm::DataLayout& dl = theModule->getDataLayout();
  if (dl.getTypeSizeInBits(valueTy) == dl.getTypeSizeInBits(storedTy)) {
    return builder->CreateBitCast(value, storedTy, name + ".cast");
  }
  return nullptr;
}

auto Codegen::emitUnionPayloadLoadFromSlot(llvm::Value* unionAllocaPtr, lesma::Type* unionTy,
                                           lesma::Type* memberTy) -> llvm::Value* {
  if (nullablePointerUnionMember(unionTy) != nullptr) {
    // The pointer is the payload of either member (`null` is the null pointer).
    return builder->CreateLoad(builder->getPtrTy(), unionAllocaPtr, "union.payload");
  }
  auto* st = llvm::cast<llvm::StructType>(getOrCreateLlvmType(unionTy));
  llvm::Type* memLt = getStoredAggregateFieldLlvmType(memberTy);
  llvm::Value* payloadPtr = builder->CreateStructGEP(st, unionAllocaPtr, 1U, "union.payload.ptr");
  return builder->CreateLoad(memLt, payloadPtr, "union.payload");
}

auto Codegen::emitEnumPayloadLoadFromSlot(llvm::Value* enumAllocaPtr, lesma::Type* enumTy,
                                          unsigned variantIndex) -> llvm::Value* {
  // Rejects a non-enum type and an invalid variant index.
  Type* payloadType = getEnumVariantAggregatePayloadType(enumTy, variantIndex);
  if (payloadType == nullptr) {
    return llvm::UndefValue::get(builder->getInt8Ty());
  }
  auto* st = llvm::cast<llvm::StructType>(getOrCreateLlvmType(enumTy));
  llvm::Type* payloadLt = getStoredAggregateFieldLlvmType(payloadType);
  llvm::Value* payloadPtr = builder->CreateStructGEP(st, enumAllocaPtr, 1U, "enum.payload.ptr");
  return builder->CreateLoad(payloadLt, payloadPtr, "enum.payload");
}

auto Codegen::emitValuesEqual(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                              lesma::Type* type, llvm::Value* left, llvm::Value* right)
    -> llvm::Value* {
  if (type == nullptr || left == nullptr || right == nullptr ||
      left->getType() != right->getType()) {
    return nullptr;
  }
  if (type->is(BaseType::TY_ENUM)) {
    return emitEnumEquality(result, span, type, left, right);
  }
  if (type->is(BaseType::TY_VOID)) {
    return builder->getTrue();
  }
  lesma::Type* classTy = type->is(BaseType::TY_PTR) ? type->getElementType() : type;
  if (classTy != nullptr && classTy->is(BaseType::TY_CLASS) && left->getType()->isPointerTy()) {
    (void) lookupClassStructSymbol(result, classTy); // emits a specialization's methods
    auto const operatorName = OperatorUtils::getBinaryOperatorName(TokenType::EQUAL_EQUAL);
    lesma::Value leftValue("", type, left);
    lesma::Value rightValue("", type, right);
    std::vector<lesma::Type*> paramTypes;
    std::vector<llvm::Value*> paramsLLVM;
    appendCallableArgument(&leftValue, paramTypes, paramsLLVM);
    appendCallableArgument(&rightValue, paramTypes, paramsLLVM);
    if (operatorName.has_value() && declaresOperatorFor(std::string{*operatorName}, paramTypes)) {
      auto equal =
          callMethodByName(result, span, &leftValue, std::string{*operatorName}, {&rightValue});
      return equal != nullptr ? equal->getLlvmValue() : nullptr;
    }
    return builder->CreateICmpEQ(left, right, "eq.ref");
  }
  if (left->getType()->isFloatingPointTy()) {
    return builder->CreateFCmpOEQ(left, right, "eq.float");
  }
  if (left->getType()->isIntegerTy() || left->getType()->isPointerTy()) {
    return builder->CreateICmpEQ(left, right, "eq");
  }
  return nullptr;
}

auto Codegen::emitEnumEquality(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                               lesma::Type* enumTy, llvm::Value* left, llvm::Value* right)
    -> llvm::Value* {
  llvm::Value* sameTag =
      builder->CreateICmpEQ(builder->CreateExtractValue(left, {0U}),
                            builder->CreateExtractValue(right, {0U}), "enum.eq.tag");
  auto variants = enumTy->getEnumVariants();
  // A payload of the enum's own type (through a recursive enum) is compared by tag only: this
  // is expanded in place, and would never end.
  bool const hasPayloads = llvm::any_of(variants, [](const EnumVariant* variant) -> bool {
    return variant != nullptr && !variant->payloadTypes.empty();
  });
  if (!hasPayloads || llvm::is_contained(enumEqualityInProgress, enumTy)) {
    return sameTag;
  }
  enumEqualityInProgress.push_back(enumTy);
  auto substitute = [this, enumTy, &result](lesma::Type* type) -> lesma::Type* {
    if (!currentGenericTypes.empty()) {
      return substituteTypeForSpecializationEnv(type, currentGenericTypes);
    }
    if (const auto* env = specializedNominalEnvFor(result, enumTy); env != nullptr) {
      return substituteTypeForSpecializationEnv(type, *env);
    }
    return type;
  };

  llvm::Function* parentFn = builder->GetInsertBlock()->getParent();
  llvm::Type* enumLlvmTy = getOrCreateLlvmType(enumTy);
  llvm::AllocaInst* leftSlot = createAllocaInEntry(parentFn, enumLlvmTy, "enum.eq.lhs");
  llvm::AllocaInst* rightSlot = createAllocaInEntry(parentFn, enumLlvmTy, "enum.eq.rhs");
  builder->CreateStore(left, leftSlot);
  builder->CreateStore(right, rightSlot);
  llvm::BasicBlock* dispatchBlock = createBlock("enum.eq.payload", parentFn);
  llvm::BasicBlock* mergeBlock = createBlock("enum.eq.done", parentFn);
  std::vector<std::pair<llvm::Value*, llvm::BasicBlock*>> incomings;
  incomings.emplace_back(builder->getFalse(), builder->GetInsertBlock());
  builder->CreateCondBr(sameTag, dispatchBlock, mergeBlock);

  builder->SetInsertPoint(dispatchBlock);
  llvm::Value* tag = emitTagLoad(enumTy, leftSlot, "enum.eq.which");
  // Variants without a payload are equal once their tags are.
  llvm::BasicBlock* noPayloadBlock = createBlock("enum.eq.same", parentFn);
  auto* dispatch =
      builder->CreateSwitch(tag, noPayloadBlock, static_cast<unsigned>(variants.size()));
  builder->SetInsertPoint(noPayloadBlock);
  incomings.emplace_back(builder->getTrue(), noPayloadBlock);
  builder->CreateBr(mergeBlock);
  for (unsigned index = 0; index < variants.size(); ++index) {
    const EnumVariant* variant = variants[index];
    if (variant == nullptr || variant->payloadTypes.empty()) {
      continue;
    }
    llvm::BasicBlock* variantBlock = createBlock("enum.eq." + variant->name, parentFn);
    dispatch->addCase(llvm::cast<llvm::ConstantInt>(llvm::ConstantInt::get(tag->getType(), index)),
                      variantBlock);
    builder->SetInsertPoint(variantBlock);
    llvm::Value* leftPayload = emitEnumPayloadLoadFromSlot(leftSlot, enumTy, index);
    llvm::Value* rightPayload = emitEnumPayloadLoadFromSlot(rightSlot, enumTy, index);
    llvm::Value* equal = builder->getTrue();
    bool const single = variant->payloadTypes.size() == 1U;
    for (unsigned i = 0; i < variant->payloadTypes.size(); ++i) {
      llvm::Value* leftPart = single ? leftPayload : builder->CreateExtractValue(leftPayload, {i});
      llvm::Value* rightPart =
          single ? rightPayload : builder->CreateExtractValue(rightPayload, {i});
      if (llvm::Value* partEqual = emitValuesEqual(
              result, span, substitute(variant->payloadTypes[i]), leftPart, rightPart)) {
        equal = builder->CreateAnd(equal, partEqual, "enum.eq.part");
      }
    }
    incomings.emplace_back(equal, builder->GetInsertBlock());
    builder->CreateBr(mergeBlock);
  }
  enumEqualityInProgress.pop_back();

  builder->SetInsertPoint(mergeBlock);
  llvm::PHINode* phi =
      builder->CreatePHI(builder->getInt1Ty(), static_cast<unsigned>(incomings.size()), "enum.eq");
  for (const auto& [value, block] : incomings) {
    phi->addIncoming(value, block);
  }
  return phi;
}

auto Codegen::enumVariantConstant(lesma::Type* enumTy, unsigned variantIndex) -> llvm::Constant* {
  auto* st = llvm::cast<llvm::StructType>(getOrCreateLlvmType(enumTy));
  std::vector<llvm::Constant*> fields;
  fields.reserve(st->getNumElements());
  fields.push_back(llvm::ConstantInt::get(getOrCreateEnumTagLlvmType(enumTy), variantIndex));
  // No payload to hold: the payload storage is zero, as a fresh slot's would be.
  for (unsigned i = 1; i < st->getNumElements(); ++i) {
    fields.push_back(llvm::Constant::getNullValue(st->getElementType(i)));
  }
  return llvm::ConstantStruct::get(st, fields);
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
  if (variant->payloadTypes.empty()) {
    return std::make_unique<Value>("", enumTy, enumVariantConstant(enumTy, variantIndex));
  }
  auto* st = llvm::cast<llvm::StructType>(getOrCreateLlvmType(enumTy));
  llvm::Function* parent = builder->GetInsertBlock()->getParent();
  llvm::AllocaInst* slot = createAllocaInEntry(parent, st, "enum.wrap.slot");
  llvm::Value* tagPtr = builder->CreateStructGEP(st, slot, 0U, "enum.tag.ptr");
  llvm::Type* tagTy = getOrCreateEnumTagLlvmType(enumTy);
  builder->CreateStore(llvm::ConstantInt::get(tagTy, variantIndex), tagPtr);
  bool ownsPayload = false;
  if (!variant->payloadTypes.empty()) {
    llvm::Value* payPtr = builder->CreateStructGEP(st, slot, 1U, "enum.pay.ptr");
    Type* aggregatePayloadType = getEnumVariantAggregatePayloadType(enumTy, variantIndex);
    // A payload converted to its declared type; the enum holds a reference of its own to it.
    auto ownedPayload = [&](lesma::Value* value, Type* payloadTy) -> llvm::Value* {
      auto casted = cast(result, span, value, payloadTy);
      if (TypeUtils::containsArcManagedValue(payloadTy) && !casted->getArcOwnedValue()) {
        emitRetainLoadedValue(payloadTy, casted->getLlvmValue(), casted->getStoresFuncValuePair());
        ownsPayload = true;
      } else {
        ownsPayload = ownsPayload || casted->getArcOwnedValue();
      }
      return casted->getLlvmValue();
    };
    llvm::Value* payloadValue = nullptr;
    if (variant->payloadTypes.size() == 1U) {
      payloadValue = ownedPayload(payloadValues.front(), aggregatePayloadType);
    } else {
      payloadValue = llvm::UndefValue::get(getOrCreateLlvmType(aggregatePayloadType));
      for (size_t i = 0; i < payloadValues.size(); ++i) {
        llvm::Value* element = ownedPayload(payloadValues[i], variant->payloadTypes[i]);
        payloadValue = builder->CreateInsertValue(payloadValue, element, {static_cast<unsigned>(i)},
                                                  "enum.tuple.ins");
      }
    }
    llvm::Type* payloadStoredTy = getStoredAggregateFieldLlvmType(aggregatePayloadType);
    if (payloadStoredTy == getFuncValuePairLlvmType() &&
        payloadValue->getType() != payloadStoredTy) {
      payloadValue = emitClosurePairValue(payloadValue); // a function payload is its pair
    }
    if (payloadValue->getType() != payloadStoredTy) {
      if (theModule->getDataLayout().getTypeSizeInBits(payloadValue->getType()) !=
          theModule->getDataLayout().getTypeSizeInBits(payloadStoredTy)) {
        throw CodegenError(span, "Internal error: enum payload store type mismatch");
      }
      payloadValue = builder->CreateBitCast(payloadValue, payloadStoredTy, "enum.pay.cast");
    }
    builder->CreateStore(payloadValue, payPtr);
  }
  auto out = std::make_unique<lesma::Value>("", enumTy, builder->CreateLoad(st, slot, "enum.val"));
  out->setArcOwnedValue(ownsPayload);
  return out;
}

auto Codegen::getOptionalPayloadType(lesma::Type* type) const -> lesma::Type* {
  auto payloadMembers = TypeUtils::computeOptionalPayloadMembers(type);
  if (!payloadMembers.has_value()) {
    return nullptr;
  }
  if (payloadMembers->members.size() == 1U) {
    return payloadMembers->members.front();
  }
  auto payload = std::make_unique<Type>(BaseType::TY_UNION);
  payload->setDisplayName(payloadMembers->displayName);
  payload->setUnionMembers(std::move(payloadMembers->members));
  return const_cast<Codegen*>(this)->cacheType(std::move(payload));
}

auto Codegen::emitOptionalIsNull(lesma::Value* optional) -> llvm::Value* {
  lesma::Type* optionalType = optional->getType();
  std::optional<unsigned> const nullIndex = unionNullMemberIndex(optionalType);
  if (!nullIndex.has_value()) {
    return builder->getFalse();
  }
  llvm::Value* storage =
      spillToSlot(optional->getLlvmValue(), getOrCreateLlvmType(optionalType), "opt.cmp.slot");
  llvm::Value* tag = emitTagLoad(optionalType, storage, "opt.cmp.tag");
  return builder->CreateICmpEQ(tag, llvm::ConstantInt::get(tag->getType(), *nullIndex),
                               "opt.cmp.isnull");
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
  auto* payloadBlock = createBlock("opt.cmp.payload", parent);
  auto* nullBlock = createBlock("opt.cmp.null", parent);
  auto* mergeBlock = createBlock("opt.cmp.merge", parent);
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
  builder->CreateBr(mergeBlock);

  builder->SetInsertPoint(mergeBlock);
  llvm::PHINode* phi = builder->CreatePHI(builder->getInt1Ty(), 2U, "opt.cmp.result");
  phi->addIncoming(payloadResult, payloadIncoming);
  phi->addIncoming(nullResult, nullBlock);
  releaseOwnedTemporary(left);
  releaseOwnedTemporary(right);
  return makeBoolCompareResult(phi);
}

auto Codegen::classDeclaresOperator(lesma::Type* classTy, const std::string& operatorName) -> bool {
  lesma::Type* templateTy = templateOfSpecialization(classTy);
  auto declaredIn = [&](SymbolTable* table) -> bool {
    if (table == nullptr) {
      return false;
    }
    return llvm::any_of(table->functionsNamedInChain(operatorName), [&](Value* fn) -> bool {
      Type* owner = fn->getMemberDeclaredInClass();
      return owner != nullptr && (owner->isEqual(classTy) || owner->isEqual(templateTy) ||
                                  owner->getDisplayName() == templateTy->getDisplayName());
    });
  };
  return declaredIn(scope) || llvm::any_of(*importedScopes, [&](const auto& imported) -> bool {
           return declaredIn(imported.get());
         });
}

auto Codegen::declaresOperatorFor(const std::string& operatorName,
                                  const std::vector<lesma::Type*>& paramTypes) -> bool {
  // The operator is a method of the module declaring the class, which this one need not have
  // imported (the class reached it through another module); callMethodByName looks there too.
  auto declaredIn = [&](SymbolTable* table) -> bool {
    return table != nullptr && table->lookupFunction(operatorName, paramTypes) != nullptr;
  };
  return declaredIn(scope) || llvm::any_of(*importedScopes, [&](const auto& imported) -> bool {
           return declaredIn(imported.get());
         });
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
  llvm::Type* structTy = getOrCreateLlvmType(unionTy);
  llvm::Function* parent = builder->GetInsertBlock()->getParent();
  llvm::Value* leftSlot = spillToSlot(left->getLlvmValue(), structTy, "union.cmp.left");
  llvm::Value* rightSlot = spillToSlot(right->getLlvmValue(), structTy, "union.cmp.right");
  llvm::Value* leftTag = emitTagLoad(unionTy, leftSlot, "union.cmp.ltag");
  llvm::Value* rightTag = emitTagLoad(unionTy, rightSlot, "union.cmp.rtag");
  llvm::Type* tagTy = leftTag->getType();
  bool const isEqual = node->getOperator() == TokenType::EQUAL_EQUAL;

  auto* sameBlock = createBlock("union.cmp.same", parent);
  auto* differBlock = createBlock("union.cmp.differ", parent);
  auto* invalidBlock = createBlock("union.cmp.invalid", parent);
  auto* mergeBlock = createBlock("union.cmp.merge", parent);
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
    auto* caseBlock = createBlock("union.cmp.case", parent);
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
  lesma::Type* unionTy = value->getType();
  llvm::Type* unionLlvmTy = getOrCreateLlvmType(unionTy);
  getOrCreateLlvmType(narrowedType);
  if (value->getLlvmValue() == nullptr) {
    throw CodegenError({}, "Cannot narrow union value without lowered storage");
  }
  llvm::Value* storage = spillToSlot(value->getLlvmValue(), unionLlvmTy, tempName);
  // The payload is the union's only reference to it, so the narrowed value owns it exactly when
  // the union did (a call's +1 result: `d["k"]` after `d["k"] is str`). Dropping that ownership
  // leaked the payload, since nothing released the union temporary either.
  bool const ownsPayload = value->getArcOwnedValue();
  // A member read out of the union; a function member is a closure pair, as \p value's is.
  auto memberValue = [&](lesma::Type* memberTy) -> std::unique_ptr<Value> {
    auto member = std::make_unique<Value>("", memberTy,
                                          emitUnionPayloadLoadFromSlot(storage, unionTy, memberTy));
    member->setArcOwnedValue(ownsPayload);
    if (memberTy->is(BaseType::TY_FUNCTION)) {
      member->setStoresFuncValuePair(true);
      member->setCategory(ValueCategory::DIRECT_VALUE);
      member->setClosureCalleeUsesEnvParameter(value->getClosureCalleeUsesEnvParameter());
    }
    return member;
  };
  if (!narrowedType->is(BaseType::TY_UNION)) {
    if (!unionVariantIndexOf(unionTy, narrowedType).has_value()) {
      // `x is str` on an `any?`: no member is a `str`, the value is boxed in the `any` member.
      // Reading the payload as a `str` read the box's type info as the string.
      auto anyMember = llvm::find_if(unionTy->getUnionMembers(), [](Type* memberTy) -> bool {
        return memberTy->is(BaseType::TY_ANY);
      });
      if (anyMember != unionTy->getUnionMembers().end()) {
        auto boxed = memberValue(*anyMember);
        std::unique_ptr<lesma::Value> scratch;
        return cast(scratch, {}, boxed.get(), narrowedType);
      }
    }
    return memberValue(narrowedType);
  }
  auto* parentFn = builder->GetInsertBlock()->getParent();
  llvm::Type* narrowedStructTy = getOrCreateLlvmType(narrowedType);
  auto* narrowedSlot = createAllocaInEntry(parentFn, narrowedStructTy, tempName + ".slot");
  llvm::Value* tagVal = emitTagLoad(unionTy, storage, tempName + ".tag");
  auto* invalidBlock = createBlock(tempName + ".invalid", parentFn);
  auto* mergeBlock = createBlock(tempName + ".merge", parentFn);
  auto* switchInst =
      builder->CreateSwitch(tagVal, invalidBlock, narrowedType->getUnionMembers().size());
  for (Type* memberTy : narrowedType->getUnionMembers()) {
    auto sourceIndex = unionVariantIndexOf(unionTy, memberTy);
    auto narrowedIndex = unionVariantIndexOf(narrowedType, memberTy);
    if (!sourceIndex.has_value() || !narrowedIndex.has_value()) {
      continue;
    }
    auto* caseBlock = createBlock(tempName + ".case", parentFn);
    switchInst->addCase(
        llvm::cast<llvm::ConstantInt>(llvm::ConstantInt::get(tagVal->getType(), *sourceIndex)),
        caseBlock);
    builder->SetInsertPoint(caseBlock);
    // Re-tagged, not copied: the narrowed union takes over the payload's reference (if any).
    emitUnionWrapValueToSlot({}, memberValue(memberTy).get(), narrowedType, *narrowedIndex,
                             narrowedSlot, /*retainBorrowedPayload=*/false);
    builder->CreateBr(mergeBlock);
  }
  builder->SetInsertPoint(invalidBlock);
  builder->CreateUnreachable();
  builder->SetInsertPoint(mergeBlock);
  auto narrowed = std::make_unique<Value>(
      "", narrowedType, builder->CreateLoad(narrowedStructTy, narrowedSlot, tempName));
  narrowed->setArcOwnedValue(ownsPayload);
  return narrowed;
}

auto Codegen::emitUnionWrapValueToSlot(llvm::SMRange /*span*/, lesma::Value* val,
                                       lesma::Type* unionTy, unsigned variantIndex,
                                       llvm::Value* destSlot, bool retainBorrowedPayload)
    -> std::unique_ptr<lesma::Value> {
  llvm::Type* unionLlvmTy = getOrCreateLlvmType(unionTy);
  getOrCreateLlvmType(val->getType());
  llvm::Value* v = nullptr;
  if (nullablePointerUnionMember(unionTy) != nullptr) {
    // `{ptr}`: the object itself, or null for the `null` member.
    const auto& members = unionTy->getUnionMembers();
    bool const isNullMember =
        variantIndex < members.size() && members[variantIndex]->is(BaseType::TY_NULL);
    v = isNullMember ? llvm::ConstantPointerNull::get(builder->getPtrTy()) : val->getLlvmValue();
    if (v == nullptr || !v->getType()->isPointerTy()) {
      throw CodegenError({}, "Internal error: nullable pointer union payload is not a pointer");
    }
    builder->CreateStore(v, destSlot);
  } else {
    auto* st = llvm::cast<llvm::StructType>(unionLlvmTy);
    llvm::Value* tagPtr = builder->CreateStructGEP(st, destSlot, 0U, "union.tag.ptr");
    builder->CreateStore(llvm::ConstantInt::get(st->getElementType(0U), variantIndex), tagPtr);
    llvm::Value* payPtr = builder->CreateStructGEP(st, destSlot, 1U, "union.pay.ptr");
    llvm::Type* storedTy = getStoredAggregateFieldLlvmType(val->getType());
    llvm::Value* raw = val->getLlvmValue();
    if (storedTy == getFuncValuePairLlvmType()) {
      raw = emitClosurePairValue(raw); // a function member is stored as its closure pair
    }
    v = coerceToStorageType(raw, storedTy, /*isSigned=*/true, "union.pay");
    if (v == nullptr) {
      throw CodegenError({}, "Internal error: union payload store type mismatch");
    }
    builder->CreateStore(v, payPtr);
  }
  bool ownsWrappedPayload = val->getArcOwnedValue();
  if (retainBorrowedPayload && !ownsWrappedPayload &&
      TypeUtils::containsArcManagedValue(val->getType())) {
    emitRetainLoadedValue(val->getType(), v, false);
    ownsWrappedPayload = true;
  }
  auto out = std::make_unique<lesma::Value>(
      "", unionTy, builder->CreateLoad(unionLlvmTy, destSlot, "union.val"));
  out->setArcOwnedValue(ownsWrappedPayload);
  return out;
}

auto Codegen::emitUnionWrapValue(llvm::SMRange span, lesma::Value* val, lesma::Type* unionTy,
                                 unsigned variantIndex) -> std::unique_ptr<lesma::Value> {
  llvm::AllocaInst* slot = createAllocaInEntry(builder->GetInsertBlock()->getParent(),
                                               getOrCreateLlvmType(unionTy), "union.wrap.slot");
  return emitUnionWrapValueToSlot(span, val, unionTy, variantIndex, slot,
                                  /*retainBorrowedPayload=*/!borrowUnionWrapPayloads);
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
  llvm::GlobalVariable* gv = theModule->getGlobalVariable(globalName, true);
  if (gv == nullptr) {
    auto* typeInfoTy =
        llvm::StructType::getTypeByName(theModule->getContext(), "lesma.any.typeinfo");
    if (typeInfoTy == nullptr) {
      typeInfoTy = llvm::StructType::create(theModule->getContext(),
                                            {builder->getPtrTy(), builder->getPtrTy()},
                                            "lesma.any.typeinfo");
    }
    llvm::Constant* retainFn = getOrCreateArcStorageRetainFunction(type);
    llvm::Constant* releaseFn = getOrCreateArcStorageReleaseFunction(type);
    auto* init = llvm::ConstantStruct::get(typeInfoTy, {retainFn, releaseFn});
    gv = new llvm::GlobalVariable(*theModule, typeInfoTy, true,
                                  llvm::GlobalValue::LinkOnceODRLinkage, init, globalName);
    gv->setAlignment(theModule->getDataLayout().getABITypeAlign(typeInfoTy));
  }
  anyTypeInfoGlobals[typeName] = gv;
  return gv;
}

auto Codegen::resolveBuiltinStrClass() -> lesma::Type* {
  auto loweredStrIn = [](SymbolTable* table) -> lesma::Type* {
    Value* sym = table != nullptr ? table->lookupStruct("str") : nullptr;
    return sym != nullptr && sym->getType() != nullptr && sym->getType()->isBuiltinStringClass() &&
                   sym->getType()->getLlvmType() != nullptr
               ? sym->getType()
               : nullptr;
  };
  if (lesma::Type* resolved = loweredStrIn(scope); resolved != nullptr) {
    return resolved;
  }
  for (const auto& importedScope : *importedScopes) {
    if (lesma::Type* resolved = loweredStrIn(importedScope.get()); resolved != nullptr) {
      return resolved;
    }
  }
  return nullptr;
}

auto Codegen::emitAnyTypeInfoPtr(lesma::Type* type) -> llvm::Value* {
  lesma::Type* canonicalType = isLesmaPtrToClass(type) ? type->getElementType() : type;
  if (canonicalType != nullptr && canonicalType->isBuiltinStringClass()) {
    if (lesma::Type* resolved = resolveBuiltinStrClass(); resolved != nullptr) {
      canonicalType = resolved;
    }
  }
  return getOrCreateAnyTypeInfoGlobal(canonicalType);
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
  // A `str` matches both its boxed class and `cstr`, whichever module's `str` made the box.
  auto orMatches = [&](lesma::Type* other, const char* cmpSuffix, const char* orSuffix) -> void {
    match = builder->CreateOr(
        match, builder->CreateICmpEQ(typeInfo, emitAnyTypeInfoPtr(other), name + cmpSuffix),
        name + orSuffix);
  };
  auto isStrClassSymbol = [](Value* strSymbol) -> bool {
    return strSymbol != nullptr && strSymbol->getType() != nullptr &&
           strSymbol->getType()->isBuiltinStringClass();
  };
  lesma::Type* canonicalCandidate =
      isLesmaPtrToClass(candidate) ? candidate->getElementType() : candidate;
  if (canonicalCandidate->isBuiltinStringClass()) {
    orMatches(types.primitive(BaseType::TY_STRING, builder->getPtrTy()), ".string.compat",
              ".string.box");
    if (Value* strSymbol = scope->lookupStruct("str"); isStrClassSymbol(strSymbol)) {
      orMatches(strSymbol->getType(), ".string.import.compat", ".string.import");
    }
    for (const auto& importedScope : *importedScopes) {
      if (importedScope == nullptr) {
        continue;
      }
      if (Value* strSymbol = importedScope->lookupStruct("str"); isStrClassSymbol(strSymbol)) {
        orMatches(strSymbol->getType(), ".string.import.compat", ".string.import");
      }
    }
  } else if (canonicalCandidate->is(BaseType::TY_STRING)) {
    Value* strSymbol = scope->lookupStruct("str");
    for (const auto& importedScope : *importedScopes) {
      if (strSymbol != nullptr) {
        break;
      }
      if (importedScope != nullptr) {
        strSymbol = importedScope->lookupStruct("str");
      }
    }
    if (isStrClassSymbol(strSymbol)) {
      orMatches(strSymbol->getType(), ".string.class.compat", ".string.class");
    }
  }
  return match;
}

auto Codegen::emitBoxToAny(llvm::SMRange span, lesma::Value* value, lesma::Type* anyType)
    -> std::unique_ptr<lesma::Value> {
  if (value == nullptr || value->getType() == nullptr || anyType == nullptr) {
    throw CodegenError(span, "Cannot box invalid value as any");
  }
  lesma::Type* valueType = value->getType();
  if (valueType->is(BaseType::TY_ANY)) {
    return std::make_unique<Value>(*value);
  }

  getOrCreateLlvmType(anyType);

  llvm::Type* storageTy = nullptr;
  llvm::Value* storageValue = value->getLlvmValue();
  if (valueType->is(BaseType::TY_FUNCTION)) {
    auto* pairTy = getFuncValuePairLlvmType();
    storageTy = pairTy;
    if (value->getStoresFuncValuePair()) {
      if (storageValue != nullptr && storageValue->getType()->isPointerTy()) {
        storageValue = builder->CreateLoad(pairTy, storageValue, "any.fnpair.load");
      }
    } else {
      llvm::Constant* nullPtr = llvm::ConstantPointerNull::get(builder->getPtrTy());
      llvm::Value* pair = llvm::UndefValue::get(pairTy);
      pair = builder->CreateInsertValue(pair, storageValue != nullptr ? storageValue : nullPtr,
                                        {0U}, "any.fnpair.code");
      pair = builder->CreateInsertValue(pair, nullPtr, {1U}, "any.fnpair.env");
      storageValue =
          builder->CreateInsertValue(pair, builder->getFalse(), {2U}, "any.fnpair.uses_env");
    }
  } else {
    storageTy = getStoredAggregateFieldLlvmType(valueType);
  }
  if (storageTy != nullptr && storageValue != nullptr) {
    storageValue = coerceToStorageType(storageValue, storageTy, valueType->isSigned(), "any.box");
  }
  if (storageTy == nullptr || storageValue == nullptr) {
    throw CodegenError(span, "Cannot box value of type {} as any", valueType->toString());
  }

  auto* allocSize =
      builder->getInt64(theModule->getDataLayout().getTypeAllocSize(storageTy).getFixedValue());
  llvm::Value* payloadPtr =
      emitArcAlloc(allocSize, getOrCreateArcPayloadDestroyFunction(valueType), "any.payload");
  builder->CreateStore(storageValue, payloadPtr);
  if (!value->getArcOwnedValue() && TypeUtils::containsArcManagedValue(valueType)) {
    auto* retainFn = getOrCreateArcStorageRetainFunction(valueType);
    auto* retainTy = llvm::FunctionType::get(builder->getVoidTy(), {builder->getPtrTy()}, false);
    builder->CreateCall(retainTy, retainFn, {payloadPtr});
  }

  llvm::Value* anyAgg = llvm::UndefValue::get(anyType->getLlvmType());
  anyAgg =
      builder->CreateInsertValue(anyAgg, emitAnyTypeInfoPtr(valueType), {0U}, "any.box.typeinfo");
  anyAgg = builder->CreateInsertValue(anyAgg, payloadPtr, {1U}, "any.box.payload");
  auto out = std::make_unique<Value>("", anyType, anyAgg);
  out->setArcOwnedValue(true);
  return out;
}

auto Codegen::emitAnyCastFailure(llvm::BasicBlock* failBlock) -> void {
  builder->SetInsertPoint(failBlock);
  emitRuntimeStderrMessage("Runtime cast from any failed\n");
  emitExit(1);
  builder->CreateUnreachable();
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
  llvm::Function* parentFn = builder->GetInsertBlock()->getParent();
  // The payload read as a \p type (a function is stored as its closure pair).
  auto payloadAs = [&](lesma::Type* type) -> std::unique_ptr<Value> {
    auto out = std::make_unique<Value>(
        "", type,
        builder->CreateLoad(getStoredAggregateFieldLlvmType(type), payloadPtr, "any.unbox.value"));
    if (type->is(BaseType::TY_FUNCTION)) {
      out->setStoresFuncValuePair(true);
      out->setCategory(ValueCategory::DIRECT_VALUE);
    }
    return out;
  };
  Type* canonicalTargetType =
      isLesmaPtrToClass(targetType) ? targetType->getElementType() : targetType;
  if (canonicalTargetType->isBuiltinStringClass()) {
    if (lesma::Type* resolved = resolveBuiltinStrClass(); resolved != nullptr) {
      canonicalTargetType = resolved;
    }
    // A `str` box holds the object; a boxed `cstr` is wrapped into a new `str`.
    auto* cstrType = types.primitive(BaseType::TY_STRING, builder->getPtrTy());
    llvm::Value* stringCompatMatch =
        emitAnyTypeInfoMatches(typeInfo, canonicalTargetType, "any.str.compat");
    llvm::Value* cstrMatch =
        builder->CreateICmpEQ(typeInfo, emitAnyTypeInfoPtr(cstrType), "any.str.cstr");
    llvm::Value* exactStringMatch =
        builder->CreateAnd(stringCompatMatch, builder->CreateNot(cstrMatch), "any.str.exact");
    auto* exactBlock = createBlock("any.str.exact", parentFn);
    auto* cstrBlock = createBlock("any.str.cstr", parentFn);
    auto* failBlock = createBlock("any.str.fail", parentFn);
    auto* mergeBlock = createBlock("any.str.merge", parentFn);
    builder->CreateCondBr(exactStringMatch, exactBlock, cstrBlock);

    builder->SetInsertPoint(exactBlock);
    llvm::Value* exactLoaded =
        builder->CreateLoad(builder->getPtrTy(), payloadPtr, "any.str.exact.value");
    builder->CreateBr(mergeBlock);

    builder->SetInsertPoint(cstrBlock);
    auto* cstrOkBlock = createBlock("any.str.cstr.ok", parentFn);
    builder->CreateCondBr(cstrMatch, cstrOkBlock, failBlock);

    builder->SetInsertPoint(cstrOkBlock);
    llvm::Value* loadedCstr =
        builder->CreateLoad(builder->getPtrTy(), payloadPtr, "any.str.cstr.value");
    auto boxedString = emitBoxedStrWithCstrField(span, loadedCstr, canonicalTargetType);
    builder->CreateBr(mergeBlock);
    llvm::BasicBlock* cstrDone = builder->GetInsertBlock();

    emitAnyCastFailure(failBlock);

    builder->SetInsertPoint(mergeBlock);
    llvm::PHINode* phi = builder->CreatePHI(builder->getPtrTy(), 2U, "any.str.value");
    phi->addIncoming(exactLoaded, exactBlock);
    phi->addIncoming(boxedString->getLlvmValue(), cstrDone);
    return std::make_unique<Value>("", canonicalTargetType, phi);
  }
  if (targetType->is(BaseType::TY_UNION)) {
    llvm::Type* unionStructTy = getOrCreateLlvmType(targetType);
    auto* unionSlot = createAllocaInEntry(parentFn, unionStructTy, "any.union.slot");
    llvm::BasicBlock* failBlock = createBlock("any.unbox.fail", parentFn);
    llvm::BasicBlock* mergeBlock = createBlock("any.unbox.merge", parentFn);

    llvm::BasicBlock* currentBlock = builder->GetInsertBlock();
    const auto& members = targetType->getUnionMembers();
    for (unsigned idx = 0; idx < members.size(); ++idx) {
      Type* member = members[idx];
      if (member == nullptr) {
        continue;
      }
      llvm::BasicBlock* matchBlock = createBlock("any.unbox.match", parentFn);
      llvm::BasicBlock* nextBlock = createBlock("any.unbox.next", parentFn);
      builder->SetInsertPoint(currentBlock);
      llvm::Value* memberMatch = emitAnyTypeInfoMatches(typeInfo, member, "any.union.match");
      builder->CreateCondBr(memberMatch, matchBlock, nextBlock);

      builder->SetInsertPoint(matchBlock);
      emitUnionWrapValueToSlot(span, payloadAs(member).get(), targetType, idx, unionSlot);
      builder->CreateBr(mergeBlock);
      currentBlock = nextBlock;
    }

    builder->SetInsertPoint(currentBlock);
    builder->CreateBr(failBlock);
    emitAnyCastFailure(failBlock);

    builder->SetInsertPoint(mergeBlock);
    llvm::Value* unionValue = builder->CreateLoad(unionStructTy, unionSlot, "any.union.value");
    auto out = std::make_unique<Value>("", targetType, unionValue);
    // Each arm retained the payload it wrapped (the box keeps its own reference): the union owns
    // it. Without this, `let u = boxed as Node | null` retained it once more and leaked it.
    out->setArcOwnedValue(TypeUtils::containsArcManagedValue(targetType));
    return out;
  }

  llvm::Value* typeMatch = emitAnyTypeInfoMatches(typeInfo, targetType, "any.is");
  auto* okBlock = createBlock("any.unbox.ok", parentFn);
  auto* failBlock = createBlock("any.unbox.fail", parentFn);
  builder->CreateCondBr(typeMatch, okBlock, failBlock);
  emitAnyCastFailure(failBlock);

  builder->SetInsertPoint(okBlock);
  return payloadAs(targetType);
}

auto Codegen::emitAnyIsCheck(llvm::SMRange span, lesma::Value* value, lesma::Type* testType,
                             bool negate) -> std::unique_ptr<lesma::Value> {
  if (value == nullptr || value->getType() == nullptr || !value->getType()->is(BaseType::TY_ANY) ||
      testType == nullptr) {
    throw CodegenError(span, "Cannot evaluate `is` on invalid any value");
  }
  if (testType->is(BaseType::TY_ANY)) {
    return makeBoolCompareResult(builder->getInt1(!negate));
  }
  llvm::Value* anyValue = value->getLlvmValue();
  if (anyValue == nullptr) {
    throw CodegenError(span, "Cannot evaluate `is` on any without lowered value");
  }
  if (anyValue->getType()->isPointerTy()) {
    anyValue = builder->CreateLoad(value->getType()->getLlvmType(), anyValue, "any.is.load");
  }
  llvm::Value* typeInfo = builder->CreateExtractValue(anyValue, {0U}, "any.is.typeinfo");
  llvm::Value* cmp = emitAnyTypeInfoMatches(typeInfo, testType, "any.is.cmp");
  return makeBoolCompareResult(negate ? builder->CreateNot(cmp) : cmp);
}

auto Codegen::visit(const CastOp* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  setDebugLoc(node->getSpan());
  auto expr = node->getExpression()->accept(*this);
  auto* castType = (result = node->getType()->accept(*this))->getType();
  setDebugLoc(node->getSpan());
  return cast(result, node->getSpan(), expr.get(), castType);
}

auto Codegen::visit(const IsOp* node) -> std::unique_ptr<lesma::Value> {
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
  bool const negate = node->getOperator() == TokenType::IS_NOT;

  if (leftType != nullptr && leftType->is(BaseType::TY_ANY)) {
    return emitAnyIsCheck(node->getSpan(), leftOwner.get(), rightType, negate);
  }

  if (leftType != nullptr && leftType->is(BaseType::TY_UNION)) {
    auto idxOpt = unionVariantIndexOf(leftType, rightType);
    const auto& members = leftType->getUnionMembers();
    auto anyIt = llvm::find_if(members, [](Type* member) -> bool {
      return member != nullptr && (member->is(BaseType::TY_ANY) || member->toString() == "any");
    });
    if (!idxOpt.has_value() && anyIt == members.end()) {
      throw CodegenError(node->getSpan(), "`is` type is not a member of the union value type");
    }
    llvm::Function* parent = builder->GetInsertBlock()->getParent();
    llvm::Value* unionPtr =
        spillToSlot(leftOwner->getLlvmValue(), getOrCreateLlvmType(leftType), "union.is.slot");
    llvm::Value* tagVal = emitTagLoad(leftType, unionPtr, "union.is.tag");
    auto tagIs = [&](std::size_t index) -> llvm::Value* {
      return builder->CreateICmpEQ(tagVal, llvm::ConstantInt::get(tagVal->getType(), index));
    };
    llvm::Value* cmp = idxOpt.has_value() ? tagIs(*idxOpt) : builder->getFalse();
    if (anyIt != members.end()) {
      // An `any` member may hold the tested type too.
      llvm::Value* anyCmp = tagIs(anyIt - members.begin());
      if (!rightType->is(BaseType::TY_ANY)) {
        llvm::BasicBlock* activeBlock = createBlock("union.is.any.active", parent);
        llvm::BasicBlock* inactiveBlock = createBlock("union.is.any.inactive", parent);
        llvm::BasicBlock* mergeBlock = createBlock("union.is.any.merge", parent);
        builder->CreateCondBr(anyCmp, activeBlock, inactiveBlock);

        builder->SetInsertPoint(activeBlock);
        auto anyValue = std::make_unique<lesma::Value>(
            "", *anyIt, emitUnionPayloadLoadFromSlot(unionPtr, leftType, *anyIt));
        auto anyCheck = emitAnyIsCheck(node->getSpan(), anyValue.get(), rightType, false);
        llvm::BasicBlock* activeIncoming = builder->GetInsertBlock();
        builder->CreateBr(mergeBlock);

        builder->SetInsertPoint(inactiveBlock);
        builder->CreateBr(mergeBlock);

        builder->SetInsertPoint(mergeBlock);
        auto* phi = builder->CreatePHI(builder->getInt1Ty(), 2U, "union.is.any.phi");
        phi->addIncoming(anyCheck->getLlvmValue(), activeIncoming);
        phi->addIncoming(builder->getFalse(), inactiveBlock);
        anyCmp = phi;
      }
      cmp = idxOpt.has_value() ? builder->CreateOr(cmp, anyCmp, "union.is.any.or") : anyCmp;
    }
    return makeBoolCompareResult(negate ? builder->CreateNot(cmp) : cmp);
  }

  if (isLesmaPtrToClass(leftType)) {
    leftType = leftType->getElementType();
  }
  if (isLesmaPtrToClass(rightType)) {
    rightType = rightType->getElementType();
  }
  setDebugLoc(node->getSpan());
  bool typesEqual = leftType != nullptr && leftType->isEqual(rightType);
  if (!typesEqual && leftType != nullptr && leftType->getBaseType() == rightType->getBaseType() &&
      TypeUtils::isNominalTypeForIdentity(leftType)) {
    typesEqual = leftType->toString() == rightType->toString();
  }
  return makeBoolCompareResult(builder->getInt1(typesEqual != negate));
}

auto Codegen::cast(std::unique_ptr<lesma::Value>& result, llvm::SMRange span, lesma::Value* val,
                   lesma::Type* type) -> std::unique_ptr<lesma::Value> {
  if (type == nullptr || val == nullptr || val->getType() == nullptr) {
    return CodegenTypeUtils::cast(span, val, type, builder.get());
  }
  lesma::Type* fromType = val->getType();
  if (type->is(BaseType::TY_VOID) && fromType->is(BaseType::TY_VOID)) {
    // A `void` value stored or passed (`Box<void>.put(f())`): the empty struct, also for the
    // result of a call to a function without one.
    return std::make_unique<lesma::Value>("", type, voidValueConstant());
  }
  // Every function value is the same closure pair at run time, so converting between function
  // types the typechecker accepted (e.g. `func() -> *str` for `func() -> T`, T = str) is free.
  if (type->is(BaseType::TY_FUNCTION) && fromType->is(BaseType::TY_FUNCTION) && fromType != type) {
    auto out = std::make_unique<lesma::Value>(*val);
    out->setType(type);
    return out;
  }
  if (type->is(BaseType::TY_ANY)) {
    return emitBoxToAny(span, val, type);
  }
  if (type->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
    if (lesma::Type* actualType = classAsPointerType(fromType); isLesmaPtrToClass(actualType)) {
      auto out = std::make_unique<lesma::Value>(
          "", type, emitBoxClassToExistential(type, actualType, val->getLlvmValue()));
      out->setArcOwnedValue(val->getArcOwnedValue());
      return out;
    }
  }
  if (type->is(BaseType::TY_UNION)) {
    // An integer of another width (`let level: uint8? = 3`, as `let level: uint8 = 3`): converted
    // to the union's integer member first, when it has exactly one.
    std::unique_ptr<lesma::Value> narrowed;
    if (fromType->is(BaseType::TY_INT) && !unionVariantIndexOf(type, fromType).has_value()) {
      lesma::Type* integerMember = nullptr;
      unsigned integerMembers = 0;
      for (lesma::Type* member : type->getUnionMembers()) {
        if (member != nullptr && member->is(BaseType::TY_INT)) {
          integerMember = member;
          ++integerMembers;
        }
      }
      if (integerMembers == 1U) {
        narrowed = CodegenTypeUtils::cast(span, val, integerMember, builder.get());
        val = narrowed.get();
      }
    }
    if (auto wrapped = castToUnion(result, span, val, type); wrapped != nullptr) {
      return wrapped;
    }
  }
  if (fromType->is(BaseType::TY_ANY) && !type->is(BaseType::TY_ANY)) {
    return emitUnboxFromAny(span, val, type);
  }
  return CodegenTypeUtils::cast(span, val, type, builder.get());
}

auto Codegen::unionArmAccepts(std::unique_ptr<lesma::Value>& result, lesma::Type* from,
                              lesma::Type* to) -> bool {
  if (from == nullptr || to == nullptr) {
    return false;
  }
  auto isNominalPtr = [](lesma::Type* t) -> bool {
    return t->is(BaseType::TY_PTR) && t->getElementType() != nullptr &&
           t->getElementType()->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM});
  };
  if (isNominalPtr(from) || isNominalPtr(to)) {
    auto pointee = [](lesma::Type* t) -> lesma::Type* {
      return t->is(BaseType::TY_PTR) && t->getElementType() != nullptr ? t->getElementType() : t;
    };
    return unionArmAccepts(result, pointee(from), pointee(to));
  }
  if (from->isEqual(to)) {
    return true;
  }
  if (to->is(BaseType::TY_UNION)) {
    return llvm::any_of(to->getUnionMembers(), [&](Type* member) -> bool {
      return unionArmAccepts(result, from, member);
    });
  }
  if (from->is(BaseType::TY_UNION)) {
    return llvm::all_of(from->getUnionMembers(),
                        [&](Type* member) -> bool { return unionArmAccepts(result, member, to); });
  }
  if (!from->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM}) ||
      !to->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM})) {
    return false;
  }
  // Two specializations of one generic template whose type arguments are accepted in turn.
  Type* fromTemplate = templateOfSpecialization(from);
  Type* toTemplate = templateOfSpecialization(to);
  if (!fromTemplate->isEqual(toTemplate)) {
    auto baseName = [](lesma::Type* nominal) -> std::string {
      const std::string& displayName = nominal->getDisplayName();
      return displayName.substr(0U, displayName.find('<'));
    };
    std::string const fromName = baseName(fromTemplate);
    if (fromName.empty() || fromName != baseName(toTemplate)) {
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
  return llvm::all_of(genericNames, [&](const std::string& genericName) -> bool {
    auto fromArgIt = fromEnv->find(genericName);
    auto toArgIt = toEnv->find(genericName);
    return fromArgIt != fromEnv->end() && toArgIt != toEnv->end() &&
           unionArmAccepts(result, fromArgIt->second, toArgIt->second);
  });
}

auto Codegen::castToUnion(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                          lesma::Value* val, lesma::Type* type) -> std::unique_ptr<lesma::Value> {
  lesma::Type* fromType = val->getType();
  const auto& mem = type->getUnionMembers();
  if (fromType->is(BaseType::TY_UNION)) {
    // Widening: every member of the source is a member of the destination.
    const auto& fromMembers = fromType->getUnionMembers();
    std::vector<unsigned> destIdxPerFrom;
    destIdxPerFrom.reserve(fromMembers.size());
    for (Type* fm : fromMembers) {
      auto dest = unionVariantIndexOf(type, fm);
      if (!dest.has_value()) {
        break;
      }
      destIdxPerFrom.push_back(*dest);
    }
    if (!fromMembers.empty() && destIdxPerFrom.size() == fromMembers.size()) {
      llvm::Type* fromSt = getOrCreateLlvmType(fromType);
      llvm::Type* destSt = getOrCreateLlvmType(type);
      llvm::Value* agg = val->getLlvmValue();
      llvm::Function* func = builder->GetInsertBlock()->getParent();
      llvm::AllocaInst* srcSlot = createAllocaInEntry(func, fromSt, "union.widen.src");
      builder->CreateStore(agg, srcSlot);
      llvm::AllocaInst* wrapSlot = createAllocaInEntry(func, destSt, "union.widen.wrap");
      llvm::BasicBlock* mergeBB = createBlock("union.widen.merge", func);
      llvm::BasicBlock* defaultBB = createBlock("union.widen.badtag", func);

      llvm::Value* tagVal = emitUnionTagFromValue(fromType, agg, "union.widen.tag");
      auto* sw =
          builder->CreateSwitch(tagVal, defaultBB, static_cast<unsigned>(fromMembers.size()));
      std::vector<std::pair<llvm::Value*, llvm::BasicBlock*>> phiIncomings;
      phiIncomings.reserve(fromMembers.size());
      for (unsigned i = 0; i < fromMembers.size(); ++i) {
        llvm::BasicBlock* caseBB = createBlock("union.widen.case." + std::to_string(i), func);
        sw->addCase(llvm::cast<llvm::ConstantInt>(llvm::ConstantInt::get(tagVal->getType(), i)),
                    caseBB);
        builder->SetInsertPoint(caseBB);
        auto tmp = std::make_unique<lesma::Value>(
            "", fromMembers[i], emitUnionPayloadLoadFromSlot(srcSlot, fromType, fromMembers[i]));
        auto wrapped =
            emitUnionWrapValueToSlot(span, tmp.get(), type, destIdxPerFrom[i], wrapSlot, false);
        builder->CreateBr(mergeBB);
        phiIncomings.emplace_back(wrapped->getLlvmValue(), caseBB);
      }

      builder->SetInsertPoint(defaultBB);
      builder->CreateUnreachable();

      builder->SetInsertPoint(mergeBB);
      llvm::PHINode* phi =
          builder->CreatePHI(destSt, static_cast<unsigned>(phiIncomings.size()), "union.widen.out");
      for (auto const& [value, block] : phiIncomings) {
        phi->addIncoming(value, block);
      }
      auto out = std::make_unique<lesma::Value>("", type, phi);
      // The arms move the source's payload references into the widened union without retaining
      // them, so it owns them exactly when the source did (e.g. a call's +1 result). Dropping
      // that made the store retain once more and leak.
      out->setArcOwnedValue(val->getArcOwnedValue());
      return out;
    }
  }
  for (unsigned i = 0; i < mem.size(); ++i) {
    Type* memI = mem[i];
    if (memI == nullptr) {
      continue;
    }
    if (fromType->isEqual(memI)) {
      return emitUnionWrapValue(span, val, type, i);
    }
    // An object into the arm of a trait its class implements (`Shape?`).
    if (lesma::Type* classPtr = classAsPointerType(fromType);
        memI->is(BaseType::TY_TRAIT_EXISTENTIAL) && isLesmaPtrToClass(classPtr) &&
        classPtr->getElementType()->declaresImplOf(memI->getDisplayName())) {
      auto boxed = cast(result, span, val, memI);
      return emitUnionWrapValue(span, boxed.get(), type, i);
    }
    if (unionArmAccepts(result, fromType, memI)) {
      // Nominal values use pointer ABI; reuse the existing handle and retag it with the
      // destination union arm type that type-checking already proved assignable.
      getOrCreateLlvmType(memI);
      auto tmp = std::make_unique<lesma::Value>("", memI, val->getLlvmValue());
      // Same handle, same ownership: dropping it made `return a + b` (a `str | int` return)
      // retain the concatenation again and leak it.
      tmp->setArcOwnedValue(val->getArcOwnedValue());
      return emitUnionWrapValue(span, tmp.get(), type, i);
    }
    if (memI->is(BaseType::TY_ANY) && !fromType->is(BaseType::TY_NULL)) {
      auto boxed = emitBoxToAny(span, val, memI);
      return emitUnionWrapValue(span, boxed.get(), type, i);
    }
  }
  return nullptr;
}
