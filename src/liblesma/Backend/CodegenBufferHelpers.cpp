#include <algorithm>
#include <string>

#include <llvm/ADT/STLExtras.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/MDBuilder.h>
#include <llvm/Support/Casting.h>

#include "Codegen.h"

#include "liblesma/Backend/CodegenError.h"
#include "liblesma/Backend/CodegenRuntimeNames.h"
#include "liblesma/Backend/MangleUtils.h"
#include "liblesma/Symbol/Type.h"
#include "liblesma/Symbol/TypeUtils.h"
#include "liblesma/Symbol/Value.h"

using namespace lesma;
using namespace llvm;

auto Codegen::isLesmaTypeReadyForArcTypeMangling(lesma::Type* type) -> bool {
  if (type == nullptr) {
    return false;
  }
  if (type->is(BaseType::TY_GENERIC) || type->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
    return true;
  }
  if (type->getLlvmType() == nullptr) {
    return false;
  }
  auto fieldReady = [](Field* field) -> bool {
    return field != nullptr && isLesmaTypeReadyForArcTypeMangling(field->type);
  };
  switch (type->getBaseType()) {
  case BaseType::TY_ARRAY:
  case BaseType::TY_PTR:
    return isLesmaTypeReadyForArcTypeMangling(type->getElementType());
  case BaseType::TY_FUNCTION:
  case BaseType::TY_TUPLE:
    return std::ranges::all_of(type->getFields(), fieldReady);
  case BaseType::TY_ENUM:
    return llvm::isa<llvm::StructType>(type->getLlvmType()) &&
           std::ranges::all_of(type->getEnumVariants(), [](EnumVariant* variant) -> bool {
             return variant != nullptr &&
                    std::ranges::all_of(variant->payloadTypes, isLesmaTypeReadyForArcTypeMangling);
           });
  case BaseType::TY_CLASS:
    return llvm::isa<llvm::StructType>(type->getLlvmType());
  case BaseType::TY_UNION:
    return std::ranges::all_of(type->getUnionMembers(), isLesmaTypeReadyForArcTypeMangling);
  case BaseType::TY_IMPORT:
  case BaseType::TY_INVALID:
    return false;
  default:
    return true;
  }
}

auto Codegen::getOrCreateListStructType(lesma::Type* listType) -> llvm::StructType* {
  std::string typeName = "lesma.list";
  if (listType != nullptr && listType->getElementType() != nullptr) {
    getOrCreateLlvmType(listType->getElementType());
    typeName += "." + MangleUtils::getTypeMangledName({}, listType->getElementType());
  }
  llvm::StructType*& structType = listStructTypes[typeName];
  if (structType == nullptr) {
    structType = getOrCreateSharedStruct(
        typeName, {builder->getPtrTy(), builder->getInt64Ty(), builder->getInt64Ty()});
  }
  return structType;
}

auto Codegen::getListElementAllocSize(llvm::Type* storedType) -> uint64_t {
  // A zero-size element (`void`) still takes a byte: no list allocates zero bytes, which some
  // allocators answer with a pointer another thread cannot free.
  return std::max<uint64_t>(theModule->getDataLayout().getTypeAllocSize(storedType).getFixedValue(),
                            1U);
}

auto Codegen::getListStoredElementType(lesma::Type* listType) -> llvm::Type* {
  auto* elementType = listType->getElementType();
  if (elementType != nullptr && elementType->is(BaseType::TY_CLASS)) {
    return builder->getPtrTy();
  }
  if (elementType != nullptr && elementType->is(BaseType::TY_FUNCTION)) {
    return getFuncValuePairLlvmType(); // see getStoredAggregateFieldLlvmType
  }
  return getValueLlvmType(elementType);
}

auto Codegen::getListStoredElementValue(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                                        lesma::Value* value, lesma::Type* elementType,
                                        bool& ownsResult) -> llvm::Value* {
  if (elementType != nullptr && elementType->is(BaseType::TY_CLASS)) {
    ownsResult = value->getArcOwnedValue();
    return value->getLlvmValue();
  }
  if (elementType != nullptr && elementType->is(BaseType::TY_FUNCTION) &&
      value->getLlvmValue() != nullptr) {
    ownsResult = value->getArcOwnedValue();
    return emitClosurePairValue(value->getLlvmValue());
  }
  auto castVal = cast(result, span, value, elementType);
  ownsResult = castVal->getArcOwnedValue();
  return castVal->getLlvmValue();
}

auto Codegen::runtimeFunction(std::string_view name, llvm::Type* returnType,
                              llvm::ArrayRef<llvm::Type*> params) -> llvm::FunctionCallee {
  return theModule->getOrInsertFunction(name, llvm::FunctionType::get(returnType, params, false));
}

auto Codegen::emitMalloc(llvm::Value* size, const llvm::Twine& name) -> llvm::Value* {
  llvm::FunctionCallee callee =
      runtimeFunction(codegen::runtime::MALLOC, builder->getPtrTy(), {builder->getInt64Ty()});
  if (auto* fn = llvm::dyn_cast<llvm::Function>(callee.getCallee())) {
    if (!fn->hasFnAttribute(llvm::Attribute::NoUnwind)) {
      fn->addFnAttr(llvm::Attribute::NoUnwind);
      fn->addFnAttr(llvm::Attribute::getWithAllocKind(
          theModule->getContext(), llvm::AllocFnKind::Alloc | llvm::AllocFnKind::Uninitialized));
      fn->addFnAttr(llvm::Attribute::getWithAllocSizeArgs(theModule->getContext(), 0U, std::nullopt));
      fn->addRetAttr(llvm::Attribute::NoAlias);
    }
  }
  return builder->CreateCall(callee, {size}, name);
}

auto Codegen::emitRealloc(llvm::Value* ptr, llvm::Value* size, const llvm::Twine& name)
    -> llvm::Value* {
  llvm::FunctionCallee callee = runtimeFunction(codegen::runtime::REALLOC, builder->getPtrTy(),
                                                {builder->getPtrTy(), builder->getInt64Ty()});
  if (auto* fn = llvm::dyn_cast<llvm::Function>(callee.getCallee())) {
    if (!fn->hasFnAttribute(llvm::Attribute::NoUnwind)) {
      fn->addFnAttr(llvm::Attribute::NoUnwind);
      fn->addFnAttr(llvm::Attribute::getWithAllocKind(theModule->getContext(),
                                                      llvm::AllocFnKind::Realloc));
      fn->addFnAttr(llvm::Attribute::getWithAllocSizeArgs(theModule->getContext(), 1U, std::nullopt));
      fn->addRetAttr(llvm::Attribute::NoAlias);
    }
  }
  return builder->CreateCall(callee, {ptr, size}, name);
}

auto Codegen::emitFree(llvm::Value* ptr) -> void {
  llvm::FunctionCallee callee =
      runtimeFunction(codegen::runtime::FREE, builder->getVoidTy(), {builder->getPtrTy()});
  if (auto* fn = llvm::dyn_cast<llvm::Function>(callee.getCallee())) {
    if (!fn->hasFnAttribute(llvm::Attribute::NoUnwind)) {
      fn->addFnAttr(llvm::Attribute::NoUnwind);
      fn->addFnAttr(
          llvm::Attribute::getWithAllocKind(theModule->getContext(), llvm::AllocFnKind::Free));
    }
  }
  builder->CreateCall(callee, {ptr});
}

auto Codegen::memcpyFunction() -> llvm::FunctionCallee {
  return runtimeFunction(codegen::runtime::MEMCPY, builder->getPtrTy(),
                         {builder->getPtrTy(), builder->getPtrTy(), builder->getInt64Ty()});
}

auto Codegen::emitFreeUnlessNull(llvm::Value* ptr, const char* freeBlockName,
                                 const char* doneBlockName) -> void {
  llvm::Function* parentFn = builder->GetInsertBlock()->getParent();
  auto* freeBlock = createBlock(freeBlockName, parentFn);
  auto* doneBlock = createBlock(doneBlockName, parentFn);
  builder->CreateCondBr(builder->CreateIsNull(ptr), doneBlock, freeBlock);
  builder->SetInsertPoint(freeBlock);
  emitFree(ptr);
  builder->CreateBr(doneBlock);
  builder->SetInsertPoint(doneBlock);
}

auto Codegen::emitHelperBody(llvm::Function* fn, bool clearDebugLoc,
                             llvm::function_ref<void()> body) -> llvm::Function* {
  auto savedIp = builder->saveIP();
  auto savedLoc = builder->getCurrentDebugLocation();
  if (clearDebugLoc) {
    builder->SetCurrentDebugLocation(llvm::DebugLoc());
  }
  builder->SetInsertPoint(createBlock("entry", fn));
  body();
  builder->restoreIP(savedIp);
  if (clearDebugLoc) {
    builder->SetCurrentDebugLocation(savedLoc);
  }
  return fn;
}

auto Codegen::voidPtrFnTy() -> llvm::FunctionType* {
  return llvm::FunctionType::get(builder->getVoidTy(), {builder->getPtrTy()}, false);
}

auto Codegen::getOrCreateArcHeaderType() -> llvm::StructType* {
  if (arcHeaderLlvmType == nullptr) {
    arcHeaderLlvmType =
        getOrCreateSharedStruct("lesma.arc.header", {builder->getInt64Ty(), builder->getPtrTy()});
  }
  return arcHeaderLlvmType;
}

auto Codegen::arcHeaderSize() -> llvm::ConstantInt* {
  return builder->getInt64(
      theModule->getDataLayout().getTypeAllocSize(getOrCreateArcHeaderType()).getFixedValue());
}

auto Codegen::emitArcHeaderPtr(llvm::Value* payloadPtr, const llvm::Twine& name) -> llvm::Value* {
  return builder->CreateInBoundsGEP(builder->getInt8Ty(), payloadPtr,
                                    builder->CreateNeg(arcHeaderSize()), name);
}

auto Codegen::emitArcAlloc(llvm::Value* payloadSize, llvm::Function* destroyFn,
                           const llvm::Twine& name) -> llvm::Value* {
  if (destroyFn == nullptr) {
    throw CodegenError({}, "ARC allocation '{}' is missing a destroy function", name.str());
  }
  auto* headerTy = getOrCreateArcHeaderType();
  auto* headerSize = arcHeaderSize();
  auto* totalSize = builder->CreateAdd(payloadSize, headerSize, name + ".arc.bytes");
  auto* raw = emitMalloc(totalSize, name + ".arc.raw");
  builder->CreateStore(builder->getInt64(1), builder->CreateStructGEP(headerTy, raw, 0U));
  builder->CreateStore(destroyFn, builder->CreateStructGEP(headerTy, raw, 1U));
  auto* payload =
      builder->CreateInBoundsGEP(builder->getInt8Ty(), raw, headerSize, name + ".arc.payload");
  builder->CreateMemSet(payload, builder->getInt8(0), payloadSize, llvm::MaybeAlign(1U));
  emitArcDebugDelta(1, payload, "[arc] alloc");
  return payload;
}

auto Codegen::emitArcFreePayload(llvm::Value* payloadPtr) -> void {
  auto* raw = emitArcHeaderPtr(payloadPtr, "arc.raw");
  emitArcDebugDelta(-1, payloadPtr, "[arc] free");
  emitFree(raw);
}

auto Codegen::getOrCreateArcRefcountHelper(bool release) -> llvm::Function* {
  // Retain/release as one shared (null-safe) function each instead of a few blocks at every use:
  // ARC sites are everywhere, and inlining them made the IR (and debug-build code generation) much
  // larger. Optimized builds inline them back where it pays.
  llvm::StringRef const name = release ? "__lesma_arc_release" : "__lesma_arc_retain";
  if (llvm::Function* existing = theModule->getFunction(name)) {
    return existing;
  }
  auto* fn = llvm::Function::Create(voidPtrFnTy(), llvm::GlobalValue::LinkOnceODRLinkage, name,
                                    *theModule);
  fn->setVisibility(llvm::GlobalValue::HiddenVisibility);
  fn->addFnAttr(llvm::Attribute::NoUnwind);
  fn->addFnAttr(llvm::Attribute::InlineHint);
  return emitHelperBody(fn, /*clearDebugLoc=*/true, [&]() -> void {
    emitArcRefcountInline(fn->getArg(0), release);
    builder->CreateRetVoid();
  });
}

auto Codegen::emitArcRefcount(llvm::Value* payloadPtr, bool release) -> void {
  if (emitArcDebug || emitArcTrace) {
    emitArcRefcountInline(payloadPtr, release);
    return;
  }
  builder->CreateCall(getOrCreateArcRefcountHelper(release), {payloadPtr});
}

auto Codegen::emitArcReleaseNullable(llvm::Value* payloadPtr) -> void {
  emitArcRefcount(payloadPtr, /*release=*/true);
}

auto Codegen::getOrCreateArcThreadsActiveFlag() -> llvm::GlobalVariable* {
  // One flag per process, set by `__thread_spawn` before the first thread starts (while the
  // spawning thread is still the only one) and never cleared. The program's main module defines
  // it (see defineArcThreadsActiveFlag); every other module, the stdlib's shipped objects
  // included, refers to that definition.
  std::string const name{codegen::runtime::ARC_THREADS_ACTIVE};
  if (llvm::GlobalVariable* existing = theModule->getGlobalVariable(name, true)) {
    return existing;
  }
  auto* flag = new llvm::GlobalVariable(*theModule, builder->getInt8Ty(), false,
                                        llvm::GlobalValue::ExternalLinkage, nullptr, name);
  flag->setVisibility(llvm::GlobalValue::HiddenVisibility);
  return flag;
}

auto Codegen::emitArcThreadsActive() -> llvm::Value* {
  // Monotonic is a plain load on every target; it only rules out the (benign) data race with the
  // store of a later `__thread_spawn` on another thread.
  auto* load = builder->CreateLoad(builder->getInt8Ty(), getOrCreateArcThreadsActiveFlag(),
                                   "arc.threads.active");
  load->setAtomic(llvm::AtomicOrdering::Monotonic);
  load->setAlignment(llvm::Align(1));
  return builder->CreateICmpNE(load, builder->getInt8(0), "arc.threads.on");
}

auto Codegen::emitArcRefSlot(llvm::Value* payloadPtr, unsigned field, const llvm::Twine& name)
    -> llvm::Value* {
  return builder->CreateStructGEP(getOrCreateArcHeaderType(),
                                  emitArcHeaderPtr(payloadPtr, name + ".raw"), field, name);
}

auto Codegen::emitArcRefcountInline(llvm::Value* payloadPtr, bool release) -> void {
  // Null-safe: `if (payload != null) { --/++count; if (released to zero) destroy(payload); }`.
  std::string const op = release ? "release" : "retain";
  std::string const stem = "arc." + op;
  std::string const zeroCount = "[arc] " + op + " on zero-count object\n";
  llvm::Function* parentFn = builder->GetInsertBlock()->getParent();
  auto* countBlock = createBlock(stem, parentFn);
  auto* atomicBlock = createBlock(stem + ".atomic", parentFn);
  llvm::BasicBlock* fenceBlock = release ? createBlock(stem + ".fence", parentFn) : nullptr;
  auto* plainBlock = createBlock(stem + ".plain", parentFn);
  llvm::BasicBlock* destroyBlock = release ? createBlock(stem + ".destroy", parentFn) : nullptr;
  auto* doneBlock = createBlock(stem + ".done", parentFn);
  builder->CreateCondBr(builder->CreateIsNull(payloadPtr), doneBlock, countBlock);

  builder->SetInsertPoint(countBlock);
  auto* refSlot = emitArcRefSlot(payloadPtr, 0U, stem + ".slot");
  auto* one = builder->getInt64(1);
  builder->CreateCondBr(emitArcThreadsActive(), atomicBlock, plainBlock);

  // Once threads exist any object may be shared: counts change atomically. Relaxed suffices for
  // an increment, as in std::shared_ptr. A decrement uses release ordering, which publishes this
  // thread's writes to the object before the count drops; the thread that frees it synchronizes
  // with all of them through the acquire fence.
  builder->SetInsertPoint(atomicBlock);
  auto* previous = builder->CreateAtomicRMW(
      release ? llvm::AtomicRMWInst::Sub : llvm::AtomicRMWInst::Add, refSlot, one, llvm::Align(8),
      release ? llvm::AtomicOrdering::Release : llvm::AtomicOrdering::Monotonic);
  emitArcDebugValidateRefcount(previous, zeroCount);
  auto* atomicNext = release ? builder->CreateSub(previous, one, stem + ".anext")
                             : builder->CreateAdd(previous, one, stem + ".anext");
  emitArcDebugTraceCounts("[arc] " + op, payloadPtr, previous, atomicNext);
  if (release) {
    builder->CreateCondBr(builder->CreateICmpEQ(atomicNext, builder->getInt64(0)), fenceBlock,
                          doneBlock);
    builder->SetInsertPoint(fenceBlock);
    builder->CreateFence(llvm::AtomicOrdering::Acquire);
    builder->CreateBr(destroyBlock);
  } else {
    builder->CreateBr(doneBlock);
  }

  builder->SetInsertPoint(plainBlock);
  auto* refCount = builder->CreateLoad(builder->getInt64Ty(), refSlot, stem + ".count");
  emitArcDebugValidateRefcount(refCount, zeroCount);
  auto* next = release ? builder->CreateSub(refCount, one, stem + ".next")
                       : builder->CreateAdd(refCount, one, stem + ".next");
  builder->CreateStore(next, refSlot);
  emitArcDebugTraceCounts("[arc] " + op, payloadPtr, refCount, next);
  if (release) {
    builder->CreateCondBr(builder->CreateICmpEQ(next, builder->getInt64(0)), destroyBlock,
                          doneBlock);

    builder->SetInsertPoint(destroyBlock);
    auto* destroyPtr = builder->CreateLoad(builder->getPtrTy(),
                                           emitArcRefSlot(payloadPtr, 1U, stem + ".destroyslot"),
                                           "arc.release.destroyfn");
    builder->CreateCall(voidPtrFnTy(), destroyPtr, {payloadPtr});
  }
  builder->CreateBr(doneBlock);

  builder->SetInsertPoint(doneBlock);
}

auto Codegen::emitArcLoadedValue(lesma::Type* type, llvm::Value* value, bool release) -> void {
  if (type == nullptr || value == nullptr) {
    return;
  }
  if (TypeUtils::isArcReferenceType(type)) {
    emitArcRefcount(value, release);
    return;
  }
  auto forPayload = [this, release](Type* payloadType, llvm::Value* payload) -> void {
    emitArcLoadedValue(payloadType, payload, release);
  };
  switch (type->getBaseType()) {
  case BaseType::TY_PTR:
    if (type->getElementType() != nullptr && type->getElementType()->is(BaseType::TY_CLASS)) {
      emitArcRefcount(value, release);
    }
    return;
  case BaseType::TY_FUNCTION:
    // A loaded closure pair (elements of lists and dicts are pairs too, see
    // getStoredAggregateFieldLlvmType); a bare function pointer owns nothing.
    if (value->getType() == getFuncValuePairLlvmType()) {
      emitArcRefcount(builder->CreateExtractValue(value, {1U}, "arc.fn.env"), release);
    }
    return;
  case BaseType::TY_TRAIT_EXISTENTIAL:
    emitArcRefcount(builder->CreateExtractValue(value, {0U}, "arc.existential.payload"), release);
    return;
  case BaseType::TY_ANY:
    emitArcRefcount(builder->CreateExtractValue(value, {1U}, "arc.any.payload"), release);
    return;
  case BaseType::TY_TUPLE: {
    auto fields = type->getFields();
    for (unsigned i = 0; i < fields.size(); ++i) {
      if (TypeUtils::containsArcManagedValue(fields[i]->type)) {
        forPayload(fields[i]->type, builder->CreateExtractValue(value, {i}, "arc.tuple.v"));
      }
    }
    return;
  }
  case BaseType::TY_ENUM:
  case BaseType::TY_UNION: {
    bool const isEnum = type->is(BaseType::TY_ENUM);
    bool const hasArcPayload =
        isEnum
            ? std::ranges::any_of(type->getEnumVariants(),
                                  [](EnumVariant const* variant) {
                                    return variant != nullptr &&
                                           std::ranges::any_of(variant->payloadTypes,
                                                               TypeUtils::containsArcManagedValue);
                                  })
            : std::ranges::any_of(type->getUnionMembers(), TypeUtils::containsArcManagedValue);
    if (!hasArcPayload) {
      return;
    }
    if (!isEnum && nullablePointerUnionMember(type) != nullptr) {
      emitArcRefcount(builder->CreateExtractValue(value, {0U}, "arc.optional.object"), release);
      return;
    }
    std::string const kind = isEnum ? "arc.enum" : "arc.union";
    std::string const stem = kind + (release ? ".release" : ".retain");
    auto* slot = createAllocaInEntry(builder->GetInsertBlock()->getParent(),
                                     getOrCreateLlvmType(type), stem + ".slot");
    builder->CreateStore(value, slot);
    llvm::Value* tagVal = builder->CreateExtractValue(value, {0U}, kind + ".tag");
    emitForEachArcPayloadWithTagDispatch(type, slot, tagVal, stem, forPayload);
    return;
  }
  default:
    return;
  }
}

auto Codegen::emitRetainLoadedValue(lesma::Type* type, llvm::Value* value,
                                    bool /*storesFuncValuePair*/) -> void {
  emitArcLoadedValue(type, value, /*release=*/false);
}

auto Codegen::emitReleaseLoadedValue(lesma::Type* type, llvm::Value* value,
                                     bool /*storesFuncValuePair*/) -> void {
  emitArcLoadedValue(type, value, /*release=*/true);
}

auto Codegen::emitReleaseOwnedCallArgs(const std::vector<lesma::Value*>& args, lesma::Value* callee,
                                       bool conversionsBorrow) -> void {
  // `Foo(args)` resolves to the class; its constructor carries the parameter list.
  if (callee != nullptr && callee->getConstructor() != nullptr &&
      (callee->getType() == nullptr || !callee->getType()->is(BaseType::TY_FUNCTION))) {
    callee = callee->getConstructor();
  }
  if (callee == nullptr || callee->getType() == nullptr ||
      !callee->getType()->is(BaseType::TY_FUNCTION)) {
    return;
  }
  // Parameters line up with the trailing arguments (methods may carry a leading `self`).
  std::vector<Field*> const params = callee->getType()->getFields();
  // A C function's variadic arguments (`printf("%s", "v=${x}")`) follow its parameters and are
  // passed as they are.
  bool const variadic = callee->getType()->isVarArgs();
  if (params.size() < args.size() && !variadic) {
    return;
  }
  // A class object passed for a `*Class` parameter is the same pointer, not a conversion.
  auto objectType = [](lesma::Type* t) -> lesma::Type* {
    return isLesmaPtrToClass(t) ? t->getElementType() : t;
  };
  size_t const offset = params.size() > args.size() ? params.size() - args.size() : 0;
  for (size_t i = 0; i < args.size(); ++i) {
    lesma::Value* arg = args[i];
    if (arg == nullptr || !arg->getArcOwnedValue() || arg->getLlvmValue() == nullptr ||
        !TypeUtils::containsArcManagedValue(arg->getType())) {
      continue;
    }
    bool const isVariadicArg = offset + i >= params.size();
    lesma::Type* paramTy = isVariadicArg ? nullptr : objectType(params[offset + i]->type);
    if (!conversionsBorrow && !isVariadicArg &&
        (paramTy == nullptr || !paramTy->isEqual(objectType(arg->getType())))) {
      continue; // converted at the call: ownership moved into the converted value
    }
    llvm::Value* value = arg->getLlvmValue();
    if (arg->getType()->is(BaseType::TY_FUNCTION) && arg->getStoresFuncValuePair() &&
        value->getType()->isPointerTy()) {
      // Closure literals are owned pair slots; release the loaded pair's env.
      value = builder->CreateLoad(getFuncValuePairLlvmType(), value, "arg.fnpair.release");
    }
    emitReleaseLoadedValue(arg->getType(), value);
    arg->setArcOwnedValue(false); // released: a later release site skips it
  }
}

auto Codegen::emitForEachArcPayloadWithTagDispatch(
    lesma::Type* type, llvm::Value* slot, llvm::Value* tagVal, const std::string& blockStem,
    llvm::function_ref<void(lesma::Type*, llvm::Value*)> callback) -> void {
  // One `tag == index` test per enum variant or union member that holds ARC-managed values.
  bool const isEnum = type->is(BaseType::TY_ENUM);
  auto variants = isEnum ? type->getEnumVariants() : std::vector<EnumVariant*>{};
  size_t const count = isEnum ? variants.size() : type->getUnionMembers().size();
  llvm::Function* parentFn = builder->GetInsertBlock()->getParent();
  llvm::BasicBlock* mergeBlock = createBlock(blockStem + ".done", parentFn);
  llvm::BasicBlock* currentBlock = builder->GetInsertBlock();
  for (unsigned idx = 0; idx < count; ++idx) {
    Type* payloadType = nullptr;
    if (!isEnum) {
      payloadType = type->getUnionMembers()[idx];
    } else if (variants[idx] != nullptr && !variants[idx]->payloadTypes.empty()) {
      payloadType = getEnumVariantAggregatePayloadType(type, idx);
    } else {
      continue;
    }
    if (!TypeUtils::containsArcManagedValue(payloadType)) {
      continue;
    }
    auto* matchBlock = createBlock(blockStem + ".match", parentFn);
    auto* nextBlock = createBlock(blockStem + ".next", parentFn);
    builder->SetInsertPoint(currentBlock);
    builder->CreateCondBr(
        builder->CreateICmpEQ(tagVal, llvm::ConstantInt::get(tagVal->getType(), idx)), matchBlock,
        nextBlock);
    builder->SetInsertPoint(matchBlock);
    callback(payloadType, isEnum ? emitEnumPayloadLoadFromSlot(slot, type, idx)
                                 : emitUnionPayloadLoadFromSlot(slot, type, payloadType));
    builder->CreateBr(mergeBlock);
    currentBlock = nextBlock;
  }
  builder->SetInsertPoint(currentBlock);
  builder->CreateBr(mergeBlock);
  builder->SetInsertPoint(mergeBlock);
}

auto Codegen::emitArcStorageReleaseCall(lesma::Type* type, llvm::Value* slot) -> bool {
  llvm::Function* releaseFn = getOrCreateArcStorageReleaseFunction(type);
  if (releaseFn != nullptr) {
    builder->CreateCall(voidPtrFnTy(), releaseFn, {slot});
  }
  return releaseFn != nullptr;
}

auto Codegen::emitReleaseTrackedSlot(const ArcTrackedSlot& tracked) -> void {
  if (tracked.arcObjectPointer) {
    emitArcReleaseNullable(
        builder->CreateLoad(builder->getPtrTy(), tracked.slot, "arc.box.release"));
    return;
  }
  if (tracked.slot == nullptr || tracked.type == nullptr ||
      !TypeUtils::containsArcManagedValue(tracked.type) ||
      emitArcStorageReleaseCall(tracked.type, tracked.slot)) {
    return;
  }
  llvm::Type* slotTy = tracked.type->is(BaseType::TY_FUNCTION) && tracked.storesFuncValuePair
                           ? static_cast<llvm::Type*>(getFuncValuePairLlvmType())
                           : getStoredAggregateFieldLlvmType(tracked.type);
  if (slotTy != nullptr) {
    emitReleaseLoadedValue(tracked.type,
                           builder->CreateLoad(slotTy, tracked.slot, "arc.slot.release"));
  }
}

auto Codegen::pushArcOwnedSlotFrame() -> void {
  arcOwnedSlotFrames.emplace_back();
  arcOwnedSlotFrameExits.emplace_back();
  statementTemporaryFrames.emplace_back();
}

auto Codegen::releaseOrDeferOwnedTemporary(lesma::Value* value, bool resultMayBorrow) -> void {
  if (resultMayBorrow) {
    deferOwnedTemporary(value);
  } else {
    releaseOwnedTemporary(value);
  }
}

auto Codegen::deferOwnedTemporary(lesma::Value* value) -> void {
  // `"${port}".cstr()`, `Session(url).header(...)`: the result may point into the temporary's
  // raw storage, so it cannot be released after the call; it leaked before. It lives in a slot
  // of the function's until the end of the statement (finishStatementTemporaries). The slot is
  // also registered with the function's ARC frame, so a `return` in the middle of the statement
  // (or in an `if` whose condition made it) releases it as well.
  if (value == nullptr || !value->getArcOwnedValue() || value->getLlvmValue() == nullptr ||
      value->getType() == nullptr || !TypeUtils::containsArcManagedValue(value->getType()) ||
      value->getStoresFuncValuePair() || statementTemporaryFrames.empty() ||
      arcOwnedSlotFrames.empty() || builder->GetInsertBlock() == nullptr ||
      builder->GetInsertBlock()->hasTerminator()) {
    return;
  }
  StatementTemporaryFrame& frame = statementTemporaryFrames.back();
  llvm::Function* fn = builder->GetInsertBlock()->getParent();
  if (frame.function == nullptr) {
    frame.function = fn;
  } else if (frame.function != fn) {
    return; // not a statement of the frame's function: it stays alive
  }
  lesma::Type* type = value->getType();
  llvm::Type* slotTy = getStoredAggregateFieldLlvmType(type);
  if (slotTy == nullptr || slotTy != value->getLlvmValue()->getType()) {
    return; // not a plain stored value: it stays alive
  }
  auto* slot = createAllocaInEntry(fn, slotTy, "temp.slot");
  registerArcOwnedSlot(slot, type); // null at the entry, released at every exit
  // A statement that runs again (in a loop) and kept its temporaries (keepStatementTemporaries)
  // releases the previous run's here.
  emitReleaseTrackedSlot(ArcTrackedSlot{slot, type});
  builder->CreateStore(value->getLlvmValue(), slot);
  value->setArcOwnedValue(false);
  frame.pending.push_back(StatementTemporary{slot, type});
}

auto Codegen::statementTemporaryMark() -> size_t {
  if (statementTemporaryFrames.empty()) {
    return 0U;
  }
  StatementTemporaryFrame& frame = statementTemporaryFrames.back();
  if (frame.function == nullptr && builder->GetInsertBlock() != nullptr) {
    frame.function = builder->GetInsertBlock()->getParent();
  }
  return frame.pending.size();
}

auto Codegen::releaseStatementTemporaries(size_t mark) -> void {
  if (statementTemporaryFrames.empty()) {
    return;
  }
  auto& pending = statementTemporaryFrames.back().pending;
  bool const reachable =
      builder->GetInsertBlock() != nullptr && !builder->GetInsertBlock()->hasTerminator();
  while (pending.size() > mark) {
    StatementTemporary const temp = pending.back();
    pending.pop_back();
    if (reachable) { // else every path left the function, whose exits released it
      emitReleaseTrackedSlot(ArcTrackedSlot{temp.slot, temp.type});
      builder->CreateStore(llvm::Constant::getNullValue(temp.slot->getAllocatedType()), temp.slot);
    }
  }
}

auto Codegen::abandonStatementTemporaries(size_t mark) -> void {
  if (statementTemporaryFrames.empty()) {
    return;
  }
  auto& pending = statementTemporaryFrames.back().pending;
  bool const reachable =
      builder->GetInsertBlock() != nullptr && !builder->GetInsertBlock()->hasTerminator();
  while (pending.size() > mark) {
    if (reachable) {
      builder->CreateStore(llvm::Constant::getNullValue(pending.back().slot->getAllocatedType()),
                           pending.back().slot);
    }
    pending.pop_back();
  }
}

auto Codegen::finishStatementTemporaries(size_t mark, const Statement* stmt) -> void {
  BorrowedStore stored = std::exchange(statementBorrowedStore, BorrowedStore::None);
  if (statementTemporaryFrames.empty() || statementTemporaryFrames.back().pending.size() <= mark) {
    return;
  }
  // `let p = "${x}".cstr()`: the variable may point into a temporary of the statement, which
  // then lives as long as the variable can be used: until the statement runs again or the
  // function returns (a module's variable, for good).
  if (const auto* decl = llvm::dyn_cast_if_present<VarDecl>(stmt); decl != nullptr) {
    for (const Literal* name : decl->getVarLiterals()) {
      lesma::Value* symbol = scope->lookup(name->getValue());
      if (symbol == nullptr || !TypeUtils::mayBorrowRawStorage(symbol->getType())) {
        continue;
      }
      bool const local = llvm::isa_and_present<llvm::AllocaInst>(symbol->getLlvmValue()) ||
                         (isMain && builder->GetInsertBlock()->getParent() == topLevelFunc);
      stored = std::max(stored, local ? BorrowedStore::LocalVariable : BorrowedStore::Escaping);
    }
  }
  switch (stored) {
  case BorrowedStore::None:
    releaseStatementTemporaries(mark);
    return;
  case BorrowedStore::LocalVariable:
    keepStatementTemporaries(mark);
    return;
  case BorrowedStore::Escaping:
    abandonStatementTemporaries(mark);
    return;
  }
}

auto Codegen::keepStatementTemporaries(size_t mark) -> void {
  if (!statementTemporaryFrames.empty() && statementTemporaryFrames.back().pending.size() > mark) {
    statementTemporaryFrames.back().pending.resize(mark);
  }
}

auto Codegen::popArcOwnedSlotFrame(bool emitCleanup) -> void {
  if (!statementTemporaryFrames.empty()) {
    // Temporaries no statement end released (an expression-bodied lambda's) are in slots of the
    // frame, which its exits release.
    statementTemporaryFrames.pop_back();
  }
  if (arcOwnedSlotFrames.empty()) {
    return;
  }
  const std::vector<ArcTrackedSlot>& slots = arcOwnedSlotFrames.back();
  if (!arcOwnedSlotFrameExits.empty()) {
    auto const savedIp = builder->saveIP();
    llvm::DebugLoc const savedLoc = builder->getCurrentDebugLocation();
    for (const ArcSlotFrameExit& exit : arcOwnedSlotFrameExits.back()) {
      if (exit.releasedSlots >= slots.size()) {
        continue;
      }
      if (exit.after != nullptr) {
        builder->SetInsertPoint(exit.after->getNextNode());
      } else {
        builder->SetInsertPoint(exit.block, exit.block->getFirstInsertionPt());
      }
      for (size_t i = slots.size(); i > exit.releasedSlots; --i) {
        emitReleaseTrackedSlot(slots[i - 1]);
      }
    }
    builder->restoreIP(savedIp);
    builder->SetCurrentDebugLocation(savedLoc);
    arcOwnedSlotFrameExits.pop_back();
  }
  if (emitCleanup) {
    for (const ArcTrackedSlot& slot : llvm::reverse(slots)) {
      emitReleaseTrackedSlot(slot);
    }
  }
  arcOwnedSlotFrames.pop_back();
}

auto Codegen::registerArcOwnedSlot(llvm::Value* slot, lesma::Type* type, bool storesFuncValuePair)
    -> void {
  if (slot == nullptr || type == nullptr || arcOwnedSlotFrames.empty() ||
      !TypeUtils::containsArcManagedValue(type)) {
    return;
  }
  auto& frame = arcOwnedSlotFrames.back();
  if (llvm::any_of(frame, [slot](const ArcTrackedSlot& t) -> bool { return t.slot == slot; })) {
    return;
  }
  // Exits emitted earlier release this slot too (see popArcOwnedSlotFrame), possibly before any
  // store reached it: start it out null.
  if (auto* alloca = llvm::dyn_cast<llvm::AllocaInst>(slot);
      alloca != nullptr && alloca->getParent() == &alloca->getFunction()->getEntryBlock()) {
    emitEntryNullInit(alloca, alloca->getAllocatedType());
  }
  frame.push_back(ArcTrackedSlot{slot, type, storesFuncValuePair});
  if (auto* alloca = llvm::dyn_cast<llvm::AllocaInst>(slot)) {
    arcOwnedSlotSet.insert(alloca);
  }
}

auto Codegen::registerArcObjectPointerSlot(llvm::AllocaInst* slot) -> void {
  emitEntryNullInit(slot, builder->getPtrTy());
  if (arcOwnedSlotFrames.empty() ||
      llvm::any_of(arcOwnedSlotFrames.back(),
                   [slot](const ArcTrackedSlot& t) -> bool { return t.slot == slot; })) {
    return;
  }
  arcOwnedSlotFrames.back().push_back(ArcTrackedSlot{.slot = slot, .arcObjectPointer = true});
}

auto Codegen::emitReleaseCurrentArcOwnedSlots() -> void {
  if (arcOwnedSlotFrames.empty()) {
    return;
  }
  for (const ArcTrackedSlot& slot : llvm::reverse(arcOwnedSlotFrames.back())) {
    emitReleaseTrackedSlot(slot);
  }
  if (!arcOwnedSlotFrameExits.empty() && builder->GetInsertBlock() != nullptr) {
    llvm::BasicBlock* bb = builder->GetInsertBlock();
    arcOwnedSlotFrameExits.back().push_back(ArcSlotFrameExit{
        .block = bb,
        .after = bb->empty() ? nullptr : &bb->back(),
        .releasedSlots = arcOwnedSlotFrames.back().size(),
    });
  }
}

auto Codegen::registerModuleArcRoot(llvm::GlobalVariable* slot, lesma::Type* type,
                                    const std::string& debugName, bool storesFuncValuePair)
    -> void {
  if (slot == nullptr || type == nullptr || !TypeUtils::containsArcManagedValue(type) ||
      llvm::any_of(moduleArcTrackedRoots,
                   [slot](const ModuleArcTrackedRoot& t) -> bool { return t.slot == slot; })) {
    return;
  }
  moduleArcTrackedRoots.push_back(ModuleArcTrackedRoot{slot, type, storesFuncValuePair, debugName});
}

auto Codegen::emitReleaseRegisteredModuleArcRoots() -> void {
  for (const ModuleArcTrackedRoot& root : llvm::reverse(moduleArcTrackedRoots)) {
    emitArcDebugTraceModuleRoot(root);
    llvm::Type* storageTy = root.slot->getValueType();
    if (!emitArcStorageReleaseCall(root.type, root.slot)) {
      emitReleaseLoadedValue(root.type, builder->CreateLoad(storageTy, root.slot, "arc.root.load"));
    }
    builder->CreateStore(llvm::Constant::getNullValue(storageTy), root.slot);
    if (emitArcDebug) {
      builder->CreateCall(getOrCreateArcDebugCleanupStepFunction());
    }
  }
}

auto Codegen::getOrCreateArcFunction(std::unordered_map<std::string, llvm::Function*>& cache,
                                     const char* namePrefix, const std::string& key,
                                     llvm::function_ref<void(llvm::Function*)> body)
    -> llvm::Function* {
  if (auto it = cache.find(key); it != cache.end()) {
    return it->second;
  }
  auto* fn = llvm::Function::Create(voidPtrFnTy(), llvm::GlobalValue::PrivateLinkage,
                                    namePrefix + key, *theModule);
  cache[key] = fn; // before the body: a recursive type's function calls itself
  return emitHelperBody(fn, /*clearDebugLoc=*/false, [&]() -> void {
    body(fn);
    builder->CreateRetVoid();
  });
}

auto Codegen::getOrCreateArcTypeFunction(std::unordered_map<std::string, llvm::Function*>& cache,
                                         const char* namePrefix, lesma::Type* type,
                                         llvm::function_ref<void(llvm::Function*)> body)
    -> llvm::Function* {
  if (type == nullptr || !isLesmaTypeReadyForArcTypeMangling(type)) {
    return nullptr;
  }
  return getOrCreateArcFunction(cache, namePrefix, MangleUtils::getTypeMangledName({}, type), body);
}

auto Codegen::getOrCreateArcStorageFunction(lesma::Type* type, bool release) -> llvm::Function* {
  return getOrCreateArcTypeFunction(
      release ? arcStorageReleaseFns : arcStorageRetainFns,
      release ? "__lesma_arc_release_storage_" : "__lesma_arc_retain_storage_", type,
      [&](llvm::Function* fn) -> void {
        llvm::Type* storageTy = type->is(BaseType::TY_FUNCTION)
                                    ? static_cast<llvm::Type*>(getFuncValuePairLlvmType())
                                    : getStoredAggregateFieldLlvmType(type);
        emitArcLoadedValue(type, builder->CreateLoad(storageTy, fn->getArg(0U), "arc.storage.load"),
                           release);
      });
}

auto Codegen::getOrCreateArcStorageRetainFunction(lesma::Type* type) -> llvm::Function* {
  return getOrCreateArcStorageFunction(type, /*release=*/false);
}

auto Codegen::getOrCreateArcStorageReleaseFunction(lesma::Type* type) -> llvm::Function* {
  return getOrCreateArcStorageFunction(type, /*release=*/true);
}

auto Codegen::getOrCreateArcPayloadDestroyFunction(lesma::Type* type) -> llvm::Function* {
  return getOrCreateArcTypeFunction(arcPayloadDestroyFns, "__lesma_arc_destroy_payload_", type,
                                    [&](llvm::Function* fn) -> void {
                                      emitArcStorageReleaseCall(type, fn->getArg(0U));
                                      emitArcFreePayload(fn->getArg(0U));
                                    });
}

auto Codegen::emitReleaseListElements(lesma::Type* listType, llvm::Value* listHandle,
                                      const std::string& stem, const char* doneSuffix,
                                      const char* elementName) -> void {
  lesma::Type* elementType = listType->getElementType();
  if (elementType == nullptr || !TypeUtils::containsArcManagedValue(elementType)) {
    return;
  }
  llvm::Function* parentFn = builder->GetInsertBlock()->getParent();
  auto* loopCond = createBlock(stem + ".cond", parentFn);
  auto* loopBody = createBlock(stem + ".body", parentFn);
  auto* loopInc = createBlock(stem + ".inc", parentFn);
  auto* loopDone = createBlock(stem + doneSuffix, parentFn);
  auto* indexPtr = createAllocaInEntry(parentFn, builder->getInt64Ty(), stem + ".idx");
  builder->CreateStore(builder->getInt64(0), indexPtr);
  builder->CreateBr(loopCond);

  builder->SetInsertPoint(loopCond);
  auto* index = builder->CreateLoad(builder->getInt64Ty(), indexPtr);
  auto* length = emitListLength(listType, listHandle);
  builder->CreateCondBr(builder->CreateICmpSLT(index, length), loopBody, loopDone);

  builder->SetInsertPoint(loopBody);
  auto* elemPtr = emitListElementPointer({}, listType, listHandle, index);
  emitReleaseLoadedValue(
      elementType, builder->CreateLoad(getListStoredElementType(listType), elemPtr, elementName));
  builder->CreateBr(loopInc);

  builder->SetInsertPoint(loopInc);
  builder->CreateStore(builder->CreateAdd(builder->CreateLoad(builder->getInt64Ty(), indexPtr),
                                          builder->getInt64(1)),
                       indexPtr);
  builder->CreateBr(loopCond);
  builder->SetInsertPoint(loopDone);
}

auto Codegen::getOrCreateArcDestroyFunction(lesma::Type* type) -> llvm::Function* {
  return getOrCreateArcTypeFunction(
      arcDestroyFns, "__lesma_arc_destroy_", type, [&](llvm::Function* fn) -> void {
        llvm::Value* object = fn->getArg(0U);
        if (type->is(BaseType::TY_ARRAY)) {
          emitReleaseListElements(type, object, "arc.list.release", ".done", "arc.list.elem");
          emitFreeUnlessNull(emitListDataPtr(type, object), "arc.list.data.free",
                             "arc.list.data.done");
        } else if (type->is(BaseType::TY_ENUM)) {
          auto* enumTy = llvm::cast<llvm::StructType>(getOrCreateLlvmType(type));
          auto* tagPtr = builder->CreateStructGEP(enumTy, object, 0U, "arc.enum.tag.ptr");
          auto* tagVal =
              builder->CreateLoad(getOrCreateEnumTagLlvmType(type), tagPtr, "arc.enum.tag");
          emitForEachArcPayloadWithTagDispatch(type, object, tagVal, "arc.enum.destroy",
                                               [this](Type* payloadType, llvm::Value* payload) {
                                                 emitReleaseLoadedValue(payloadType, payload);
                                               });
        } else {
          auto* classTy = llvm::cast<llvm::StructType>(getOrCreateLlvmType(type));
          emitClassDeinitCalls(type, object);
          auto fields = type->getFields();
          for (unsigned i = 0; i < fields.size(); ++i) {
            Type* fieldTy = fields[i]->type;
            auto* slot = builder->CreateStructGEP(
                classTy, object, TypeUtils::classDataFieldStructIndex(type, i), "arc.field.ptr");
            if (TypeUtils::containsArcManagedValue(fieldTy)) {
              emitReleaseLoadedValue(fieldTy,
                                     builder->CreateLoad(getStoredAggregateFieldLlvmType(fieldTy),
                                                         slot, "arc.field.load"));
            } else if (type->isBuiltinStringClass() && fieldTy != nullptr &&
                       fieldTy->is(BaseType::TY_STRING)) {
              // Single-allocation inline strings store bytes immediately after the str payload
              // (storage == object + sizeof(str)); only separately malloc'd buffers are freed here.
              llvm::Value* rawBuf = builder->CreateLoad(builder->getPtrTy(), slot, "arc.str.raw");
              uint64_t const strPayloadSize =
                  theModule->getDataLayout().getTypeAllocSize(classTy).getFixedValue();
              llvm::Value* inlineBuf = builder->CreateInBoundsGEP(
                  builder->getInt8Ty(), object, builder->getInt64(strPayloadSize),
                  "arc.str.inline");
              llvm::Value* isNonNull = builder->CreateIsNotNull(rawBuf);
              llvm::Value* isSeparate = builder->CreateICmpNE(rawBuf, inlineBuf);
              llvm::Function* parentFn = builder->GetInsertBlock()->getParent();
              auto* freeBlock = createBlock("arc.str.free", parentFn);
              auto* doneBlock = createBlock("arc.str.free.done", parentFn);
              builder->CreateCondBr(builder->CreateAnd(isNonNull, isSeparate), freeBlock,
                                    doneBlock);
              builder->SetInsertPoint(freeBlock);
              emitFree(rawBuf);
              builder->CreateBr(doneBlock);
              builder->SetInsertPoint(doneBlock);
            }
          }
        }
        emitArcFreePayload(object);
      });
}

auto Codegen::getOrCreateArcClosureDestroyFunction(const std::string& key,
                                                   llvm::StructType* envStructTy,
                                                   const std::vector<lesma::Type*>& captureTypes,
                                                   const std::vector<bool>& boxedCaptures)
    -> llvm::Function* {
  return getOrCreateArcFunction(
      arcClosureDestroyFns, "__lesma_arc_destroy_env_", key, [&](llvm::Function* fn) -> void {
        llvm::Value* env = fn->getArg(0U);
        for (unsigned i = 0; i < captureTypes.size(); ++i) {
          if (i < boxedCaptures.size() && boxedCaptures[i]) {
            emitArcReleaseNullable(builder->CreateLoad(
                builder->getPtrTy(), builder->CreateStructGEP(envStructTy, env, i, "arc.env.slot"),
                "arc.env.box"));
            continue;
          }
          if (!TypeUtils::containsArcManagedValue(captureTypes[i])) {
            continue;
          }
          auto* slot = builder->CreateStructGEP(envStructTy, env, i, "arc.env.slot");
          emitReleaseLoadedValue(
              captureTypes[i], builder->CreateLoad(getStoredAggregateFieldLlvmType(captureTypes[i]),
                                                   slot, "arc.env.load"));
        }
        emitArcFreePayload(env);
      });
}

auto Codegen::getOrCreateArcBoxDestroyFunction(lesma::Type* storedType, bool storesFuncValuePair)
    -> llvm::Function* {
  // Boxes of plain data all free the same way; one that holds references releases them first.
  bool const holdsReferences = TypeUtils::containsArcManagedValue(storedType);
  std::string const key =
      holdsReferences ? "box." + std::to_string(arcClosureDestroyFns.size()) : "box.plain";
  return getOrCreateArcFunction(
      arcClosureDestroyFns, "__lesma_arc_destroy_", key, [&](llvm::Function* fn) -> void {
        llvm::Value* box = fn->getArg(0U);
        // (A bare function pointer, not a closure pair, owns nothing.)
        if (holdsReferences && (!storedType->is(BaseType::TY_FUNCTION) || storesFuncValuePair)) {
          emitReleaseTrackedSlot(ArcTrackedSlot{box, storedType, storesFuncValuePair});
        }
        emitArcFreePayload(box);
      });
}

auto Codegen::emitRuntimeStderrMessage(std::string_view message) -> void {
  auto writeFn =
      runtimeFunction("write", builder->getInt64Ty(),
                      {builder->getInt32Ty(), builder->getPtrTy(), builder->getInt64Ty()});
  builder->CreateCall(writeFn,
                      {builder->getInt32(2), builder->CreateGlobalString(message, "runtime.errmsg"),
                       builder->getInt64(message.size())});
}

auto Codegen::emitExit(int code) -> void {
  llvm::FunctionCallee callee =
      runtimeFunction(codegen::runtime::EXIT, builder->getVoidTy(), {builder->getInt64Ty()});
  if (auto* fn = llvm::dyn_cast<llvm::Function>(callee.getCallee())) {
    fn->addFnAttr(llvm::Attribute::NoReturn);
    fn->addFnAttr(llvm::Attribute::NoUnwind);
    fn->addFnAttr(llvm::Attribute::Cold);
  }
  builder->CreateCall(callee, {builder->getInt64(code)});
}

auto Codegen::emitPrintf(std::initializer_list<llvm::Value*> formatAndArgs) -> void {
  auto printfFn = theModule->getOrInsertFunction(
      "printf", llvm::FunctionType::get(builder->getInt32Ty(), {builder->getPtrTy()}, true));
  builder->CreateCall(printfFn, formatAndArgs);
}

auto Codegen::getOrCreateArcDebugCounter(std::string_view name) -> llvm::GlobalVariable* {
  if (auto* counter = theModule->getGlobalVariable(name, true)) {
    return counter;
  }
  return new llvm::GlobalVariable(*theModule, builder->getInt64Ty(), false,
                                  llvm::GlobalValue::CommonLinkage, builder->getInt64(0), name);
}

auto Codegen::getOrCreateArcDebugFunction(llvm::Function*& cached, std::string_view name,
                                          llvm::FunctionType* fnTy, bool noInline,
                                          llvm::function_ref<void(llvm::Function*)> body)
    -> llvm::Function* {
  if (cached != nullptr) {
    return cached;
  }
  cached = theModule->getFunction(name);
  if (cached == nullptr) {
    cached = llvm::Function::Create(fnTy, llvm::Function::LinkOnceODRLinkage, name, *theModule);
  }
  if (!cached->empty()) {
    return cached;
  }
  if (noInline) {
    cached->addFnAttr(llvm::Attribute::NoInline);
  }
  return emitHelperBody(cached, /*clearDebugLoc=*/false, [&]() -> void { body(cached); });
}

auto Codegen::getOrCreateArcDebugDeltaFunction() -> llvm::Function* {
  auto* fnTy = llvm::FunctionType::get(builder->getInt64Ty(), {builder->getInt64Ty()}, false);
  return getOrCreateArcDebugFunction(
      arcDebugDeltaFn, codegen::runtime::ARC_DEBUG_DELTA, fnTy, /*noInline=*/true,
      [&](llvm::Function* fn) -> void {
        auto* liveCount = getOrCreateArcDebugCounter(codegen::runtime::ARC_DEBUG_LIVE_COUNT);
        // Atomic: threads allocate and free concurrently (a debug-only cost).
        auto* current =
            builder->CreateAtomicRMW(llvm::AtomicRMWInst::Add, liveCount, fn->getArg(0U),
                                     llvm::Align(8), llvm::AtomicOrdering::Monotonic);
        auto* next = builder->CreateAdd(current, fn->getArg(0U), "arc.debug.live.next");
        builder->CreateRet(next);
      });
}

auto Codegen::getOrCreateArcDebugReportFunction() -> llvm::Function* {
  auto* fnTy = llvm::FunctionType::get(builder->getVoidTy(), {}, false);
  return getOrCreateArcDebugFunction(
      arcDebugReportFn, codegen::runtime::ARC_DEBUG_REPORT, fnTy, /*noInline=*/true,
      [&](llvm::Function* /*fn*/) -> void {
        auto* i64 = builder->getInt64Ty();
        auto* liveCount = getOrCreateArcDebugCounter(codegen::runtime::ARC_DEBUG_LIVE_COUNT);
        auto* rootsTotal =
            getOrCreateArcDebugCounter(codegen::runtime::ARC_DEBUG_MODULE_ROOTS_TOTAL);
        auto* rootsRemaining =
            getOrCreateArcDebugCounter(codegen::runtime::ARC_DEBUG_MODULE_ROOTS_REMAINING);
        auto* format = builder->CreateGlobalString("[arc] live objects: %lld (roots tracked: %lld, "
                                                   "roots remaining: %lld)\n",
                                                   "arc.debug.report");
        emitPrintf({format, builder->CreateLoad(i64, liveCount, "arc.debug.live.report"),
                    builder->CreateLoad(i64, rootsTotal, "arc.debug.roots.total"),
                    builder->CreateLoad(i64, rootsRemaining, "arc.debug.roots.remaining")});
        builder->CreateRetVoid();
      });
}

auto Codegen::getOrCreateArcDebugCleanupBeginFunction() -> llvm::Function* {
  auto* fnTy = llvm::FunctionType::get(builder->getVoidTy(), {builder->getInt64Ty()}, false);
  return getOrCreateArcDebugFunction(
      arcDebugCleanupBeginFn, codegen::runtime::ARC_DEBUG_CLEANUP_BEGIN, fnTy, /*noInline=*/false,
      [&](llvm::Function* fn) -> void {
        auto* i64 = builder->getInt64Ty();
        auto* rootsTotal =
            getOrCreateArcDebugCounter(codegen::runtime::ARC_DEBUG_MODULE_ROOTS_TOTAL);
        auto* rootsRemaining =
            getOrCreateArcDebugCounter(codegen::runtime::ARC_DEBUG_MODULE_ROOTS_REMAINING);
        auto* currentTotal =
            builder->CreateLoad(i64, rootsTotal, "arc.debug.cleanup.total.current");
        auto* currentRemaining =
            builder->CreateLoad(i64, rootsRemaining, "arc.debug.cleanup.remaining.current");
        auto* delta = fn->getArg(0U);
        builder->CreateStore(builder->CreateAdd(currentTotal, delta), rootsTotal);
        builder->CreateStore(builder->CreateAdd(currentRemaining, delta), rootsRemaining);
        builder->CreateRetVoid();
      });
}

auto Codegen::getOrCreateArcDebugCleanupStepFunction() -> llvm::Function* {
  auto* fnTy = llvm::FunctionType::get(builder->getVoidTy(), {}, false);
  return getOrCreateArcDebugFunction(
      arcDebugCleanupStepFn, codegen::runtime::ARC_DEBUG_CLEANUP_STEP, fnTy, /*noInline=*/false,
      [&](llvm::Function* /*fn*/) -> void {
        auto* rootsRemaining =
            getOrCreateArcDebugCounter(codegen::runtime::ARC_DEBUG_MODULE_ROOTS_REMAINING);
        auto* current = builder->CreateLoad(builder->getInt64Ty(), rootsRemaining,
                                            "arc.debug.cleanup.step.current");
        auto* next =
            builder->CreateSub(current, builder->getInt64(1), "arc.debug.cleanup.step.next");
        builder->CreateStore(next, rootsRemaining);
        builder->CreateRetVoid();
      });
}

auto Codegen::emitArcDebugDelta(std::int64_t delta, llvm::Value* payloadPtr,
                                std::string_view traceMessagePrefix) -> void {
  if (!emitArcDebug) {
    return;
  }
  auto* next = builder->CreateCall(getOrCreateArcDebugDeltaFunction(), {builder->getInt64(delta)});
  if (emitArcTrace) {
    auto* format = builder->CreateGlobalString(
        std::string(traceMessagePrefix) + " ptr=%p live=%lld\n", "arc.debug.live.trace");
    emitPrintf({format, payloadPtr, next});
  }
}

auto Codegen::emitArcDebugTraceCounts(std::string_view traceMessagePrefix, llvm::Value* payloadPtr,
                                      llvm::Value* before, llvm::Value* after) -> void {
  if (emitArcTrace) {
    auto* format = builder->CreateGlobalString(std::string(traceMessagePrefix) +
                                                   " ptr=%p before=%lld after=%lld\n",
                                               "arc.debug.count.trace");
    emitPrintf({format, payloadPtr, before, after});
  }
}

auto Codegen::emitArcDebugValidateRefcount(llvm::Value* refCount, std::string_view message)
    -> void {
  if (!emitArcDebug) {
    return;
  }
  llvm::Function* parentFn = builder->GetInsertBlock()->getParent();
  auto* failBlock = createBlock("arc.debug.fail", parentFn);
  auto* okBlock = createBlock("arc.debug.ok", parentFn);
  builder->CreateCondBr(builder->CreateICmpSGE(refCount, builder->getInt64(1)), okBlock, failBlock);
  builder->SetInsertPoint(failBlock);
  emitRuntimeStderrMessage(message);
  emitExit(1);
  builder->CreateUnreachable();
  builder->SetInsertPoint(okBlock);
}

auto Codegen::emitArcDebugTraceModuleRoot(const ModuleArcTrackedRoot& tracked) -> void {
  if (emitArcTrace) {
    auto* format = builder->CreateGlobalString("[arc] cleanup root %s\n", "arc.debug.root.trace");
    emitPrintf({format, builder->CreateGlobalString(tracked.debugName, "arc.debug.root.name")});
  }
}

auto Codegen::getOrCreateModuleCleanupFunction() -> llvm::Function* {
  if (moduleCleanupFn != nullptr || moduleArcTrackedRoots.empty()) {
    return moduleCleanupFn;
  }
  auto* fn = llvm::Function::Create(
      llvm::FunctionType::get(builder->getVoidTy(), {}, false), llvm::GlobalValue::PrivateLinkage,
      MangleUtils::getImportedModuleFiniSymbolName(filename, packageGraph()), *theModule);
  moduleCleanupFn = fn;
  auto* doneGlobal = new llvm::GlobalVariable(*theModule, builder->getInt1Ty(), false,
                                              llvm::GlobalValue::PrivateLinkage,
                                              builder->getFalse(), fn->getName().str() + ".done");
  return emitHelperBody(fn, /*clearDebugLoc=*/false, [&]() -> void {
    auto* cleanupBlock = createBlock("cleanup", fn);
    auto* doneBlock = createBlock("done", fn);
    auto* alreadyDone = builder->CreateLoad(builder->getInt1Ty(), doneGlobal, "arc.cleanup.done");
    builder->CreateCondBr(alreadyDone, doneBlock, cleanupBlock);

    builder->SetInsertPoint(cleanupBlock);
    builder->CreateStore(builder->getTrue(), doneGlobal);
    if (emitArcDebug) {
      builder->CreateCall(
          getOrCreateArcDebugCleanupBeginFunction(),
          {builder->getInt64(static_cast<std::int64_t>(moduleArcTrackedRoots.size()))});
    }
    emitReleaseRegisteredModuleArcRoots();
    builder->CreateBr(doneBlock);

    builder->SetInsertPoint(doneBlock);
    builder->CreateRetVoid();
  });
}

auto Codegen::emitCallPendingModuleFinis() -> void {
  if (pendingModuleFinis == nullptr) {
    return;
  }
  auto* fnTy = llvm::FunctionType::get(builder->getVoidTy(), {}, false);
  for (const std::string& fini : llvm::reverse(*pendingModuleFinis)) {
    if (!fini.empty()) {
      builder->CreateCall(theModule->getOrInsertFunction(fini, fnTy));
    }
  }
}

auto Codegen::emitCallPendingModuleInits() -> void {
  if (pendingModuleInits == nullptr || pendingModuleInits->empty()) {
    return;
  }
  // Dependencies finish compiling (and are pushed) first, so they initialize first.
  auto savedIp = builder->saveIP();
  llvm::BasicBlock& entry = topLevelFunc->getEntryBlock();
  builder->SetInsertPoint(&entry, entry.getFirstInsertionPt());
  // With -g every call to a definition needs a location: imports are linked into this module.
  setDebugLoc(parser != nullptr && parser->getAst() != nullptr ? parser->getAst()->getSpan()
                                                               : llvm::SMRange());
  auto* initTy = llvm::FunctionType::get(builder->getInt64Ty(), {}, false);
  for (const std::string& sym : *pendingModuleInits) {
    builder->CreateCall(theModule->getOrInsertFunction(sym, initTy));
  }
  builder->restoreIP(savedIp);
}

auto Codegen::getTbaaScalarTag(llvm::MDNode*& cache, llvm::StringRef typeName) -> llvm::MDNode* {
  // One root for every Lesma access type: tags under it never alias each other, and accesses
  // without a tag (raw pointers, `any`, C memory, plain class fields) alias all of them.
  if (cache == nullptr) {
    llvm::MDBuilder mdb(theModule->getContext());
    llvm::MDNode* root = mdb.createTBAARoot("lesma.tbaa");
    llvm::MDNode* node = mdb.createTBAAScalarTypeNode(typeName, root);
    cache = mdb.createTBAAStructTagNode(node, node, 0);
  }
  return cache;
}

auto Codegen::getTbaaListHeaderTag() -> llvm::MDNode* {
  return getTbaaScalarTag(tbaaListHeaderTag, "lesma.list.header");
}

auto Codegen::getTbaaListElemTag() -> llvm::MDNode* {
  return getTbaaScalarTag(tbaaListElemTag, "lesma.list.elem");
}

auto Codegen::getTbaaListStorageTag() -> llvm::MDNode* {
  return getTbaaScalarTag(tbaaListStorageTag, "lesma.list.storage");
}

auto Codegen::getTbaaArcHeaderTag() -> llvm::MDNode* {
  return getTbaaScalarTag(tbaaArcHeaderTag, "lesma.arc.header");
}

auto Codegen::emitLoadListStorage(lesma::Type* listClassType, llvm::Value* listObject)
    -> llvm::Value* {
  // A `list<T>` object's one field, the `__buffer<T>` header, set by every constructor before the
  // object is used: never null and always a whole header. Only these loads carry the storage
  // tag; the prelude's own `self.storage` reads and writes have none, so they order with them.
  unsigned const bufIdx = TypeUtils::classDataFieldStructIndex(listClassType, 0U);
  auto* storagePtr = builder->CreateStructGEP(getOrCreateLlvmType(listClassType), listObject,
                                              bufIdx, "list.storage.ptr");
  auto* load = builder->CreateLoad(builder->getPtrTy(), storagePtr, "list.storage");
  llvm::LLVMContext& ctx = theModule->getContext();
  load->setMetadata(llvm::LLVMContext::MD_tbaa, getTbaaListStorageTag());
  load->setMetadata(llvm::LLVMContext::MD_nonnull, llvm::MDNode::get(ctx, {}));
  load->setMetadata(llvm::LLVMContext::MD_noundef, llvm::MDNode::get(ctx, {}));
  auto* headerBytes = llvm::ConstantAsMetadata::get(builder->getInt64(LIST_HEADER_BYTES));
  load->setMetadata(llvm::LLVMContext::MD_dereferenceable, llvm::MDNode::get(ctx, {headerBytes}));
  auto* headerAlign = llvm::ConstantAsMetadata::get(builder->getInt64(8));
  load->setMetadata(llvm::LLVMContext::MD_align, llvm::MDNode::get(ctx, {headerAlign}));
  return load;
}

auto Codegen::getRuntimeStrDestroyArg(lesma::Type* strClass) -> llvm::Value* {
  // Pass nullptr when ARC debug/trace is off so `LesmaRuntime` can allocate small inline strings
  // from its lock-free 64-byte slab pool (with `__lesma_rt_str_destroy_slab`). When ARC debug or
  // trace is active, pass the module's `__lesma_arc_destroy_(struct_str)` so every alloc/free
  // updates the module's live-object counter.
  if (!emitArcDebug && !emitArcTrace) {
    return llvm::ConstantPointerNull::get(builder->getPtrTy());
  }
  getOrCreateLlvmType(strClass);
  return getOrCreateArcDestroyFunction(strClass);
}

auto Codegen::getOrCreateListGrowHelper() -> llvm::Function* {
  constexpr llvm::StringRef NAME = "__lesma_list_grow";
  if (llvm::Function* existing = theModule->getFunction(NAME)) {
    return existing;
  }
  auto* fnTy = llvm::FunctionType::get(
      builder->getVoidTy(), {builder->getPtrTy(), builder->getInt64Ty(), builder->getInt64Ty()},
      false);
  auto* fn = llvm::Function::Create(fnTy, llvm::GlobalValue::LinkOnceODRLinkage, NAME, *theModule);
  fn->setVisibility(llvm::GlobalValue::HiddenVisibility);
  fn->addFnAttr(llvm::Attribute::NoUnwind);
  fn->addFnAttr(llvm::Attribute::NoInline);
  fn->addFnAttr(llvm::Attribute::Cold);
  return emitHelperBody(fn, /*clearDebugLoc=*/true, [&]() -> void {
    auto* listStructTy = getOrCreateSharedStruct(
        "lesma.list.raw", {builder->getPtrTy(), builder->getInt64Ty(), builder->getInt64Ty()});
    llvm::Value* listHandle = fn->getArg(0);
    llvm::Value* minCapacity = fn->getArg(1);
    llvm::Value* elementSize = fn->getArg(2);
    auto* dataSlot = builder->CreateStructGEP(listStructTy, listHandle, 0, "list.data.slot");
    auto* capSlot = builder->CreateStructGEP(listStructTy, listHandle, 2, "list.cap.slot");
    auto* curData = builder->CreateLoad(builder->getPtrTy(), dataSlot, "list.data.cur");
    curData->setMetadata(llvm::LLVMContext::MD_tbaa, getTbaaListHeaderTag());
    auto* capacity = builder->CreateLoad(builder->getInt64Ty(), capSlot, "list.cap.cur");
    capacity->setMetadata(llvm::LLVMContext::MD_tbaa, getTbaaListHeaderTag());
    auto* doubledCap = builder->CreateShl(capacity, builder->getInt64(1), "list.cap.doubled");
    auto* baseCap = builder->CreateSelect(builder->CreateICmpEQ(capacity, builder->getInt64(0)),
                                          builder->getInt64(8), doubledCap);
    auto* newCap = builder->CreateSelect(builder->CreateICmpSGE(baseCap, minCapacity), baseCap,
                                         minCapacity, "list.cap.new");
    auto* newBytes = builder->CreateMul(newCap, elementSize, "list.grow.bytes");
    auto* allocBlock = createBlock("alloc", fn);
    auto* reallocBlock = createBlock("realloc", fn);
    auto* storeBlock = createBlock("store", fn);
    builder->CreateCondBr(builder->CreateIsNull(curData), allocBlock, reallocBlock);

    builder->SetInsertPoint(allocBlock);
    auto* allocatedData = emitMalloc(newBytes, "list.grow.alloc");
    builder->CreateBr(storeBlock);

    builder->SetInsertPoint(reallocBlock);
    auto* reallocatedData = emitRealloc(curData, newBytes, "list.grow.realloc");
    builder->CreateBr(storeBlock);

    builder->SetInsertPoint(storeBlock);
    auto* newData = builder->CreatePHI(builder->getPtrTy(), 2, "list.grow.result");
    newData->addIncoming(allocatedData, allocBlock);
    newData->addIncoming(reallocatedData, reallocBlock);
    auto* stData = builder->CreateStore(newData, dataSlot);
    stData->setMetadata(llvm::LLVMContext::MD_tbaa, getTbaaListHeaderTag());
    auto* stCap = builder->CreateStore(newCap, capSlot);
    stCap->setMetadata(llvm::LLVMContext::MD_tbaa, getTbaaListHeaderTag());
    builder->CreateRetVoid();
  });
}

auto Codegen::emitListLength(lesma::Type* listType, llvm::Value* listHandle) -> llvm::Value* {
  auto* structType = getOrCreateListStructType(listType);
  auto* lenPtr = builder->CreateStructGEP(structType, listHandle, 1, "list.len.ptr");
  auto* ld = builder->CreateLoad(builder->getInt64Ty(), lenPtr, "list.len");
  ld->setMetadata(llvm::LLVMContext::MD_tbaa, getTbaaListHeaderTag());
  // A length is a count of allocated elements, never negative: with this the bounds check's
  // `index <u length` and a loop's `index <s length` are one fact to LLVM.
  llvm::MDBuilder mdb(theModule->getContext());
  ld->setMetadata(llvm::LLVMContext::MD_range,
                  mdb.createRange(llvm::APInt(64, 0), llvm::APInt::getSignedMaxValue(64)));
  return ld;
}

auto Codegen::emitListCapacity(lesma::Type* listType, llvm::Value* listHandle) -> llvm::Value* {
  auto* structType = getOrCreateListStructType(listType);
  auto* capPtr = builder->CreateStructGEP(structType, listHandle, 2, "list.cap.ptr");
  auto* ld = builder->CreateLoad(builder->getInt64Ty(), capPtr, "list.cap");
  ld->setMetadata(llvm::LLVMContext::MD_tbaa, getTbaaListHeaderTag());
  return ld;
}

auto Codegen::emitListDataPtr(lesma::Type* listType, llvm::Value* listHandle) -> llvm::Value* {
  auto* structType = getOrCreateListStructType(listType);
  auto* dataPtrPtr = builder->CreateStructGEP(structType, listHandle, 0, "list.data.ptr.ptr");
  auto* ld = builder->CreateLoad(builder->getPtrTy(), dataPtrPtr, "list.data.ptr");
  ld->setMetadata(llvm::LLVMContext::MD_tbaa, getTbaaListHeaderTag());
  return ld;
}

auto Codegen::emitStoreListDataPtr(lesma::Type* listType, llvm::Value* listHandle,
                                   llvm::Value* dataValue) -> void {
  auto* structType = getOrCreateListStructType(listType);
  auto* st = builder->CreateStore(
      dataValue, builder->CreateStructGEP(structType, listHandle, 0, "list.data.slot"));
  st->setMetadata(llvm::LLVMContext::MD_tbaa, getTbaaListHeaderTag());
}

auto Codegen::emitStoreListLength(lesma::Type* listType, llvm::Value* listHandle,
                                  llvm::Value* length) -> void {
  auto* structType = getOrCreateListStructType(listType);
  auto* st = builder->CreateStore(
      length, builder->CreateStructGEP(structType, listHandle, 1, "list.len.slot"));
  st->setMetadata(llvm::LLVMContext::MD_tbaa, getTbaaListHeaderTag());
}

auto Codegen::emitStoreListCapacity(lesma::Type* listType, llvm::Value* listHandle,
                                    llvm::Value* capacity) -> void {
  auto* structType = getOrCreateListStructType(listType);
  auto* st = builder->CreateStore(
      capacity, builder->CreateStructGEP(structType, listHandle, 2, "list.cap.slot"));
  st->setMetadata(llvm::LLVMContext::MD_tbaa, getTbaaListHeaderTag());
}

auto Codegen::emitListClear(lesma::Type* listType, llvm::Value* listHandle) -> void {
  emitReleaseListElements(listType, listHandle, "list.clear", ".release.done", "");
  emitFreeUnlessNull(emitListDataPtr(listType, listHandle), "list.clear.free", "list.clear.done");
  emitResetList(listType, listHandle);
}

auto Codegen::emitResetList(lesma::Type* listType, llvm::Value* listHandle) -> void {
  emitStoreListDataPtr(listType, listHandle, llvm::ConstantPointerNull::get(builder->getPtrTy()));
  emitStoreListLength(listType, listHandle, builder->getInt64(0));
  emitStoreListCapacity(listType, listHandle, builder->getInt64(0));
}

auto Codegen::emitListElementPointerUnchecked(lesma::Type* listType, llvm::Value* listHandle,
                                              llvm::Value* index) -> llvm::Value* {
  auto* dataPtr = emitListDataPtr(listType, listHandle);
  return builder->CreateInBoundsGEP(getListStoredElementType(listType), dataPtr, index,
                                    "list.elem.ptr");
}

auto Codegen::emitListElementPointer(llvm::SMRange /*span*/, lesma::Type* listType,
                                     llvm::Value* listHandle, llvm::Value* index) -> llvm::Value* {
  // Bounds check: single unsigned comparison (index <u length) checks 0 <= index < length when
  // length >= 0.
  llvm::Function* parentFunction = builder->GetInsertBlock()->getParent();
  auto* okBlock = createBlock("list.bounds.ok", parentFunction);
  auto* failBlock = createBlock("list.bounds.fail", parentFunction);
  auto* length = emitListLength(listType, listHandle);
  // Read the data pointer beside the length, before the check: the header is always there, so
  // the load needs no speculation (LLVM drops a speculated load's TBAA tag, and an untagged load
  // of the data pointer may alias every element store, which keeps it inside loops).
  auto* dataPtr = emitListDataPtr(listType, listHandle);
  auto* inRange = builder->CreateICmpULT(index, length);
  auto* br = builder->CreateCondBr(inRange, okBlock, failBlock);
  llvm::MDBuilder mdb(theModule->getContext());
  br->setMetadata(llvm::LLVMContext::MD_prof, mdb.createBranchWeights(1000, 1));

  builder->SetInsertPoint(failBlock);
  emitRuntimeStderrMessage("Index out of range\n");
  emitExit(1);
  builder->CreateUnreachable();

  builder->SetInsertPoint(okBlock);
  return builder->CreateInBoundsGEP(getListStoredElementType(listType), dataPtr, index,
                                    "list.elem.ptr");
}

auto Codegen::emitListEnsureCapacity(lesma::Type* listType, llvm::Value* listHandle,
                                     llvm::Value* minCapacity) -> void {
  llvm::Function* parentFunction = builder->GetInsertBlock()->getParent();
  auto* growBlock = createBlock("list.grow", parentFunction);
  auto* doneBlock = createBlock("list.grow.done", parentFunction);
  auto* capacity = emitListCapacity(listType, listHandle);
  auto* br = builder->CreateCondBr(builder->CreateICmpSGE(capacity, minCapacity), doneBlock,
                                   growBlock);
  llvm::MDBuilder mdb(theModule->getContext());
  br->setMetadata(llvm::LLVMContext::MD_prof, mdb.createBranchWeights(1000, 1));

  builder->SetInsertPoint(growBlock);
  auto* elementSize =
      builder->getInt64(getListElementAllocSize(getListStoredElementType(listType)));
  builder->CreateCall(getOrCreateListGrowHelper(), {listHandle, minCapacity, elementSize});
  builder->CreateBr(doneBlock);

  builder->SetInsertPoint(doneBlock);
}

auto Codegen::emitListDeepCopy(std::unique_ptr<lesma::Value>& result, lesma::Type* listType,
                               llvm::Value* listHandle) -> llvm::Value* {
  auto& dataLayout = theModule->getDataLayout();
  auto* headerSize = builder->getInt64(
      dataLayout.getTypeAllocSize(getOrCreateListStructType(listType)).getFixedValue());
  auto* newHandle =
      emitArcAlloc(headerSize, getOrCreateArcDestroyFunction(listType), "list.copy.header");
  auto* length = emitListLength(listType, listHandle);
  auto* capacity = emitListCapacity(listType, listHandle);
  emitStoreListLength(listType, newHandle, length);
  emitStoreListCapacity(listType, newHandle, capacity);
  auto* elementType = listType->getElementType();
  auto* elementLlvmType = getListStoredElementType(listType);
  auto* elementSize = builder->getInt64(getListElementAllocSize(elementLlvmType));
  auto* hasCapacity = builder->CreateICmpSGT(capacity, builder->getInt64(0));
  auto* dataSlot = builder->CreateAlloca(builder->getPtrTy(), nullptr, "list.copy.data.slot");
  builder->CreateStore(llvm::ConstantPointerNull::get(builder->getPtrTy()), dataSlot);

  llvm::Function* parentFunction = builder->GetInsertBlock()->getParent();
  auto* copyElementsBlock = createBlock("list.copy.elements", parentFunction);
  auto* doneBlock = createBlock("list.copy.done", parentFunction);
  builder->CreateCondBr(hasCapacity, copyElementsBlock, doneBlock);

  builder->SetInsertPoint(copyElementsBlock);
  auto* newBytes = builder->CreateMul(capacity, elementSize, "list.copy.bytes");
  auto* initBytes = builder->CreateMul(length, elementSize, "list.copy.initbytes");
  auto* newData = emitMalloc(newBytes, "list.copy.data");
  builder->CreateStore(newData, dataSlot);
  // A class whose first field is a buffer (`list<T>`) is copied with its `copy` method.
  bool isNestedListLike = false;
  if (elementType->is(BaseType::TY_CLASS)) {
    auto fields = elementType->getFields();
    isNestedListLike = !fields.empty() && fields.front()->type != nullptr &&
                       fields.front()->type->is(BaseType::TY_ARRAY);
  }
  if (elementType->is(BaseType::TY_ARRAY) || isNestedListLike ||
      TypeUtils::containsArcManagedValue(elementType)) {
    auto* indexPtr = builder->CreateAlloca(builder->getInt64Ty(), nullptr, "list.copy.index");
    builder->CreateStore(builder->getInt64(0), indexPtr);
    auto* loopCond = createBlock("list.copy.loop.cond", parentFunction);
    auto* loopBody = createBlock("list.copy.loop.body", parentFunction);
    auto* loopInc = createBlock("list.copy.loop.inc", parentFunction);
    builder->CreateBr(loopCond);

    builder->SetInsertPoint(loopCond);
    auto* index = builder->CreateLoad(builder->getInt64Ty(), indexPtr);
    builder->CreateCondBr(builder->CreateICmpSLT(index, length), loopBody, doneBlock);

    builder->SetInsertPoint(loopBody);
    auto* oldElementPtr = emitListElementPointer({}, listType, listHandle, index);
    llvm::Value* element = builder->CreateLoad(elementLlvmType, oldElementPtr);
    if (elementType->is(BaseType::TY_ARRAY)) {
      element = emitListDeepCopy(result, elementType, element);
    } else if (isNestedListLike) {
      lesma::Value oldValue("", elementType, element);
      element = callMethodByName(result, {}, &oldValue, "copy")->getLlvmValue();
    } else {
      emitRetainLoadedValue(elementType, element);
    }
    builder->CreateStore(element,
                         builder->CreateGEP(elementLlvmType, newData, index, "list.copy.elem.ptr"));
    builder->CreateBr(loopInc);

    builder->SetInsertPoint(loopInc);
    auto* nextIndex = builder->CreateAdd(builder->CreateLoad(builder->getInt64Ty(), indexPtr),
                                         builder->getInt64(1));
    builder->CreateStore(nextIndex, indexPtr);
    builder->CreateBr(loopCond);
  } else {
    builder->CreateCall(memcpyFunction(),
                        {newData, emitListDataPtr(listType, listHandle), initBytes});
    builder->CreateBr(doneBlock);
  }

  builder->SetInsertPoint(doneBlock);
  emitStoreListDataPtr(listType, newHandle, builder->CreateLoad(builder->getPtrTy(), dataSlot));
  return newHandle;
}

auto Codegen::lookupClassStructSymbol(std::unique_ptr<lesma::Value>& result, lesma::Type* classTy)
    -> Value* {
  if (classTy == nullptr || !classTy->is(BaseType::TY_CLASS)) {
    return nullptr;
  }
  if (auto it = specializedClassSymbolsByType.find(classTy);
      it != specializedClassSymbolsByType.end()) {
    return it->second;
  }
  if (auto envIt = specializedClassTypeEnvs.find(classTy);
      envIt != specializedClassTypeEnvs.end() &&
      llvm::all_of(envIt->second,
                   [this](const auto& binding) { return isTypeFullyConcrete(binding.second); })) {
    if (const Class* templateAst =
            findGenericClassAstForTemplateType(templateOfSpecialization(classTy))) {
      return emitClassMonomorph(result, classTy, templateAst);
    }
  }
  // Only this very class: a module may declare a class with the name of an imported one
  // (`class Item` beside `m.Item`); then the imported one is found below. Importers may hold
  // their own copy of an imported class type; the declaration identifies the class.
  llvm::SMLoc const declared = classTy->getDeclarationSpan().Start;
  auto lookup = [&](SymbolTable* table, const std::string& name, bool needsDeclaration) -> Value* {
    Value* v = table->lookupStruct(name);
    if (v == nullptr || v->getType() == nullptr) {
      return nullptr;
    }
    bool const sameDeclaration = declared.isValid()
                                     ? v->getType()->getDeclarationSpan().Start == declared
                                     : !needsDeclaration;
    return v->getType() == classTy || sameDeclaration ? v : nullptr;
  };
  if (auto* st = llvm::dyn_cast_if_present<llvm::StructType>(classTy->getLlvmType());
      st != nullptr && st->hasName()) {
    if (Value* v = lookup(scope, st->getName().str(), false)) {
      return v;
    }
  }
  const std::string& displayName = classTy->getDisplayName();
  if (displayName.empty()) {
    return nullptr;
  }
  if (Value* v = lookup(scope, displayName, false)) {
    return v;
  }
  // Not visible from here: a class that generic code from another module uses (`Condition` inside
  // `Channel<T>` when only `Channel` was imported). Types are shared between modules, so match the
  // class itself in the template's home scope and the imported modules.
  if (!specializationHomeScopes.empty() && specializationHomeScopes.back() != nullptr) {
    if (Value* v = lookup(specializationHomeScopes.back(), displayName, true)) {
      return v;
    }
  }
  for (const auto& imported : *importedScopes) {
    if (imported != nullptr) {
      if (Value* v = lookup(imported.get(), displayName, true)) {
        return v;
      }
    }
  }
  return nullptr;
}

auto Codegen::specializedClassEnvFor(std::unique_ptr<lesma::Value>& result, lesma::Type* classTy)
    -> const std::unordered_map<std::string, lesma::Type*>* {
  if (classTy == nullptr || !classTy->is(BaseType::TY_CLASS)) {
    return nullptr;
  }
  if (auto it = specializedClassTypeEnvs.find(classTy); it != specializedClassTypeEnvs.end()) {
    return &it->second;
  }
  if (Value* sym = lookupClassStructSymbol(result, classTy);
      sym != nullptr && sym->getType() != nullptr) {
    if (auto it = specializedClassTypeEnvs.find(sym->getType());
        it != specializedClassTypeEnvs.end()) {
      return &it->second;
    }
  }
  return nullptr;
}

auto Codegen::specializedNominalEnvFor(std::unique_ptr<lesma::Value>& result,
                                       lesma::Type* nominalTy)
    -> const std::unordered_map<std::string, lesma::Type*>* {
  if (nominalTy == nullptr) {
    return nullptr;
  }
  if (nominalTy->is(BaseType::TY_CLASS)) {
    return specializedClassEnvFor(result, nominalTy);
  }
  if (nominalTy->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
    return specializedTraitExistentialEnvFor(nominalTy);
  }
  if (nominalTy->is(BaseType::TY_ENUM)) {
    if (auto it = specializedClassTypeEnvs.find(nominalTy); it != specializedClassTypeEnvs.end()) {
      return &it->second;
    }
  }
  return nullptr;
}

auto Codegen::specializedTraitExistentialEnvFor(lesma::Type* existentialTy)
    -> const std::unordered_map<std::string, lesma::Type*>* {
  if (existentialTy == nullptr || !existentialTy->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
    return nullptr;
  }
  if (auto it = specializedClassTypeEnvs.find(existentialTy);
      it != specializedClassTypeEnvs.end()) {
    return &it->second;
  }
  // A specialization the typechecker made (`Iterator<int>` as a declared type) carries its
  // arguments, in the order of the trait's type parameters.
  auto decl = traitDeclByName.find(traitExistentialBaseName(existentialTy->getDisplayName()));
  if (existentialTy->getSpecializationTemplate() == nullptr || decl == traitDeclByName.end() ||
      decl->second == nullptr) {
    return nullptr;
  }
  std::vector<std::string> const names = decl->second->getGenericParams();
  const std::vector<lesma::Type*>& args = existentialTy->getSpecializationArgs();
  if (names.size() != args.size()) {
    return nullptr;
  }
  std::unordered_map<std::string, lesma::Type*> env;
  for (size_t i = 0; i < names.size(); ++i) {
    env[names[i]] = args[i];
  }
  return &(specializedClassTypeEnvs[existentialTy] = std::move(env));
}

auto Codegen::lookupClassVtableGlobal(std::unique_ptr<lesma::Value>& result, lesma::Type* classTy)
    -> llvm::GlobalVariable* {
  if (classTy == nullptr) {
    return nullptr;
  }
  if (auto it = classVtableGlobals.find(classTy); it != classVtableGlobals.end()) {
    return it->second;
  }
  if (Value* sym = lookupClassStructSymbol(result, classTy);
      sym != nullptr && sym->getType() != nullptr) {
    if (auto it = classVtableGlobals.find(sym->getType()); it != classVtableGlobals.end()) {
      return it->second;
    }
  }
  return nullptr;
}
