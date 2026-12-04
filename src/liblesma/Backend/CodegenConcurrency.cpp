// Threads and atomics: the compiler side of the `thread` stdlib module.
//
// Threads are plain pthreads. `__thread_spawn` hands the new thread a heap copy of the closure
// (with its own reference to the closure environment) and a trampoline that calls it; before the
// first thread starts it sets `__lesma_arc_threads_active`, which makes every later refcount update
// atomic (see `emitArcRetainInline`). The atomics are sequentially consistent `int` cells.

#include <string>

#include <llvm/IR/Constants.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/Instructions.h>

#include "Codegen.h"

#include "liblesma/Backend/CodegenError.h"
#include "liblesma/Backend/CodegenRuntimeNames.h"

namespace lesma {

auto Codegen::getOrCreateThreadEntryFunction() -> llvm::Function* {
  llvm::StringRef const name = "__lesma_thread_entry";
  if (llvm::Function* existing = theModule->getFunction(name)) {
    return existing;
  }
  auto* fnTy = llvm::FunctionType::get(builder->getPtrTy(), {builder->getPtrTy()}, false);
  auto* fn = llvm::Function::Create(fnTy, llvm::GlobalValue::LinkOnceODRLinkage, name, *theModule);
  fn->setVisibility(llvm::GlobalValue::HiddenVisibility);
  auto savedIp = builder->saveIP();
  auto savedLoc = builder->getCurrentDebugLocation();
  builder->SetCurrentDebugLocation(llvm::DebugLoc());
  auto& ctx = theModule->getContext();
  auto* entry = llvm::BasicBlock::Create(ctx, "entry", fn);
  auto* withEnv = llvm::BasicBlock::Create(ctx, "call.env", fn);
  auto* noEnv = llvm::BasicBlock::Create(ctx, "call.noenv", fn);
  auto* done = llvm::BasicBlock::Create(ctx, "done", fn);
  builder->SetInsertPoint(entry);
  llvm::Value* box = fn->getArg(0U);
  llvm::Value* pair = builder->CreateLoad(getFuncValuePairLlvmType(), box, "thread.closure");
  llvm::Value* code = builder->CreateExtractValue(pair, {0U}, "thread.code");
  llvm::Value* env = builder->CreateExtractValue(pair, {1U}, "thread.env");
  llvm::Value* usesEnv = builder->CreateExtractValue(pair, {2U}, "thread.uses_env");
  builder->CreateCondBr(usesEnv, withEnv, noEnv);

  builder->SetInsertPoint(withEnv);
  builder->CreateCall(llvm::FunctionType::get(builder->getVoidTy(), {builder->getPtrTy()}, false),
                      code, {env});
  builder->CreateBr(done);

  builder->SetInsertPoint(noEnv);
  builder->CreateCall(llvm::FunctionType::get(builder->getVoidTy(), {}, false), code, {});
  builder->CreateBr(done);

  builder->SetInsertPoint(done);
  emitArcReleaseNullable(env);
  emitFree(box);
  builder->CreateRet(llvm::ConstantPointerNull::get(builder->getPtrTy()));
  builder->restoreIP(savedIp);
  builder->SetCurrentDebugLocation(savedLoc);
  return fn;
}

auto Codegen::emitThreadSpawn(llvm::Value* closure) -> llvm::Value* {
  llvm::StructType* pairTy = getFuncValuePairLlvmType();
  llvm::Value* pair = emitClosurePairValue(closure);
  // The new thread owns a reference to the environment; the trampoline drops it when done.
  emitArcRetain(builder->CreateExtractValue(pair, {1U}, "thread.env"));
  auto* box = emitMalloc(
      builder->getInt64(theModule->getDataLayout().getTypeAllocSize(pairTy).getFixedValue()),
      "thread.box");
  builder->CreateStore(pair, box);

  // From here on objects may be shared between threads. The flag is set while this thread may
  // still be the only one, and pthread_create orders it before everything the new thread does.
  auto* flagStore = builder->CreateStore(builder->getInt8(1), getOrCreateArcThreadsActiveFlag());
  flagStore->setAtomic(llvm::AtomicOrdering::Monotonic);
  flagStore->setAlignment(llvm::Align(1));

  llvm::Type* ptrTy = builder->getPtrTy();
  llvm::Type* i32 = builder->getInt32Ty();
  llvm::Type* i64 = builder->getInt64Ty();
  llvm::Function* parentFn = builder->GetInsertBlock()->getParent();
  // pthread_attr_t is 64 bytes on macOS and 56 on Linux; pthread_t fits in 8 bytes on both.
  llvm::AllocaInst* attr =
      createAllocaInEntry(parentFn, llvm::ArrayType::get(builder->getInt8Ty(), 128), "thread.attr");
  llvm::AllocaInst* handleSlot = createAllocaInEntry(parentFn, i64, "thread.handle");
  auto attrInit = theModule->getOrInsertFunction("pthread_attr_init",
                                                 llvm::FunctionType::get(i32, {ptrTy}, false));
  auto attrStack = theModule->getOrInsertFunction(
      "pthread_attr_setstacksize", llvm::FunctionType::get(i32, {ptrTy, i64}, false));
  auto attrDestroy = theModule->getOrInsertFunction("pthread_attr_destroy",
                                                    llvm::FunctionType::get(i32, {ptrTy}, false));
  auto create = theModule->getOrInsertFunction(
      "pthread_create", llvm::FunctionType::get(i32, {ptrTy, ptrTy, ptrTy, ptrTy}, false));
  builder->CreateCall(attrInit, {attr});
  // Secondary threads get 512KB stacks on macOS by default; give them the main thread's 8MB.
  builder->CreateCall(attrStack, {attr, builder->getInt64(8ULL * 1024ULL * 1024ULL)});
  llvm::Value* rc =
      builder->CreateCall(create, {handleSlot, attr, getOrCreateThreadEntryFunction(), box});
  builder->CreateCall(attrDestroy, {attr});

  auto* failBlock = llvm::BasicBlock::Create(theModule->getContext(), "thread.fail", parentFn);
  auto* okBlock = llvm::BasicBlock::Create(theModule->getContext(), "thread.ok", parentFn);
  builder->CreateCondBr(builder->CreateICmpNE(rc, builder->getInt32(0)), failBlock, okBlock);
  builder->SetInsertPoint(failBlock);
  emitRuntimeStderrMessage("panic: could not start a thread\n");
  emitExit(1);
  builder->CreateUnreachable();
  builder->SetInsertPoint(okBlock);
  return builder->CreateLoad(i64, handleSlot, "thread.id");
}

auto Codegen::emitThreadJoinOrDetach(llvm::Value* handle, bool join) -> void {
  llvm::Type* i32 = builder->getInt32Ty();
  llvm::Type* i64 = builder->getInt64Ty();
  if (join) {
    auto joinFn = theModule->getOrInsertFunction(
        "pthread_join", llvm::FunctionType::get(i32, {i64, builder->getPtrTy()}, false));
    builder->CreateCall(joinFn, {handle, llvm::ConstantPointerNull::get(builder->getPtrTy())});
    return;
  }
  auto detachFn =
      theModule->getOrInsertFunction("pthread_detach", llvm::FunctionType::get(i32, {i64}, false));
  builder->CreateCall(detachFn, {handle});
}

auto Codegen::emitAtomicCellOp(const std::string& op, const std::vector<llvm::Value*>& args)
    -> llvm::Value* {
  constexpr auto ORDER = llvm::AtomicOrdering::SequentiallyConsistent;
  llvm::Value* cell = args.front();
  llvm::Type* i64 = builder->getInt64Ty();
  if (op == "__atomic_load") {
    auto* load = builder->CreateLoad(i64, cell, "atomic.load");
    load->setAtomic(ORDER);
    load->setAlignment(llvm::Align(8));
    return load;
  }
  if (op == "__atomic_store") {
    auto* store = builder->CreateStore(builder->CreateSExtOrTrunc(args[1], i64), cell);
    store->setAtomic(ORDER);
    store->setAlignment(llvm::Align(8));
    return nullptr;
  }
  if (op == "__atomic_add") {
    return builder->CreateAtomicRMW(llvm::AtomicRMWInst::Add, cell,
                                    builder->CreateSExtOrTrunc(args[1], i64), llvm::Align(8),
                                    ORDER);
  }
  if (op == "__atomic_cas") {
    auto* cas = builder->CreateAtomicCmpXchg(cell, builder->CreateSExtOrTrunc(args[1], i64),
                                             builder->CreateSExtOrTrunc(args[2], i64),
                                             llvm::Align(8), ORDER, ORDER);
    return builder->CreateExtractValue(cas, {1U}, "atomic.cas.ok");
  }
  throw CodegenError({}, "Unknown atomic intrinsic {}", op);
}

} // namespace lesma
