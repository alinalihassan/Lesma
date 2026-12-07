#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>

#include <llvm/IR/Intrinsics.h>
#include <llvm/TargetParser/Triple.h>

#include "Codegen.h"

#include "liblesma/Backend/CodegenError.h"
#include "liblesma/Backend/CodegenRuntimeNames.h"
#include "liblesma/Common/Stdlib.h"
#include "liblesma/Common/Utils.h"
#include "liblesma/Symbol/Type.h"
#include "liblesma/Symbol/TypeUtils.h"
#include "liblesma/Symbol/Value.h"

namespace lesma {

enum class Codegen::BuiltinIntrinsicKind : std::uint8_t {
  CstrByteAt,
  CstrByteSet,
  StrConcat,
  StrSlice,
  CstrIndexOf,
  CstrOffset,
  BufferNew,
  BufferLen,
  BufferCopy,
  BufferClear,
  BufferPush,
  BufferGet,
  BufferSet,
  BufferPop,
  Hash,
  Hashable,
  ThreadSpawn,
  ThreadJoin,
  ThreadDetach,
  CpuCount,
  Atomic,
  CoroResume,
  CoroBegin,
  CoroAwait,
};

auto Codegen::classifyBuiltinIntrinsic(std::string_view name)
    -> std::optional<BuiltinIntrinsicKind> {
  static const std::unordered_map<std::string_view, BuiltinIntrinsicKind> kTable = {
      {"__cstr_byte_at", BuiltinIntrinsicKind::CstrByteAt},
      {"__cstr_byte_set", BuiltinIntrinsicKind::CstrByteSet},
      {"__str_concat", BuiltinIntrinsicKind::StrConcat},
      {"__str_slice", BuiltinIntrinsicKind::StrSlice},
      {"__cstr_index_of", BuiltinIntrinsicKind::CstrIndexOf},
      {"__cstr_offset", BuiltinIntrinsicKind::CstrOffset},
      {"__buffer_new", BuiltinIntrinsicKind::BufferNew},
      {"__buffer_len", BuiltinIntrinsicKind::BufferLen},
      {"__buffer_copy", BuiltinIntrinsicKind::BufferCopy},
      {"__buffer_clear", BuiltinIntrinsicKind::BufferClear},
      {"__buffer_push", BuiltinIntrinsicKind::BufferPush},
      {"__buffer_get", BuiltinIntrinsicKind::BufferGet},
      {"__buffer_set", BuiltinIntrinsicKind::BufferSet},
      {"__buffer_pop", BuiltinIntrinsicKind::BufferPop},
      {"__hash", BuiltinIntrinsicKind::Hash},
      {"__hashable", BuiltinIntrinsicKind::Hashable},
      {"__thread_spawn", BuiltinIntrinsicKind::ThreadSpawn},
      {"__thread_join", BuiltinIntrinsicKind::ThreadJoin},
      {"__thread_detach", BuiltinIntrinsicKind::ThreadDetach},
      {"__cpu_count", BuiltinIntrinsicKind::CpuCount},
      {"__coro_resume", BuiltinIntrinsicKind::CoroResume},
      {"__coro_begin", BuiltinIntrinsicKind::CoroBegin},
      {"__coro_await", BuiltinIntrinsicKind::CoroAwait},
      {"__atomic_load", BuiltinIntrinsicKind::Atomic},
      {"__atomic_store", BuiltinIntrinsicKind::Atomic},
      {"__atomic_add", BuiltinIntrinsicKind::Atomic},
      {"__atomic_cas", BuiltinIntrinsicKind::Atomic},
  };
  auto const it = kTable.find(name);
  if (it == kTable.end()) {
    return std::nullopt;
  }
  return it->second;
}

auto Codegen::isListIntrinsicName(const std::string& functionName) const -> bool {
  return classifyBuiltinIntrinsic(functionName).has_value();
}

auto Codegen::genListIntrinsicCall(std::unique_ptr<lesma::Value>& result, const FuncCall* node,
                                   const std::vector<lesma::Type*>& paramTypes,
                                   const std::vector<llvm::Value*>& paramsLLVM,
                                   const std::vector<lesma::Value*>& argValues)
    -> std::unique_ptr<lesma::Value> {
  auto const kindOpt = classifyBuiltinIntrinsic(node->getName());
  llvm::Type* i8 = builder->getInt8Ty();
  if (!kindOpt.has_value()) {
    throw CodegenError(node->getSpan(), "Unknown compiler intrinsic {}", node->getName());
  }
  BuiltinIntrinsicKind const kind = *kindOpt;
  auto expectArgs = [&](size_t count, const char* message) -> void {
    if (paramTypes.size() != count || paramsLLVM.size() != count) {
      throw CodegenError(node->getSpan(), "{}", message);
    }
  };
  // Argument \p index as lowered, carrying the original's ownership (an owned temporary, such as
  // `f(x)` in `__buffer_push(out.storage, f(x))`, is +1).
  auto loweredArg = [&](size_t index) -> Value {
    Value arg("", paramTypes[index], paramsLLVM[index]);
    if (index < argValues.size() && argValues[index] != nullptr) {
      arg.setArcOwnedValue(argValues[index]->getArcOwnedValue());
    }
    return arg;
  };
  // After storing argument \p index into a list: the element took over an owned temporary's
  // reference (\p elementOwned), else it retained its own and the temporary is released. Without
  // this, list.map leaked every heap value its callback returned.
  auto settleStoredArg = [&](size_t index, bool elementOwned) -> void {
    if (index >= argValues.size() || argValues[index] == nullptr) {
      return;
    }
    if (elementOwned) {
      argValues[index]->setArcOwnedValue(false);
    } else {
      releaseOwnedTemporary(argValues[index]);
    }
  };
  auto cstrValue = [this](llvm::Value* value) -> std::unique_ptr<Value> {
    return std::make_unique<Value>("", types.primitive(BaseType::TY_STRING, builder->getPtrTy()),
                                   value);
  };

  switch (kind) {
  case BuiltinIntrinsicKind::ThreadSpawn:
    if (paramsLLVM.size() != 1U || paramsLLVM[0] == nullptr) {
      throw CodegenError(node->getSpan(), "__thread_spawn expects one closure");
    }
    return std::make_unique<Value>("", types.integer(64, true, builder->getInt64Ty()),
                                   emitThreadSpawn(paramsLLVM[0]));
  case BuiltinIntrinsicKind::ThreadJoin:
  case BuiltinIntrinsicKind::ThreadDetach:
    if (paramsLLVM.size() != 1U) {
      throw CodegenError(node->getSpan(), "{} expects a thread handle", node->getName());
    }
    emitThreadJoinOrDetach(paramsLLVM[0], kind == BuiltinIntrinsicKind::ThreadJoin);
    return std::make_unique<Value>("", types.primitive(BaseType::TY_VOID, builder->getVoidTy()),
                                   nullptr);
  case BuiltinIntrinsicKind::CoroResume:
    if (paramsLLVM.size() != 1U) {
      throw CodegenError(node->getSpan(), "__coro_resume expects a coroutine handle");
    }
    builder->CreateIntrinsic(llvm::Intrinsic::coro_resume, {},
                             {builder->CreateIntToPtr(paramsLLVM[0], builder->getPtrTy())});
    return std::make_unique<Value>("", types.primitive(BaseType::TY_VOID, builder->getVoidTy()),
                                   nullptr);
  case BuiltinIntrinsicKind::CoroBegin:
  case BuiltinIntrinsicKind::CoroAwait:
    // Lowered where the call's argument values are at hand (see Codegen::genFuncCall).
    throw CodegenError(node->getSpan(), "{} is only valid in an async function", node->getName());
  case BuiltinIntrinsicKind::CpuCount:
    return std::make_unique<Value>("", types.integer(64, true, builder->getInt64Ty()),
                                   emitCpuCount());
  case BuiltinIntrinsicKind::Atomic: {
    if (paramsLLVM.empty()) {
      throw CodegenError(node->getSpan(), "{} expects a cell", node->getName());
    }
    llvm::Value* out = emitAtomicCellOp(node->getName(), paramsLLVM);
    if (node->getName() == "__atomic_store") {
      return std::make_unique<Value>("", types.primitive(BaseType::TY_VOID, builder->getVoidTy()),
                                     nullptr);
    }
    if (node->getName() == "__atomic_cas") {
      return std::make_unique<Value>("", types.primitive(BaseType::TY_BOOL, builder->getInt1Ty()),
                                     out);
    }
    return std::make_unique<Value>("", types.integer(64, true, builder->getInt64Ty()), out);
  }
  case BuiltinIntrinsicKind::Hashable: {
    if (paramTypes.size() != 1U) {
      throw CodegenError(node->getSpan(), "__hashable expects one argument");
    }
    auto* boolTy = types.primitive(BaseType::TY_BOOL, builder->getInt1Ty());
    return std::make_unique<Value>(
        "", boolTy, builder->getInt1(hashKeyKind(paramTypes[0]) != HashKeyKind::None));
  }
  case BuiltinIntrinsicKind::Hash: {
    expectArgs(1U, "__hash expects one argument");
    auto* intTy = types.integer(64, true, builder->getInt64Ty());
    return std::make_unique<Value>("", intTy, emitHashValue(paramTypes[0], paramsLLVM[0]));
  }
  case BuiltinIntrinsicKind::CstrByteAt: {
    expectArgs(2U, "__cstr_byte_at expects cstr and index");
    auto* gep = builder->CreateInBoundsGEP(i8, paramsLLVM[0], paramsLLVM[1], "cstr.byte.ptr");
    auto* byteVal = builder->CreateLoad(i8, gep);
    auto* int8Ty = cacheType(std::make_unique<Type>(BaseType::TY_INT, i8));
    int8Ty->setIntWidth(8);
    int8Ty->setSigned(false);
    return std::make_unique<Value>("", int8Ty, byteVal);
  }
  case BuiltinIntrinsicKind::CstrByteSet: {
    expectArgs(3U, "__cstr_byte_set expects cstr, index, and int8");
    auto* gep = builder->CreateInBoundsGEP(i8, paramsLLVM[0], paramsLLVM[1], "cstr.set.ptr");
    llvm::Value* v = paramsLLVM[2];
    if (!v->getType()->isIntegerTy(8)) {
      v = builder->CreateTrunc(v, i8);
    }
    builder->CreateStore(v, gep);
    return makeVoidValue();
  }
  case BuiltinIntrinsicKind::StrConcat: {
    expectArgs(2U, "__str_concat expects two cstr arguments");
    auto strlenFn =
        runtimeFunction(codegen::runtime::STRLEN, builder->getInt64Ty(), {builder->getPtrTy()});
    auto memcpyFn = memcpyFunction();
    llvm::Value* la = paramsLLVM[0];
    llvm::Value* lb = paramsLLVM[1];
    auto* lenA = builder->CreateCall(strlenFn, {la}, "strcat.lenA");
    auto* lenB = builder->CreateCall(strlenFn, {lb}, "strcat.lenB");
    auto* total =
        builder->CreateAdd(builder->CreateAdd(lenA, lenB), builder->getInt64(1), "strcat.total");
    llvm::Value* buf = emitMalloc(total, "strcat.buf");
    builder->CreateCall(memcpyFn, {buf, la, lenA});
    auto* tail = builder->CreateInBoundsGEP(i8, buf, lenA, "strcat.tail");
    builder->CreateCall(memcpyFn, {tail, lb, lenB});
    auto* endPtr = builder->CreateInBoundsGEP(
        i8, buf, builder->CreateSub(total, builder->getInt64(1)), "strcat.nul");
    builder->CreateStore(llvm::ConstantInt::get(i8, 0), endPtr);
    return cstrValue(buf);
  }
  case BuiltinIntrinsicKind::StrSlice: {
    expectArgs(3U, "__str_slice expects cstr, start, and length");
    llvm::Value* s = paramsLLVM[0];
    llvm::Value* start = paramsLLVM[1];
    llvm::Value* len = paramsLLVM[2];
    llvm::Function* parentFunction = builder->GetInsertBlock()->getParent();
    auto* emptyBlock = createBlock("slice.empty", parentFunction);
    auto* copyBlock = createBlock("slice.copy", parentFunction);
    auto* mergeBlock = createBlock("slice.merge", parentFunction);
    auto* lenPos = builder->CreateICmpSGT(len, builder->getInt64(0));
    builder->CreateCondBr(lenPos, copyBlock, emptyBlock);

    builder->SetInsertPoint(emptyBlock);
    llvm::Value* emptyBuf = emitMalloc(builder->getInt64(1), "slice.empty.buf");
    builder->CreateStore(llvm::ConstantInt::get(i8, 0), emptyBuf);
    builder->CreateBr(mergeBlock);

    builder->SetInsertPoint(copyBlock);
    auto* total = builder->CreateAdd(len, builder->getInt64(1), "slice.total");
    llvm::Value* buf = emitMalloc(total, "slice.buf");
    auto* src = builder->CreateInBoundsGEP(i8, s, start, "slice.src");
    builder->CreateCall(memcpyFunction(), {buf, src, len});
    auto* nulPtr = builder->CreateInBoundsGEP(i8, buf, len, "slice.nul");
    builder->CreateStore(llvm::ConstantInt::get(i8, 0), nulPtr);
    builder->CreateBr(mergeBlock);

    builder->SetInsertPoint(mergeBlock);
    auto* phi = builder->CreatePHI(builder->getPtrTy(), 2, "slice.result");
    phi->addIncoming(emptyBuf, emptyBlock);
    phi->addIncoming(buf, copyBlock);
    return cstrValue(phi);
  }
  case BuiltinIntrinsicKind::CstrIndexOf: {
    expectArgs(2U, "__cstr_index_of expects haystack and needle");
    auto strstrFn = runtimeFunction(codegen::runtime::STRSTR, builder->getPtrTy(),
                                    {builder->getPtrTy(), builder->getPtrTy()});
    llvm::Value* hay = paramsLLVM[0];
    llvm::Value* needle = paramsLLVM[1];
    llvm::Value* found = builder->CreateCall(strstrFn, {hay, needle}, "idx.found");
    llvm::Function* parentFunction = builder->GetInsertBlock()->getParent();
    auto* okBlock = createBlock("idx.ok", parentFunction);
    auto* failBlock = createBlock("idx.fail", parentFunction);
    auto* mergeBlock = createBlock("idx.merge", parentFunction);
    builder->CreateCondBr(
        builder->CreateICmpEQ(found, llvm::ConstantPointerNull::get(builder->getPtrTy())),
        failBlock, okBlock);

    builder->SetInsertPoint(failBlock);
    builder->CreateBr(mergeBlock);

    builder->SetInsertPoint(okBlock);
    auto* diff =
        builder->CreateSub(builder->CreatePtrToInt(found, builder->getInt64Ty()),
                           builder->CreatePtrToInt(hay, builder->getInt64Ty()), "idx.diff");
    builder->CreateBr(mergeBlock);

    builder->SetInsertPoint(mergeBlock);
    auto* phi = builder->CreatePHI(builder->getInt64Ty(), 2, "idx.result");
    phi->addIncoming(builder->getInt64(-1), failBlock);
    phi->addIncoming(diff, okBlock);
    auto* intTy = types.integer(64, true, builder->getInt64Ty());
    return std::make_unique<Value>("", intTy, phi);
  }
  case BuiltinIntrinsicKind::CstrOffset: {
    expectArgs(2U, "__cstr_offset expects cstr and offset");
    auto* out = builder->CreateInBoundsGEP(i8, paramsLLVM[0], paramsLLVM[1], "cstr.off");
    return cstrValue(out);
  }
  case BuiltinIntrinsicKind::BufferNew: {
    auto explicitTypeArgs = node->getExplicitTypeArgs();
    if (explicitTypeArgs.size() != 1U) {
      throw CodegenError(node->getSpan(), "__buffer_new<T>() expects exactly one type argument");
    }
    result = explicitTypeArgs.front()->accept(*this);
    auto* listType =
        cacheType(std::make_unique<Type>(BaseType::TY_ARRAY, nullptr, result->getType()));
    listType->setDisplayName("__buffer");
    getOrCreateLlvmType(listType);
    auto* listStructTy = getOrCreateListStructType(listType);
    auto* headerSize = builder->getInt64(
        theModule->getDataLayout().getTypeAllocSize(listStructTy).getFixedValue());
    auto* listHandle =
        emitArcAlloc(headerSize, getOrCreateArcDestroyFunction(listType), "buffer.header");
    emitResetList(listType, listHandle);
    auto out = std::make_unique<Value>("", listType, listHandle);
    out->setArcOwnedValue(true);
    return out;
  }
  case BuiltinIntrinsicKind::BufferLen:
  case BuiltinIntrinsicKind::BufferCopy:
  case BuiltinIntrinsicKind::BufferClear:
  case BuiltinIntrinsicKind::BufferPush:
  case BuiltinIntrinsicKind::BufferGet:
  case BuiltinIntrinsicKind::BufferSet:
  case BuiltinIntrinsicKind::BufferPop:
    break;
  }

  if (paramTypes.empty() || paramsLLVM.empty()) {
    throw CodegenError(node->getSpan(), "Buffer intrinsic {} requires a buffer argument",
                       node->getName());
  }
  auto* listType = paramTypes.front();
  auto* listHandle = paramsLLVM.front();
  if (listType == nullptr || !listType->is(BaseType::TY_ARRAY) ||
      listType->getElementType() == nullptr) {
    throw CodegenError(node->getSpan(), "Buffer intrinsic {} requires __buffer<T>",
                       node->getName());
  }

  switch (kind) {
  case BuiltinIntrinsicKind::BufferLen: {
    auto* lenTy = types.integer(64, true, builder->getInt64Ty());
    return std::make_unique<Value>("", lenTy, emitListLength(listType, listHandle));
  }
  case BuiltinIntrinsicKind::BufferCopy: {
    auto out =
        std::make_unique<Value>("", listType, emitListDeepCopy(result, listType, listHandle));
    out->setArcOwnedValue(true);
    return out;
  }
  case BuiltinIntrinsicKind::BufferClear: {
    emitListClear(listType, listHandle);
    return makeVoidValue();
  }
  case BuiltinIntrinsicKind::BufferPush: {
    expectArgs(2U, "__buffer_push expects buffer and value");
    auto* length = emitListLength(listType, listHandle);
    auto* nextLength = builder->CreateAdd(length, builder->getInt64(1));
    emitListEnsureCapacity(listType, listHandle, nextLength);
    auto* elementPtr =
        builder->CreateGEP(getListStoredElementType(listType),
                           emitListDataPtr(listType, listHandle), length, "list.push.ptr");
    Value pushedArg = loweredArg(1U);
    bool elementOwned = false;
    auto* storedElement = getListStoredElementValue(result, node->getSpan(), &pushedArg,
                                                    listType->getElementType(), elementOwned);
    if (!elementOwned && TypeUtils::containsArcManagedValue(listType->getElementType())) {
      emitRetainLoadedValue(listType->getElementType(), storedElement,
                            pushedArg.getStoresFuncValuePair());
    }
    builder->CreateStore(storedElement, elementPtr);
    emitStoreListLength(listType, listHandle, nextLength);
    settleStoredArg(1U, elementOwned);
    return makeVoidValue();
  }
  case BuiltinIntrinsicKind::BufferGet: {
    expectArgs(2U, "__buffer_get expects buffer and index");
    auto* elementPtr = emitListElementPointer(node->getSpan(), listType, listHandle, paramsLLVM[1]);
    auto element = std::make_unique<Value>(
        "", listType->getElementType(),
        builder->CreateLoad(getListStoredElementType(listType), elementPtr));
    if (TypeUtils::isFunctionType(listType->getElementType())) {
      element->setStoresFuncValuePair(true); // the stored closure pair (getListStoredElementType)
      element->setCategory(ValueCategory::DIRECT_VALUE);
    }
    return element;
  }
  case BuiltinIntrinsicKind::BufferSet: {
    expectArgs(3U, "__buffer_set expects buffer, index, and value");
    auto* elementPtr = emitListElementPointer(node->getSpan(), listType, listHandle, paramsLLVM[1]);
    Value setArg = loweredArg(2U);
    bool elementOwned = false;
    auto* storedElement = getListStoredElementValue(result, node->getSpan(), &setArg,
                                                    listType->getElementType(), elementOwned);
    if (TypeUtils::containsArcManagedValue(listType->getElementType())) {
      if (!elementOwned) {
        emitRetainLoadedValue(listType->getElementType(), storedElement,
                              setArg.getStoresFuncValuePair());
      }
      auto* oldElement = builder->CreateLoad(getListStoredElementType(listType), elementPtr);
      emitReleaseLoadedValue(listType->getElementType(), oldElement,
                             TypeUtils::isFunctionType(listType->getElementType()));
    }
    builder->CreateStore(storedElement, elementPtr);
    settleStoredArg(2U, elementOwned);
    return makeVoidValue();
  }
  case BuiltinIntrinsicKind::BufferPop: {
    auto* length = emitListLength(listType, listHandle);
    std::vector<Type*> members = {listType->getElementType(),
                                  types.primitive(BaseType::TY_NULL, builder->getPtrTy())};
    auto [canonical, displayName] = TypeUtils::canonicalizeUnionMembers(std::move(members));
    if (canonical.size() == 1U) {
      auto* onlyType = canonical.front();
      return std::make_unique<Value>("", onlyType,
                                     llvm::ConstantPointerNull::getNullValue(builder->getPtrTy()));
    }
    auto optionalType = std::make_unique<Type>(BaseType::TY_UNION);
    optionalType->setDisplayName(displayName);
    optionalType->setUnionMembers(std::move(canonical));
    Type* popType = cacheType(std::move(optionalType));
    getOrCreateLlvmType(popType);

    llvm::Function* parentFunction = builder->GetInsertBlock()->getParent();
    auto* emptyBlock = createBlock("list.pop.empty", parentFunction);
    auto* valueBlock = createBlock("list.pop.value", parentFunction);
    auto* mergeBlock = createBlock("list.pop.merge", parentFunction);
    builder->CreateCondBr(builder->CreateICmpEQ(length, builder->getInt64(0)), emptyBlock,
                          valueBlock);

    builder->SetInsertPoint(emptyBlock);
    auto* nullType = types.primitive(BaseType::TY_NULL, builder->getPtrTy());
    Value nullValue("", nullType, llvm::ConstantPointerNull::getNullValue(builder->getPtrTy()));
    auto nullIndex = unionVariantIndexOf(popType, nullType);
    if (nullIndex == std::nullopt) {
      throw CodegenError(node->getSpan(), "pop() could not resolve null union arm");
    }
    auto nullWrapped = emitUnionWrapValue(node->getSpan(), &nullValue, popType, *nullIndex);
    builder->CreateBr(mergeBlock);

    builder->SetInsertPoint(valueBlock);
    auto* newLength = builder->CreateSub(length, builder->getInt64(1), "list.pop.len");
    auto* elementPtr =
        builder->CreateGEP(getListStoredElementType(listType),
                           emitListDataPtr(listType, listHandle), newLength, "list.pop.ptr");
    auto* poppedValue = builder->CreateLoad(getListStoredElementType(listType), elementPtr);
    emitStoreListLength(listType, listHandle, newLength);
    Value popped("", listType->getElementType(), poppedValue);
    if (TypeUtils::isFunctionType(listType->getElementType())) {
      popped.setStoresFuncValuePair(true);
      popped.setCategory(ValueCategory::DIRECT_VALUE);
    }
    // Moved out of the list, which no longer releases it: wrapping it in the optional must not
    // retain it again (every popped str, object or closure leaked).
    popped.setArcOwnedValue(TypeUtils::containsArcManagedValue(listType->getElementType()));
    auto poppedWrapped = cast(result, node->getSpan(), &popped, popType);
    if (TypeUtils::containsArcManagedValue(listType->getElementType()) &&
        poppedWrapped != nullptr) {
      poppedWrapped->setArcOwnedValue(true);
    }
    llvm::BasicBlock* valueIncoming = builder->GetInsertBlock();
    builder->CreateBr(mergeBlock);

    builder->SetInsertPoint(mergeBlock);
    auto* phi = builder->CreatePHI(popType->getLlvmType(), 2, "list.pop.result");
    phi->addIncoming(nullWrapped->getLlvmValue(), emptyBlock);
    phi->addIncoming(poppedWrapped->getLlvmValue(), valueIncoming);
    auto out = std::make_unique<Value>("", popType, phi);
    out->setArcOwnedValue(TypeUtils::containsArcManagedValue(listType->getElementType()));
    return out;
  }
  default:
    break;
  }

  throw CodegenError(node->getSpan(), "Unhandled compiler intrinsic {}", node->getName());
}

auto Codegen::hashKeyKind(lesma::Type* type) -> HashKeyKind {
  if (type == nullptr) {
    return HashKeyKind::None;
  }
  if (type->is(BaseType::TY_INT) || type->is(BaseType::TY_BOOL)) {
    return HashKeyKind::Integer;
  }
  if (type->isFloatingPoint()) {
    return HashKeyKind::Float;
  }
  lesma::Type* classType = type;
  if (type->is(BaseType::TY_PTR) && type->getElementType() != nullptr) {
    classType = type->getElementType();
  }
  if (classType->is(BaseType::TY_CLASS) && classType->isBuiltinStringClass()) {
    return HashKeyKind::String;
  }
  // Other types (classes may overload ==, raw cstr) are not hashed: dict falls back to a scan.
  return HashKeyKind::None;
}

auto Codegen::getOrCreateCstrHashFunction() -> llvm::Function* {
  static constexpr llvm::StringLiteral NAME("__lesma_hash_cstr");
  if (llvm::Function* existing = theModule->getFunction(NAME)) {
    return existing;
  }
  // FNV-1a over the NUL-terminated bytes.
  auto* fn = llvm::Function::Create(
      llvm::FunctionType::get(builder->getInt64Ty(), {builder->getPtrTy()}, false),
      llvm::GlobalValue::LinkOnceODRLinkage, NAME, *theModule);
  fn->setVisibility(llvm::GlobalValue::HiddenVisibility);
  return emitHelperBody(fn, /*clearDebugLoc=*/true, [&]() -> void {
    llvm::BasicBlock* entry = builder->GetInsertBlock();
    auto* loop = createBlock("loop", fn);
    auto* body = createBlock("body", fn);
    auto* done = createBlock("done", fn);
    builder->CreateBr(loop);
    builder->SetInsertPoint(loop);
    auto* hash = builder->CreatePHI(builder->getInt64Ty(), 2, "hash");
    auto* ptr = builder->CreatePHI(builder->getPtrTy(), 2, "ptr");
    hash->addIncoming(builder->getInt64(0xcbf29ce484222325ULL), entry);
    ptr->addIncoming(fn->getArg(0), entry);
    auto* byte = builder->CreateLoad(builder->getInt8Ty(), ptr, "byte");
    builder->CreateCondBr(builder->CreateICmpEQ(byte, builder->getInt8(0)), done, body);
    builder->SetInsertPoint(body);
    auto* mixed = builder->CreateMul(
        builder->CreateXor(hash, builder->CreateZExt(byte, builder->getInt64Ty())),
        builder->getInt64(0x100000001b3ULL), "hash.next");
    auto* nextPtr = builder->CreateInBoundsGEP(builder->getInt8Ty(), ptr, builder->getInt64(1));
    hash->addIncoming(mixed, body);
    ptr->addIncoming(nextPtr, body);
    builder->CreateBr(loop);
    builder->SetInsertPoint(done);
    builder->CreateRet(hash);
  });
}

auto Codegen::emitHashValue(lesma::Type* type, llvm::Value* value) -> llvm::Value* {
  llvm::Value* bits = nullptr;
  switch (hashKeyKind(type)) {
  case HashKeyKind::Integer:
    bits = value->getType()->isIntegerTy(64)
               ? value
               : builder->CreateZExtOrTrunc(value, builder->getInt64Ty(), "hash.int");
    break;
  case HashKeyKind::Float: {
    llvm::Value* asDouble = value->getType()->isDoubleTy()
                                ? value
                                : builder->CreateFPExt(value, builder->getDoubleTy(), "hash.fpext");
    // -0.0 == 0.0, so both must hash alike (NaN never equals anything, its hash is irrelevant).
    auto* zero = llvm::ConstantFP::get(builder->getDoubleTy(), 0.0);
    auto* canonical =
        builder->CreateSelect(builder->CreateFCmpOEQ(asDouble, zero), zero, asDouble, "hash.fp");
    bits = builder->CreateBitCast(canonical, builder->getInt64Ty(), "hash.fpbits");
    break;
  }
  case HashKeyKind::String: {
    lesma::Type* classType = type->is(BaseType::TY_PTR) ? type->getElementType() : type;
    auto* structTy = llvm::cast<llvm::StructType>(getOrCreateLlvmType(classType));
    unsigned const storageIdx = TypeUtils::classDataFieldStructIndex(classType, 0U);
    auto* storage = builder->CreateLoad(builder->getPtrTy(),
                                        builder->CreateStructGEP(structTy, value, storageIdx),
                                        "hash.str.storage");
    bits = builder->CreateCall(getOrCreateCstrHashFunction(), {storage}, "hash.str");
    break;
  }
  case HashKeyKind::None:
    return builder->getInt64(0);
  }
  // splitmix64 finalizer: spreads small integer keys over the table's low bits.
  bits = builder->CreateXor(bits, builder->CreateLShr(bits, 30));
  bits = builder->CreateMul(bits, builder->getInt64(0xbf58476d1ce4e5b9ULL));
  bits = builder->CreateXor(bits, builder->CreateLShr(bits, 27));
  bits = builder->CreateMul(bits, builder->getInt64(0x94d049bb133111ebULL));
  return builder->CreateXor(bits, builder->CreateLShr(bits, 31), "hash");
}

auto Codegen::targetPlatformValue(const std::string& declarationFile, const std::string& name,
                                  lesma::Type* type) -> llvm::Constant* {
  if (type == nullptr || (name != "os" && name != "arch" && name != "isUnix")) {
    return nullptr;
  }
  static std::string const platformModule =
      normalizeResolvedFilesystemPath(Stdlib::modulePath("platform.les"));
  if (declarationFile.empty() ||
      normalizeResolvedFilesystemPath(declarationFile) != platformModule) {
    return nullptr;
  }
  llvm::Triple const& triple = targetTriple();
  if (name == "isUnix") {
    return builder->getInt1(triple.isOSDarwin() || triple.isOSLinux());
  }
  if (!type->is(BaseType::TY_ENUM)) {
    return nullptr;
  }
  // The variant of `OS` / `Arch` named after the target; the enums are declared in platform.les.
  std::string variant;
  if (name == "os") {
    variant = triple.isWasm()        ? "Wasm"
              : triple.isOSDarwin()  ? "MacOS"
              : triple.isOSWindows() ? "Windows"
                                     : "Linux";
  } else {
    variant = triple.isWasm()                            ? "Wasm64"
              : triple.getArch() == llvm::Triple::x86_64 ? "X86_64"
                                                         : "Arm64";
  }
  int const index = TypeUtils::findIndexInEnumVariants(type, variant);
  if (index < 0) {
    throw CodegenError({}, "platform.{}: the enum has no variant {}", name, variant);
  }
  return enumVariantConstant(type, static_cast<unsigned>(index));
}

} // namespace lesma
