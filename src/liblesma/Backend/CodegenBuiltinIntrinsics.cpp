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
  CstrWordAt,
  CstrWordSet,
  StrSlice,
  CstrOffset,
  BufferNew,
  BufferZeroed,
  BufferReserve,
  BufferSetLen,
  BufferTakeUnchecked,
  BufferMoveUnchecked,
  BufferGetUnchecked,
  BufferInitUnchecked,
  BufferSetUnchecked,
  BufferSortNumeric,
  BufferFindNumeric,
  BufferCountNumeric,
  SwissInit,
  SwissMatch,
  SwissSetSlot,
  SwissFindFast,
  SwissRebuildFast,
  SwissCtz,
  SwissHashH2,
  BufferLen,
  BufferCopy,
  BufferClear,
  BufferPush,
  BufferGet,
  BufferSet,
  BufferPop,
  StrRtIsNative,
  StrRtFind,
  StrRtCount,
  StrRtSplit,
  StrRtJoin,
  StrRtConcat,
  StrRtNew,
  HashRtBlocks,
  HashRtCrc32,
  JsonRtScan,
  JsonRtNumber,
  FloatText,
  IntText,
  RegexRtNew,
  RegexRtFree,
  RegexRtExec,
  RegexRtReplace,
  StrRtToLower,
  StrRtToUpper,
  StrRtIsDigit,
  StrRtIsAlpha,
  StrRtIsAlnum,
  StrRtIsSpace,
  Hash,
  Hashable,
  ThreadSpawn,
  ThreadJoin,
  ThreadDetach,
  ThreadAtExit,
  CpuCount,
  Atomic,
  CoroResume,
  CoroBegin,
  CoroAwait,
  CallerLocation,
  Describe,
};

auto Codegen::classifyBuiltinIntrinsic(std::string_view name)
    -> std::optional<BuiltinIntrinsicKind> {
  static const std::unordered_map<std::string_view, BuiltinIntrinsicKind> kTable = {
      {"__cstr_byte_at", BuiltinIntrinsicKind::CstrByteAt},
      {"__cstr_byte_set", BuiltinIntrinsicKind::CstrByteSet},
      {"__cstr_word_at", BuiltinIntrinsicKind::CstrWordAt},
      {"__cstr_word_set", BuiltinIntrinsicKind::CstrWordSet},
      {"__str_slice", BuiltinIntrinsicKind::StrSlice},
      {"__cstr_offset", BuiltinIntrinsicKind::CstrOffset},
      {"__buffer_new", BuiltinIntrinsicKind::BufferNew},
      {"__buffer_zeroed", BuiltinIntrinsicKind::BufferZeroed},
      {"__buffer_reserve", BuiltinIntrinsicKind::BufferReserve},
      {"__buffer_set_len", BuiltinIntrinsicKind::BufferSetLen},
      {"__buffer_take_unchecked", BuiltinIntrinsicKind::BufferTakeUnchecked},
      {"__buffer_move_unchecked", BuiltinIntrinsicKind::BufferMoveUnchecked},
      {"__buffer_get_unchecked", BuiltinIntrinsicKind::BufferGetUnchecked},
      {"__buffer_init_unchecked", BuiltinIntrinsicKind::BufferInitUnchecked},
      {"__buffer_set_unchecked", BuiltinIntrinsicKind::BufferSetUnchecked},
      {"__buffer_sort_numeric", BuiltinIntrinsicKind::BufferSortNumeric},
      {"__buffer_find_numeric", BuiltinIntrinsicKind::BufferFindNumeric},
      {"__buffer_count_numeric", BuiltinIntrinsicKind::BufferCountNumeric},
      {"__swiss_init", BuiltinIntrinsicKind::SwissInit},
      {"__swiss_match", BuiltinIntrinsicKind::SwissMatch},
      {"__swiss_set_slot", BuiltinIntrinsicKind::SwissSetSlot},
      {"__swiss_find_fast", BuiltinIntrinsicKind::SwissFindFast},
      {"__swiss_rebuild_fast", BuiltinIntrinsicKind::SwissRebuildFast},
      {"__swiss_ctz", BuiltinIntrinsicKind::SwissCtz},
      {"__swiss_hash_h2", BuiltinIntrinsicKind::SwissHashH2},
      {"__buffer_len", BuiltinIntrinsicKind::BufferLen},
      {"__buffer_copy", BuiltinIntrinsicKind::BufferCopy},
      {"__buffer_clear", BuiltinIntrinsicKind::BufferClear},
      {"__buffer_push", BuiltinIntrinsicKind::BufferPush},
      {"__buffer_get", BuiltinIntrinsicKind::BufferGet},
      {"__buffer_set", BuiltinIntrinsicKind::BufferSet},
      {"__buffer_pop", BuiltinIntrinsicKind::BufferPop},
      {"__str_rt_is_native", BuiltinIntrinsicKind::StrRtIsNative},
      {"__str_rt_find", BuiltinIntrinsicKind::StrRtFind},
      {"__str_rt_count", BuiltinIntrinsicKind::StrRtCount},
      {"__str_rt_split", BuiltinIntrinsicKind::StrRtSplit},
      {"__str_rt_join", BuiltinIntrinsicKind::StrRtJoin},
      {"__str_rt_concat", BuiltinIntrinsicKind::StrRtConcat},
      {"__str_rt_new", BuiltinIntrinsicKind::StrRtNew},
      {"__hash_rt_blocks", BuiltinIntrinsicKind::HashRtBlocks},
      {"__hash_rt_crc32", BuiltinIntrinsicKind::HashRtCrc32},
      {"__json_rt_scan", BuiltinIntrinsicKind::JsonRtScan},
      {"__json_rt_number", BuiltinIntrinsicKind::JsonRtNumber},
      {"__float_text", BuiltinIntrinsicKind::FloatText},
      {"__int_text", BuiltinIntrinsicKind::IntText},
      {"__regex_rt_new", BuiltinIntrinsicKind::RegexRtNew},
      {"__regex_rt_free", BuiltinIntrinsicKind::RegexRtFree},
      {"__regex_rt_exec", BuiltinIntrinsicKind::RegexRtExec},
      {"__regex_rt_replace", BuiltinIntrinsicKind::RegexRtReplace},
      {"__str_rt_tolower", BuiltinIntrinsicKind::StrRtToLower},
      {"__str_rt_toupper", BuiltinIntrinsicKind::StrRtToUpper},
      {"__str_rt_is_digit", BuiltinIntrinsicKind::StrRtIsDigit},
      {"__str_rt_is_alpha", BuiltinIntrinsicKind::StrRtIsAlpha},
      {"__str_rt_is_alnum", BuiltinIntrinsicKind::StrRtIsAlnum},
      {"__str_rt_is_space", BuiltinIntrinsicKind::StrRtIsSpace},
      {"__hash", BuiltinIntrinsicKind::Hash},
      {"__hashable", BuiltinIntrinsicKind::Hashable},
      {"__thread_spawn", BuiltinIntrinsicKind::ThreadSpawn},
      {"__thread_join", BuiltinIntrinsicKind::ThreadJoin},
      {"__thread_detach", BuiltinIntrinsicKind::ThreadDetach},
      {"__thread_at_exit", BuiltinIntrinsicKind::ThreadAtExit},
      {"__cpu_count", BuiltinIntrinsicKind::CpuCount},
      {"__coro_resume", BuiltinIntrinsicKind::CoroResume},
      {"__coro_begin", BuiltinIntrinsicKind::CoroBegin},
      {"__coro_await", BuiltinIntrinsicKind::CoroAwait},
      {"__atomic_load", BuiltinIntrinsicKind::Atomic},
      {"__atomic_store", BuiltinIntrinsicKind::Atomic},
      {"__atomic_add", BuiltinIntrinsicKind::Atomic},
      {"__atomic_cas", BuiltinIntrinsicKind::Atomic},
      {"__caller_location", BuiltinIntrinsicKind::CallerLocation},
      {"__describe", BuiltinIntrinsicKind::Describe},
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
  case BuiltinIntrinsicKind::ThreadAtExit:
    if (paramsLLVM.size() != 1U || paramsLLVM[0] == nullptr) {
      throw CodegenError(node->getSpan(), "__thread_at_exit expects one closure");
    }
    emitSetThreadExitHook(paramsLLVM[0]);
    return makeVoidValue();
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
  case BuiltinIntrinsicKind::CallerLocation:
    return emitSourceLocationText(node->getSpan());
  case BuiltinIntrinsicKind::Describe: {
    expectArgs(1U, "__describe expects one value");
    // Borrowed: the call's argument temporaries are released after it, as for any call.
    auto value = std::make_unique<Value>("", paramTypes[0], paramsLLVM[0]);
    return emitDescribedText(node->getSpan(), std::move(value));
  }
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
  case BuiltinIntrinsicKind::CstrWordAt: {
    // The index-th 64-bit word at a raw pointer (the bigint module's limbs).
    expectArgs(2U, "__cstr_word_at expects cstr and index");
    auto* i64 = builder->getInt64Ty();
    auto* gep = builder->CreateInBoundsGEP(i64, paramsLLVM[0], paramsLLVM[1], "cstr.word.ptr");
    return std::make_unique<Value>("", types.integer(64, false, i64), builder->CreateLoad(i64, gep));
  }
  case BuiltinIntrinsicKind::CstrWordSet: {
    expectArgs(3U, "__cstr_word_set expects cstr, index, and uint64");
    auto* i64 = builder->getInt64Ty();
    auto* gep = builder->CreateInBoundsGEP(i64, paramsLLVM[0], paramsLLVM[1], "cstr.word.set.ptr");
    builder->CreateStore(paramsLLVM[2], gep);
    return makeVoidValue();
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
  case BuiltinIntrinsicKind::CstrOffset: {
    expectArgs(2U, "__cstr_offset expects cstr and offset");
    auto* out = builder->CreateInBoundsGEP(i8, paramsLLVM[0], paramsLLVM[1], "cstr.off");
    return cstrValue(out);
  }
  case BuiltinIntrinsicKind::StrRtIsNative:
    return std::make_unique<Value>("", types.primitive(BaseType::TY_BOOL, builder->getInt1Ty()),
                                   builder->getInt1(!targetIsWasm()));
  case BuiltinIntrinsicKind::StrRtFind:
  case BuiltinIntrinsicKind::StrRtCount: {
    expectArgs(4U, "str runtime search expects 4 arguments");
    auto* intTy = types.integer(64, true, builder->getInt64Ty());
    if (targetIsWasm()) {
      return std::make_unique<Value>("", intTy, builder->getInt64(-1));
    }
    const char* rtName =
        kind == BuiltinIntrinsicKind::StrRtFind ? "__lesma_rt_str_find" : "__lesma_rt_str_count";
    auto rtFn = runtimeFunction(
        rtName, builder->getInt64Ty(),
        {builder->getPtrTy(), builder->getInt64Ty(), builder->getPtrTy(), builder->getInt64Ty()});
    if (auto* fn = llvm::dyn_cast<llvm::Function>(rtFn.getCallee());
        fn != nullptr && !fn->hasFnAttribute(llvm::Attribute::NoUnwind)) {
      fn->addFnAttr(llvm::Attribute::NoUnwind);
      fn->addFnAttr(llvm::Attribute::WillReturn);
      fn->setOnlyReadsMemory();
      fn->setOnlyAccessesArgMemory();
    }
    return std::make_unique<Value>(
        "", intTy,
        builder->CreateCall(rtFn, {paramsLLVM[0], paramsLLVM[1], paramsLLVM[2], paramsLLVM[3]}));
  }
  case BuiltinIntrinsicKind::StrRtSplit: {
    expectArgs(5U, "__str_rt_split expects 5 arguments");
    auto* boolTy = types.primitive(BaseType::TY_BOOL, builder->getInt1Ty());
    if (targetIsWasm()) {
      return std::make_unique<Value>("", boolTy, builder->getInt1(false));
    }
    lesma::Type* strClass = resolveBuiltinStrClass();
    llvm::Value* strDestroyArg = getRuntimeStrDestroyArg(strClass);
    auto rtFn = runtimeFunction("__lesma_rt_str_split_into_buf", builder->getInt64Ty(),
                                {builder->getPtrTy(), builder->getInt64Ty(), builder->getPtrTy(),
                                 builder->getInt64Ty(), builder->getPtrTy(), builder->getPtrTy()});
    if (auto* fn = llvm::dyn_cast<llvm::Function>(rtFn.getCallee());
        fn != nullptr && !fn->hasFnAttribute(llvm::Attribute::NoUnwind)) {
      fn->addFnAttr(llvm::Attribute::NoUnwind);
      fn->addFnAttr(llvm::Attribute::WillReturn);
    }
    llvm::Value* allocatedCount = builder->CreateCall(
        rtFn, {paramsLLVM[0], paramsLLVM[1], paramsLLVM[2], paramsLLVM[3], strDestroyArg,
               paramsLLVM[4]});
    if (emitArcDebug) {
      builder->CreateCall(getOrCreateArcDebugDeltaFunction(), {allocatedCount});
    }
    return std::make_unique<Value>("", boolTy, builder->getInt1(true));
  }
  case BuiltinIntrinsicKind::StrRtJoin: {
    expectArgs(3U, "__str_rt_join expects (__buffer<str>, cstr, int)");
    lesma::Type* strClass = resolveBuiltinStrClass();
    getOrCreateLlvmType(strClass);
    if (targetIsWasm()) {
      auto out = std::make_unique<Value>("", strClass,
                                         llvm::ConstantPointerNull::get(builder->getPtrTy()));
      out->setArcOwnedValue(true);
      return out;
    }
    auto* bufType = paramTypes[0];
    llvm::Value* dataPtr = emitListDataPtr(bufType, paramsLLVM[0]);
    llvm::Value* count = emitListLength(bufType, paramsLLVM[0]);
    llvm::Value* strDestroyArg = getRuntimeStrDestroyArg(strClass);
    auto rtFn = runtimeFunction("__lesma_rt_str_join", builder->getPtrTy(),
                                {builder->getPtrTy(), builder->getInt64Ty(), builder->getPtrTy(),
                                 builder->getInt64Ty(), builder->getPtrTy()});
    if (auto* fn = llvm::dyn_cast<llvm::Function>(rtFn.getCallee());
        fn != nullptr && !fn->hasFnAttribute(llvm::Attribute::NoUnwind)) {
      fn->addFnAttr(llvm::Attribute::NoUnwind);
      fn->addFnAttr(llvm::Attribute::WillReturn);
      fn->addRetAttr(llvm::Attribute::NoAlias);
    }
    llvm::Value* joined =
        builder->CreateCall(rtFn, {dataPtr, count, paramsLLVM[1], paramsLLVM[2], strDestroyArg});
    emitArcDebugDelta(1, joined, "[arc] alloc");
    auto out = std::make_unique<Value>("", strClass, joined);
    out->setArcOwnedValue(true);
    return out;
  }
  case BuiltinIntrinsicKind::StrRtConcat: {
    expectArgs(4U, "__str_rt_concat expects (cstr, int, cstr, int)");
    lesma::Type* strClass = resolveBuiltinStrClass();
    getOrCreateLlvmType(strClass);
    if (targetIsWasm()) {
      auto out = std::make_unique<Value>("", strClass,
                                         llvm::ConstantPointerNull::get(builder->getPtrTy()));
      out->setArcOwnedValue(true);
      return out;
    }
    llvm::Value* strDestroyArg = getRuntimeStrDestroyArg(strClass);
    auto rtFn = runtimeFunction("__lesma_rt_str_concat2", builder->getPtrTy(),
                                {builder->getPtrTy(), builder->getInt64Ty(), builder->getPtrTy(),
                                 builder->getInt64Ty(), builder->getPtrTy()});
    if (auto* fn = llvm::dyn_cast<llvm::Function>(rtFn.getCallee());
        fn != nullptr && !fn->hasFnAttribute(llvm::Attribute::NoUnwind)) {
      fn->addFnAttr(llvm::Attribute::NoUnwind);
      fn->addFnAttr(llvm::Attribute::WillReturn);
      fn->addRetAttr(llvm::Attribute::NoAlias);
      fn->setMemoryEffects(llvm::MemoryEffects::argMemOnly(llvm::ModRefInfo::Ref) |
                           llvm::MemoryEffects::inaccessibleMemOnly(llvm::ModRefInfo::ModRef));
    }
    llvm::Value* res = builder->CreateCall(
        rtFn, {paramsLLVM[0], paramsLLVM[1], paramsLLVM[2], paramsLLVM[3], strDestroyArg});
    emitArcDebugDelta(1, res, "[arc] alloc");
    auto out = std::make_unique<Value>("", strClass, res);
    out->setArcOwnedValue(true);
    return out;
  }
  case BuiltinIntrinsicKind::HashRtBlocks: {
    // Whole blocks of a digest on the CPU's SHA instructions; false (nothing done) where the
    // runtime or the CPU has none, and the stdlib's own compression function runs.
    expectArgs(5U, "__hash_rt_blocks expects (int, cstr, cstr, cstr, int)");
    auto* boolTy = types.primitive(BaseType::TY_BOOL, builder->getInt1Ty());
    if (targetIsWasm()) {
      return std::make_unique<Value>("", boolTy, builder->getInt1(false));
    }
    auto rtFn = runtimeFunction("__lesma_rt_hash_blocks", builder->getInt8Ty(),
                                {builder->getInt64Ty(), builder->getPtrTy(), builder->getPtrTy(),
                                 builder->getPtrTy(), builder->getInt64Ty()});
    llvm::Value* done = builder->CreateCall(
        rtFn, {paramsLLVM[0], paramsLLVM[1], paramsLLVM[2], paramsLLVM[3], paramsLLVM[4]});
    return std::make_unique<Value>("", boolTy, builder->CreateICmpNE(done, builder->getInt8(0)));
  }
  case BuiltinIntrinsicKind::HashRtCrc32: {
    expectArgs(3U, "__hash_rt_crc32 expects (int, cstr, int)");
    auto* intTy = types.integer(64, true, builder->getInt64Ty());
    if (targetIsWasm()) {
      return std::make_unique<Value>("", intTy, builder->getInt64(-1));
    }
    auto rtFn = runtimeFunction("__lesma_rt_crc32", builder->getInt64Ty(),
                                {builder->getInt64Ty(), builder->getPtrTy(), builder->getInt64Ty()});
    return std::make_unique<Value>(
        "", intTy, builder->CreateCall(rtFn, {paramsLLVM[0], paramsLLVM[1], paramsLLVM[2]}));
  }
  case BuiltinIntrinsicKind::JsonRtScan: {
    // The first byte a JSON string cannot hold as it is, at or after the position; -1 where
    // there is no runtime (the json module then scans in Lesma).
    expectArgs(3U, "__json_rt_scan expects (cstr, int, int)");
    auto* intTy = types.integer(64, true, builder->getInt64Ty());
    if (targetIsWasm()) {
      return std::make_unique<Value>("", intTy, builder->getInt64(-1));
    }
    auto rtFn =
        runtimeFunction("__lesma_rt_json_scan", builder->getInt64Ty(),
                        {builder->getPtrTy(), builder->getInt64Ty(), builder->getInt64Ty()});
    if (auto* fn = llvm::dyn_cast<llvm::Function>(rtFn.getCallee());
        fn != nullptr && !fn->hasFnAttribute(llvm::Attribute::NoUnwind)) {
      fn->addFnAttr(llvm::Attribute::NoUnwind);
      fn->addFnAttr(llvm::Attribute::WillReturn);
      fn->setMemoryEffects(llvm::MemoryEffects::argMemOnly(llvm::ModRefInfo::Ref));
    }
    return std::make_unique<Value>(
        "", intTy, builder->CreateCall(rtFn, {paramsLLVM[0], paramsLLVM[1], paramsLLVM[2]}));
  }
  case BuiltinIntrinsicKind::JsonRtNumber: {
    // The JSON number at the position (see __lesma_rt_json_number); -100 where there is no
    // runtime (the json module then reads it in Lesma).
    expectArgs(5U, "__json_rt_number expects (cstr, int, int, *float, *int)");
    auto* intTy = types.integer(64, true, builder->getInt64Ty());
    if (targetIsWasm()) {
      return std::make_unique<Value>("", intTy, builder->getInt64(-100));
    }
    auto rtFn = runtimeFunction("__lesma_rt_json_number", builder->getInt64Ty(),
                                {builder->getPtrTy(), builder->getInt64Ty(), builder->getInt64Ty(),
                                 builder->getPtrTy(), builder->getPtrTy()});
    if (auto* fn = llvm::dyn_cast<llvm::Function>(rtFn.getCallee());
        fn != nullptr && !fn->hasFnAttribute(llvm::Attribute::NoUnwind)) {
      fn->addFnAttr(llvm::Attribute::NoUnwind);
      fn->addFnAttr(llvm::Attribute::WillReturn);
      fn->setMemoryEffects(llvm::MemoryEffects::argMemOnly(llvm::ModRefInfo::ModRef));
    }
    return std::make_unique<Value>(
        "", intTy,
        builder->CreateCall(
            rtFn, {paramsLLVM[0], paramsLLVM[1], paramsLLVM[2], paramsLLVM[3], paramsLLVM[4]}));
  }
  case BuiltinIntrinsicKind::FloatText: {
    // Writes the text "${x}" gives a float into the FLOAT_TEXT_BUFFER_SIZE bytes at `out`, with a
    // 0 after it, and is its length: what a writer needs to put the text in place.
    expectArgs(2U, "__float_text expects (cstr, float)");
    auto* intTy = types.integer(64, true, builder->getInt64Ty());
    llvm::Value* x = paramsLLVM[1];
    if (x->getType()->isFloatTy()) {
      x = builder->CreateFPExt(x, builder->getDoubleTy());
    }
    if (!targetIsWasm()) {
      auto rtFn = runtimeFunction("__lesma_rt_float_text_len", builder->getInt64Ty(),
                                  {builder->getPtrTy(), builder->getDoubleTy()});
      return std::make_unique<Value>("", intTy, builder->CreateCall(rtFn, {paramsLLVM[0], x}));
    }
    builder->CreateCall(getOrCreateFloatTextFunction(false), {paramsLLVM[0], x});
    llvm::FunctionCallee strlenFn = theModule->getOrInsertFunction(
        "strlen", llvm::FunctionType::get(builder->getInt64Ty(), {builder->getPtrTy()}, false));
    return std::make_unique<Value>("", intTy, builder->CreateCall(strlenFn, {paramsLLVM[0]}));
  }
  case BuiltinIntrinsicKind::IntText: {
    // Writes the decimal text of an int at `out` (at most 20 bytes, no 0 after it) and is its
    // length; -1 where there is no runtime.
    expectArgs(2U, "__int_text expects (cstr, int)");
    auto* intTy = types.integer(64, true, builder->getInt64Ty());
    if (targetIsWasm()) {
      return std::make_unique<Value>("", intTy, builder->getInt64(-1));
    }
    auto rtFn = runtimeFunction("__lesma_rt_i64_to_chars", builder->getInt64Ty(),
                                {builder->getPtrTy(), builder->getInt64Ty()});
    return std::make_unique<Value>("", intTy,
                                   builder->CreateCall(rtFn, {paramsLLVM[0], paramsLLVM[1]}));
  }
  case BuiltinIntrinsicKind::RegexRtNew: {
    // regex.les's compiled program handed to the runtime's matcher (LesmaRegex.cpp); null on
    // WebAssembly, where the module runs its own VM.
    expectArgs(4U, "__regex_rt_new expects (code, classes, ranges, capture slots)");
    if (targetIsWasm()) {
      return cstrValue(llvm::ConstantPointerNull::get(builder->getPtrTy()));
    }
    auto* i64 = builder->getInt64Ty();
    auto* ptr = builder->getPtrTy();
    auto rtFn = runtimeFunction("__lesma_rt_regex_new", ptr, {ptr, i64, ptr, i64, ptr, i64, i64});
    std::vector<llvm::Value*> args;
    for (size_t i = 0; i < 3U; ++i) {
      args.push_back(emitListDataPtr(paramTypes[i], paramsLLVM[i]));
      args.push_back(emitListLength(paramTypes[i], paramsLLVM[i]));
    }
    args.push_back(paramsLLVM[3]);
    return cstrValue(builder->CreateCall(rtFn, args));
  }
  case BuiltinIntrinsicKind::RegexRtFree: {
    expectArgs(1U, "__regex_rt_free expects a matcher");
    if (!targetIsWasm()) {
      auto rtFn =
          runtimeFunction("__lesma_rt_regex_free", builder->getVoidTy(), {builder->getPtrTy()});
      builder->CreateCall(rtFn, {paramsLLVM[0]});
    }
    return makeVoidValue();
  }
  case BuiltinIntrinsicKind::RegexRtExec: {
    expectArgs(6U, "__regex_rt_exec expects (matcher, text, length, start, mode, captures)");
    auto* boolTy = types.primitive(BaseType::TY_BOOL, builder->getInt1Ty());
    if (targetIsWasm()) {
      return std::make_unique<Value>("", boolTy, builder->getInt1(false));
    }
    auto* i64 = builder->getInt64Ty();
    auto* ptr = builder->getPtrTy();
    auto rtFn = runtimeFunction("__lesma_rt_regex_exec", builder->getInt8Ty(),
                                {ptr, ptr, i64, i64, i64, ptr});
    if (auto* fn = llvm::dyn_cast<llvm::Function>(rtFn.getCallee());
        fn != nullptr && !fn->hasFnAttribute(llvm::Attribute::NoUnwind)) {
      fn->addFnAttr(llvm::Attribute::NoUnwind);
      fn->addFnAttr(llvm::Attribute::WillReturn);
    }
    llvm::Value* found =
        builder->CreateCall(rtFn, {paramsLLVM[0], paramsLLVM[1], paramsLLVM[2], paramsLLVM[3],
                                   paramsLLVM[4], emitListDataPtr(paramTypes[5], paramsLLVM[5])});
    return std::make_unique<Value>("", boolTy, builder->CreateICmpNE(found, builder->getInt8(0)));
  }
  case BuiltinIntrinsicKind::RegexRtReplace: {
    expectArgs(7U, "__regex_rt_replace expects (matcher, text, length, template, parts, limit, "
                   "captures)");
    lesma::Type* strClass = resolveBuiltinStrClass();
    getOrCreateLlvmType(strClass);
    if (targetIsWasm()) {
      auto out = std::make_unique<Value>("", strClass,
                                         llvm::ConstantPointerNull::get(builder->getPtrTy()));
      out->setArcOwnedValue(true);
      return out;
    }
    auto* i64 = builder->getInt64Ty();
    auto* ptr = builder->getPtrTy();
    llvm::Value* strDestroyArg = getRuntimeStrDestroyArg(strClass);
    auto rtFn = runtimeFunction("__lesma_rt_regex_replace", ptr,
                                {ptr, ptr, i64, ptr, ptr, i64, i64, ptr, ptr});
    if (auto* fn = llvm::dyn_cast<llvm::Function>(rtFn.getCallee());
        fn != nullptr && !fn->hasFnAttribute(llvm::Attribute::NoUnwind)) {
      fn->addFnAttr(llvm::Attribute::NoUnwind);
      fn->addFnAttr(llvm::Attribute::WillReturn);
      fn->addRetAttr(llvm::Attribute::NoAlias);
    }
    llvm::Value* res =
        builder->CreateCall(rtFn, {paramsLLVM[0], paramsLLVM[1], paramsLLVM[2], paramsLLVM[3],
                                   emitListDataPtr(paramTypes[4], paramsLLVM[4]),
                                   emitListLength(paramTypes[4], paramsLLVM[4]), paramsLLVM[5],
                                   emitListDataPtr(paramTypes[6], paramsLLVM[6]), strDestroyArg});
    emitArcDebugDelta(1, res, "[arc] alloc");
    auto out = std::make_unique<Value>("", strClass, res);
    out->setArcOwnedValue(true);
    return out;
  }
  case BuiltinIntrinsicKind::StrRtNew: {
    // A str holding a copy of `len` bytes: object and bytes in one block (the runtime's slab for
    // short ones) instead of the two a `str` made by the prelude has.
    expectArgs(2U, "__str_rt_new expects (cstr, int)");
    lesma::Type* strClass = resolveBuiltinStrClass();
    getOrCreateLlvmType(strClass);
    if (targetIsWasm()) {
      auto out = std::make_unique<Value>("", strClass,
                                         llvm::ConstantPointerNull::get(builder->getPtrTy()));
      out->setArcOwnedValue(true);
      return out;
    }
    auto rtFn = runtimeFunction("__lesma_rt_str_new", builder->getPtrTy(),
                                {builder->getPtrTy(), builder->getInt64Ty(), builder->getPtrTy()});
    if (auto* fn = llvm::dyn_cast<llvm::Function>(rtFn.getCallee());
        fn != nullptr && !fn->hasFnAttribute(llvm::Attribute::NoUnwind)) {
      fn->addFnAttr(llvm::Attribute::NoUnwind);
      fn->addFnAttr(llvm::Attribute::WillReturn);
      fn->addRetAttr(llvm::Attribute::NoAlias);
      fn->setMemoryEffects(llvm::MemoryEffects::argMemOnly(llvm::ModRefInfo::Ref) |
                           llvm::MemoryEffects::inaccessibleMemOnly(llvm::ModRefInfo::ModRef));
    }
    llvm::Value* res = builder->CreateCall(
        rtFn, {paramsLLVM[0], paramsLLVM[1], getRuntimeStrDestroyArg(strClass)});
    emitArcDebugDelta(1, res, "[arc] alloc");
    auto out = std::make_unique<Value>("", strClass, res);
    out->setArcOwnedValue(true);
    return out;
  }
  case BuiltinIntrinsicKind::StrRtToLower:
  case BuiltinIntrinsicKind::StrRtToUpper: {
    expectArgs(2U, "str case conversion expects (cstr, int)");
    lesma::Type* strClass = resolveBuiltinStrClass();
    getOrCreateLlvmType(strClass);
    if (targetIsWasm()) {
      auto out = std::make_unique<Value>("", strClass,
                                         llvm::ConstantPointerNull::get(builder->getPtrTy()));
      out->setArcOwnedValue(true);
      return out;
    }
    llvm::Value* strDestroyArg = getRuntimeStrDestroyArg(strClass);
    const char* rtName = kind == BuiltinIntrinsicKind::StrRtToLower ? "__lesma_rt_str_tolower"
                                                                    : "__lesma_rt_str_toupper";
    auto rtFn = runtimeFunction(rtName, builder->getPtrTy(),
                                {builder->getPtrTy(), builder->getInt64Ty(), builder->getPtrTy()});
    if (auto* fn = llvm::dyn_cast<llvm::Function>(rtFn.getCallee());
        fn != nullptr && !fn->hasFnAttribute(llvm::Attribute::NoUnwind)) {
      fn->addFnAttr(llvm::Attribute::NoUnwind);
      fn->addFnAttr(llvm::Attribute::WillReturn);
      fn->addRetAttr(llvm::Attribute::NoAlias);
      fn->setMemoryEffects(llvm::MemoryEffects::argMemOnly(llvm::ModRefInfo::Ref) |
                           llvm::MemoryEffects::inaccessibleMemOnly(llvm::ModRefInfo::ModRef));
    }
    llvm::Value* res = builder->CreateCall(rtFn, {paramsLLVM[0], paramsLLVM[1], strDestroyArg});
    emitArcDebugDelta(1, res, "[arc] alloc");
    auto out = std::make_unique<Value>("", strClass, res);
    out->setArcOwnedValue(true);
    return out;
  }
  case BuiltinIntrinsicKind::StrRtIsDigit:
  case BuiltinIntrinsicKind::StrRtIsAlpha:
  case BuiltinIntrinsicKind::StrRtIsAlnum:
  case BuiltinIntrinsicKind::StrRtIsSpace: {
    expectArgs(2U, "str classifier expects (cstr, int)");
    auto* boolTy = types.primitive(BaseType::TY_BOOL, builder->getInt1Ty());
    if (targetIsWasm()) {
      return std::make_unique<Value>("", boolTy, builder->getInt1(false));
    }
    const char* rtName = kind == BuiltinIntrinsicKind::StrRtIsDigit   ? "__lesma_rt_str_is_digit"
                         : kind == BuiltinIntrinsicKind::StrRtIsAlpha ? "__lesma_rt_str_is_alpha"
                         : kind == BuiltinIntrinsicKind::StrRtIsAlnum ? "__lesma_rt_str_is_alnum"
                                                                      : "__lesma_rt_str_is_space";
    auto rtFn = runtimeFunction(rtName, builder->getInt8Ty(),
                                {builder->getPtrTy(), builder->getInt64Ty()});
    if (auto* fn = llvm::dyn_cast<llvm::Function>(rtFn.getCallee());
        fn != nullptr && !fn->hasFnAttribute(llvm::Attribute::NoUnwind)) {
      fn->addFnAttr(llvm::Attribute::NoUnwind);
      fn->addFnAttr(llvm::Attribute::WillReturn);
      fn->setOnlyReadsMemory();
      fn->setOnlyAccessesArgMemory();
    }
    llvm::Value* byteRes = builder->CreateCall(rtFn, {paramsLLVM[0], paramsLLVM[1]});
    return std::make_unique<Value>("", boolTy, builder->CreateICmpNE(byteRes, builder->getInt8(0)));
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
  case BuiltinIntrinsicKind::BufferZeroed: {
    expectArgs(1U, "__buffer_zeroed<T>(count) expects 1 argument");
    auto explicitTypeArgs = node->getExplicitTypeArgs();
    if (explicitTypeArgs.size() != 1U) {
      throw CodegenError(node->getSpan(), "__buffer_zeroed<T>(n) expects one type argument");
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
        emitArcAlloc(headerSize, getOrCreateArcDestroyFunction(listType), "buffer.zeroed.header");
    auto* elemSize = builder->getInt64(getListElementAllocSize(getListStoredElementType(listType)));
    auto callocFn = runtimeFunction("calloc", builder->getPtrTy(),
                                    {builder->getInt64Ty(), builder->getInt64Ty()});
    llvm::Value* dataPtr = builder->CreateCall(callocFn, {paramsLLVM[0], elemSize}, "buffer.zeroed");
    emitStoreListDataPtr(listType, listHandle, dataPtr);
    emitStoreListLength(listType, listHandle, paramsLLVM[0]);
    emitStoreListCapacity(listType, listHandle, paramsLLVM[0]);
    auto out = std::make_unique<Value>("", listType, listHandle);
    out->setArcOwnedValue(true);
    return out;
  }
  case BuiltinIntrinsicKind::SwissCtz: {
    expectArgs(1U, "__swiss_ctz expects (int)");
    auto* intTy = types.integer(64, true, builder->getInt64Ty());
    llvm::Value* ctz = builder->CreateIntrinsic(
        llvm::Intrinsic::cttz, {builder->getInt64Ty()}, {paramsLLVM[0], builder->getInt1(true)},
        nullptr, "swiss.ctz");
    return std::make_unique<Value>("", intTy, ctz);
  }
  case BuiltinIntrinsicKind::SwissHashH2: {
    expectArgs(1U, "__swiss_hash_h2 expects (int)");
    auto* intTy = types.integer(64, true, builder->getInt64Ty());
    llvm::Value* h2 = builder->CreateAnd(builder->CreateLShr(paramsLLVM[0], 57),
                                         builder->getInt64(0x7F), "swiss.h2");
    return std::make_unique<Value>("", intTy, h2);
  }
  case BuiltinIntrinsicKind::SwissInit: {
    expectArgs(3U, "__swiss_init expects (ctrlBuf, slotsBuf, cap)");
    if (!targetIsWasm()) {
      auto rtFn = runtimeFunction("__lesma_rt_swiss_init", builder->getVoidTy(),
                                  {builder->getPtrTy(), builder->getPtrTy(), builder->getInt64Ty()});
      if (auto* fn = llvm::dyn_cast<llvm::Function>(rtFn.getCallee());
          fn != nullptr && !fn->hasFnAttribute(llvm::Attribute::NoUnwind)) {
        fn->addFnAttr(llvm::Attribute::NoUnwind);
        fn->addFnAttr(llvm::Attribute::WillReturn);
      }
      builder->CreateCall(rtFn, {paramsLLVM[0], paramsLLVM[1], paramsLLVM[2]});
      return makeVoidValue();
    }
    // Portable LLVM IR path (WASM): allocate ctrl (cap + 16, filled 0x80) and slots (cap * 4).
    llvm::Value* cap = paramsLLVM[2];
    llvm::Value* ctrlBytes = builder->CreateAdd(cap, builder->getInt64(16), "swiss.ctrl.bytes");
    emitListClear(paramTypes[0], paramsLLVM[0]);
    llvm::Value* ctrlData = emitMalloc(ctrlBytes, "swiss.ctrl.data");
    builder->CreateMemSet(ctrlData, builder->getInt8(0x80), ctrlBytes, llvm::MaybeAlign(1));
    emitStoreListDataPtr(paramTypes[0], paramsLLVM[0], ctrlData);
    emitStoreListLength(paramTypes[0], paramsLLVM[0], ctrlBytes);
    emitStoreListCapacity(paramTypes[0], paramsLLVM[0], ctrlBytes);

    emitListClear(paramTypes[1], paramsLLVM[1]);
    llvm::Value* slotsBytes = builder->CreateShl(cap, builder->getInt64(2), "swiss.slots.bytes");
    llvm::Value* slotsData = emitMalloc(slotsBytes, "swiss.slots.data");
    emitStoreListDataPtr(paramTypes[1], paramsLLVM[1], slotsData);
    emitStoreListLength(paramTypes[1], paramsLLVM[1], cap);
    emitStoreListCapacity(paramTypes[1], paramsLLVM[1], cap);
    return makeVoidValue();
  }
  case BuiltinIntrinsicKind::SwissMatch: {
    expectArgs(3U, "__swiss_match expects (ctrlBuf, pos, h2)");
    auto* intTy = types.integer(64, true, builder->getInt64Ty());
    llvm::Value* ctrlData = emitListDataPtr(paramTypes[0], paramsLLVM[0]);
    llvm::Value* h2Byte = builder->CreateTrunc(paramsLLVM[2], i8, "swiss.h2.i8");
    // Inline <16 x i8> vector match (cmeq / pcmpeqb plus a bit mask), so that a dict's probe
    // loop compiles into its caller: a runtime call per lookup cost more than the probe.
    auto* vecTy = llvm::FixedVectorType::get(i8, 16);
    llvm::Value* groupPtr = builder->CreateInBoundsGEP(i8, ctrlData, paramsLLVM[1], "swiss.grp");
    llvm::LoadInst* v = builder->CreateLoad(vecTy, groupPtr, "swiss.v");
    v->setAlignment(llvm::Align(1));
    v->setMetadata(llvm::LLVMContext::MD_tbaa, getTbaaListElemTag());
    llvm::Value* splatH2 = builder->CreateVectorSplat(16, h2Byte);
    llvm::Value* splatEmpty = builder->CreateVectorSplat(16, builder->getInt8(0x80));
    llvm::Value* tagMask = builder->CreateZExt(
        builder->CreateBitCast(builder->CreateICmpEQ(v, splatH2), builder->getInt16Ty()),
        builder->getInt64Ty());
    llvm::Value* emptyMask = builder->CreateZExt(
        builder->CreateBitCast(builder->CreateICmpEQ(v, splatEmpty), builder->getInt16Ty()),
        builder->getInt64Ty());
    llvm::Value* packed = builder->CreateOr(tagMask, builder->CreateShl(emptyMask, 16), "swiss.pair");
    return std::make_unique<Value>("", intTy, packed);
  }
  case BuiltinIntrinsicKind::SwissSetSlot: {
    expectArgs(6U, "__swiss_set_slot expects (ctrlBuf, slotsBuf, slotMask, pos, h2, entryIdx)");
    llvm::Value* ctrlData = emitListDataPtr(paramTypes[0], paramsLLVM[0]);
    llvm::Value* slotsData = emitListDataPtr(paramTypes[1], paramsLLVM[1]);
    llvm::Value* slotMask = paramsLLVM[2];
    llvm::Value* pos = paramsLLVM[3];
    llvm::Value* h2Byte = builder->CreateTrunc(paramsLLVM[4], i8, "swiss.h2.i8");
    llvm::Value* entryI32 =
        builder->CreateTrunc(paramsLLVM[5], builder->getInt32Ty(), "swiss.entry.i32");
    auto* st0 = builder->CreateStore(h2Byte, builder->CreateInBoundsGEP(i8, ctrlData, pos));
    st0->setMetadata(llvm::LLVMContext::MD_tbaa, getTbaaListElemTag());
    llvm::Value* mirrorIdx = builder->CreateAdd(
        builder->CreateAnd(builder->CreateSub(pos, builder->getInt64(16)), slotMask),
        builder->getInt64(16), "swiss.mirror");
    auto* st1 = builder->CreateStore(h2Byte, builder->CreateInBoundsGEP(i8, ctrlData, mirrorIdx));
    st1->setMetadata(llvm::LLVMContext::MD_tbaa, getTbaaListElemTag());
    auto* st2 = builder->CreateStore(
        entryI32, builder->CreateInBoundsGEP(builder->getInt32Ty(), slotsData, pos));
    st2->setMetadata(llvm::LLVMContext::MD_tbaa, getTbaaListElemTag());
    return makeVoidValue();
  }
  case BuiltinIntrinsicKind::SwissFindFast: {
    expectArgs(5U, "__swiss_find_fast expects (ctrlBuf, slotsBuf, keyBuf, slotMask, key)");
    auto* intTy = types.integer(64, true, builder->getInt64Ty());
    constexpr int64_t FALLBACK_SENTINEL = -9223372036854775807LL;
    lesma::Type* keyTy = paramTypes[2]->getElementType();
    if (!targetIsWasm() && keyTy != nullptr) {
      // Integer keys take the stdlib's inline probe loop (see SwissMatch): the hash is a few
      // instructions, and a call per lookup cost more than the probe.
      if (isStrBoxLesmaType(keyTy)) {
        auto rtFn = runtimeFunction("__lesma_rt_swiss_find_str", builder->getInt64Ty(),
                                    {builder->getPtrTy(), builder->getPtrTy(), builder->getPtrTy(),
                                     builder->getInt64Ty(), builder->getPtrTy()});
        if (auto* fn = llvm::dyn_cast<llvm::Function>(rtFn.getCallee());
            fn != nullptr && !fn->hasFnAttribute(llvm::Attribute::NoUnwind)) {
          fn->addFnAttr(llvm::Attribute::NoUnwind);
          fn->addFnAttr(llvm::Attribute::WillReturn);
          fn->setOnlyReadsMemory();
        }
        return std::make_unique<Value>(
            "", intTy,
            builder->CreateCall(rtFn, {emitListDataPtr(paramTypes[0], paramsLLVM[0]),
                                       emitListDataPtr(paramTypes[1], paramsLLVM[1]),
                                       emitListDataPtr(paramTypes[2], paramsLLVM[2]),
                                       paramsLLVM[3], paramsLLVM[4]},
                                "swiss.find.str"));
      }
    }
    return std::make_unique<Value>("", intTy, builder->getInt64(FALLBACK_SENTINEL));
  }
  case BuiltinIntrinsicKind::SwissRebuildFast: {
    expectArgs(5U, "__swiss_rebuild_fast expects (ctrlBuf, slotsBuf, keyBuf, n, cap)");
    auto* boolTy = types.primitive(BaseType::TY_BOOL, builder->getInt1Ty());
    lesma::Type* keyTy = paramTypes[2]->getElementType();
    if (!targetIsWasm() && keyTy != nullptr) {
      if (keyTy->is(BaseType::TY_INT) && keyTy->isSigned() && keyTy->getIntWidth() == 64U) {
        auto rtFn = runtimeFunction("__lesma_rt_swiss_rebuild_i64", builder->getVoidTy(),
                                    {builder->getPtrTy(), builder->getPtrTy(), builder->getPtrTy(),
                                     builder->getInt64Ty(), builder->getInt64Ty()});
        if (auto* fn = llvm::dyn_cast<llvm::Function>(rtFn.getCallee());
            fn != nullptr && !fn->hasFnAttribute(llvm::Attribute::NoUnwind)) {
          fn->addFnAttr(llvm::Attribute::NoUnwind);
          fn->addFnAttr(llvm::Attribute::WillReturn);
        }
        builder->CreateCall(rtFn, {paramsLLVM[0], paramsLLVM[1],
                                   emitListDataPtr(paramTypes[2], paramsLLVM[2]), paramsLLVM[3],
                                   paramsLLVM[4]});
        return std::make_unique<Value>("", boolTy, builder->getInt1(true));
      }
      if (isStrBoxLesmaType(keyTy)) {
        auto rtFn = runtimeFunction("__lesma_rt_swiss_rebuild_str", builder->getVoidTy(),
                                    {builder->getPtrTy(), builder->getPtrTy(), builder->getPtrTy(),
                                     builder->getInt64Ty(), builder->getInt64Ty()});
        if (auto* fn = llvm::dyn_cast<llvm::Function>(rtFn.getCallee());
            fn != nullptr && !fn->hasFnAttribute(llvm::Attribute::NoUnwind)) {
          fn->addFnAttr(llvm::Attribute::NoUnwind);
          fn->addFnAttr(llvm::Attribute::WillReturn);
        }
        builder->CreateCall(rtFn, {paramsLLVM[0], paramsLLVM[1],
                                   emitListDataPtr(paramTypes[2], paramsLLVM[2]), paramsLLVM[3],
                                   paramsLLVM[4]});
        return std::make_unique<Value>("", boolTy, builder->getInt1(true));
      }
    }
    return std::make_unique<Value>("", boolTy, builder->getInt1(false));
  }
  case BuiltinIntrinsicKind::BufferReserve:
  case BuiltinIntrinsicKind::BufferSetLen:
  case BuiltinIntrinsicKind::BufferTakeUnchecked:
  case BuiltinIntrinsicKind::BufferMoveUnchecked:
  case BuiltinIntrinsicKind::BufferGetUnchecked:
  case BuiltinIntrinsicKind::BufferInitUnchecked:
  case BuiltinIntrinsicKind::BufferSetUnchecked:
  case BuiltinIntrinsicKind::BufferSortNumeric:
  case BuiltinIntrinsicKind::BufferFindNumeric:
  case BuiltinIntrinsicKind::BufferCountNumeric:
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
  case BuiltinIntrinsicKind::BufferReserve: {
    expectArgs(2U, "__buffer_reserve expects buffer and capacity");
    emitListEnsureCapacity(listType, listHandle, paramsLLVM[1]);
    return makeVoidValue();
  }
  case BuiltinIntrinsicKind::BufferSetLen: {
    expectArgs(2U, "__buffer_set_len expects buffer and length");
    emitStoreListLength(listType, listHandle, paramsLLVM[1]);
    return makeVoidValue();
  }
  case BuiltinIntrinsicKind::BufferTakeUnchecked: {
    // Moves the element out: the caller owns it, and the slot is left holding stale bits that
    // nothing may read or release again (dict's removed entries).
    expectArgs(2U, "__buffer_take_unchecked expects buffer and index");
    auto* elementPtr = emitListElementPointerUnchecked(listType, listHandle, paramsLLVM[1]);
    auto* elemLoad = builder->CreateLoad(getListStoredElementType(listType), elementPtr);
    elemLoad->setMetadata(llvm::LLVMContext::MD_tbaa, getTbaaListElemTag());
    auto element = std::make_unique<Value>("", listType->getElementType(), elemLoad);
    if (TypeUtils::isFunctionType(listType->getElementType())) {
      element->setStoresFuncValuePair(true);
      element->setCategory(ValueCategory::DIRECT_VALUE);
    }
    element->setArcOwnedValue(TypeUtils::containsArcManagedValue(listType->getElementType()));
    return element;
  }
  case BuiltinIntrinsicKind::BufferMoveUnchecked: {
    // Copies element src over element dst without counting references: dst must hold stale
    // bits (taken or moved away), and src is stale afterwards.
    expectArgs(3U, "__buffer_move_unchecked expects buffer, destination and source");
    auto* srcPtr = emitListElementPointerUnchecked(listType, listHandle, paramsLLVM[2]);
    auto* elemLoad = builder->CreateLoad(getListStoredElementType(listType), srcPtr);
    elemLoad->setMetadata(llvm::LLVMContext::MD_tbaa, getTbaaListElemTag());
    auto* dstPtr = emitListElementPointerUnchecked(listType, listHandle, paramsLLVM[1]);
    auto* elemStore = builder->CreateStore(elemLoad, dstPtr);
    elemStore->setMetadata(llvm::LLVMContext::MD_tbaa, getTbaaListElemTag());
    return makeVoidValue();
  }
  case BuiltinIntrinsicKind::BufferGetUnchecked: {
    expectArgs(2U, "__buffer_get_unchecked expects buffer and index");
    auto* elementPtr = emitListElementPointerUnchecked(listType, listHandle, paramsLLVM[1]);
    auto* elemLoad = builder->CreateLoad(getListStoredElementType(listType), elementPtr);
    elemLoad->setMetadata(llvm::LLVMContext::MD_tbaa, getTbaaListElemTag());
    auto element = std::make_unique<Value>("", listType->getElementType(), elemLoad);
    if (TypeUtils::isFunctionType(listType->getElementType())) {
      element->setStoresFuncValuePair(true);
      element->setCategory(ValueCategory::DIRECT_VALUE);
    }
    return element;
  }
  case BuiltinIntrinsicKind::BufferInitUnchecked: {
    expectArgs(3U, "__buffer_init_unchecked expects buffer, index, and value");
    auto* elementPtr = emitListElementPointerUnchecked(listType, listHandle, paramsLLVM[1]);
    Value setArg = loweredArg(2U);
    bool elementOwned = false;
    auto* storedElement = getListStoredElementValue(result, node->getSpan(), &setArg,
                                                    listType->getElementType(), elementOwned);
    if (!elementOwned && TypeUtils::containsArcManagedValue(listType->getElementType())) {
      emitRetainLoadedValue(listType->getElementType(), storedElement,
                            setArg.getStoresFuncValuePair());
    }
    auto* elemStore = builder->CreateStore(storedElement, elementPtr);
    elemStore->setMetadata(llvm::LLVMContext::MD_tbaa, getTbaaListElemTag());
    settleStoredArg(2U, elementOwned);
    return makeVoidValue();
  }
  case BuiltinIntrinsicKind::BufferSetUnchecked: {
    expectArgs(3U, "__buffer_set_unchecked expects buffer, index, and value");
    auto* elementPtr = emitListElementPointerUnchecked(listType, listHandle, paramsLLVM[1]);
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
      oldElement->setMetadata(llvm::LLVMContext::MD_tbaa, getTbaaListElemTag());
      emitReleaseLoadedValue(listType->getElementType(), oldElement,
                             TypeUtils::isFunctionType(listType->getElementType()));
    }
    auto* elemStore = builder->CreateStore(storedElement, elementPtr);
    elemStore->setMetadata(llvm::LLVMContext::MD_tbaa, getTbaaListElemTag());
    settleStoredArg(2U, elementOwned);
    return makeVoidValue();
  }
  case BuiltinIntrinsicKind::BufferSortNumeric: {
    auto* boolTy = types.primitive(BaseType::TY_BOOL, builder->getInt1Ty());
    lesma::Type* elemTy = listType->getElementType();
    if (!targetIsWasm() && elemTy != nullptr) {
      if (elemTy->is(BaseType::TY_INT) && elemTy->isSigned() && elemTy->getIntWidth() == 64U) {
        auto rtFn = runtimeFunction("__lesma_rt_sort_i64", builder->getVoidTy(),
                                    {builder->getPtrTy(), builder->getInt64Ty()});
        builder->CreateCall(rtFn, {emitListDataPtr(listType, listHandle),
                                   emitListLength(listType, listHandle)});
        return std::make_unique<Value>("", boolTy, builder->getInt1(true));
      }
      if (elemTy->is(BaseType::TY_FLOAT)) {
        auto rtFn = runtimeFunction("__lesma_rt_sort_f64", builder->getVoidTy(),
                                    {builder->getPtrTy(), builder->getInt64Ty()});
        builder->CreateCall(rtFn, {emitListDataPtr(listType, listHandle),
                                   emitListLength(listType, listHandle)});
        return std::make_unique<Value>("", boolTy, builder->getInt1(true));
      }
    }
    return std::make_unique<Value>("", boolTy, builder->getInt1(false));
  }
  case BuiltinIntrinsicKind::BufferFindNumeric:
  case BuiltinIntrinsicKind::BufferCountNumeric: {
    expectArgs(2U, "numeric buffer search expects buffer and value");
    auto* intTy = types.integer(64, true, builder->getInt64Ty());
    lesma::Type* elemTy = listType->getElementType();
    if (!targetIsWasm() && elemTy != nullptr && elemTy->is(BaseType::TY_INT) &&
        elemTy->isSigned() && elemTy->getIntWidth() == 64U) {
      const char* rtName = kind == BuiltinIntrinsicKind::BufferFindNumeric
                               ? "__lesma_rt_find_i64"
                               : "__lesma_rt_count_i64";
      auto rtFn = runtimeFunction(rtName, builder->getInt64Ty(),
                                  {builder->getPtrTy(), builder->getInt64Ty(),
                                   builder->getInt64Ty()});
      return std::make_unique<Value>(
          "", intTy,
          builder->CreateCall(rtFn, {emitListDataPtr(listType, listHandle),
                                     emitListLength(listType, listHandle), paramsLLVM[1]}));
    }
    return std::make_unique<Value>(
        "", intTy,
        builder->getInt64(kind == BuiltinIntrinsicKind::BufferFindNumeric ? -2 : -1));
  }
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
    auto* elemStore = builder->CreateStore(storedElement, elementPtr);
    elemStore->setMetadata(llvm::LLVMContext::MD_tbaa, getTbaaListElemTag());
    emitStoreListLength(listType, listHandle, nextLength);
    settleStoredArg(1U, elementOwned);
    return makeVoidValue();
  }
  case BuiltinIntrinsicKind::BufferGet: {
    expectArgs(2U, "__buffer_get expects buffer and index");
    auto* elementPtr = emitListElementPointer(node->getSpan(), listType, listHandle, paramsLLVM[1]);
    auto* elemLoad = builder->CreateLoad(getListStoredElementType(listType), elementPtr);
    elemLoad->setMetadata(llvm::LLVMContext::MD_tbaa, getTbaaListElemTag());
    auto element = std::make_unique<Value>("", listType->getElementType(), elemLoad);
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
      oldElement->setMetadata(llvm::LLVMContext::MD_tbaa, getTbaaListElemTag());
      emitReleaseLoadedValue(listType->getElementType(), oldElement,
                             TypeUtils::isFunctionType(listType->getElementType()));
    }
    auto* elemStore = builder->CreateStore(storedElement, elementPtr);
    elemStore->setMetadata(llvm::LLVMContext::MD_tbaa, getTbaaListElemTag());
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
    poppedValue->setMetadata(llvm::LLVMContext::MD_tbaa, getTbaaListElemTag());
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

auto Codegen::getOrCreateStrHashFunction() -> llvm::Function* {
  static constexpr llvm::StringLiteral NAME("__lesma_hash_bytes");
  if (llvm::Function* existing = theModule->getFunction(NAME)) {
    return existing;
  }
  // FNV-1a over a string's bytes: (pointer, length), since a string may hold 0 bytes.
  auto* fn = llvm::Function::Create(
      llvm::FunctionType::get(builder->getInt64Ty(), {builder->getPtrTy(), builder->getInt64Ty()},
                              false),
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
    auto* index = builder->CreatePHI(builder->getInt64Ty(), 2, "index");
    hash->addIncoming(builder->getInt64(0xcbf29ce484222325ULL), entry);
    index->addIncoming(builder->getInt64(0), entry);
    builder->CreateCondBr(builder->CreateICmpULT(index, fn->getArg(1)), body, done);
    builder->SetInsertPoint(body);
    auto* byte = builder->CreateLoad(
        builder->getInt8Ty(), builder->CreateInBoundsGEP(builder->getInt8Ty(), fn->getArg(0), index),
        "byte");
    auto* mixed = builder->CreateMul(
        builder->CreateXor(hash, builder->CreateZExt(byte, builder->getInt64Ty())),
        builder->getInt64(0x100000001b3ULL), "hash.next");
    hash->addIncoming(mixed, body);
    index->addIncoming(builder->CreateAdd(index, builder->getInt64(1)), body);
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
    auto* storage = builder->CreateLoad(
        builder->getPtrTy(),
        builder->CreateStructGEP(structTy, value,
                                 TypeUtils::classDataFieldStructIndex(classType, 0U)),
        "hash.str.storage");
    auto* length = builder->CreateLoad(
        builder->getInt64Ty(),
        builder->CreateStructGEP(structTy, value,
                                 TypeUtils::classDataFieldStructIndex(classType, 1U)),
        "hash.str.length");
    if (!targetIsWasm()) {
      auto rtHash = runtimeFunction("__lesma_rt_hash_bytes", builder->getInt64Ty(),
                                    {builder->getPtrTy(), builder->getInt64Ty()});
      if (auto* fn = llvm::dyn_cast<llvm::Function>(rtHash.getCallee());
          fn != nullptr && !fn->hasFnAttribute(llvm::Attribute::NoUnwind)) {
        fn->addFnAttr(llvm::Attribute::NoUnwind);
        fn->addFnAttr(llvm::Attribute::WillReturn);
        fn->setOnlyReadsMemory();
        fn->setOnlyAccessesArgMemory();
      }
      return builder->CreateCall(rtHash, {storage, length}, "hash.str");
    }
    bits = builder->CreateCall(getOrCreateStrHashFunction(), {storage, length}, "hash.str");
    break;
  }
  case HashKeyKind::None:
    return builder->getInt64(0);
  }
  // wyhash's folded multiply by the golden ratio (high xor low half of the 128-bit product):
  // spreads integer keys over both the table's low bits and the 7 tag bits at the top, in three
  // instructions (mul, umulh, eor). The runtime's swissIntHash must stay the same.
  auto* i128 = builder->getInt128Ty();
  llvm::Value* prod = builder->CreateMul(
      builder->CreateZExt(bits, i128),
      llvm::ConstantInt::get(i128, 0x9e3779b97f4a7c15ULL), "hash.mum");
  llvm::Value* low = builder->CreateTrunc(prod, builder->getInt64Ty());
  llvm::Value* high = builder->CreateTrunc(builder->CreateLShr(prod, 64), builder->getInt64Ty());
  return builder->CreateXor(low, high, "hash");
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
