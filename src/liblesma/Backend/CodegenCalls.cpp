// Codegen: function, method and constructor calls, argument passing and their ARC.
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <llvm/ADT/STLExtras.h>
#include <llvm/ADT/ScopeExit.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Analysis/ValueTracking.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DebugLoc.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalValue.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Value.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/SourceMgr.h>

#include "Codegen.h"

#include "liblesma/AST/AST.h"
#include "liblesma/Backend/CodegenError.h"
#include "liblesma/Common/OperatorUtils.h"
#include "liblesma/Common/Utils.h"
#include "liblesma/Symbol/Type.h"
#include "liblesma/Symbol/TypeUtils.h"
#include "liblesma/Symbol/Value.h"

using namespace lesma;

auto lesma::Codegen::makeCallableSignatureKey(const std::string& name,
                                              const std::vector<lesma::Type*>& types)
    -> std::string {
  std::string key = name;
  for (lesma::Type* type : types) {
    key += "|" + (type != nullptr ? type->toString() : "?");
  }
  return key;
}

auto lesma::Codegen::findExactNonGenericOverload(const std::string& functionName,
                                                 const std::vector<lesma::Type*>& argTypes)
    -> Value* {
  // Only a specialization has concrete types where its template had type parameters: there
  // `bracket(value)` with `value: str` calls `bracket(text: str)`, as in a generic class's method.
  if (currentGenericTypes.empty() || llvm::any_of(argTypes, [](lesma::Type* argType) {
        return argType == nullptr || typeContainsUnboundGeneric(argType);
      })) {
    return nullptr;
  }
  auto nonGeneric = [](Value* fn) -> Value* {
    bool const isNonGeneric = fn != nullptr && fn->getType() != nullptr &&
                              fn->getType()->is(BaseType::TY_FUNCTION) &&
                              fn->getType()->getGenericParams().empty();
    return isNonGeneric ? fn : nullptr;
  };
  if (Value* found = nonGeneric(scope->lookupFunction(functionName, argTypes))) {
    return found;
  }
  // The template's own module (its private overloads are not names of this one).
  if (!specializationHomeScopes.empty() && specializationHomeScopes.back() != nullptr) {
    return nonGeneric(specializationHomeScopes.back()->lookupFunction(functionName, argTypes));
  }
  return nullptr;
}

auto lesma::Codegen::makeResolvedCallableKey(const lesma::Value* symbol) -> std::string {
  if (symbol == nullptr) {
    return {};
  }
  lesma::Type* callableType = symbol->getType();
  if (callableType == nullptr || !callableType->is(lesma::BaseType::TY_FUNCTION)) {
    return symbol->getName();
  }
  // As makeCallableSignatureKey of the parameters after a method's `self`. A free function's
  // first parameter counts: without it `print<T>(value: T)` and `print<T>(value: T?)` shared a
  // key, so a call of one instantiated the other.
  std::string key = symbol->getDeclaredName();
  std::vector<lesma::Field*> const fields = callableType->getFields();
  size_t const first =
      !fields.empty() && fields.front() != nullptr && fields.front()->name == "self" ? 1U : 0U;
  for (size_t i = first; i < fields.size(); ++i) {
    lesma::Type* type = fields[i] != nullptr ? fields[i]->type : nullptr;
    key += "|" + (type != nullptr ? type->toString() : "?");
  }
  return key;
}

auto Codegen::releaseDiscardedCallResult(std::unique_ptr<lesma::Value>& result,
                                         const Expression* expression) -> void {
  // `f()` / `obj.m()` as a statement: nothing takes the owned (+1) result, so release it here
  // (it leaked once per execution, i.e. every iteration in a loop).
  const auto* call = llvm::dyn_cast_if_present<FuncCall>(expression);
  if (call == nullptr) {
    if (const auto* dot = llvm::dyn_cast_if_present<DotOp>(expression); dot != nullptr) {
      call = llvm::dyn_cast_if_present<FuncCall>(dot->getRight());
    }
  }
  if (call != nullptr) {
    releaseOwnedTemporary(result.get());
  }
}

auto Codegen::releaseOwnedTemporary(lesma::Value* value) -> void {
  if (value == nullptr || !value->getArcOwnedValue() || value->getLlvmValue() == nullptr ||
      value->getType() == nullptr || !TypeUtils::containsArcManagedValue(value->getType()) ||
      builder->GetInsertBlock() == nullptr || builder->GetInsertBlock()->hasTerminator()) {
    return;
  }
  llvm::Value* loaded = value->getLlvmValue();
  bool const isPair =
      value->getType()->is(BaseType::TY_FUNCTION) && value->getStoresFuncValuePair();
  if (isPair && loaded->getType()->isPointerTy()) {
    loaded = builder->CreateLoad(getFuncValuePairLlvmType(), loaded, "temp.fnpair");
  }
  emitReleaseLoadedValue(value->getType(), loaded, isPair);
  // Released: callers that would release it too (emitReleaseOwnedCallArgs) now skip it.
  value->setArcOwnedValue(false);
}

auto Codegen::callClassComparisonOverload(std::unique_ptr<lesma::Value>& result,
                                          const BinaryOp* node, lesma::Value* left,
                                          lesma::Value* right) -> std::unique_ptr<lesma::Value> {
  // Mirrors the typechecker: comparisons on a class value use the class's operator method when it
  // has one, identity otherwise. Two `str` variables compared their pointers here (only a
  // literal operand reached the overload), so equal strings compared unequal.
  auto const operatorName = OperatorUtils::getBinaryOperatorName(node->getOperator());
  if (!operatorName.has_value() || left == nullptr || right == nullptr ||
      left->getType() == nullptr || right->getType() == nullptr ||
      right->getType()->is(BaseType::TY_NULL)) {
    return nullptr;
  }
  lesma::Type* classTy = left->getType();
  if (classTy->is(BaseType::TY_PTR)) {
    classTy = classTy->getElementType();
  }
  if (classTy == nullptr || !classTy->is(BaseType::TY_CLASS)) {
    return nullptr;
  }
  // A specialization's methods exist once it is emitted: `[1] == [1]` may be the first use of
  // `list<int>`, and its `==` would not be found (comparing identity instead).
  (void) lookupClassStructSymbol(result, classTy);
  std::vector<lesma::Type*> paramTypes;
  std::vector<llvm::Value*> paramsLLVM;
  appendCallableArgument(left, paramTypes, paramsLLVM);
  appendCallableArgument(right, paramTypes, paramsLLVM);
  if (declaresOperatorFor(std::string{*operatorName}, paramTypes)) {
    return callMethodByName(result, node->getSpan(), left, std::string{*operatorName}, {right});
  }
  // A class with `==` but no `!=` of its own: `a != b` is `not (a == b)`, as the typechecker
  // decided (typecheckBinaryOpResult).
  auto const equalName = OperatorUtils::getBinaryOperatorName(TokenType::EQUAL_EQUAL);
  if (node->getOperator() != TokenType::BANG_EQUAL || !equalName.has_value() ||
      !declaresOperatorFor(std::string{*equalName}, paramTypes)) {
    return nullptr;
  }
  auto equal = callMethodByName(result, node->getSpan(), left, std::string{*equalName}, {right});
  if (equal == nullptr || equal->getLlvmValue() == nullptr ||
      !equal->getLlvmValue()->getType()->isIntegerTy(1)) {
    return nullptr;
  }
  return makeBoolCompareResult(builder->CreateNot(equal->getLlvmValue(), "ne.from.eq"));
}

auto Codegen::passFunctionPointersToC(lesma::Value* callee, std::vector<llvm::Value*>& args)
    -> void {
  // A `func extern` symbol keeps its C name; every Lesma function's mangled name has a `:`.
  if (callee == nullptr || callee->getType() == nullptr || callee->getMangledName().empty() ||
      callee->getMangledName().find(':') != std::string::npos) {
    return;
  }
  auto fields = callee->getType()->getFields();
  llvm::StructType* pairTy = getFuncValuePairLlvmType();
  for (size_t i = 0; i < args.size() && i < fields.size(); ++i) {
    if (fields[i]->type == nullptr || !fields[i]->type->is(BaseType::TY_FUNCTION) ||
        args[i] == nullptr || !args[i]->getType()->isPointerTy()) {
      continue;
    }
    // C calls the code directly, so there is nowhere to pass what a closure captured.
    llvm::Function* parentFn = builder->GetInsertBlock()->getParent();
    auto* failBlock = createBlock("c.callback.closure", parentFn);
    auto* okBlock = createBlock("c.callback.ok", parentFn);
    llvm::Value* usesEnv = builder->CreateLoad(
        builder->getInt1Ty(), builder->CreateStructGEP(pairTy, args[i], 2U), "c.callback.env");
    builder->CreateCondBr(usesEnv, failBlock, okBlock);
    builder->SetInsertPoint(failBlock);
    emitRuntimeStderrMessage(
        "A function that captures variables cannot be passed to a C function\n");
    emitExit(1);
    builder->CreateUnreachable();
    builder->SetInsertPoint(okBlock);
    args[i] = builder->CreateLoad(builder->getPtrTy(),
                                  builder->CreateStructGEP(pairTy, args[i], 0U), "c.callback");
  }
}

auto Codegen::emitCVariadicArgument(llvm::SMRange span, lesma::Type* type, llvm::Value* value)
    -> llvm::Value* {
  if (type == nullptr || value == nullptr) {
    return value;
  }
  // A `str` is passed as its text (`printf("%s", name)`), as a string literal is. The pointer is
  // into the string's own bytes: the argument (a variable, or a temporary released after the
  // call) outlives the call.
  if (isStrBoxLesmaType(type)) {
    std::unique_ptr<lesma::Value> result;
    Value text("", type, value);
    return callMethodByName(result, span, &text, "cstr", {})->getLlvmValue();
  }
  // C's default argument promotions: what a variadic function reads with `va_arg`.
  llvm::Type* llvmTy = value->getType();
  if (llvmTy->isFloatTy()) {
    return builder->CreateFPExt(value, builder->getDoubleTy(), "vararg.fpext");
  }
  if (llvmTy->isIntegerTy() && llvmTy->getIntegerBitWidth() < 32U) {
    bool const isSigned = !type->is(BaseType::TY_BOOL) && type->isSigned();
    return builder->CreateIntCast(value, builder->getInt32Ty(), isSigned, "vararg.int");
  }
  return value;
}

auto Codegen::localizeFunctionValue(llvm::Value* value) -> llvm::Value* {
  auto* fn = llvm::dyn_cast_or_null<llvm::Function>(value);
  if (fn == nullptr || fn->getParent() == theModule.get()) {
    return value;
  }
  // Defined by another module (an import, or a template's home module): call it through a
  // declaration here, since IR may not reference another module's globals.
  if (llvm::Function* local = theModule->getFunction(fn->getName())) {
    return local;
  }
  return llvm::Function::Create(fn->getFunctionType(), llvm::GlobalValue::ExternalLinkage,
                                fn->getName(), *theModule);
}

auto Codegen::callThroughBinding(std::unique_ptr<lesma::Value>& result, const FuncCall* call,
                                 std::unique_ptr<lesma::Value> binding)
    -> std::unique_ptr<lesma::Value> {
  binding->setCategory(binding->getLlvmValue()->getType()->isPointerTy()
                           ? ValueCategory::ADDRESSABLE_STORAGE
                           : ValueCategory::DIRECT_VALUE);
  binding->setDeclarationKind(ValueDeclarationKind::VARIABLE);
  binding->setStoresFuncValuePair(true);
  ScopeRestore const restore{scope, scope->createChildBlock()};
  scope->insertSymbol(std::move(binding));
  return genFuncCall(result, call, {});
}

auto Codegen::visit(const FuncCall* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  setDebugLoc(node->getSpan());
  llvm::scope_exit const releaseHeld(
      [this, mark = heldArguments.size()] { releaseArgumentsHeldSince(mark); });
  // The overload the typechecker chose: a variadic one only for a call that passes the list.
  SymbolTable::VariadicCall const resolving(node->getName(), node->passesVariadicList());
  if (Type* narrowed = node->getNarrowedCalleeType(); narrowed != nullptr) {
    // The optional function narrowed to its function (Typechecker): bound under its own name.
    Value* holder = scope->lookup(node->getName());
    if (holder == nullptr || holder->getLlvmValue() == nullptr) {
      throw CodegenError(node->getSpan(), "Unknown function value {}", node->getName());
    }
    auto function = materializeNarrowedUnionValue(holder, narrowed, node->getName() + ".narrowed");
    return callThroughBinding(
        result, node,
        std::make_unique<Value>(node->getName(), narrowed, function->getLlvmValue()));
  }
  if (node->isFromAsyncSyntax() && node->getName() == "__coro_await" &&
      node->getArguments().size() == 1U) {
    // `await ch.recv()`: the method call suspends by itself (emitAwaitedMethodCall).
    if (auto const* dot = llvm::dyn_cast_if_present<DotOp>(node->getArguments().front())) {
      if (auto const* op = llvm::dyn_cast_if_present<FuncCall>(dot->getRight());
          op != nullptr && op->isAwaitedOperation()) {
        return dot->accept(*this);
      }
    }
  }
  return genFuncCall(result, node, {});
}

void Codegen::emitMethodCall(std::unique_ptr<lesma::Value>& result, const DotOp* node,
                             lesma::Value* receiver, const FuncCall* method) {
  auto args = evaluateCallArgs(result, method);
  setDebugLoc(node->getSpan());
  auto const overwrittenDefaults = loadFieldDefaultsBeforeDelegation(node, method);
  result = callMethodByName(result, node->getSpan(), receiver, method->getName(), args.values,
                            args.explicitTypes, method->getResolvedSymbol(), method);
  emitReleaseOwnedCallArgs(args.values, method->getResolvedSymbol());
  for (auto const& [type, value] : overwrittenDefaults) {
    emitReleaseLoadedValue(type, value);
  }
}

void Codegen::emitClassStaticMethodCall(std::unique_ptr<lesma::Value>& result, const DotOp* node,
                                        Type* classTy, const FuncCall* method) {
  lesma::Value receiver("", classTy, static_cast<llvm::Value*>(nullptr));
  receiver.setCategory(ValueCategory::TYPE_SYMBOL);
  emitMethodCall(result, node, &receiver, method);
}

void Codegen::emitClassInstanceMethodCall(std::unique_ptr<lesma::Value>& result, const DotOp* node,
                                          lesma::Value* receiver, const FuncCall* method) {
  if (method->getCallsFieldValue()) {
    emitFunctionFieldCall(result, node, receiver, method);
  } else {
    // The receiver is an argument too: `g.advance()` may assign `g`. Not for a list's built-in
    // methods, which are lowered in place (callMethodByName) and assign nothing.
    lesma::Type* receiverType =
        receiver->getType() != nullptr ? pointeeOrSelf(receiver->getType()) : nullptr;
    bool const loweredInPlace = receiverType != nullptr && receiverType->is(BaseType::TY_CLASS) &&
                                classHasSingleBufferStorageField(receiverType) &&
                                isBuiltinListBuiltinMethodName(method->getName());
    if (!loweredInPlace) {
      holdArgumentReadFromSharedStorage(receiver);
    }
    if (method->isAwaitedOperation() && coroutine.has_value() && coroutine->handle != nullptr) {
      emitAwaitedMethodCall(result, node, receiver, method);
      return;
    }
    emitMethodCall(result, node, receiver, method);
  }
}

void Codegen::emitFunctionFieldCall(std::unique_ptr<lesma::Value>& result, const DotOp* node,
                                    lesma::Value* receiver, const FuncCall* call) {
  // `obj.f(x)` with a function stored in field `f` (Typechecker marks it): load the field and
  // call it as a function variable named `f`, which is how the typechecker checked the call.
  lesma::Type* receiverType = receiver->getType();
  while (receiverType != nullptr && receiverType->is(BaseType::TY_PTR) &&
         receiverType->getElementType() != nullptr) {
    receiverType = receiverType->getElementType();
  }
  Value* cls = lookupClassStructSymbol(result, receiverType);
  if (cls == nullptr) {
    throw CodegenError(node->getSpan(), "Cannot find the class of field {}", call->getName());
  }
  auto field = emitClassInstanceDataField(cls, receiver->getLlvmValue(), call->getName(),
                                          call->getSpan(), true);
  if (Type* narrowed = call->getNarrowedCalleeType(); narrowed != nullptr) {
    // An optional function field the typechecker narrowed to its function.
    field = materializeNarrowedUnionValue(field.get(), narrowed, call->getName() + ".narrowed");
  }
  auto binding = std::make_unique<Value>(call->getName(), field->getType(), field->getLlvmValue());
  binding->setClosureCalleeUsesEnvParameter(field->getClosureCalleeUsesEnvParameter());
  result = callThroughBinding(result, call, std::move(binding));
}

auto Codegen::substituteCurrentGenerics(lesma::Type* type) -> lesma::Type* {
  if (type != nullptr && !currentGenericTypes.empty() && typeContainsUnboundGeneric(type)) {
    return substituteTypeForSpecializationEnv(type, currentGenericTypes);
  }
  return type;
}

auto Codegen::makeCallResult(lesma::Type* returnType, llvm::Value* value)
    -> std::unique_ptr<lesma::Value> {
  // Calls return +1 (a borrowed return is retained in the callee).
  auto out = std::make_unique<Value>("", returnType, value);
  if (returnType != nullptr && returnType->is(BaseType::TY_FUNCTION)) {
    out->setStoresFuncValuePair(true);
    out->setCategory(ValueCategory::DIRECT_VALUE);
  }
  if (returnType != nullptr && TypeUtils::containsArcManagedValue(returnType)) {
    out->setArcOwnedValue(true);
  }
  return out;
}

void Codegen::lowerDotOpSuperMethodCall(std::unique_ptr<lesma::Value>& result, const DotOp* node) {
  auto* method = llvm::dyn_cast_if_present<FuncCall>(node->getRight());
  if (method == nullptr) {
    throw CodegenError(node->getSpan(), "Expected super.method(...)");
  }
  Value* resolved = method->getResolvedSymbol();
  if (resolved != nullptr && builder->GetInsertBlock() != nullptr &&
      resolved->getLlvmValue() != nullptr &&
      resolved->getLlvmValue() == builder->GetInsertBlock()->getParent()) {
    resolved = nullptr;
  }
  std::vector<std::unique_ptr<lesma::Value>> argStorage;
  std::vector<lesma::Value*> args;
  evaluateCallArgValues(result, method, argStorage, args);
  std::vector<lesma::Type*> paramTypes;
  std::vector<llvm::Value*> paramsLLVM;
  std::unique_ptr<lesma::Value> implicitSelfValue;
  bool const chainingCtorWithExplicitReceiver = method->passesSelfToSuperConstructor();
  if (!chainingCtorWithExplicitReceiver) {
    Value* selfSym = scope->lookup("self");
    if (selfSym == nullptr) {
      throw CodegenError(node->getSpan(),
                         "Internal error: super call requires `self` in scope (instance method)");
    }
    implicitSelfValue = materializeSymbolValue(selfSym);
    appendCallableArgument(implicitSelfValue.get(), paramTypes, paramsLLVM);
  }
  for (auto* arg : args) {
    appendCallableArgument(arg, paramTypes, paramsLLVM);
  }
  if (resolved == nullptr || resolved->getLlvmValue() == nullptr) {
    Type* curCls = nullptr;
    if (currentFunction != nullptr) {
      std::vector<Field*> const ff = currentFunction->getType()->getFields();
      if (!ff.empty() && isLesmaPtrToClass(ff[0]->type)) {
        curCls = ff[0]->type->getElementType();
      }
    }
    if (curCls == nullptr && selfSymbol != nullptr && selfSymbol->getType() != nullptr) {
      curCls = selfSymbol->getType()->getElementType();
    }
    if (Type* superTy = curCls != nullptr ? curCls->getClassSuperclass() : nullptr) {
      const auto* superSeed = specializedClassEnvFor(result, superTy);
      if (Value* superPick = scope->lookupSuperClassMethod(
              method->getName(), paramTypes,
              [this, superTy](Type* recvCls) {
                return superMethodReceiverMatchesFormalCodegen(recvCls, superTy);
              },
              superTy, superSeed)) {
        resolved = superPick;
      }
    }
  }
  if (resolved == nullptr || resolved->getLlvmValue() == nullptr) {
    throw CodegenError(node->getSpan(), "Internal error: super call has no lowered method");
  }
  auto fields = resolved->getType()->getFields();
  SpecializationScope const generics{*this, currentGenericTypes};
  if (auto genIt = specializationEnvs.find(resolved); genIt != specializationEnvs.end()) {
    currentGenericTypes = genIt->second;
  } else if (!fields.empty() && fields[0]->type != nullptr &&
             fields[0]->type->is(BaseType::TY_PTR) &&
             fields[0]->type->getElementType() != nullptr) {
    if (const auto* env = specializedClassEnvFor(result, fields[0]->type->getElementType())) {
      currentGenericTypes = *env;
    }
  }
  for (const auto& [name, type] : method->getGenericBindingEnv()) {
    if (type != nullptr && !typeContainsUnboundGeneric(type)) {
      currentGenericTypes[name] = type;
    }
  }
  std::vector<llvm::Value*> finalParams;
  finalParams.reserve(fields.size());
  for (size_t i = 0; i < paramsLLVM.size(); ++i) {
    Value paramVal("", paramTypes[i], paramsLLVM[i]);
    finalParams.push_back(
        cast(result, node->getSpan(), &paramVal, fields[i]->type)->getLlvmValue());
  }
  std::vector<std::unique_ptr<Value>> defaultTemps;
  for (size_t i = paramsLLVM.size(); i < fields.size(); ++i) {
    finalParams.push_back(emitDefaultArgument(result, node->getSpan(), fields[i],
                                              "super." + method->getName(), defaultTemps));
  }
  lesma::Type* returnTy = substituteCurrentGenerics(resolved->getType()->getReturnType());
  if (returnTy != nullptr) {
    getOrCreateLlvmType(returnTy);
  }
  // The base class may live in another module (subclassing an imported class).
  auto* calleeFn = llvm::cast<llvm::Function>(localizeFunctionValue(resolved->getLlvmValue()));
  llvm::Value* callResult = builder->CreateCall(calleeFn, finalParams);
  // The callee only borrows its arguments: release owned temporaries (`super.new(a + b)`).
  emitReleaseOwnedCallArgs(args, resolved, /*conversionsBorrow=*/true);
  for (auto& temp : defaultTemps) {
    releaseOwnedTemporary(temp.get());
  }
  result = makeCallResult(returnTy, callResult);
}

auto Codegen::visit(const SuperExpr* node) -> std::unique_ptr<lesma::Value> {
  throw CodegenError(node->getSpan(), "`super` must be used as super.method(...)");
}

auto Codegen::appendCallableArgument(lesma::Value* arg, std::vector<lesma::Type*>& paramTypes,
                                     std::vector<llvm::Value*>& paramsLLVM) -> void {
  lesma::Type* const originalLesmaType = arg->getType();
  lesma::Type* argType = originalLesmaType;
  llvm::Value* llvmArg = arg->getLlvmValue();
  if (originalLesmaType != nullptr && originalLesmaType->is(BaseType::TY_CLASS)) {
    // One pointer type per class (scanning the whole type cache for it made every call with a
    // class argument linear in the number of types).
    lesma::Type*& ptrType = pointerTypeForClass[originalLesmaType];
    if (ptrType == nullptr) {
      ptrType = types.pointerTo(originalLesmaType, builder->getPtrTy());
    }
    argType = ptrType;
    if (llvmArg != nullptr && !llvmArg->getType()->isPointerTy()) {
      llvm::Type* st = getOrCreateLlvmType(originalLesmaType);
      llvm::Value* slot = builder->CreateAlloca(st);
      builder->CreateStore(llvmArg, slot);
      llvmArg = slot;
    }
  }
  paramTypes.push_back(argType);
  // Static class methods use a null `self` at the call site; materialize as a typed null pointer so
  // LLVM does not get an untyped null operand (breaks the optimizer on invalid IR).
  if (llvmArg == nullptr && argType->is(BaseType::TY_PTR)) {
    llvm::Type* lt = getOrCreateLlvmType(argType);
    if (lt != nullptr && lt->isPointerTy()) {
      llvmArg = llvm::ConstantPointerNull::get(llvm::cast<llvm::PointerType>(lt));
    }
  }
  paramsLLVM.push_back(llvmArg);
}

auto Codegen::evaluateCallArgValues(std::unique_ptr<lesma::Value>& result, const FuncCall* call,
                                    std::vector<std::unique_ptr<lesma::Value>>& storage,
                                    std::vector<lesma::Value*>& argsOut) -> void {
  storage.clear();
  argsOut.clear();
  if (call == nullptr) {
    return;
  }
  std::vector<Expression*> const operands = call->getArguments();
  storage.reserve(operands.size());
  // A compiler intrinsic is lowered in place: there is no callee that could assign anything.
  bool const callsFunction = !classifyBuiltinIntrinsic(call->getName()).has_value();
  for (Expression* arg : operands) {
    result = arg->accept(*this);
    storage.push_back(std::move(result));
    argsOut.push_back(storage.back().get());
    if (callsFunction) {
      holdArgumentReadFromSharedStorage(storage.back().get());
    }
  }
  // `f(xs...)` for a variadic parameter passes the list as it is.
  if (call->spreadsLastArgument() && !argsOut.empty() && argsOut.back()->getType() != nullptr &&
      argsOut.back()->getType()->is(BaseType::TY_TUPLE)) {
    // `f(args...)`: the pack's tuple is passed one element per parameter (borrowed, as the
    // pack's own parameters were).
    lesma::Value* pack = argsOut.back();
    argsOut.pop_back();
    lesma::Type* tuple = pack->getType();
    llvm::Value* aggregate = pack->getLlvmValue();
    for (size_t i = 0; i < tuple->getFieldCount(); ++i) {
      lesma::Type* elementType = tuple->getField(i)->type;
      llvm::Value* element =
          builder->CreateExtractValue(aggregate, static_cast<unsigned>(i), "pack.element");
      storage.push_back(std::make_unique<Value>("", elementType, element));
      argsOut.push_back(storage.back().get());
    }
  }
}

auto Codegen::holdArgumentReadFromSharedStorage(lesma::Value* value) -> void {
  // A parameter borrows its argument: the caller's reference keeps the object alive. That holds
  // for a local or a parameter of the caller, which the callee cannot assign, but not for a
  // value read from a module variable, a field, a container or a variable closures share: the
  // callee may assign that place, releasing the only reference while its parameter still names
  // the object (`func f(p: str) { g = "x"; print(p) }` called as `f(g)`). Such an argument is
  // retained here and released when the call expression is done (releaseArgumentsHeldSince).
  // Swift does the same for arguments loaded from class fields and globals. The ARC pass drops
  // the pair again around a callee that cannot release (eliminateLocalArcPairs).
  if (value == nullptr || value->getArcOwnedValue() || value->getLlvmValue() == nullptr ||
      value->getType() == nullptr || !TypeUtils::containsArcManagedValue(value->getType()) ||
      builder->GetInsertBlock() == nullptr || builder->GetInsertBlock()->hasTerminator()) {
    return;
  }
  auto* load = llvm::dyn_cast<llvm::LoadInst>(value->getLlvmValue()->stripPointerCasts());
  if (load == nullptr) {
    return; // a parameter, a constant, a value computed here, or storage passed by address
  }
  llvm::Value* from = load->getPointerOperand()->stripPointerCasts();
  if (llvm::isa<llvm::AllocaInst>(from)) {
    return; // the caller's own local or parameter slot
  }
  // A part of a slot that holds its own reference (the payload of a union local, `l.check()`
  // for `let l: Node? = ...` narrowed): the callee cannot reach the slot. A temporary copy of a
  // field's union is no such slot: it shares the field's reference.
  if (auto* slot = llvm::dyn_cast<llvm::AllocaInst>(llvm::getUnderlyingObject(from));
      slot != nullptr && arcOwnedSlotSet.contains(slot)) {
    return;
  }
  bool const isPair =
      value->getType()->is(BaseType::TY_FUNCTION) && value->getStoresFuncValuePair();
  emitRetainLoadedValue(value->getType(), load, isPair);
  heldArguments.push_back({.type = value->getType(), .value = load, .isPair = isPair});
}

auto Codegen::convertArgumentForBorrowingParameter(std::unique_ptr<lesma::Value>& result,
                                                   llvm::SMRange span, lesma::Value* arg,
                                                   lesma::Type* paramType)
    -> std::unique_ptr<lesma::Value> {
  lesma::Type* argType = arg->getType();
  // Only a value that becomes one arm of the union: a union or tuple argument is converted
  // member by member, into storage of its own.
  bool const retagsArgument = paramType != nullptr && paramType->is(BaseType::TY_UNION) &&
                              argType != nullptr && !arg->getArcOwnedValue() &&
                              !argType->isOneOf({BaseType::TY_UNION, BaseType::TY_TUPLE});
  if (!retagsArgument) {
    return cast(result, span, arg, paramType);
  }
  bool const saved = borrowUnionWrapPayloads;
  borrowUnionWrapPayloads = true;
  auto converted = cast(result, span, arg, paramType);
  borrowUnionWrapPayloads = saved;
  return converted;
}

auto Codegen::releaseArgumentsHeldSince(size_t mark) -> void {
  // After the call, on the path that returns from it (a call that does not return needs none).
  bool const reachable =
      builder->GetInsertBlock() != nullptr && !builder->GetInsertBlock()->hasTerminator();
  while (heldArguments.size() > mark) {
    HeldArgument const held = heldArguments.back();
    heldArguments.pop_back();
    if (reachable) {
      emitReleaseLoadedValue(held.type, held.value, held.isPair);
    }
  }
}

auto Codegen::evaluateCallExplicitTypeArgs(std::unique_ptr<lesma::Value>& result,
                                           const FuncCall* call,
                                           std::vector<lesma::Type*>& typesOut) -> void {
  typesOut.clear();
  if (call == nullptr) {
    return;
  }
  for (TypeExpr* ta : call->getExplicitTypeArgs()) {
    result = ta->accept(*this);
    typesOut.push_back(result->getType());
  }
}

auto Codegen::callNamedFunction(
    std::unique_ptr<lesma::Value>& result, llvm::SMRange span, const std::string& functionName,
    const std::vector<lesma::Type*>& paramTypes, const std::vector<llvm::Value*>& paramsLLVM,
    const std::vector<lesma::Type*>& explicitTypeArgs, Value* typecheckCalleeFallback,
    Type* allocatedClassMonomorph,
    const std::vector<std::pair<std::string, lesma::Type*>>* genericBindingHint)
    -> std::unique_ptr<lesma::Value> {
  std::vector<lesma::Type*> localParamTypes = paramTypes;
  std::vector<llvm::Value*> localParamsLLVM = paramsLLVM;
  bool const hasBindingHint = genericBindingHint != nullptr && !genericBindingHint->empty();
  std::unordered_map<std::string, lesma::Type*> callSiteGenericFallback;
  if (genericBindingHint != nullptr) {
    for (const auto& [name, type] : *genericBindingHint) {
      if (type != nullptr) {
        callSiteGenericFallback[name] = type;
      }
    }
  }
  bool const pushedFallback = !callSiteGenericFallback.empty();
  if (pushedFallback) {
    pushGenericTypeFallback(&callSiteGenericFallback);
  }
  llvm::scope_exit const popFallback([&] {
    if (pushedFallback) {
      popGenericTypeFallback();
    }
  });

  auto hintedGenericBindings = [&]() -> std::unordered_map<std::string, lesma::Type*> {
    std::unordered_map<std::string, lesma::Type*> env;
    if (genericBindingHint != nullptr) {
      for (const auto& [name, ty] : *genericBindingHint) {
        env[name] = substituteTypeForSpecializationEnv(ty, currentGenericTypes);
      }
    }
    return env;
  };
  // No `self` at the call site: use the hint for free/generic calls instead of inferring only from
  // parameter types (mirrors `buildFunctionSpecializationEnv` when there is no class receiver).
  auto freeCallGenericEnvFromHint = [&]() -> std::unordered_map<std::string, lesma::Type*> {
    if (selfSymbol != nullptr || !hasBindingHint) {
      return {};
    }
    return hintedGenericBindings();
  };
  // The callee type as this call sees it: with the call site's bindings (e.g. `T = int` for
  // `Cell.of(7)`, even when the stored type does not trip `typeContainsUnboundGeneric`), else the
  // current specialization's.
  auto specializeCallableType = [&](lesma::Type* type) -> lesma::Type* {
    if (type != nullptr && hasBindingHint) {
      return substituteTypeForSpecializationEnv(type, hintedGenericBindings());
    }
    return substituteCurrentGenerics(type);
  };
  // Monomorphize generic class template when typechecker fixed class parameters (e.g. Cell.of(7)).
  if (selfSymbol != nullptr && functionName != "new" && hasBindingHint) {
    lesma::Type* recvTy = selfSymbol->getType();
    if (recvTy != nullptr && recvTy->is(BaseType::TY_CLASS) &&
        !recvTy->getGenericParams().empty()) {
      if (auto git = genericClasses.find(selfSymbol->getName()); git != genericClasses.end()) {
        std::unordered_map<std::string, lesma::Type*> envFromHint = hintedGenericBindings();
        if (llvm::all_of(git->second->getGenericParams(), [&](const std::string& name) {
              auto it = envFromHint.find(name);
              return it != envFromHint.end() && it->second != nullptr;
            })) {
          selfSymbol = specializeClass(result, git->second, {}, {}, &envFromHint);
        }
      }
    }
  }
  for (auto* type : llvm::concat<lesma::Type* const>(explicitTypeArgs, localParamTypes)) {
    if (type != nullptr) {
      getOrCreateLlvmType(type);
    }
  }
  std::string const resolvedCallableKey = makeResolvedCallableKey(typecheckCalleeFallback);
  // The generic template this call names: a method of `self`'s class, else (or, with
  // \p functionsForMethods, failing that) a free function.
  auto findTemplate = [&](bool functionsForMethods) -> const FuncDecl* {
    if (selfSymbol != nullptr) {
      if (auto* methodMap = genericMethodMapForSelf(genericMethods, selfSymbol)) {
        if (auto mit = methodMap->find(functionName); mit != methodMap->end()) {
          return mit->second;
        }
      }
      if (!functionsForMethods) {
        return nullptr;
      }
    }
    if (!resolvedCallableKey.empty()) {
      if (auto git = genericFunctions.find(resolvedCallableKey); git != genericFunctions.end()) {
        return git->second;
      }
    }
    auto git = genericFunctions.find(functionName);
    return git != genericFunctions.end() ? git->second : nullptr;
  };
  const FuncDecl* genericFuncTemplateForLookup = findTemplate(false);
  // A method body calls generic free functions too (`spawn(...)` inside a method): such a call
  // is resolved and specialized as outside any class.
  Value* const enclosingSelfSymbol = selfSymbol;
  llvm::scope_exit restoreEnclosingSelf(
      [this, enclosingSelfSymbol] { selfSymbol = enclosingSelfSymbol; });
  if (selfSymbol != nullptr && genericFuncTemplateForLookup == nullptr &&
      typecheckCalleeFallback != nullptr &&
      typecheckCalleeFallback->getDeclarationKind() != ValueDeclarationKind::METHOD &&
      typecheckCalleeFallback->getType() != nullptr &&
      typecheckCalleeFallback->getType()->is(BaseType::TY_FUNCTION) &&
      !typecheckCalleeFallback->getType()->getGenericParams().empty()) {
    selfSymbol = nullptr;
    genericFuncTemplateForLookup = findTemplate(false);
  }
  auto appendGenericBindingsForTemplate = [&](std::string& out) -> void {
    if (genericFuncTemplateForLookup == nullptr) {
      return;
    }
    const auto& genericNames = genericFuncTemplateForLookup->getGenericParams();
    if (genericNames.empty()) {
      return;
    }
    std::unordered_map<std::string, lesma::Type*> env = freeCallGenericEnvFromHint();
    if (env.empty()) {
      env = computeGenericFunctionBindingEnv(result, genericFuncTemplateForLookup, localParamTypes,
                                             genericNames, explicitTypeArgs);
    }
    appendGenericBindingSuffix(span, out, genericNames, env);
  };
  auto specializeTemplate = [&](const FuncDecl* templateDecl) -> Value* {
    std::vector<std::string> const genericNames = templateDecl->getGenericParams();
    std::unordered_map<std::string, lesma::Type*> env;
    if (selfSymbol != nullptr && selfSymbol->getType() != nullptr) {
      lesma::Type* selfTy = selfSymbol->getType();
      selfTy = pointeeOrSelf(selfTy);
      if (const auto* classEnv = specializedClassEnvFor(result, selfTy); classEnv != nullptr) {
        env = *classEnv;
      }
    } else if (genericBindingHint != nullptr) {
      env = hintedGenericBindings();
    }
    for (const auto& [name, ty] : computeGenericFunctionBindingEnv(
             result, templateDecl, localParamTypes, genericNames, explicitTypeArgs)) {
      env[name] = ty;
    }
    return specializeFunction(result, templateDecl, localParamTypes, genericNames, explicitTypeArgs,
                              env.empty() ? nullptr : &env);
  };
  Value* symbol = nullptr;
  auto* selfSymbolTmp = selfSymbol;
  // A module-qualified call (`m.Item(3)`) means that module's class, even if this module
  // declares one with the same name.
  SymbolTable* const qualifiedScope = std::exchange(moduleQualifiedCallScope, nullptr);
  Value* classSym =
      qualifiedScope != nullptr ? qualifiedScope->lookupStruct(functionName) : nullptr;
  if (classSym == nullptr) {
    classSym = scope->lookupStruct(functionName);
  }
  SymbolTable* const homeScope =
      specializationHomeScopes.empty() ? nullptr : specializationHomeScopes.back();
  if (classSym == nullptr && homeScope != nullptr) {
    // Generic code from another module names that module's classes, which the importing module
    // may not have imported.
    classSym = homeScope->lookupStruct(functionName);
  }
  llvm::Value* classPtr = nullptr;

  if (selfSymbol == nullptr && typecheckCalleeFallback != nullptr &&
      typecheckCalleeFallback->getType() != nullptr &&
      typecheckCalleeFallback->getType()->is(BaseType::TY_FUNCTION) &&
      !typecheckCalleeFallback->getType()->getGenericParams().empty() &&
      genericFuncTemplateForLookup != nullptr) {
    symbol = findExactNonGenericOverload(functionName, localParamTypes);
    if (symbol == nullptr) {
      symbol = specializeTemplate(genericFuncTemplateForLookup);
    }
  }

  if (classSym == nullptr || (classSym->getType()->is(BaseType::TY_CLASS) &&
                              classSym->getType()->getLlvmType() == nullptr)) {
    const Class* templateClass = nullptr;
    if (auto git = genericClasses.find(functionName); git != genericClasses.end()) {
      templateClass = git->second;
    } else if (classSym != nullptr && classSym->getGenericClassTemplate() != nullptr) {
      templateClass = static_cast<const Class*>(classSym->getGenericClassTemplate());
    }
    if (templateClass != nullptr) {
      auto envIt = allocatedClassMonomorph != nullptr
                       ? specializedClassTypeEnvs.find(allocatedClassMonomorph)
                       : specializedClassTypeEnvs.end();
      bool const monomorphIsConcrete = envIt != specializedClassTypeEnvs.end() &&
                                       llvm::all_of(envIt->second, [](const auto& entry) {
                                         // `Box<list<U>>` inside a generic function is not concrete
                                         // either: specialize it for this instantiation.
                                         return !SymbolTable::typeContainsGeneric(entry.second);
                                       });
      classSym = monomorphIsConcrete
                     ? emitClassMonomorph(result, allocatedClassMonomorph, templateClass)
                     : specializeClass(result, templateClass, localParamTypes, explicitTypeArgs);
    }
  }

  bool const constructsClass =
      symbol == nullptr && classSym != nullptr && classSym->getType()->is(BaseType::TY_CLASS);
  if (constructsClass) {
    classPtr = emitClassObjectAlloc(classSym->getType(), functionName + ".obj");
    localParamsLLVM.insert(localParamsLLVM.begin(), classPtr);
    localParamTypes.insert(localParamTypes.begin(),
                           types.pointerTo(classSym->getType(), builder->getPtrTy()));
    selfSymbol = classSym;
    symbol = scope->lookupFunction("new", localParamTypes, FunctionLookupKind::VALUE, nullptr,
                                   classSym->getType());
    if (symbol == nullptr && rootScope != nullptr) {
      // Method/template body scopes may not chain to the table where monomorph constructors live.
      symbol = rootScope->lookupFunction("new", localParamTypes, FunctionLookupKind::VALUE, nullptr,
                                         classSym->getType());
    }
    if (symbol == nullptr) {
      symbol = classSym->getConstructor();
    }
  } else if (symbol == nullptr && qualifiedScope != nullptr) {
    // `other.label()`: the function of that module, not a same-named one another import (or
    // this module) exposes here.
    if (Value* qualified = qualifiedScope->lookupFunction(functionName, localParamTypes);
        qualified != nullptr && qualified->getLlvmValue() != nullptr) {
      symbol = qualified;
    }
  }
  if (!constructsClass && symbol == nullptr) {
    auto directSignatureKey = makeCallableSignatureKey(functionName, localParamTypes);
    std::string directMangledLookup =
        getMangledName(span, functionName, localParamTypes, selfSymbol != nullptr);
    appendGenericBindingsForTemplate(directSignatureKey);
    appendGenericBindingsForTemplate(directMangledLookup);
    if (auto directIt = specializedFunctions.find(directSignatureKey);
        directIt != specializedFunctions.end()) {
      symbol = directIt->second;
    }
    // An exact match wins; one that only fits through an `any` parameter is the fallback.
    Value* anyFallback = nullptr;
    if (symbol == nullptr) {
      for (auto* candidate : scope->allSymbolsNamed(functionName)) {
        if (candidate == nullptr || !candidate->getType()->is(BaseType::TY_FUNCTION) ||
            candidate->getLlvmValue() == nullptr ||
            !SymbolTable::variadicCallAdmits(&functionName, candidate->getType(), 0,
                                             localParamTypes.size(), FunctionLookupKind::VALUE)) {
          continue;
        }
        SignatureMatch const match =
            matchSignature(candidate->getType()->getFields(), localParamTypes, true);
        if (match == SignatureMatch::EXACT) {
          symbol = candidate;
          break;
        }
        if (match == SignatureMatch::VIA_ANY && anyFallback == nullptr) {
          anyFallback = candidate;
        }
      }
    }
    if (symbol == nullptr) {
      symbol = anyFallback;
    }
    if (symbol == nullptr) {
      if (auto directIt = specializedFunctions.find(directMangledLookup);
          directIt != specializedFunctions.end()) {
        symbol = directIt->second;
      } else {
        symbol = scope->lookupFunction(functionName, localParamTypes);
      }
    }
  }

  bool const fallbackIsPlainFunction =
      typecheckCalleeFallback != nullptr && typecheckCalleeFallback->getType() != nullptr &&
      typecheckCalleeFallback->getType()->is(BaseType::TY_FUNCTION) &&
      typecheckCalleeFallback->getName() == functionName &&
      typecheckCalleeFallback->getType()->getGenericParams().empty();
  // `split(a, b)` calling a free function must not become `a.split(b)`: an instance method's
  // `self` parameter also matches a first argument of its class, so a by-name lookup can find the
  // method; so can a static method with the same parameters (`make(1)` beside `R.make(v: int)`).
  // The typechecker resolved the call to the free function.
  if (symbol != nullptr && fallbackIsPlainFunction && symbol != typecheckCalleeFallback &&
      symbol->getDeclarationKind() == ValueDeclarationKind::METHOD &&
      typecheckCalleeFallback->getDeclarationKind() != ValueDeclarationKind::METHOD) {
    symbol = typecheckCalleeFallback;
    // Unless the typechecker's symbol is the lowered function itself.
    for (Value* candidate : typecheckCalleeFallback->getLlvmValue() == nullptr
                                ? scope->functionsNamedInChain(functionName)
                                : std::vector<Value*>{}) {
      if (candidate->getDeclarationKind() != ValueDeclarationKind::METHOD &&
          candidate->getLlvmValue() != nullptr &&
          candidate->getType()->getFields().size() == localParamTypes.size()) {
        symbol = candidate;
        break;
      }
    }
  }
  if (symbol == nullptr && fallbackIsPlainFunction) {
    symbol = typecheckCalleeFallback;
  }
  if (symbol == nullptr && genericFuncTemplateForLookup != nullptr) {
    symbol = specializeTemplate(genericFuncTemplateForLookup);
  }
  if (symbol == nullptr && classSym == nullptr && homeScope != nullptr) {
    symbol = homeScope->lookupFunction(functionName, localParamTypes);
  }
  if (symbol == nullptr) {
    throw CodegenError(span, "{} {} not in current scope.",
                       classSym != nullptr ? "Constructor for" : "Function", functionName);
  }
  if (symbol->getLlvmValue() == nullptr) {
    std::vector<lesma::Type*> moduleLookupParamTypes = localParamTypes;
    lesma::Type* lookupCallableType = specializeCallableType(symbol->getType());
    if (lookupCallableType != nullptr && lookupCallableType->is(BaseType::TY_FUNCTION) &&
        !typeContainsUnboundGeneric(lookupCallableType)) {
      moduleLookupParamTypes.clear();
      for (Field* field : lookupCallableType->getFields()) {
        moduleLookupParamTypes.push_back(field != nullptr ? field->type : nullptr);
      }
    }
    for (lesma::Type* lookupTy : moduleLookupParamTypes) {
      if (lookupTy != nullptr) {
        getOrCreateLlvmType(lookupTy);
      }
    }
    std::string moduleLookupName =
        getMangledName(span, functionName, moduleLookupParamTypes, selfSymbol != nullptr);
    appendGenericBindingsForTemplate(moduleLookupName);
    if (auto* directFunction = theModule->getFunction(moduleLookupName);
        directFunction != nullptr) {
      symbol->setLlvmValue(directFunction);
    } else if (!moduleLookupParamTypes.empty()) {
      if (Value* rebound = scope->lookupFunction(functionName, moduleLookupParamTypes,
                                                 FunctionLookupKind::OVERLOAD_IDENTITY);
          rebound != nullptr) {
        symbol = rebound;
      }
    }
  }

  const bool genericLambdaNeedsSpecialize =
      symbol->getOriginLambdaExpr() != nullptr && !symbol->getType()->getGenericParams().empty();
  // What a generic lambda that captures is called with: the environment its variable holds.
  llvm::Value* genericLambdaEnv = nullptr;
  if (symbol->getLlvmValue() == nullptr || genericLambdaNeedsSpecialize) {
    if (const FuncDecl* templateDecl = findTemplate(true)) {
      symbol = specializeTemplate(templateDecl);
    } else if (const LambdaExpr* lamNode = symbol->getOriginLambdaExpr()) {
      Value* lamSym = lamNode->getResolvedSymbol();
      if (lamSym != nullptr && lamSym->getType() != nullptr &&
          !lamSym->getType()->getGenericParams().empty()) {
        Value* lambdaVariable = symbol;
        std::unordered_map<std::string, lesma::Type*> bindingEnv = freeCallGenericEnvFromHint();
        symbol = specializeLambda(result, lamNode, localParamTypes,
                                  lamSym->getType()->getGenericParams(), explicitTypeArgs,
                                  bindingEnv.empty() ? nullptr : &bindingEnv);
        if (symbol->getClosureCalleeUsesEnvParameter()) {
          if (lambdaVariable->getLlvmValue() == nullptr ||
              !lambdaVariable->getStoresFuncValuePair()) {
            throw CodegenError(span, "Lambda {} has no environment here", functionName);
          }
          genericLambdaEnv =
              builder->CreateLoad(builder->getPtrTy(),
                                  builder->CreateStructGEP(getFuncValuePairLlvmType(),
                                                           lambdaVariable->getLlvmValue(), 1U),
                                  functionName + ".env");
        }
      }
    }
  }

  if (symbol != nullptr && symbol->getType() != nullptr &&
      symbol->getType()->is(BaseType::TY_FUNCTION)) {
    auto ff = symbol->getType()->getFields();
    for (size_t i = 0; i < localParamsLLVM.size() && i < ff.size(); ++i) {
      lesma::Type* formal = ff[i]->type;
      if (formal != nullptr && formal->is(BaseType::TY_TRAIT_EXISTENTIAL) &&
          isLesmaPtrToClass(localParamTypes[i])) {
        getOrCreateLlvmType(formal);
        localParamsLLVM[i] =
            emitBoxClassToExistential(formal, localParamTypes[i], localParamsLLVM[i]);
        localParamTypes[i] = formal;
      }
    }
  }

  Type* callableLesmaType = specializeCallableType(symbol->getType());
  if (callableLesmaType == nullptr ||
      !callableLesmaType->isOneOf({BaseType::TY_CLASS, BaseType::TY_FUNCTION})) {
    throw CodegenError(span, "Symbol {} is not a function or constructor.", functionName);
  }

  // Defaults evaluated for this call (a `str`): owned temporaries, released after the call.
  std::vector<std::unique_ptr<Value>> defaultTemps;
  std::vector<Field*> const calleeFields = callableLesmaType->getFields();
  for (size_t i = localParamsLLVM.size(); i < calleeFields.size(); ++i) {
    localParamsLLVM.push_back(
        emitDefaultArgument(result, span, calleeFields[i], functionName, defaultTemps));
    localParamTypes.push_back(calleeFields[i]->type);
  }

  std::vector<llvm::Value*> callParamsLLVM = localParamsLLVM;
  // Conversions start from a borrowed view of the argument, so one that had to retain (wrapping
  // a class value into a union parameter, say) yields an owned temporary: released after the
  // call, which only borrows its parameters.
  std::vector<std::unique_ptr<Value>> convertedTemps;
  bool const variadicCall = callableLesmaType->is(BaseType::TY_FUNCTION) &&
                            callableLesmaType->isVarArgs() &&
                            calleeFields.size() < localParamsLLVM.size();
  if (callableLesmaType->is(BaseType::TY_FUNCTION) &&
      (calleeFields.size() == localParamsLLVM.size() || variadicCall)) {
    for (size_t i = 0; i < calleeFields.size(); ++i) {
      Value holder("", localParamTypes[i], localParamsLLVM[i]);
      auto casted =
          convertArgumentForBorrowingParameter(result, span, &holder, calleeFields[i]->type);
      callParamsLLVM[i] = casted->getLlvmValue();
      if (casted->getLlvmValue() != localParamsLLVM[i] && casted->getArcOwnedValue()) {
        convertedTemps.push_back(std::move(casted));
      }
    }
  }
  for (size_t i = calleeFields.size(); variadicCall && i < callParamsLLVM.size(); ++i) {
    callParamsLLVM[i] = emitCVariadicArgument(span, localParamTypes[i], localParamsLLVM[i]);
  }

  llvm::Value* callableValue = nullptr;
  llvm::Value* loadedClosureEnv = genericLambdaEnv;
  llvm::Value* loadedClosureUsesEnv = nullptr;
  if (callableLesmaType->is(BaseType::TY_CLASS)) {
    if (symbol->getConstructor() == nullptr ||
        symbol->getConstructor()->getLlvmValue() == nullptr) {
      throw CodegenError(span, "Constructor for {} is declared but not defined", functionName);
    }
    callableValue = localizeFunctionValue(symbol->getConstructor()->getLlvmValue());
  } else if (symbol->getStoresFuncValuePair()) {
    if (symbol->getLlvmValue() == nullptr) {
      throw CodegenError(span, "Function value {} is not initialized", functionName);
    }
    llvm::StructType* pairTy = getFuncValuePairLlvmType();
    llvm::Value* pairVal = symbol->getLlvmValue();
    if (pairVal->getType()->isPointerTy()) {
      llvm::Value* fnSlot = builder->CreateStructGEP(pairTy, pairVal, 0U);
      llvm::Value* envSlot = builder->CreateStructGEP(pairTy, pairVal, 1U);
      llvm::Value* usesEnvSlot = builder->CreateStructGEP(pairTy, pairVal, 2U);
      callableValue = builder->CreateLoad(builder->getPtrTy(), fnSlot, functionName + ".code");
      loadedClosureEnv = builder->CreateLoad(builder->getPtrTy(), envSlot, functionName + ".env");
      loadedClosureUsesEnv =
          builder->CreateLoad(builder->getInt1Ty(), usesEnvSlot, functionName + ".uses_env");
    } else {
      callableValue = builder->CreateExtractValue(pairVal, {0U}, functionName + ".code");
      loadedClosureEnv = builder->CreateExtractValue(pairVal, {1U}, functionName + ".env");
      loadedClosureUsesEnv = builder->CreateExtractValue(pairVal, {2U}, functionName + ".uses_env");
    }
  } else {
    if (symbol->getLlvmValue() == nullptr && !symbol->getMangledName().empty() &&
        callableLesmaType->getLlvmType() != nullptr) {
      std::string const declaredPath =
          normalizeResolvedFilesystemPath(symbol->getDeclarationFilePath());
      if (!declaredPath.empty() && declaredPath != normalizeResolvedFilesystemPath(filename)) {
        // Declared in another module: call it through a declaration here.
        llvm::Function* importedFn = theModule->getFunction(symbol->getMangledName());
        if (importedFn == nullptr) {
          importedFn = llvm::Function::Create(
              llvm::cast<llvm::FunctionType>(callableLesmaType->getLlvmType()),
              llvm::Function::ExternalLinkage, symbol->getMangledName(), *theModule);
        }
        symbol->setLlvmValue(importedFn);
      }
    }
    if (symbol->getLlvmValue() == nullptr) {
      throw CodegenError(span, "Function {} is declared but not defined", functionName);
    }
    callableValue = localizeFunctionValue(symbol->getLlvmValue());
  }

  auto emitIndirectCall = [&](llvm::Value* calleePtr, llvm::Value* envArg) -> llvm::CallInst* {
    std::vector<llvm::Type*> callParamTypes;
    std::vector<llvm::Value*> callArgs;
    if (envArg != nullptr) {
      callParamTypes.push_back(builder->getPtrTy());
      callArgs.push_back(envArg);
    }
    callParamTypes.reserve(callParamTypes.size() + calleeFields.size());
    for (Field* pf : calleeFields) {
      if (pf->type == nullptr) {
        continue;
      }
      getOrCreateLlvmType(pf->type);
      // A function argument is passed as a pointer to its closure pair, as functions and
      // lambdas declare such parameters (spilled below).
      callParamTypes.push_back(
          pf->type->isOneOf({BaseType::TY_CLASS, BaseType::TY_FUNCTION, BaseType::TY_PTR})
              ? builder->getPtrTy()
              : getValueLlvmType(pf->type));
    }
    callArgs.insert(callArgs.end(), callParamsLLVM.begin(), callParamsLLVM.end());
    Type* retType = callableLesmaType->getReturnType();
    if (retType == nullptr) {
      retType = types.primitive(BaseType::TY_VOID, builder->getVoidTy());
      symbol->getType()->setReturnType(retType);
    }
    getOrCreateLlvmType(retType);
    llvm::FunctionType* callTy =
        llvm::FunctionType::get(llvmReturnTypeFor(retType), callParamTypes, false);
    spillFuncValuePairArgs(callTy, callArgs);
    return builder->CreateCall(callTy, calleePtr, callArgs);
  };

  llvm::Value* callInst = nullptr;
  if (symbol->getStoresFuncValuePair()) {
    if (auto* constFlag = llvm::dyn_cast_or_null<llvm::ConstantInt>(loadedClosureUsesEnv);
        loadedClosureUsesEnv == nullptr || constFlag != nullptr) {
      bool const usesEnv = constFlag != nullptr && constFlag->isOne();
      callInst = emitIndirectCall(callableValue, usesEnv ? loadedClosureEnv : nullptr);
    } else {
      llvm::Function* parentFn = builder->GetInsertBlock()->getParent();
      llvm::BasicBlock* envBlock = createBlock(functionName + ".call.env", parentFn);
      llvm::BasicBlock* noEnvBlock = createBlock(functionName + ".call.noenv", parentFn);
      llvm::BasicBlock* mergeBlock = createBlock(functionName + ".call.merge", parentFn);
      builder->CreateCondBr(loadedClosureUsesEnv, envBlock, noEnvBlock);
      builder->SetInsertPoint(envBlock);
      llvm::Value* withEnvCall = emitIndirectCall(callableValue, loadedClosureEnv);
      builder->CreateBr(mergeBlock);
      llvm::BasicBlock* withEnvDone = builder->GetInsertBlock();
      builder->SetInsertPoint(noEnvBlock);
      llvm::Value* withoutEnvCall = emitIndirectCall(callableValue, nullptr);
      builder->CreateBr(mergeBlock);
      llvm::BasicBlock* withoutEnvDone = builder->GetInsertBlock();
      builder->SetInsertPoint(mergeBlock);
      Type* retType = callableLesmaType->getReturnType();
      if (retType == nullptr || !retType->is(BaseType::TY_VOID)) {
        llvm::PHINode* phi =
            builder->CreatePHI(withEnvCall->getType(), 2U, functionName + ".call.result");
        phi->addIncoming(withEnvCall, withEnvDone);
        phi->addIncoming(withoutEnvCall, withoutEnvDone);
        callInst = phi;
      }
    }
  } else if (auto* func = llvm::dyn_cast<Function>(callableValue)) {
    llvm::Value* const envArgForCall =
        symbol->getClosureCalleeUsesEnvParameter() ? loadedClosureEnv : nullptr;
    if (envArgForCall != nullptr) {
      callParamsLLVM.insert(callParamsLLVM.begin(), envArgForCall);
    }
    spillFuncValuePairArgs(func->getFunctionType(), callParamsLLVM);
    passFunctionPointersToC(symbol, callParamsLLVM);
    callInst = builder->CreateCall(func, callParamsLLVM);
  } else {
    llvm::Value* calleePtr = callableValue;
    if (symbol->getCategory() == ValueCategory::ADDRESSABLE_STORAGE) {
      calleePtr = builder->CreateLoad(builder->getPtrTy(), callableValue, functionName + ".fn");
    }
    callInst = emitIndirectCall(calleePtr, nullptr);
  }

  for (auto& temp : convertedTemps) {
    releaseOwnedTemporary(temp.get());
  }
  for (auto& temp : defaultTemps) {
    releaseOwnedTemporary(temp.get());
  }
  // The callee actually called (a class call resolves to its constructor here), for releasing
  // the call's owned arguments afterwards.
  lastCalledFunctionSymbol =
      callableLesmaType->is(BaseType::TY_CLASS) ? symbol->getConstructor() : symbol;
  selfSymbol = selfSymbolTmp;
  if (classSym != nullptr && classSym->getType()->is(BaseType::TY_CLASS)) {
    auto out = std::make_unique<Value>("", classSym->getType(), classPtr);
    out->setArcOwnedValue(true);
    return out;
  }
  return makeCallResult(callableLesmaType->getReturnType(), callInst);
}

auto Codegen::isBuiltinListBuiltinMethodName(const std::string& methodName) const -> bool {
  return OperatorUtils::isBuiltinListMethodName(methodName);
}

auto Codegen::classHasSingleBufferStorageField(lesma::Type* classTy) const -> bool {
  if (classTy == nullptr || !classTy->is(BaseType::TY_CLASS)) {
    return false;
  }
  auto fields = classTy->getFields();
  return fields.size() == 1U && fields.front()->type != nullptr &&
         fields.front()->type->is(BaseType::TY_ARRAY);
}

auto Codegen::emitStoredElementValue(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                                     lesma::Value* value, lesma::Type* elementType)
    -> llvm::Value* {
  bool owned = false;
  llvm::Value* stored = getListStoredElementValue(result, span, value, elementType, owned);
  if (!owned && TypeUtils::containsArcManagedValue(elementType)) {
    emitRetainLoadedValue(elementType, stored, value->getStoresFuncValuePair());
  }
  return stored;
}

auto Codegen::callListMethodByName(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                                   lesma::Value* receiver, const std::string& methodName,
                                   const std::vector<lesma::Value*>& args)
    -> std::unique_ptr<lesma::Value> {
  lesma::Type* receiverType = receiver->getType();
  lesma::Type* listClassType = nullptr;
  lesma::Type* bufferType = nullptr;
  llvm::Value* bufferHandle = receiver->getLlvmValue();

  if (receiverType->is(BaseType::TY_ARRAY)) {
    bufferType = receiverType;
  } else {
    receiverType = pointeeOrSelf(receiverType);
    if (receiverType->is(BaseType::TY_CLASS)) {
      if (!classHasSingleBufferStorageField(receiverType)) {
        throw CodegenError(span, "Function {} not in current scope.", methodName);
      }
      listClassType = receiverType;
      bufferType = receiverType->getFields().front()->type;
      bufferHandle = emitLoadListStorage(listClassType, receiver->getLlvmValue());
    }
  }
  if (bufferType == nullptr || bufferHandle == nullptr) {
    throw CodegenError(span, "Function {} not in current scope.", methodName);
  }
  lesma::Type* const elementType = bufferType->getElementType();
  bool const arcElements = TypeUtils::containsArcManagedValue(elementType);

  if (methodName == "len") {
    auto* type = types.integer(64, true, builder->getInt64Ty());
    return std::make_unique<Value>("", type, emitListLength(bufferType, bufferHandle));
  }
  if (methodName == "clear") {
    emitListClear(bufferType, bufferHandle);
    return makeVoidValue();
  }
  if (methodName == "push") {
    if (args.size() != 1U) {
      throw CodegenError(span, "push expects one argument");
    }
    auto* length = emitListLength(bufferType, bufferHandle);
    auto* nextLength = builder->CreateAdd(length, builder->getInt64(1));
    emitListEnsureCapacity(bufferType, bufferHandle, nextLength);
    auto* elementPtr =
        builder->CreateGEP(getListStoredElementType(bufferType),
                           emitListDataPtr(bufferType, bufferHandle), length, "list.push.ptr");
    auto* elementStore = builder->CreateStore(
        emitStoredElementValue(result, span, args[0], elementType), elementPtr);
    elementStore->setMetadata(llvm::LLVMContext::MD_tbaa, getTbaaListElemTag());
    emitStoreListLength(bufferType, bufferHandle, nextLength);
    return makeVoidValue();
  }
  if (methodName == "pop") {
    auto* length = emitListLength(bufferType, bufferHandle);
    auto* nullType = types.primitive(BaseType::TY_NULL, builder->getPtrTy());
    auto [canonical, displayName] = TypeUtils::canonicalizeUnionMembers({elementType, nullType});
    if (canonical.size() == 1U) {
      return std::make_unique<Value>("", canonical.front(),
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
    Value nullValue("", nullType, llvm::ConstantPointerNull::getNullValue(builder->getPtrTy()));
    auto nullIndex = unionVariantIndexOf(popType, nullType);
    if (nullIndex == std::nullopt) {
      throw CodegenError(span, "pop() could not resolve null union arm");
    }
    auto nullWrapped = emitUnionWrapValue(span, &nullValue, popType, *nullIndex);
    builder->CreateBr(mergeBlock);

    builder->SetInsertPoint(valueBlock);
    auto* newLength = builder->CreateSub(length, builder->getInt64(1), "list.pop.len");
    auto* elementPtr =
        builder->CreateGEP(getListStoredElementType(bufferType),
                           emitListDataPtr(bufferType, bufferHandle), newLength, "list.pop.ptr");
    auto* poppedValue = builder->CreateLoad(getListStoredElementType(bufferType), elementPtr);
    poppedValue->setMetadata(llvm::LLVMContext::MD_tbaa, getTbaaListElemTag());
    emitStoreListLength(bufferType, bufferHandle, newLength);
    Value popped("", elementType, poppedValue);
    if (TypeUtils::isFunctionType(elementType)) {
      popped.setStoresFuncValuePair(true);
      popped.setCategory(ValueCategory::DIRECT_VALUE);
    }
    // Moved out of the list (see the __buffer_pop intrinsic): wrapping must not retain it again.
    popped.setArcOwnedValue(arcElements);
    auto poppedWrapped = cast(result, span, &popped, popType);
    if (arcElements && poppedWrapped != nullptr) {
      poppedWrapped->setArcOwnedValue(true);
    }
    llvm::BasicBlock* valueIncoming = builder->GetInsertBlock();
    builder->CreateBr(mergeBlock);

    builder->SetInsertPoint(mergeBlock);
    auto* phi = builder->CreatePHI(popType->getLlvmType(), 2, "list.pop.result");
    phi->addIncoming(nullWrapped->getLlvmValue(), emptyBlock);
    phi->addIncoming(poppedWrapped->getLlvmValue(), valueIncoming);
    auto out = std::make_unique<Value>("", popType, phi);
    out->setArcOwnedValue(arcElements);
    return out;
  }
  if (methodName == "copy") {
    auto* copiedBuffer = emitListDeepCopy(result, bufferType, bufferHandle);
    llvm::Value* handle = copiedBuffer;
    if (listClassType != nullptr) {
      handle = emitClassObjectAlloc(listClassType, "list.copy.obj");
      unsigned const copyBufIdx = TypeUtils::classDataFieldStructIndex(listClassType, 0U);
      builder->CreateStore(copiedBuffer,
                           builder->CreateStructGEP(getOrCreateLlvmType(listClassType), handle,
                                                    copyBufIdx, "list.copy.storage.ptr"));
    }
    auto out =
        std::make_unique<Value>("", listClassType != nullptr ? listClassType : bufferType, handle);
    out->setArcOwnedValue(true);
    return out;
  }
  bool const isGet = methodName == OperatorUtils::SUBSCRIPT_GET_NAME;
  if (isGet || methodName == OperatorUtils::SUBSCRIPT_SET_NAME) {
    if (args.size() != (isGet ? 1U : 2U)) {
      throw CodegenError(span, isGet ? "operator [] expects one argument"
                                     : "operator []= expects two arguments");
    }
    auto* elementPtr =
        emitListElementPointer(span, bufferType, bufferHandle, args[0]->getLlvmValue());
    if (isGet) {
      auto* element = builder->CreateLoad(getListStoredElementType(bufferType), elementPtr);
      element->setMetadata(llvm::LLVMContext::MD_tbaa, getTbaaListElemTag());
      return std::make_unique<Value>("", elementType, element);
    }
    llvm::Value* storedElement = emitStoredElementValue(result, span, args[1], elementType);
    if (arcElements) {
      auto* oldElement = builder->CreateLoad(getListStoredElementType(bufferType), elementPtr);
      oldElement->setMetadata(llvm::LLVMContext::MD_tbaa, getTbaaListElemTag());
      emitReleaseLoadedValue(elementType, oldElement, false);
    }
    auto* elementStore = builder->CreateStore(storedElement, elementPtr);
    elementStore->setMetadata(llvm::LLVMContext::MD_tbaa, getTbaaListElemTag());
    return makeVoidValue();
  }

  throw CodegenError(span, "Function {} not in current scope.", methodName);
}

auto Codegen::emitUnionClassMethodDispatch(std::unique_ptr<lesma::Value>& result,
                                           llvm::SMRange span, lesma::Value* unionValue,
                                           const std::string& methodName,
                                           const std::vector<lesma::Value*>& args,
                                           const std::vector<lesma::Type*>& explicitTypeArgs)
    -> std::unique_ptr<lesma::Value> {
  // Each member's call is its own path and releases the owned arguments on it (clearing their
  // flags): give every path the arguments as they came, else only the first member's released
  // them. They stay owned afterwards only if no path took care of them.
  std::vector<bool> ownedOnEntry;
  std::vector<bool> ownedOnEveryPath(args.size(), true);
  ownedOnEntry.reserve(args.size());
  for (lesma::Value* arg : args) {
    ownedOnEntry.push_back(arg != nullptr && arg->getArcOwnedValue());
  }
  auto out = emitUnionClassMemberDispatch(span, unionValue, "union.m", [&](lesma::Value* receiver) {
    for (size_t i = 0; i < args.size(); ++i) {
      if (args[i] != nullptr) {
        args[i]->setArcOwnedValue(ownedOnEntry[i]);
      }
    }
    auto memberResult =
        callMethodByName(result, span, receiver, methodName, args, explicitTypeArgs);
    for (size_t i = 0; i < args.size(); ++i) {
      ownedOnEveryPath[i] = ownedOnEveryPath[i] && args[i] != nullptr && args[i]->getArcOwnedValue();
    }
    return memberResult;
  });
  for (size_t i = 0; i < args.size(); ++i) {
    if (args[i] != nullptr) {
      args[i]->setArcOwnedValue(ownedOnEntry[i] && ownedOnEveryPath[i]);
    }
  }
  // Each member's call borrowed the object, so a temporary union (`pick().name()`) is released
  // here, as a class receiver is, or at the end of the statement if the result may point into it.
  releaseOrDeferOwnedTemporary(unionValue, TypeUtils::mayBorrowRawStorage(out->getType()));
  return out;
}

auto Codegen::emitUnionClassFieldAccess(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                                        lesma::Value* unionValue, const std::string& fieldName,
                                        llvm::SMRange fieldSpan) -> std::unique_ptr<lesma::Value> {
  // In an assignment each member gives the field's address, so the merged value is the address
  // of the field of whichever class the union holds.
  return emitUnionClassMemberDispatch(span, unionValue, "union.f", [&](lesma::Value* receiver) {
    auto* cls = lookupClassStructSymbol(result, receiver->getType());
    if (cls == nullptr) {
      throw CodegenError(span, "Cannot find related class {}",
                         receiver->getType()->getDisplayName());
    }
    return emitClassInstanceDataField(cls, receiver->getLlvmValue(), fieldName, fieldSpan, false);
  });
}

auto Codegen::emitUnionClassMemberDispatch(
    llvm::SMRange span, lesma::Value* unionValue, const char* blockPrefix,
    const std::function<std::unique_ptr<lesma::Value>(lesma::Value*)>& emitForMember)
    -> std::unique_ptr<lesma::Value> {
  lesma::Type* unionTy = unionValue->getType();
  if (unionTy == nullptr || !unionTy->is(BaseType::TY_UNION)) {
    throw CodegenError(span, "Internal error: union member dispatch without union type");
  }
  const std::vector<Type*>& members = unionTy->getUnionMembers();
  if (members.empty()) {
    throw CodegenError(span, "Internal error: empty union in member dispatch");
  }
  std::string const prefix{blockPrefix};
  llvm::Function* parent = builder->GetInsertBlock()->getParent();
  llvm::Value* unionPtr = spillToSlot(unionValue->getLlvmValue(), getOrCreateLlvmType(unionTy),
                                      "union.class.dispatch.slot");
  llvm::Value* tagVal = emitTagLoad(unionTy, unionPtr, "union.dispatch.tag");
  llvm::BasicBlock* mergeBB = createBlock(prefix + ".merge", parent);
  llvm::BasicBlock* defBB = createBlock(prefix + ".bad", parent);
  llvm::SwitchInst* sw =
      builder->CreateSwitch(tagVal, defBB, static_cast<unsigned>(members.size()));
  builder->SetInsertPoint(defBB);
  builder->CreateUnreachable();

  // Every member's result has the one type the typechecker checked; the first one's describes
  // the merged value.
  std::unique_ptr<lesma::Value> first;
  llvm::SmallVector<std::pair<llvm::Value*, llvm::BasicBlock*>> incoming;
  for (unsigned i = 0; i < members.size(); ++i) {
    llvm::BasicBlock* caseBB = createBlock(prefix + ".case", parent);
    sw->addCase(llvm::cast<llvm::ConstantInt>(llvm::ConstantInt::get(tagVal->getType(), i)),
                caseBB);
    builder->SetInsertPoint(caseBB);
    lesma::Value recv("", members[i], emitUnionPayloadLoadFromSlot(unionPtr, unionTy, members[i]));
    std::unique_ptr<lesma::Value> out = emitForMember(&recv);
    incoming.emplace_back(out != nullptr ? out->getLlvmValue() : nullptr,
                          builder->GetInsertBlock());
    builder->CreateBr(mergeBB);
    if (first == nullptr) {
      first = std::move(out);
    }
  }

  builder->SetInsertPoint(mergeBB);
  lesma::Type* commonTy = first != nullptr ? first->getType() : nullptr;
  llvm::Value* firstValue = incoming.front().first;
  if (commonTy == nullptr || commonTy->is(BaseType::TY_VOID) || firstValue == nullptr ||
      firstValue->getType()->isVoidTy()) {
    return makeVoidValue();
  }
  llvm::PHINode* phi = builder->CreatePHI(firstValue->getType(),
                                          static_cast<unsigned>(incoming.size()), prefix + ".phi");
  for (auto [value, block] : incoming) {
    phi->addIncoming(value, block);
  }
  first->setLlvmValue(phi);
  return first;
}

auto Codegen::findEnumTemplateAst(lesma::Type* templateType) const -> const Enum* {
  if (auto it = codegenEnumAstByType.find(templateType); it != codegenEnumAstByType.end()) {
    return it->second;
  }
  auto it = codegenEnumAstByDisplayName.find(templateType->getDisplayName());
  return it != codegenEnumAstByDisplayName.end() ? it->second : nullptr;
}

auto Codegen::callMethodByName(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                               lesma::Value* receiver, const std::string& methodName,
                               const std::vector<lesma::Value*>& args,
                               const std::vector<lesma::Type*>& explicitTypeArgs,
                               lesma::Value* resolvedCallee, const FuncCall* callSiteForGenericEnv)
    -> std::unique_ptr<lesma::Value> {
  if (receiver->getType()->is(BaseType::TY_ARRAY)) {
    return callListMethodByName(result, span, receiver, methodName, args);
  }
  if (methodName == "str" && args.empty() && hasStructuralText(receiver->getType())) {
    // `value.str()` for a `T: Display` bound to a tuple or an enum: the text the compiler writes.
    auto text = emitStructuralText(span, receiver, pointeeOrSelf(receiver->getType()));
    releaseOwnedTemporary(receiver);
    return text;
  }

  lesma::Type* receiverType = receiver->getType();
  receiverType = pointeeOrSelf(receiverType);
  if (receiverType->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
    auto out = callExistentialMethod(span, receiver, methodName, args, explicitTypeArgs);
    // `make().area()`: the trait value a call returned is released once its method returns.
    releaseOwnedTemporary(receiver);
    return out;
  }
  if (receiverType->is(BaseType::TY_CLASS) && classHasSingleBufferStorageField(receiverType) &&
      isBuiltinListBuiltinMethodName(methodName)) {
    auto listResult = callListMethodByName(result, span, receiver, methodName, args);
    // A temporary list (`d["k"].len()`) is released once the builtin is done with it, unless the
    // result is a borrowed reference into it.
    if (listResult == nullptr || listResult->getType() == nullptr ||
        !TypeUtils::containsArcManagedValue(listResult->getType()) ||
        listResult->getArcOwnedValue()) {
      releaseOwnedTemporary(receiver);
    }
    return listResult;
  }
  if (!receiverType->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM})) {
    throw CodegenError(span, "Method {} requires class or enum receiver", methodName);
  }
  bool const isEnum = receiverType->is(BaseType::TY_ENUM);
  bool const isClass = !isEnum;
  bool const hasCallSiteBindings =
      callSiteForGenericEnv != nullptr && !callSiteForGenericEnv->getGenericBindingEnv().empty();
  bool emittedEnumMonomorph = false;
  if (isEnum && !receiverType->getGenericParams().empty()) {
    if (!specializedClassTypeEnvs.contains(receiverType) && hasCallSiteBindings) {
      std::unordered_map<std::string, Type*> env;
      for (const auto& [name, type] : callSiteForGenericEnv->getGenericBindingEnv()) {
        env[name] = type;
      }
      std::string key =
          TypeUtils::makeSpecializedClassKey(receiverType, receiverType->getGenericParams(), env);
      if (auto it = specializedClassTypesByKey.find(key); it != specializedClassTypesByKey.end()) {
        receiverType = it->second;
      }
    }
    Type* templateType = templateOfSpecialization(receiverType);
    const Enum* templateAst = findEnumTemplateAst(templateType);
    if (templateAst == nullptr) {
      std::string nominalName = templateType->getDisplayName();
      if (nominalName.empty()) {
        nominalName = receiverType->getDisplayName();
      }
      auto it = genericEnums.find(nominalName.substr(0, nominalName.find('<')));
      if (!nominalName.empty() && it != genericEnums.end()) {
        templateAst = it->second;
      }
    }
    if (templateAst != nullptr) {
      emitEnumMonomorph(receiverType, templateAst);
      emittedEnumMonomorph = true;
    }
  }
  auto* cls = isClass ? lookupClassStructSymbol(result, receiverType) : nullptr;
  if (isClass && cls == nullptr) {
    throw CodegenError(span, "Cannot find related class {}",
                       receiverType->getDisplayName().empty() ? "(unknown)"
                                                              : receiverType->getDisplayName());
  }
  Type* canonicalReceiverType =
      cls != nullptr && cls->getType() != nullptr ? cls->getType() : receiverType;
  const auto* receiverClassEnv = specializedNominalEnvFor(result, receiverType);
  std::vector<std::pair<std::string, lesma::Type*>> receiverGenericBindingsStorage;
  const std::vector<std::pair<std::string, lesma::Type*>>* callSiteGenericBindings =
      hasCallSiteBindings ? &callSiteForGenericEnv->getGenericBindingEnv() : nullptr;
  std::optional<size_t> const requiredGenericArity =
      callSiteForGenericEnv != nullptr && !callSiteForGenericEnv->getExplicitTypeArgs().empty()
          ? std::optional<size_t>(callSiteForGenericEnv->getExplicitTypeArgs().size())
          : std::nullopt;
  if (callSiteGenericBindings == nullptr && receiverClassEnv != nullptr) {
    receiverGenericBindingsStorage.assign(receiverClassEnv->begin(), receiverClassEnv->end());
    callSiteGenericBindings = &receiverGenericBindingsStorage;
  }
  auto* savedSelfSymbol = selfSymbol;
  std::vector<lesma::Type*> paramTypes;
  std::vector<llvm::Value*> paramsLLVM;
  lesma::Value* receiverForCall = receiver;
  std::unique_ptr<lesma::Value> receiverAdapter;
  bool const staticCall = receiver->getCategory() == ValueCategory::TYPE_SYMBOL;
  Type* requiredDeclaredInClass = staticCall ? canonicalReceiverType : nullptr;
  auto lookupMethod = [&](SymbolTable* table, Type* declaredIn) -> Value* {
    return table->lookupFunction(methodName, paramTypes, FunctionLookupKind::VALUE, nullptr,
                                 declaredIn, requiredGenericArity);
  };
  // A method an import defines, when \p candidate has no body here.
  auto preferImportedMethodWithBody = [&](lesma::Value* candidate,
                                          Type* declaredInClass = nullptr) -> lesma::Value* {
    if (candidate != nullptr && candidate->getLlvmValue() != nullptr) {
      return candidate;
    }
    for (const auto& importedScope : *importedScopes) {
      if (importedScope == nullptr) {
        continue;
      }
      Value* importedMethod = lookupMethod(importedScope.get(), declaredInClass);
      if (importedMethod != nullptr && importedMethod->getLlvmValue() != nullptr) {
        return importedMethod;
      }
    }
    return candidate;
  };
  Value* directMethod = nullptr;
  if (staticCall) {
    for (auto* arg : args) {
      appendCallableArgument(arg, paramTypes, paramsLLVM);
    }
    if (emittedEnumMonomorph) {
      directMethod = lookupMethod(scope, requiredDeclaredInClass);
    }
    if (directMethod == nullptr || directMethod->getLlvmValue() == nullptr) {
      directMethod = preferImportedMethodWithBody(lookupMethod(scope, requiredDeclaredInClass),
                                                  requiredDeclaredInClass);
    }
  } else {
    // Adapt imported/aliased class pointers to the canonical method-owning class type for overload
    // lookup only; the underlying LLVM pointer value is unchanged.
    if (isClass && receiver->getType()->is(BaseType::TY_PTR) &&
        receiver->getType()->getElementType() != nullptr) {
      lesma::Type* elemTy = receiver->getType()->getElementType();
      if (Value* structSym = lookupClassStructSymbol(result, elemTy);
          structSym != nullptr && structSym->getType() != nullptr &&
          structSym->getType() != elemTy) {
        receiverAdapter = std::make_unique<lesma::Value>(
            "", types.pointerTo(structSym->getType(), builder->getPtrTy()),
            receiver->getLlvmValue());
        receiverForCall = receiverAdapter.get();
      }
    }
    appendCallableArgument(receiverForCall, paramTypes, paramsLLVM);
    for (auto* arg : args) {
      appendCallableArgument(arg, paramTypes, paramsLLVM);
    }
    directMethod = lookupMethod(scope, nullptr);
    // A free function whose first parameter has the receiver's type also matches (`split(a, b)`
    // for `a.split(b)`): look among the receiver class's members first.
    if (directMethod != nullptr &&
        directMethod->getDeclarationKind() != ValueDeclarationKind::METHOD) {
      for (Type* owner = canonicalReceiverType; owner != nullptr;
           owner = owner->getClassSuperclass()) {
        if (Value* member = lookupMethod(scope, owner); member != nullptr) {
          directMethod = member;
          break;
        }
      }
    }
    directMethod = preferImportedMethodWithBody(directMethod);
  }
  if (emittedEnumMonomorph &&
      (directMethod == nullptr || directMethod->getLlvmValue() == nullptr)) {
    if (Value* specializedMethod = lookupMethod(scope, requiredDeclaredInClass)) {
      directMethod = specializedMethod;
    }
  }
  if (requiredGenericArity.has_value() && resolvedCallee != nullptr &&
      resolvedCallee->getType() != nullptr &&
      resolvedCallee->getType()->getGenericParams().size() == *requiredGenericArity &&
      (directMethod == nullptr || directMethod->getType() == nullptr ||
       directMethod->getType()->getGenericParams().size() != *requiredGenericArity)) {
    directMethod = nullptr;
    Value* methodOwner = cls != nullptr ? cls : (staticCall && isEnum ? receiver : nullptr);
    auto* methodMap =
        methodOwner != nullptr ? genericMethodMapForSelf(genericMethods, methodOwner) : nullptr;
    auto mit = methodMap != nullptr ? methodMap->find(methodName)
                                    : std::unordered_map<std::string, const FuncDecl*>::iterator{};
    if (methodMap != nullptr && mit != methodMap->end()) {
      const FuncDecl* templateDecl = mit->second;
      std::unordered_map<std::string, Type*> bindingEnv;
      if (callSiteGenericBindings != nullptr) {
        for (const auto& [name, type] : *callSiteGenericBindings) {
          bindingEnv[name] = type;
        }
      }
      // As callNamedFunction below: the specialization takes `self` only while selfSymbol is
      // the receiver's class (a method of an imported class was specialized without it).
      selfSymbol = staticCall ? nullptr : cls;
      directMethod =
          specializeFunction(result, templateDecl, paramTypes, templateDecl->getGenericParams(),
                             explicitTypeArgs, bindingEnv.empty() ? nullptr : &bindingEnv);
      selfSymbol = savedSelfSymbol;
    }
  }
  if (directMethod == nullptr || directMethod->getLlvmValue() == nullptr) {
    selfSymbol = cls;
    lastCalledFunctionSymbol = nullptr;
    auto resultValue =
        callNamedFunction(result, span, methodName, paramTypes, paramsLLVM, explicitTypeArgs,
                          resolvedCallee, nullptr, callSiteGenericBindings);
    selfSymbol = savedSelfSymbol;
    // As below and as genFuncCall does: the callee (a generic method specialized just now)
    // borrows the receiver and the arguments, and callNamedFunction released whatever it
    // converted, so owned temporaries are released here. Callers that release arguments again
    // skip them (releaseOwnedTemporary clears the flag); `c.pick("k")` leaked the string, and
    // `C().pick(1)` the object, once per call.
    emitReleaseOwnedCallArgs(args,
                             lastCalledFunctionSymbol != nullptr ? lastCalledFunctionSymbol
                                                                 : resolvedCallee,
                             /*conversionsBorrow=*/true);
    if (!staticCall) {
      releaseOrDeferOwnedTemporary(receiver,
                                   TypeUtils::mayBorrowRawStorage(resultValue->getType()));
    }
    return resultValue;
  }
  // Method symbols may retain template types with TY_GENERIC; call sites are not inside
  // defineFunction(result), so currentGenericTypes is often empty. Prefer the env recorded for
  // this specialization, else the receiver’s class env, else the FuncCall’s binding list (static
  // generic methods), so getOrCreateLlvmType / return substitution see concrete `T`.
  std::optional<SpecializationScope> generics;
  generics.emplace(*this, currentGenericTypes);
  if (auto genIt = specializationEnvs.find(directMethod); genIt != specializationEnvs.end()) {
    currentGenericTypes = genIt->second;
  } else if (receiverClassEnv != nullptr) {
    currentGenericTypes = *receiverClassEnv;
  } else if (callSiteGenericBindings != nullptr) {
    currentGenericTypes.clear();
    for (const auto& [name, type] : *callSiteGenericBindings) {
      currentGenericTypes[name] = type;
    }
  }
  if (staticCall && isEnum) {
    int const variantIndex = TypeUtils::findIndexInEnumVariants(receiverType, methodName);
    if (variantIndex >= 0) {
      Type* enumCtorType = substituteCurrentGenerics(receiverType);
      generics.reset();
      return emitEnumConstructValue(result, span, enumCtorType, static_cast<unsigned>(variantIndex),
                                    args);
    }
  }
  std::vector<llvm::Value*> finalParams;
  auto fields = directMethod->getType()->getFields();
  finalParams.reserve(paramsLLVM.size());
  // Whether `self` reached the callee as the value itself (no conversion that took over
  // ownership, e.g. boxing into a union): then an owned receiver is released after the call.
  bool receiverPassedAsIs = false;
  std::vector<std::unique_ptr<Value>> convertedTemps;
  for (size_t i = 0; i < paramsLLVM.size(); ++i) {
    Value paramVal("", paramTypes[i], paramsLLVM[i]);
    auto castVal = cast(result, span, &paramVal, fields[i]->type);
    bool const passedAsIs = castVal->getLlvmValue() == paramsLLVM[i];
    receiverPassedAsIs = i == 0 ? passedAsIs : receiverPassedAsIs;
    finalParams.push_back(castVal->getLlvmValue());
    if (!passedAsIs && castVal->getArcOwnedValue()) {
      convertedTemps.push_back(std::move(castVal)); // retained by the conversion
    }
  }
  // Trailing parameters the call left out take their defaults, as for free functions.
  for (size_t i = paramsLLVM.size(); i < fields.size(); ++i) {
    finalParams.push_back(emitDefaultArgument(result, span, fields[i], methodName, convertedTemps));
  }
  lesma::Type* returnTy = substituteCurrentGenerics(directMethod->getType()->getReturnType());
  if (returnTy != nullptr) {
    getOrCreateLlvmType(returnTy);
  }
  selfSymbol = savedSelfSymbol;
  auto* directFn = llvm::cast<Function>(localizeFunctionValue(directMethod->getLlvmValue()));
  llvm::FunctionType* ft = directFn->getFunctionType();
  llvm::Value* callee = directFn;
  const auto& vtOrder = receiverType->getClassVtableMethodOrder();
  auto const slotIt = llvm::find(vtOrder, makeResolvedCallableKey(directMethod));
  if (isClass && methodName != "new" && slotIt != vtOrder.end() &&
      (receiverType->getClassSuperclass() != nullptr || receiverType->getClassHasDerivedClass()) &&
      !directMethod->isStaticMethod()) {
    llvm::Type* const ptrTy = builder->getPtrTy();
    auto* st = llvm::cast<llvm::StructType>(getOrCreateLlvmType(receiverType));
    llvm::Value* vtablePtrAddr =
        builder->CreateStructGEP(st, receiverForCall->getLlvmValue(), 0, "vtable.ptr.ptr");
    llvm::Value* vtablePtr = builder->CreateLoad(ptrTy, vtablePtrAddr, "vtable.ptr");
    // Objects of a class that had no subclass where they were constructed (another module)
    // carry no vtable (emitInitClassVtablePointer): use the static type's.
    if (llvm::GlobalVariable* staticVtable = getOrEmitClassVtableGlobal(receiverType, nullptr);
        staticVtable != nullptr) {
      vtablePtr = builder->CreateSelect(builder->CreateIsNull(vtablePtr, "vtable.missing"),
                                        staticVtable, vtablePtr, "vtable.ptr.or.static");
    }
    auto* arrTy = llvm::ArrayType::get(ptrTy, vtOrder.size());
    auto const vtableSlot = static_cast<uint64_t>(slotIt - vtOrder.begin());
    llvm::Value* fnPtrSlot = builder->CreateGEP(
        arrTy, vtablePtr, {builder->getInt64(0), builder->getInt64(vtableSlot)}, "vt.fn.ptr");
    llvm::Value* fnPtrVal = builder->CreateLoad(ptrTy, fnPtrSlot, "vt.fn");
    llvm::Value* useVirtual = builder->CreateIsNotNull(fnPtrVal, "vt.fn.has.target");
    callee = builder->CreateSelect(useVirtual, fnPtrVal, directFn, "dispatch.fn.ptr");
  }
  spillFuncValuePairArgs(ft, finalParams);
  llvm::Value* callResult = builder->CreateCall(llvm::FunctionCallee(ft, callee), finalParams);
  generics.reset();
  // As for a function call: +1, and a function-typed result is a closure pair (without the
  // +1, binding a method result retained it again and a discarded one was never released).
  auto methodResult = makeCallResult(returnTy, callResult);
  // The callee only borrows `self` and its arguments: release owned temporaries passed in
  // (`a.f().g()`, `s + t + u` and string interpolation leaked one object per call). A result
  // that may point into the receiver's raw storage (`(a + b).cstr()`, `"ab".iter()`) keeps
  // the receiver alive instead.
  for (auto& temp : convertedTemps) {
    releaseOwnedTemporary(temp.get());
  }
  for (lesma::Value* arg : args) {
    releaseOwnedTemporary(arg);
  }
  if (!staticCall && receiverPassedAsIs) {
    releaseOrDeferOwnedTemporary(receiver, TypeUtils::mayBorrowRawStorage(returnTy));
  }
  return methodResult;
}

auto Codegen::genFuncCall(std::unique_ptr<lesma::Value>& result, const FuncCall* node,
                          const std::vector<lesma::Value*>& extraParams = {})
    -> std::unique_ptr<lesma::Value> {
  std::vector<lesma::Type*> paramTypes;
  std::vector<llvm::Value*> paramsLLVM;
  llvm::scope_exit const releaseHeld(
      [this, mark = heldArguments.size()] { releaseArgumentsHeldSince(mark); });
  // `m.Item(3)`: this call (not those in its arguments) names module m's class.
  SymbolTable* const qualifiedScope = std::exchange(moduleQualifiedCallScope, nullptr);
  for (auto* arg : extraParams) {
    appendCallableArgument(arg, paramTypes, paramsLLVM);
  }
  auto args = evaluateCallArgs(result, node);
  for (auto* arg : args.values) {
    appendCallableArgument(arg, paramTypes, paramsLLVM);
  }

  if (Type* enumType = node->getContextualEnumMonomorph(); enumType != nullptr) {
    // The function's declared return type when it is the same enum template (its bindings).
    if (currentFunction != nullptr && currentFunction->getType() != nullptr &&
        currentFunction->getType()->getReturnType() != nullptr) {
      Type* declaredShape = pointeeOrSelf(currentFunction->getType()->getReturnType());
      Type* contextualShape = pointeeOrSelf(enumType);
      if (declaredShape->is(BaseType::TY_ENUM) && contextualShape->is(BaseType::TY_ENUM) &&
          templateOfSpecialization(declaredShape)
              ->isEqual(templateOfSpecialization(contextualShape))) {
        enumType = declaredShape;
      }
    }
    enumType = pointeeOrSelf(enumType);
    if (enumType->is(BaseType::TY_ENUM)) {
      Type* enumTemplate = templateOfSpecialization(enumType);
      if (const Enum* enumAst = findEnumTemplateAst(enumTemplate);
          enumAst != nullptr && enumType != enumTemplate) {
        emitEnumMonomorph(enumType, enumAst);
      }
      int const variantIndex = TypeUtils::findIndexInEnumVariants(enumType, node->getName());
      if (variantIndex >= 0) {
        std::vector<std::unique_ptr<lesma::Value>> payloadStorage;
        std::vector<lesma::Value*> payloadValues;
        payloadStorage.reserve(args.values.size());
        payloadValues.reserve(args.values.size());
        for (auto* arg : args.values) {
          payloadStorage.push_back(std::make_unique<lesma::Value>(*arg));
          payloadValues.push_back(payloadStorage.back().get());
        }
        return emitEnumConstructValue(result, node->getSpan(), enumType,
                                      static_cast<unsigned>(variantIndex), payloadValues);
      }
    }
  }

  setDebugLoc(node->getSpan());
  if (node->isFromAsyncSyntax() && args.values.size() == 1U && paramsLLVM.size() == 1U) {
    if (node->getName() == "__coro_begin") {
      emitCoroutineBegin(node->getSpan(), args.values.front(), paramsLLVM.front());
      return makeVoidValue();
    }
    if (node->getName() == "__coro_await") {
      return emitCoroutineAwait(node->getSpan(), args.values.front(), paramsLLVM.front());
    }
  }
  if (isListIntrinsicName(node->getName())) {
    std::vector<lesma::Value*> argValues(extraParams.begin(), extraParams.end());
    argValues.insert(argValues.end(), args.values.begin(), args.values.end());
    return genListIntrinsicCall(result, node, paramTypes, paramsLLVM, argValues);
  }
  lastCalledFunctionSymbol = nullptr;
  moduleQualifiedCallScope = qualifiedScope;
  auto callResult = callNamedFunction(
      result, node->getSpan(), node->getName(), paramTypes, paramsLLVM, args.explicitTypes,
      node->getResolvedSymbol(), node->getAllocatedClassMonomorph(), &node->getGenericBindingEnv());
  emitReleaseOwnedCallArgs(args.values,
                           lastCalledFunctionSymbol != nullptr ? lastCalledFunctionSymbol
                                                               : node->getResolvedSymbol(),
                           /*conversionsBorrow=*/true);
  return callResult;
}

auto Codegen::visit(const CallExpr* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  setDebugLoc(node->getSpan());
  auto callee = node->getCallee()->accept(*this);
  if (callee == nullptr || callee->getType() == nullptr ||
      !callee->getType()->is(BaseType::TY_FUNCTION) || callee->getLlvmValue() == nullptr) {
    throw CodegenError(node->getCallee()->getSpan(), "Cannot call this expression");
  }
  // As the typechecker did: bind the value under the call's name and call that variable.
  auto binding =
      std::make_unique<Value>(node->bindingName(), callee->getType(), callee->getLlvmValue());
  binding->setClosureCalleeUsesEnvParameter(callee->getClosureCalleeUsesEnvParameter());
  result = callThroughBinding(result, node->getCall(), std::move(binding));
  releaseOwnedTemporary(callee.get());
  return result;
}
