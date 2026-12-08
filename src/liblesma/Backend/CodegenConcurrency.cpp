// Threads and atomics: the compiler side of the `thread` stdlib module.
//
// Threads are plain pthreads. `__thread_spawn` hands the new thread a heap copy of the closure
// (with its own reference to the closure environment) and a trampoline that calls it; before the
// first thread starts it sets `__lesma_threads_active`, which makes every later refcount update
// atomic (see `emitArcRetainInline`). The atomics are sequentially consistent `int` cells.

#include <algorithm>
#include <string>

#include <llvm/IR/Constants.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Intrinsics.h>

#include "Codegen.h"

#include "liblesma/Backend/CodegenError.h"
#include "liblesma/Backend/CodegenRuntimeNames.h"
#include "liblesma/Common/Stdlib.h"
#include "liblesma/Common/Utils.h"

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
  emitArcRefcount(builder->CreateExtractValue(pair, {1U}, "thread.env"), /*release=*/false);
  auto* box = emitMalloc(
      builder->getInt64(theModule->getDataLayout().getTypeAllocSize(pairTy).getFixedValue()),
      "thread.box");
  builder->CreateStore(pair, box);

  // From here on objects may be shared between threads. The flag is set while this thread may
  // still be the only one, and pthread_create orders it before everything the new thread does.
  auto* flagStore = builder->CreateStore(builder->getInt8(1), getOrCreateArcThreadsActiveFlag());
  flagStore->setAtomic(llvm::AtomicOrdering::Monotonic);
  flagStore->setAlignment(llvm::Align(1));
  if (!targetIsWasm()) {
    builder->CreateCall(runtimeFunction("__lesma_rt_enable_mt", builder->getVoidTy(), {}));
  }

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

auto Codegen::emitCpuCount() -> llvm::Value* {
  // sysconf(_SC_NPROCESSORS_ONLN): the name's value differs per OS.
  llvm::Triple const& triple = theModule->getTargetTriple();
  if (triple.isWasm()) {
    // No threads in a WebAssembly module: the scheduler runs tasks on the one there is.
    return builder->getInt64(0);
  }
  int const name = triple.isOSDarwin() ? 58 : 84;
  auto sysconfFn = theModule->getOrInsertFunction(
      "sysconf", llvm::FunctionType::get(builder->getInt64Ty(), {builder->getInt32Ty()}, false));
  llvm::Value* count = builder->CreateCall(sysconfFn, {builder->getInt32(name)}, "cpu.count");
  return builder->CreateSelect(builder->CreateICmpSGT(count, builder->getInt64(0)), count,
                               builder->getInt64(1));
}

auto Codegen::emitClassDeinitCalls(lesma::Type* classTy, llvm::Value* object) -> void {
  // `func deinit()` runs when the last reference goes away, most-derived class first, before the
  // fields are released, on whichever thread dropped that reference (the atomic release that got
  // there is followed by an acquire fence, so it sees every other thread's writes). The count is
  // set back to 1 for the calls, so references the body takes and drops again (calling a method
  // on `self`, `let me = self`) cannot free the object a second time.
  bool countRestored = false;
  for (lesma::Type* cls = classTy; cls != nullptr; cls = cls->getClassSuperclass()) {
    lesma::Value* deinit = classDeinitSymbol(cls);
    if (deinit == nullptr) {
      continue;
    }
    llvm::Constant* fn = materializeVtableFunctionPointer(theModule.get(), deinit);
    if (fn == nullptr) {
      throw CodegenError({}, "Internal error: no code for {}.deinit", cls->getDisplayName());
    }
    if (!countRestored) {
      builder->CreateStore(builder->getInt64(1), emitArcRefSlot(object, 0U, "arc.deinit.count"));
      countRestored = true;
    }
    builder->CreateCall(llvm::FunctionType::get(builder->getVoidTy(), {builder->getPtrTy()}, false),
                        fn, {object});
  }
  if (countRestored) {
    emitDeinitEscapeCheck(classTy, object);
  }
}

auto Codegen::classDeinitSymbol(lesma::Type* cls) -> lesma::Value* {
  // A specialization's deinit is its own function (recorded by emitClassMonomorph); the template's
  // FuncDecl only resolves to the template, so it must never stand in for one.
  if (specializedClassTypeEnvs.contains(cls) || specializedClassTemplateOf.contains(cls)) {
    auto it = specializedClassDeinits.find(cls);
    return it != specializedClassDeinits.end() ? it->second : nullptr;
  }
  const Class* ast = nullptr;
  if (auto it = codegenClassAstByType.find(cls); it != codegenClassAstByType.end()) {
    ast = it->second;
  } else {
    ast = findClassAstByDisplayName(cls);
  }
  if (ast == nullptr || !ast->getGenericParams().empty()) {
    return nullptr;
  }
  for (FuncDecl* method : ast->getMethods()) {
    if (method->getName() == "deinit" && !method->getIsStatic() &&
        method->getParameters().empty()) {
      return method->getResolvedSymbol();
    }
  }
  return nullptr;
}

auto Codegen::classAstDeclares(const Class* ast, lesma::Type* cls) -> bool {
  // Every module's source is in the program's one SourceMgr, so a declaration's location
  // identifies it (a specialization keeps its template's).
  llvm::SMRange const declared = cls->getDeclarationSpan();
  return !declared.isValid() || !ast->getNameSpan().isValid() ||
         declared.Start == ast->getNameSpan().Start;
}

auto Codegen::findClassAstByDisplayName(lesma::Type* cls) const -> const Class* {
  auto [first, last] = codegenClassAstByDisplayName.equal_range(cls->getDisplayName());
  for (auto it = first; it != last; ++it) {
    if (classAstDeclares(it->second, cls)) {
      return it->second;
    }
  }
  return nullptr;
}

auto Codegen::emitDeinitEscapeCheck(lesma::Type* classTy, llvm::Value* object) -> void {
  // A deinit that stored `self` somewhere (a global, a list, another object) left a reference
  // to memory about to be freed. Stop there, as Swift does, instead of a use-after-free later.
  // Acquire pairs with the release of a reference handed to another thread meanwhile.
  auto* countSlot = emitArcRefSlot(object, 0U, "arc.deinit.after");
  auto* count = builder->CreateLoad(builder->getInt64Ty(), countSlot, "arc.deinit.count.after");
  count->setAtomic(llvm::AtomicOrdering::Acquire);
  count->setAlignment(llvm::Align(8));
  llvm::Function* parentFn = builder->GetInsertBlock()->getParent();
  auto& ctx = theModule->getContext();
  auto* escaped = llvm::BasicBlock::Create(ctx, "arc.deinit.escaped", parentFn);
  auto* done = llvm::BasicBlock::Create(ctx, "arc.deinit.done", parentFn);
  builder->CreateCondBr(builder->CreateICmpEQ(count, builder->getInt64(1)), done, escaped);
  builder->SetInsertPoint(escaped);
  emitRuntimeStderrMessage(fmt::format("Runtime error: `{}.deinit` kept a reference to `self`\n",
                                       classTy->getDisplayName()));
  emitExit(1);
  builder->CreateUnreachable();
  builder->SetInsertPoint(done);
}

auto Codegen::coroutineHandleValue() -> std::unique_ptr<lesma::Value> {
  auto value = std::make_unique<Value>(
      "", types.integer(64, true, builder->getInt64Ty()),
      builder->CreatePtrToInt(coroutine->handle, builder->getInt64Ty(), "coro.handle"));
  value->setCategory(ValueCategory::DIRECT_VALUE);
  return value;
}

auto Codegen::ownCoroutineParameter(llvm::Function* fn, lesma::Value* symbol) -> void {
  lesma::Type* type = symbol->getType();
  if (type == nullptr || !TypeUtils::containsArcManagedValue(type)) {
    return;
  }
  if (type->is(BaseType::TY_FUNCTION) && symbol->getStoresFuncValuePair()) {
    // A function value arrives as a pointer to the caller's pair: keep a copy.
    llvm::StructType* pairTy = getFuncValuePairLlvmType();
    llvm::Value* pair = builder->CreateLoad(pairTy, symbol->getLlvmValue(), "coro.param.fn");
    llvm::AllocaInst* slot = createAllocaInEntry(fn, pairTy, symbol->getName() + ".own");
    builder->CreateStore(pair, slot);
    emitRetainLoadedValue(type, pair, true);
    symbol->setLlvmValue(slot);
    registerArcOwnedSlot(slot, type, true);
    return;
  }
  llvm::Type* storageTy = llvm::cast<llvm::AllocaInst>(symbol->getLlvmValue())->getAllocatedType();
  emitRetainLoadedValue(type, builder->CreateLoad(storageTy, symbol->getLlvmValue(), "coro.param"),
                        false);
  registerArcOwnedSlot(symbol->getLlvmValue(), type, false);
}

auto Codegen::emitCoroutineBegin(llvm::SMRange span, lesma::Value* task, llvm::Value* taskPtr)
    -> void {
  if (!coroutine.has_value() || coroutine->handle != nullptr) {
    throw CodegenError(span, "Internal error: __coro_begin outside an async function");
  }
  auto& ctx = theModule->getContext();
  llvm::Function* fn = builder->GetInsertBlock()->getParent();
  fn->setPresplitCoroutine();
  auto* nullPtr = llvm::ConstantPointerNull::get(builder->getPtrTy());
  coroutine->id = builder->CreateIntrinsic(llvm::Intrinsic::coro_id, {},
                                           {builder->getInt32(0), nullPtr, nullPtr, nullPtr});
  llvm::Value* size =
      builder->CreateIntrinsic(llvm::Intrinsic::coro_size, {builder->getInt64Ty()}, {});
  llvm::Value* frame = emitMalloc(size, "coro.frame");
  coroutine->handle =
      builder->CreateIntrinsic(llvm::Intrinsic::coro_begin, {}, {coroutine->id, frame});
  coroutine->task = taskPtr;
  coroutine->retBlock = llvm::BasicBlock::Create(ctx, "coro.ret");
  coroutine->cleanupBlock = llvm::BasicBlock::Create(ctx, "coro.cleanup");
  // The caller's reference to the task; the `__task` variable holds the coroutine's.
  emitArcRefcount(taskPtr, /*release=*/false);
  // Saved before the task gets the handle: a worker may resume the coroutine before this
  // thread reaches the suspend.
  llvm::Value* save = builder->CreateIntrinsic(llvm::Intrinsic::coro_save, {}, {coroutine->handle});
  auto handle = coroutineHandleValue();
  std::unique_ptr<lesma::Value> ignored;
  callMethodByName(ignored, span, task, "__start", {handle.get()});
  emitCoroutineSuspend(save);
}

auto Codegen::emitCoroutineSuspend(llvm::Value* save) -> void {
  llvm::Function* fn = builder->GetInsertBlock()->getParent();
  llvm::Value* state =
      builder->CreateIntrinsic(llvm::Intrinsic::coro_suspend, {}, {save, builder->getFalse()});
  auto* resumed = llvm::BasicBlock::Create(theModule->getContext(), "coro.resumed", fn);
  // Suspended: return to whoever called or resumed. 0: resumed. 1: destroyed while suspended.
  llvm::SwitchInst* dispatch = builder->CreateSwitch(state, coroutine->retBlock, 2U);
  dispatch->addCase(builder->getInt8(0), resumed);
  dispatch->addCase(builder->getInt8(1), coroutine->cleanupBlock);
  builder->SetInsertPoint(resumed);
}

auto Codegen::emitCoroutineAwait(llvm::SMRange span, lesma::Value* task, llvm::Value* taskPtr)
    -> std::unique_ptr<lesma::Value> {
  if (!coroutine.has_value() || coroutine->handle == nullptr) {
    throw CodegenError(span, "Internal error: await outside an async function");
  }
  // The awaited task as a borrowed receiver: a temporary one is released below, once.
  lesma::Value receiver("", task->getType(), taskPtr);
  receiver.setCategory(ValueCategory::DIRECT_VALUE);
  llvm::Function* fn = builder->GetInsertBlock()->getParent();
  llvm::Value* save = builder->CreateIntrinsic(llvm::Intrinsic::coro_save, {}, {coroutine->handle});
  auto handle = coroutineHandleValue();
  std::unique_ptr<lesma::Value> scratch;
  auto registered = callMethodByName(scratch, span, &receiver, "__addWaiter", {handle.get()});
  auto* suspend = llvm::BasicBlock::Create(theModule->getContext(), "await.suspend", fn);
  auto* ready = llvm::BasicBlock::Create(theModule->getContext(), "await.ready", fn);
  builder->CreateCondBr(registered->getLlvmValue(), suspend, ready);
  builder->SetInsertPoint(suspend);
  emitCoroutineSuspend(save);
  builder->CreateBr(ready);
  builder->SetInsertPoint(ready);
  auto value = callMethodByName(scratch, span, &receiver, "__result");
  releaseOwnedTemporary(task);
  return value;
}

auto Codegen::emitAwaitOperation(llvm::SMRange span, lesma::Value* receiver,
                                 const std::string& operation,
                                 const std::vector<lesma::Value*>& args)
    -> std::unique_ptr<lesma::Value> {
  if (!coroutine.has_value() || coroutine->handle == nullptr) {
    throw CodegenError(span, "Internal error: await outside an async function");
  }
  // Both calls borrow the receiver; a temporary one is released below, once.
  lesma::Value target(*receiver);
  target.setArcOwnedValue(false);
  llvm::Function* fn = builder->GetInsertBlock()->getParent();
  llvm::Type* i64 = builder->getInt64Ty();
  // In the coroutine's frame, as every alloca whose address escapes.
  llvm::AllocaInst* word = createAllocaInEntry(fn, i64, "await.word");
  builder->CreateStore(builder->getInt64(0), word);
  auto wordValue = std::make_unique<Value>("", types.integer(64, true, i64),
                                           builder->CreatePtrToInt(word, i64, "await.word.addr"));
  wordValue->setCategory(ValueCategory::DIRECT_VALUE);
  // Saved before the operation hands out the handle: another worker may resume the coroutine
  // before this thread reaches the suspend.
  llvm::Value* save = builder->CreateIntrinsic(llvm::Intrinsic::coro_save, {}, {coroutine->handle});
  auto handle = coroutineHandleValue();
  std::vector<lesma::Value*> startArgs{handle.get(), wordValue.get()};
  startArgs.insert(startArgs.end(), args.begin(), args.end());
  std::unique_ptr<lesma::Value> scratch;
  auto waits = callMethodByName(scratch, span, &target, "__await_" + operation, startArgs);
  auto* suspend = llvm::BasicBlock::Create(theModule->getContext(), "await.op.suspend", fn);
  auto* ready = llvm::BasicBlock::Create(theModule->getContext(), "await.op.ready", fn);
  builder->CreateCondBr(waits->getLlvmValue(), suspend, ready);
  builder->SetInsertPoint(suspend);
  emitCoroutineSuspend(save);
  builder->CreateBr(ready);
  builder->SetInsertPoint(ready);
  auto value =
      callMethodByName(scratch, span, &target, "__await_" + operation + "_result", {wordValue.get()});
  releaseOwnedTemporary(receiver);
  return value;
}

void Codegen::emitAwaitedMethodCall(std::unique_ptr<lesma::Value>& result, const DotOp* node,
                                    lesma::Value* receiver, const FuncCall* method) {
  auto args = evaluateCallArgs(result, method);
  setDebugLoc(node->getSpan());
  result = emitAwaitOperation(node->getSpan(), receiver, method->getName(), args.values);
  // The operation took its own references to what it keeps (a sent value).
  for (lesma::Value* arg : args.values) {
    releaseOwnedTemporary(arg);
  }
}

auto Codegen::emitCoroutineReturn(llvm::SMRange span, lesma::Value* task, llvm::Value* taskPtr)
    -> void {
  lesma::Value receiver("", task->getType(), taskPtr);
  receiver.setCategory(ValueCategory::DIRECT_VALUE);
  std::unique_ptr<lesma::Value> scratch;
  // `__wake` returns holding the scheduler's lock: whatever waits for the task continues only
  // once this function's last reference to it (the one a `return` takes for its caller, who got
  // the task long ago) is gone.
  auto lock = callMethodByName(scratch, span, &receiver, "__wake");
  emitArcRefcount(taskPtr, /*release=*/true);
  auto unlock = theModule->getOrInsertFunction(
      "pthread_mutex_unlock",
      llvm::FunctionType::get(builder->getInt32Ty(), {builder->getPtrTy()}, false));
  builder->CreateCall(unlock, {lock->getLlvmValue()});
  builder->CreateBr(coroutine->cleanupBlock);
}

auto Codegen::finishCoroutine() -> void {
  if (!coroutine.has_value() || coroutine->handle == nullptr) {
    return;
  }
  llvm::Function* fn = coroutine->retBlock->getParent();
  if (fn == nullptr) {
    fn = llvm::cast<llvm::Instruction>(coroutine->handle)->getFunction();
  }
  auto savedIp = builder->saveIP();
  coroutine->cleanupBlock->insertInto(fn);
  builder->SetInsertPoint(coroutine->cleanupBlock);
  llvm::Value* frame =
      builder->CreateIntrinsic(llvm::Intrinsic::coro_free, {}, {coroutine->id, coroutine->handle});
  emitFree(frame);
  builder->CreateBr(coroutine->retBlock);
  coroutine->retBlock->insertInto(fn);
  builder->SetInsertPoint(coroutine->retBlock);
  builder->CreateIntrinsic(llvm::Intrinsic::coro_end, {},
                           {coroutine->handle, builder->getFalse(),
                            llvm::ConstantTokenNone::get(theModule->getContext())});
  builder->CreateRet(coroutine->task);
  builder->restoreIP(savedIp);
}

auto Codegen::programMayStartThreads() const -> bool {
  // Only the stdlib's `thread` module calls `__thread_spawn` (intrinsics are stdlib-only).
  std::string const threadModule = Stdlib::modulePath("thread.les");
  return std::ranges::find(*importedModules, threadModule) != importedModules->end();
}

auto Codegen::getOrCreateThreadExitHook() -> llvm::GlobalVariable* {
  std::string const name{codegen::runtime::THREAD_EXIT_HOOK};
  if (llvm::GlobalVariable* existing = theModule->getGlobalVariable(name, true)) {
    return existing;
  }
  auto* hook = new llvm::GlobalVariable(*theModule, getFuncValuePairLlvmType(), false,
                                        llvm::GlobalValue::ExternalLinkage, nullptr, name);
  hook->setVisibility(llvm::GlobalValue::HiddenVisibility);
  return hook;
}

auto Codegen::emitSetThreadExitHook(llvm::Value* closure) -> void {
  // Kept for the rest of the program: its environment (if any) is never released.
  llvm::Value* pair = emitClosurePairValue(closure);
  emitArcRefcount(builder->CreateExtractValue(pair, {1U}, "exit.hook.env"), /*release=*/false);
  builder->CreateStore(pair, getOrCreateThreadExitHook());
}

auto Codegen::emitThreadExitHookCall() -> llvm::Value* {
  if (!programMayStartThreads()) {
    return builder->getTrue();
  }
  // As __lesma_thread_entry calls a closure.
  llvm::Function* parentFn = builder->GetInsertBlock()->getParent();
  auto& ctx = theModule->getContext();
  llvm::Type* i1 = builder->getInt1Ty();
  llvm::Value* pair =
      builder->CreateLoad(getFuncValuePairLlvmType(), getOrCreateThreadExitHook(), "exit.hook");
  llvm::Value* code = builder->CreateExtractValue(pair, {0U}, "exit.hook.code");
  llvm::Value* env = builder->CreateExtractValue(pair, {1U}, "exit.hook.env");
  llvm::Value* usesEnv = builder->CreateExtractValue(pair, {2U}, "exit.hook.uses_env");
  llvm::BasicBlock* entry = builder->GetInsertBlock();
  auto* callBlock = llvm::BasicBlock::Create(ctx, "exit.hook.call", parentFn);
  auto* withEnv = llvm::BasicBlock::Create(ctx, "exit.hook.env", parentFn);
  auto* noEnv = llvm::BasicBlock::Create(ctx, "exit.hook.noenv", parentFn);
  auto* done = llvm::BasicBlock::Create(ctx, "exit.hook.done", parentFn);
  builder->CreateCondBr(builder->CreateIsNull(code), done, callBlock);
  builder->SetInsertPoint(callBlock);
  builder->CreateCondBr(usesEnv, withEnv, noEnv);
  builder->SetInsertPoint(withEnv);
  llvm::Value* withEnvResult =
      builder->CreateCall(llvm::FunctionType::get(i1, {builder->getPtrTy()}, false), code, {env});
  builder->CreateBr(done);
  builder->SetInsertPoint(noEnv);
  llvm::Value* noEnvResult = builder->CreateCall(llvm::FunctionType::get(i1, {}, false), code, {});
  builder->CreateBr(done);
  builder->SetInsertPoint(done);
  auto* quiet = builder->CreatePHI(i1, 3U, "exit.quiet");
  quiet->addIncoming(builder->getTrue(), entry);
  quiet->addIncoming(withEnvResult, withEnv);
  quiet->addIncoming(noEnvResult, noEnv);
  return quiet;
}

auto Codegen::defineArcThreadsActiveFlag() -> void {
  if (programMayStartThreads()) {
    getOrCreateThreadExitHook()->setInitializer(
        llvm::Constant::getNullValue(getFuncValuePairLlvmType()));
  }
  llvm::GlobalVariable* flag = getOrCreateArcThreadsActiveFlag();
  flag->setInitializer(builder->getInt8(0));
  // A program without the `thread` module never sets the flag: its module reads it as the
  // constant 0, so its retains and releases are plain increments and decrements again (which
  // also lets LLVM delete short-lived allocations; an atomic path keeps the object escaping).
  // The stdlib's shipped objects still load it.
  flag->setConstant(!programMayStartThreads());
}

} // namespace lesma
