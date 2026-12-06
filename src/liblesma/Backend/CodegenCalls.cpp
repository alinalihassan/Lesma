// Codegen: function, method and constructor calls, argument passing and their ARC.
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
  if (currentGenericTypes.empty()) {
    return nullptr;
  }
  for (lesma::Type* argType : argTypes) {
    if (argType == nullptr || typeContainsUnboundGeneric(argType)) {
      return nullptr;
    }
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
  auto fields = callableType->getFields();
  std::vector<lesma::Type*> lookupArgs;
  size_t start = fields.empty() ? 0U : 1U;
  lookupArgs.reserve(fields.size() - start);
  for (size_t i = start; i < fields.size(); ++i) {
    lesma::Field* field = fields[i];
    lookupArgs.push_back(field != nullptr ? field->type : nullptr);
  }
  return makeCallableSignatureKey(symbol->getName(), lookupArgs);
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
  std::vector<lesma::Type*> paramTypes;
  std::vector<llvm::Value*> paramsLLVM;
  appendCallableArgument(left, paramTypes, paramsLLVM);
  appendCallableArgument(right, paramTypes, paramsLLVM);
  if (scope->lookupFunction(std::string{*operatorName}, paramTypes) == nullptr) {
    return nullptr;
  }
  return callMethodByName(result, node->getSpan(), left, std::string{*operatorName}, {right});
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

auto Codegen::visit(const FuncCall* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  setDebugLoc(node->getSpan());
  if (Type* narrowed = node->getNarrowedCalleeType(); narrowed != nullptr) {
    // The optional function narrowed to its function (Typechecker): bound under its own name.
    Value* holder = scope->lookup(node->getName());
    if (holder == nullptr || holder->getLlvmValue() == nullptr) {
      throw CodegenError(node->getSpan(), "Unknown function value {}", node->getName());
    }
    auto function = materializeNarrowedUnionValue(holder, narrowed, node->getName() + ".narrowed");
    SymbolTable* const outer = scope;
    scope = outer->createChildBlock("narrowed_call");
    auto binding = std::make_unique<Value>(node->getName(), narrowed, function->getLlvmValue());
    binding->setCategory(function->getLlvmValue()->getType()->isPointerTy()
                             ? ValueCategory::ADDRESSABLE_STORAGE
                             : ValueCategory::DIRECT_VALUE);
    binding->setDeclarationKind(ValueDeclarationKind::VARIABLE);
    binding->setStoresFuncValuePair(true);
    scope->insertSymbol(std::move(binding));
    try {
      result = genFuncCall(result, node, {});
    } catch (...) {
      scope = outer;
      throw;
    }
    scope = outer;
    return result;
  }
  result = genFuncCall(result, node, {});
  return result;
}

void Codegen::emitClassStaticMethodCall(std::unique_ptr<lesma::Value>& result, const DotOp* node,
                                        Type* classTy, const FuncCall* method) {
  auto recvHolder = std::make_unique<lesma::Value>("", classTy, static_cast<llvm::Value*>(nullptr));
  recvHolder->setCategory(ValueCategory::TYPE_SYMBOL);
  std::vector<std::unique_ptr<lesma::Value>> argStorage;
  std::vector<lesma::Value*> args;
  evaluateCallArgValues(result, method, argStorage, args);
  std::vector<lesma::Type*> explicitTypeArgs;
  evaluateCallExplicitTypeArgs(result, method, explicitTypeArgs);
  setDebugLoc(node->getSpan());
  result = callMethodByName(result, node->getSpan(), recvHolder.get(), method->getName(), args,
                            explicitTypeArgs, method->getResolvedSymbol(), method);
  emitReleaseOwnedCallArgs(args, method->getResolvedSymbol());
}

void Codegen::emitClassInstanceMethodCall(std::unique_ptr<lesma::Value>& result, const DotOp* node,
                                          lesma::Value* receiver, const FuncCall* method) {
  if (method->getCallsFieldValue()) {
    emitFunctionFieldCall(result, node, receiver, method);
    return;
  }
  std::vector<std::unique_ptr<lesma::Value>> argStorage;
  std::vector<lesma::Value*> args;
  evaluateCallArgValues(result, method, argStorage, args);
  std::vector<lesma::Type*> explicitTypeArgs;
  evaluateCallExplicitTypeArgs(result, method, explicitTypeArgs);
  setDebugLoc(node->getSpan());
  result = callMethodByName(result, node->getSpan(), receiver, method->getName(), args,
                            explicitTypeArgs, method->getResolvedSymbol(), method);
  emitReleaseOwnedCallArgs(args, method->getResolvedSymbol());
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
  SymbolTable* const outer = scope;
  scope = outer->createChildBlock("field_call");
  auto binding = std::make_unique<Value>(call->getName(), field->getType(), field->getLlvmValue());
  binding->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
  binding->setDeclarationKind(ValueDeclarationKind::VARIABLE);
  binding->setStoresFuncValuePair(true);
  binding->setClosureCalleeUsesEnvParameter(field->getClosureCalleeUsesEnvParameter());
  scope->insertSymbol(std::move(binding));
  try {
    result = genFuncCall(result, call, {});
  } catch (...) {
    scope = outer;
    throw;
  }
  scope = outer;
}

void Codegen::lowerDotOpSuperMethodCall(std::unique_ptr<lesma::Value>& result, const DotOp* node) {
  auto* method = llvm::dyn_cast_if_present<FuncCall>(node->getRight());
  if (method == nullptr) {
    throw CodegenError(node->getSpan(), "Expected super.method(...)");
  }
  Value* resolved = method->getResolvedSymbol();
  if (builder->GetInsertBlock() != nullptr) {
    if (auto* curFn = builder->GetInsertBlock()->getParent()) {
      if (resolved != nullptr && resolved->getLlvmValue() != nullptr &&
          resolved->getLlvmValue() == curFn) {
        resolved = nullptr;
      }
    }
  }
  std::vector<std::unique_ptr<lesma::Value>> argStorage;
  std::vector<lesma::Value*> args;
  evaluateCallArgValues(result, method, argStorage, args);
  std::vector<lesma::Type*> paramTypes;
  std::vector<llvm::Value*> paramsLLVM;
  std::unique_ptr<lesma::Value> implicitSelfValue;
  bool const chainingCtorWithExplicitReceiver = method->getName() == "new" && !args.empty();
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
      if (!ff.empty() && ff[0]->type != nullptr && ff[0]->type->is(BaseType::TY_PTR) &&
          ff[0]->type->getElementType() != nullptr &&
          ff[0]->type->getElementType()->is(BaseType::TY_CLASS)) {
        curCls = ff[0]->type->getElementType();
      }
    }
    if (curCls == nullptr && selfSymbol != nullptr && selfSymbol->getType() != nullptr &&
        selfSymbol->getType()->getElementType() != nullptr) {
      curCls = selfSymbol->getType()->getElementType();
    }
    Type* superTy = curCls != nullptr ? curCls->getClassSuperclass() : nullptr;
    const std::unordered_map<std::string, Type*>* superSeed = nullptr;
    if (superTy != nullptr) {
      superSeed = specializedClassEnvFor(result, superTy);
    }
    Value* superPick = nullptr;
    if (superTy != nullptr) {
      superPick = scope->lookupSuperClassMethod(
          method->getName(), paramTypes,
          [this, superTy](Type* recvCls) {
            return superMethodReceiverMatchesFormalCodegen(recvCls, superTy);
          },
          superTy, superSeed);
    }
    if (superPick != nullptr) {
      resolved = superPick;
    }
  }
  if (resolved == nullptr || resolved->getLlvmValue() == nullptr) {
    throw CodegenError(node->getSpan(), "Internal error: super call has no lowered method");
  }
  auto fields = resolved->getType()->getFields();
  auto savedGenerics = currentGenericTypes;
  if (auto genIt = specializationEnvs.find(resolved); genIt != specializationEnvs.end()) {
    currentGenericTypes = genIt->second;
  } else if (!fields.empty() && fields[0]->type != nullptr &&
             fields[0]->type->is(BaseType::TY_PTR) &&
             fields[0]->type->getElementType() != nullptr) {
    Type* baseTy = fields[0]->type->getElementType();
    if (const auto* envPtr = specializedClassEnvFor(result, baseTy); envPtr != nullptr) {
      currentGenericTypes = *envPtr;
    }
  }
  for (const auto& binding : method->getGenericBindingEnv()) {
    if (binding.second == nullptr || typeContainsUnboundGeneric(binding.second)) {
      continue;
    }
    currentGenericTypes[binding.first] = binding.second;
  }
  try {
    std::vector<llvm::Value*> finalParams;
    finalParams.reserve(fields.size());
    for (size_t i = 0; i < paramsLLVM.size(); ++i) {
      auto paramVal = std::make_unique<Value>("", paramTypes[i], paramsLLVM[i]);
      auto castVal = cast(result, node->getSpan(), paramVal.get(), fields[i]->type);
      finalParams.push_back(castVal->getLlvmValue());
    }
    std::vector<std::unique_ptr<Value>> defaultTemps;
    for (size_t i = paramsLLVM.size(); i < fields.size(); ++i) {
      finalParams.push_back(emitDefaultArgument(result, node->getSpan(), fields[i],
                                                "super." + method->getName(), defaultTemps));
    }
    lesma::Type* returnTy = resolved->getType()->getReturnType();
    if (returnTy != nullptr && !currentGenericTypes.empty() &&
        typeContainsUnboundGeneric(returnTy)) {
      returnTy = substituteTypeForSpecializationEnv(returnTy, currentGenericTypes);
    }
    if (returnTy != nullptr) {
      getOrCreateLlvmType(returnTy);
    }
    // The base class may live in another module (subclassing an imported class).
    auto* calleeFn = llvm::cast<llvm::Function>(localizeFunctionValue(resolved->getLlvmValue()));
    llvm::Value* callResult = builder->CreateCall(calleeFn, finalParams);
    // The callee only borrows its arguments: release owned temporaries (`super.new(self, a + b)`).
    emitReleaseOwnedCallArgs(args, resolved, /*conversionsBorrow=*/true);
    for (auto& temp : defaultTemps) {
      releaseOwnedTemporary(temp.get());
    }
    currentGenericTypes = std::move(savedGenerics);
    result = std::make_unique<Value>("", returnTy, callResult);
    if (returnTy != nullptr && TypeUtils::containsArcManagedValue(returnTy)) {
      result->setArcOwnedValue(true);
    }
    if (returnTy != nullptr && returnTy->is(BaseType::TY_FUNCTION)) {
      result->setStoresFuncValuePair(true);
      result->setCategory(ValueCategory::DIRECT_VALUE);
    }
  } catch (...) {
    currentGenericTypes = std::move(savedGenerics);
    throw;
  }
}

auto Codegen::visit(const SuperExpr* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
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
  for (Expression* arg : operands) {
    result = arg->accept(*this);
    storage.push_back(std::move(result));
    argsOut.push_back(storage.back().get());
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
  std::unordered_map<std::string, lesma::Type*> callSiteGenericFallbackStorage;
  if (genericBindingHint != nullptr) {
    for (const auto& kv : *genericBindingHint) {
      if (kv.second != nullptr) {
        callSiteGenericFallbackStorage[kv.first] = kv.second;
      }
    }
  }
  struct ScopedCallSiteGenericFallback {
    Codegen* cg;
    bool const on;
    ScopedCallSiteGenericFallback(Codegen* code, std::unordered_map<std::string, lesma::Type*>* map)
        : cg(code), on(map != nullptr && !map->empty()) {
      if (on) {
        code->pushGenericTypeFallback(map);
      }
    }
    ~ScopedCallSiteGenericFallback() {
      if (on) {
        cg->popGenericTypeFallback();
      }
    }
    ScopedCallSiteGenericFallback(const ScopedCallSiteGenericFallback&) = delete;
    auto operator=(const ScopedCallSiteGenericFallback&) -> ScopedCallSiteGenericFallback& = delete;
    ScopedCallSiteGenericFallback(ScopedCallSiteGenericFallback&&) = delete;
    auto operator=(ScopedCallSiteGenericFallback&&) -> ScopedCallSiteGenericFallback& = delete;
  } scopedCallSiteFallback(this, &callSiteGenericFallbackStorage);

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
    if (selfSymbol != nullptr || genericBindingHint == nullptr || genericBindingHint->empty()) {
      return {};
    }
    return hintedGenericBindings();
  };
  // Monomorphize generic class template when typechecker fixed class parameters (e.g. Cell.of(7)).
  if (selfSymbol != nullptr && functionName != "new" && genericBindingHint != nullptr &&
      !genericBindingHint->empty()) {
    lesma::Type* recvTy = selfSymbol->getType();
    if (recvTy != nullptr && recvTy->is(BaseType::TY_CLASS) &&
        !recvTy->getGenericParams().empty()) {
      if (auto git = genericClasses.find(selfSymbol->getName()); git != genericClasses.end()) {
        std::unordered_map<std::string, lesma::Type*> envFromHint = hintedGenericBindings();
        bool complete = true;
        for (const auto& gn : git->second->getGenericParams()) {
          auto it = envFromHint.find(gn);
          if (it == envFromHint.end() || it->second == nullptr) {
            complete = false;
            break;
          }
        }
        if (complete) {
          selfSymbol = specializeClass(result, git->second, {}, {}, &envFromHint);
        }
      }
    }
  }
  for (auto* explicitTypeArg : explicitTypeArgs) {
    if (explicitTypeArg != nullptr) {
      getOrCreateLlvmType(explicitTypeArg);
    }
  }
  for (auto* pt : localParamTypes) {
    if (pt != nullptr) {
      getOrCreateLlvmType(pt);
    }
  }
  const FuncDecl* genericFuncTemplateForLookup = nullptr;
  std::string resolvedCallableKey = makeResolvedCallableKey(typecheckCalleeFallback);
  if (selfSymbol != nullptr) {
    if (auto* methodMap = this->genericMethodMapForSelf(genericMethods, selfSymbol);
        methodMap != nullptr) {
      if (auto mit = methodMap->find(functionName); mit != methodMap->end()) {
        genericFuncTemplateForLookup = mit->second;
      }
    }
  }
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
  }
  if (selfSymbol == nullptr) {
    if (!resolvedCallableKey.empty()) {
      if (auto git = genericFunctions.find(resolvedCallableKey); git != genericFunctions.end()) {
        genericFuncTemplateForLookup = git->second;
      }
    }
    if (genericFuncTemplateForLookup == nullptr) {
      if (auto git = genericFunctions.find(functionName); git != genericFunctions.end()) {
        genericFuncTemplateForLookup = git->second;
      }
    }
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
  auto buildFunctionSpecializationEnv = [&](const FuncDecl* templateDecl,
                                            const std::vector<std::string>& genericNames)
      -> std::unordered_map<std::string, lesma::Type*> {
    std::unordered_map<std::string, lesma::Type*> env;
    if (selfSymbol != nullptr && selfSymbol->getType() != nullptr) {
      lesma::Type* selfTy = selfSymbol->getType();
      if (selfTy->is(BaseType::TY_PTR) && selfTy->getElementType() != nullptr) {
        selfTy = selfTy->getElementType();
      }
      if (const auto* classEnv = specializedClassEnvFor(result, selfTy); classEnv != nullptr) {
        env = *classEnv;
      }
    } else if (genericBindingHint != nullptr) {
      env = hintedGenericBindings();
    }
    auto inferred = computeGenericFunctionBindingEnv(result, templateDecl, localParamTypes,
                                                     genericNames, explicitTypeArgs);
    env.insert(inferred.begin(), inferred.end());
    for (const auto& [name, ty] : inferred) {
      env[name] = ty;
    }
    return env;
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
  if (classSym == nullptr && !specializationHomeScopes.empty() &&
      specializationHomeScopes.back() != nullptr) {
    // Generic code from another module names that module's classes, which the importing module
    // may not have imported.
    classSym = specializationHomeScopes.back()->lookupStruct(functionName);
  }
  llvm::Value* classPtr = nullptr;

  if (selfSymbol == nullptr && typecheckCalleeFallback != nullptr &&
      typecheckCalleeFallback->getType() != nullptr &&
      typecheckCalleeFallback->getType()->is(BaseType::TY_FUNCTION) &&
      !typecheckCalleeFallback->getType()->getGenericParams().empty() &&
      genericFuncTemplateForLookup != nullptr) {
    if (Value* exact = findExactNonGenericOverload(functionName, localParamTypes)) {
      symbol = exact;
    } else {
      std::vector<std::string> genericNames = genericFuncTemplateForLookup->getGenericParams();
      auto bindingEnv = buildFunctionSpecializationEnv(genericFuncTemplateForLookup, genericNames);
      symbol =
          specializeFunction(result, genericFuncTemplateForLookup, localParamTypes, genericNames,
                             explicitTypeArgs, bindingEnv.empty() ? nullptr : &bindingEnv);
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
      auto monomorphEnvIsConcrete = [this](Type* monomorph) -> bool {
        if (monomorph == nullptr) {
          return false;
        }
        auto it = specializedClassTypeEnvs.find(monomorph);
        if (it == specializedClassTypeEnvs.end()) {
          return false;
        }
        return std::ranges::all_of(it->second,
                                   [](const std::pair<const std::string, lesma::Type*>& e) {
                                     // `Box<list<U>>` inside a generic function is not
                                     // concrete either: specialize it for this instantiation.
                                     return !SymbolTable::typeContainsGeneric(e.second);
                                   });
      };
      if (allocatedClassMonomorph != nullptr && monomorphEnvIsConcrete(allocatedClassMonomorph)) {
        classSym = emitClassMonomorph(result, allocatedClassMonomorph, templateClass);
      } else {
        classSym = specializeClass(result, templateClass, localParamTypes, explicitTypeArgs);
      }
    }
  }

  bool const constructsClass =
      symbol == nullptr && classSym != nullptr && classSym->getType()->is(BaseType::TY_CLASS);
  if (constructsClass) {
    auto* classLlvmType = getOrCreateLlvmType(classSym->getType());
    auto* classSize = builder->getInt64(
        theModule->getDataLayout().getTypeAllocSize(classLlvmType).getFixedValue());
    classPtr = emitArcAlloc(classSize, getOrCreateArcDestroyFunction(classSym->getType()),
                            functionName + ".obj");
    emitInitClassVtablePointer(classSym->getType(), classPtr);
    localParamsLLVM.insert(localParamsLLVM.begin(), classPtr);
    lesma::Type* selfArgTy = types.pointerTo(classSym->getType(), builder->getPtrTy());
    localParamTypes.insert(localParamTypes.begin(), selfArgTy);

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
  } else if (symbol == nullptr) {
    // `other.label()`: the function of that module, not a same-named one another import (or
    // this module) exposes here.
    if (qualifiedScope != nullptr) {
      if (Value* qualified = qualifiedScope->lookupFunction(functionName, localParamTypes);
          qualified != nullptr && qualified->getLlvmValue() != nullptr) {
        symbol = qualified;
      }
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
    auto normalizeFunctionParamType = [](lesma::Type* type) -> lesma::Type* {
      if (type != nullptr && type->is(BaseType::TY_PTR) && type->getElementType() != nullptr &&
          type->getElementType()->is(BaseType::TY_CLASS)) {
        return type->getElementType();
      }
      return type;
    };
    Value* anyFallback = nullptr;
    for (auto* candidate : scope->getSymbols()) {
      if (symbol != nullptr) {
        break;
      }
      if (candidate == nullptr || candidate->getName() != functionName ||
          !candidate->getType()->is(BaseType::TY_FUNCTION) ||
          candidate->getLlvmValue() == nullptr) {
        continue;
      }
      auto candidateFields = candidate->getType()->getFields();
      if (candidateFields.size() != localParamTypes.size()) {
        continue;
      }
      bool compatible = true;
      bool usesAnyFallback = false;
      for (size_t i = 0; i < candidateFields.size(); ++i) {
        lesma::Type* formalType = normalizeFunctionParamType(candidateFields[i]->type);
        lesma::Type* actualType = normalizeFunctionParamType(localParamTypes[i]);
        if ((formalType == nullptr) != (actualType == nullptr)) {
          compatible = false;
          break;
        }
        if (formalType == nullptr) {
          continue;
        }
        if (formalType->is(BaseType::TY_ANY)) {
          if (actualType == nullptr || actualType->is(BaseType::TY_NULL)) {
            compatible = false;
            break;
          }
          usesAnyFallback = true;
          continue;
        }
        if (!formalType->isEqual(actualType)) {
          compatible = false;
          break;
        }
      }
      if (compatible) {
        if (usesAnyFallback) {
          if (anyFallback == nullptr) {
            anyFallback = candidate;
          }
          continue;
        }
        symbol = candidate;
        break;
      }
    }
    if (symbol == nullptr && anyFallback != nullptr) {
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

  // `split(a, b)` calling a free function must not become `a.split(b)`: an instance method's
  // `self` parameter also matches a first argument of its class, so a by-name lookup can find the
  // method; so can a static method with the same parameters (`make(1)` beside `R.make(v: int)`).
  // The typechecker resolved the call to the free function.
  if (symbol != nullptr && typecheckCalleeFallback != nullptr &&
      symbol != typecheckCalleeFallback &&
      symbol->getDeclarationKind() == ValueDeclarationKind::METHOD &&
      typecheckCalleeFallback->getDeclarationKind() != ValueDeclarationKind::METHOD &&
      typecheckCalleeFallback->getName() == functionName &&
      typecheckCalleeFallback->getType() != nullptr &&
      typecheckCalleeFallback->getType()->is(BaseType::TY_FUNCTION) &&
      typecheckCalleeFallback->getType()->getGenericParams().empty()) {
    symbol = typecheckCalleeFallback;
    for (Value* candidate : scope->functionsNamedInChain(functionName)) {
      if (typecheckCalleeFallback->getLlvmValue() != nullptr) {
        break; // the typechecker's symbol is the lowered function itself
      }
      if (candidate->getDeclarationKind() != ValueDeclarationKind::METHOD &&
          candidate->getLlvmValue() != nullptr &&
          candidate->getType()->getFields().size() == localParamTypes.size()) {
        symbol = candidate;
        break;
      }
    }
  }

  if (symbol == nullptr && typecheckCalleeFallback != nullptr &&
      typecheckCalleeFallback->getType() != nullptr &&
      typecheckCalleeFallback->getType()->is(BaseType::TY_FUNCTION) &&
      typecheckCalleeFallback->getName() == functionName &&
      typecheckCalleeFallback->getType()->getGenericParams().empty()) {
    symbol = typecheckCalleeFallback;
  }

  if (symbol == nullptr && genericFuncTemplateForLookup != nullptr) {
    std::vector<std::string> genericNames = genericFuncTemplateForLookup->getGenericParams();
    auto bindingEnv = buildFunctionSpecializationEnv(genericFuncTemplateForLookup, genericNames);
    symbol = specializeFunction(result, genericFuncTemplateForLookup, localParamTypes, genericNames,
                                explicitTypeArgs, bindingEnv.empty() ? nullptr : &bindingEnv);
  }
  if (symbol == nullptr && classSym == nullptr && !specializationHomeScopes.empty() &&
      specializationHomeScopes.back() != nullptr) {
    symbol = specializationHomeScopes.back()->lookupFunction(functionName, localParamTypes);
  }

  if (symbol == nullptr) {
    throw CodegenError(span, "{} {} not in current scope.",
                       classSym != nullptr ? "Constructor for" : "Function", functionName);
  }
  if (symbol->getLlvmValue() == nullptr) {
    std::vector<lesma::Type*> moduleLookupParamTypes = localParamTypes;
    lesma::Type* lookupCallableType = symbol->getType();
    if (lookupCallableType != nullptr && genericBindingHint != nullptr &&
        !genericBindingHint->empty()) {
      lookupCallableType =
          substituteTypeForSpecializationEnv(lookupCallableType, hintedGenericBindings());
    } else if (lookupCallableType != nullptr && !currentGenericTypes.empty() &&
               typeContainsUnboundGeneric(lookupCallableType)) {
      lookupCallableType =
          substituteTypeForSpecializationEnv(lookupCallableType, currentGenericTypes);
    }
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
  if (symbol->getLlvmValue() == nullptr || genericLambdaNeedsSpecialize) {
    const FuncDecl* templateDecl = nullptr;
    if (selfSymbol != nullptr) {
      if (auto* methodMap = this->genericMethodMapForSelf(genericMethods, selfSymbol);
          methodMap != nullptr) {
        auto mit = methodMap->find(functionName);
        if (mit != methodMap->end()) {
          templateDecl = mit->second;
        }
      }
    }
    if (templateDecl == nullptr) {
      if (!resolvedCallableKey.empty()) {
        if (auto git = genericFunctions.find(resolvedCallableKey); git != genericFunctions.end()) {
          templateDecl = git->second;
        }
      }
      if (templateDecl == nullptr) {
        auto git = genericFunctions.find(functionName);
        if (git != genericFunctions.end()) {
          templateDecl = git->second;
        }
      }
    }
    if (templateDecl != nullptr) {
      std::vector<std::string> genericNames = templateDecl->getGenericParams();
      auto bindingEnv = buildFunctionSpecializationEnv(templateDecl, genericNames);
      symbol = specializeFunction(result, templateDecl, localParamTypes, genericNames,
                                  explicitTypeArgs, bindingEnv.empty() ? nullptr : &bindingEnv);
    } else if (symbol->getOriginLambdaExpr() != nullptr) {
      const LambdaExpr* lamNode = symbol->getOriginLambdaExpr();
      Value* lamSym = lamNode->getResolvedSymbol();
      if (lamSym != nullptr && lamSym->getType() != nullptr &&
          !lamSym->getType()->getGenericParams().empty()) {
        std::vector<std::string> genericNames = lamSym->getType()->getGenericParams();
        std::unordered_map<std::string, lesma::Type*> bindingEnv = freeCallGenericEnvFromHint();
        symbol = specializeLambda(result, lamNode, localParamTypes, genericNames, explicitTypeArgs,
                                  bindingEnv.empty() ? nullptr : &bindingEnv);
      }
    }
  }

  if (symbol != nullptr && symbol->getType() != nullptr &&
      symbol->getType()->is(BaseType::TY_FUNCTION)) {
    auto ff = symbol->getType()->getFields();
    for (size_t i = 0; i < localParamsLLVM.size() && i < ff.size(); ++i) {
      lesma::Type* formal = ff[i]->type;
      if (formal != nullptr && formal->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
        lesma::Type* actual = localParamTypes[i];
        if (actual->is(BaseType::TY_PTR) && actual->getElementType() != nullptr &&
            actual->getElementType()->is(BaseType::TY_CLASS)) {
          getOrCreateLlvmType(formal);
          localParamsLLVM[i] = emitBoxClassToExistential(formal, actual, localParamsLLVM[i]);
          localParamTypes[i] = formal;
        }
      }
    }
  }

  Type* callableLesmaType = symbol->getType();
  if (callableLesmaType != nullptr) {
    if (genericBindingHint != nullptr && !genericBindingHint->empty()) {
      // Call-site env from typecheck (e.g. `T = int` for `Cell.of(7)`); apply even when the stored
      // callee type does not trip `typeContainsUnboundGeneric`.
      callableLesmaType =
          substituteTypeForSpecializationEnv(callableLesmaType, hintedGenericBindings());
    } else if (!currentGenericTypes.empty() && typeContainsUnboundGeneric(callableLesmaType)) {
      callableLesmaType =
          substituteTypeForSpecializationEnv(callableLesmaType, currentGenericTypes);
    }
  }

  if (callableLesmaType == nullptr ||
      !callableLesmaType->isOneOf({BaseType::TY_CLASS, BaseType::TY_FUNCTION})) {
    throw CodegenError(span, "Symbol {} is not a function or constructor.", functionName);
  }

  // Defaults evaluated for this call (a `str`): owned temporaries, released after the call.
  std::vector<std::unique_ptr<Value>> defaultTemps;
  if (callableLesmaType->getFields().size() > localParamsLLVM.size()) {
    auto fields = callableLesmaType->getFields();
    for (size_t i = localParamsLLVM.size(); i < fields.size(); ++i) {
      localParamsLLVM.push_back(
          emitDefaultArgument(result, span, fields[i], functionName, defaultTemps));
      localParamTypes.push_back(fields[i]->type);
    }
  }

  std::vector<llvm::Value*> callParamsLLVM = localParamsLLVM;
  // Conversions start from a borrowed view of the argument, so one that had to retain (wrapping
  // a class value into a union parameter, say) yields an owned temporary: released after the
  // call, which only borrows its parameters.
  std::vector<std::unique_ptr<Value>> convertedTemps;
  if (callableLesmaType->is(BaseType::TY_FUNCTION)) {
    std::vector<Field*> const fields = callableLesmaType->getFields();
    if (fields.size() == localParamsLLVM.size()) {
      callParamsLLVM.clear();
      for (size_t i = 0; i < fields.size(); ++i) {
        auto holder = std::make_unique<Value>("", localParamTypes[i], localParamsLLVM[i]);
        auto casted = cast(result, span, holder.get(), fields[i]->type);
        callParamsLLVM.push_back(casted->getLlvmValue());
        if (casted->getLlvmValue() != localParamsLLVM[i] && casted->getArcOwnedValue()) {
          convertedTemps.push_back(std::move(casted));
        }
      }
    }
  }

  llvm::Value* callableValue = nullptr;
  llvm::Value* loadedClosureEnv = nullptr;
  llvm::Value* loadedClosureUsesEnv = nullptr;
  if (callableLesmaType->is(BaseType::TY_CLASS)) {
    if (symbol->getConstructor() == nullptr ||
        symbol->getConstructor()->getLlvmValue() == nullptr) {
      throw CodegenError(span, "Constructor for {} is declared but not defined", functionName);
    }
    callableValue = localizeFunctionValue(symbol->getConstructor()->getLlvmValue());
  } else {
    if (symbol->getStoresFuncValuePair()) {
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
        loadedClosureUsesEnv =
            builder->CreateExtractValue(pairVal, {2U}, functionName + ".uses_env");
      }
    } else {
      if (symbol->getLlvmValue() == nullptr) {
        std::string const declaredPath =
            normalizeResolvedFilesystemPath(symbol->getDeclarationFilePath());
        std::string const currentPath = normalizeResolvedFilesystemPath(filename);
        if (!symbol->getMangledName().empty() && !declaredPath.empty() &&
            declaredPath != currentPath && callableLesmaType->getLlvmType() != nullptr) {
          llvm::FunctionType* importedTy =
              llvm::cast<llvm::FunctionType>(callableLesmaType->getLlvmType());
          if (isJit) {
            auto* importedFn = llvm::cast<llvm::Function>(
                theModule->getOrInsertFunction(symbol->getMangledName(), importedTy).getCallee());
            symbol->setLlvmValue(importedFn);
          } else {
            llvm::Function* importedFn = theModule->getFunction(symbol->getMangledName());
            if (importedFn == nullptr) {
              importedFn = llvm::Function::Create(importedTy, llvm::Function::ExternalLinkage,
                                                  symbol->getMangledName(), *theModule);
            }
            symbol->setLlvmValue(importedFn);
          }
        }
      }
      if (symbol->getLlvmValue() == nullptr) {
        throw CodegenError(span, "Function {} is declared but not defined", functionName);
      }
      callableValue = localizeFunctionValue(symbol->getLlvmValue());
    }
  }

  auto emitIndirectCall = [&](llvm::Value* calleePtr, llvm::Value* envArg) -> llvm::CallInst* {
    std::vector<llvm::Type*> callParamTypes;
    std::vector<llvm::Value*> callArgs;
    if (envArg != nullptr) {
      callParamTypes.push_back(builder->getPtrTy());
      callArgs.push_back(envArg);
    }
    callParamTypes.reserve(callParamTypes.size() + callableLesmaType->getFields().size());
    callArgs.reserve(callArgs.size() + callParamsLLVM.size());
    for (Field* pf : callableLesmaType->getFields()) {
      if (pf->type == nullptr) {
        continue;
      }
      getOrCreateLlvmType(pf->type);
      llvm::Type* plt = pf->type->getLlvmType();
      if (pf->type->is(BaseType::TY_CLASS)) {
        plt = builder->getPtrTy();
      } else if (pf->type->is(BaseType::TY_FUNCTION)) {
        // A function argument is passed as a pointer to its closure pair, as functions and
        // lambdas declare such parameters (spilled below).
        plt = builder->getPtrTy();
      } else if (pf->type->is(BaseType::TY_PTR)) {
        plt = builder->getPtrTy();
      }
      callParamTypes.push_back(plt);
    }
    callArgs.insert(callArgs.end(), callParamsLLVM.begin(), callParamsLLVM.end());
    Type* retType = callableLesmaType->getReturnType();
    if (retType == nullptr) {
      retType = types.primitive(BaseType::TY_VOID, builder->getVoidTy());
      symbol->getType()->setReturnType(retType);
    }
    getOrCreateLlvmType(retType);
    llvm::Type* llvmRetType = nullptr;
    if (retType->is(BaseType::TY_FUNCTION)) {
      llvmRetType = getFuncValuePairLlvmType();
    } else if (retType->is(BaseType::TY_CLASS) || retType->is(BaseType::TY_PTR)) {
      llvmRetType = builder->getPtrTy();
    } else {
      llvmRetType = retType->getLlvmType();
    }
    llvm::FunctionType* callTy = llvm::FunctionType::get(llvmRetType, callParamTypes, false);
    spillFuncValuePairArgs(callTy, callArgs);
    return builder->CreateCall(callTy, calleePtr, callArgs);
  };

  auto emitIndirectCallWithPairAbi = [&](llvm::Value* calleePtr, llvm::Value* envArg,
                                         llvm::Value* usesEnvFlag) -> llvm::Value* {
    if (usesEnvFlag == nullptr) {
      return emitIndirectCall(calleePtr, nullptr);
    }
    if (auto* constFlag = llvm::dyn_cast<llvm::ConstantInt>(usesEnvFlag); constFlag != nullptr) {
      return emitIndirectCall(calleePtr, constFlag->isOne() ? envArg : nullptr);
    }
    llvm::Function* parentFn = builder->GetInsertBlock()->getParent();
    llvm::BasicBlock* envBlock =
        llvm::BasicBlock::Create(theModule->getContext(), functionName + ".call.env", parentFn);
    llvm::BasicBlock* noEnvBlock =
        llvm::BasicBlock::Create(theModule->getContext(), functionName + ".call.noenv", parentFn);
    llvm::BasicBlock* mergeBlock =
        llvm::BasicBlock::Create(theModule->getContext(), functionName + ".call.merge", parentFn);
    builder->CreateCondBr(usesEnvFlag, envBlock, noEnvBlock);

    builder->SetInsertPoint(envBlock);
    llvm::Value* withEnvCall = emitIndirectCall(calleePtr, envArg);
    builder->CreateBr(mergeBlock);
    llvm::BasicBlock* withEnvDone = builder->GetInsertBlock();

    builder->SetInsertPoint(noEnvBlock);
    llvm::Value* withoutEnvCall = emitIndirectCall(calleePtr, nullptr);
    builder->CreateBr(mergeBlock);
    llvm::BasicBlock* withoutEnvDone = builder->GetInsertBlock();

    builder->SetInsertPoint(mergeBlock);
    Type* retType = callableLesmaType->getReturnType();
    if (retType != nullptr && retType->is(BaseType::TY_VOID)) {
      return nullptr;
    }
    llvm::PHINode* phi =
        builder->CreatePHI(withEnvCall->getType(), 2U, functionName + ".call.result");
    phi->addIncoming(withEnvCall, withEnvDone);
    phi->addIncoming(withoutEnvCall, withoutEnvDone);
    return phi;
  };

  llvm::Value* callInst = nullptr;
  if (symbol->getStoresFuncValuePair()) {
    llvm::Value* calleePtr = callableValue;
    callInst = emitIndirectCallWithPairAbi(calleePtr, loadedClosureEnv, loadedClosureUsesEnv);
  } else if (auto* func = llvm::dyn_cast<Function>(callableValue)) {
    llvm::Value* const envArgForCall =
        symbol->getClosureCalleeUsesEnvParameter() ? loadedClosureEnv : nullptr;
    if (envArgForCall != nullptr) {
      std::vector<llvm::Value*> withEnv;
      withEnv.push_back(envArgForCall);
      withEnv.insert(withEnv.end(), callParamsLLVM.begin(), callParamsLLVM.end());
      spillFuncValuePairArgs(func->getFunctionType(), withEnv);
      callInst = builder->CreateCall(func, withEnv);
    } else {
      spillFuncValuePairArgs(func->getFunctionType(), callParamsLLVM);
      callInst = builder->CreateCall(func, callParamsLLVM);
    }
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
  if (classSym != nullptr && classSym->getType()->is(BaseType::TY_CLASS)) {
    selfSymbol = selfSymbolTmp;
    auto out = std::make_unique<Value>("", classSym->getType(), classPtr);
    out->setArcOwnedValue(true);
    return out;
  }

  selfSymbol = selfSymbolTmp;
  Type* retLesma = callableLesmaType->getReturnType();
  auto callResult = std::make_unique<Value>("", retLesma, callInst);
  if (retLesma != nullptr && retLesma->is(BaseType::TY_FUNCTION)) {
    callResult->setStoresFuncValuePair(true);
    callResult->setCategory(ValueCategory::DIRECT_VALUE);
  }
  if (retLesma != nullptr && TypeUtils::containsArcManagedValue(retLesma)) {
    callResult->setArcOwnedValue(true);
  }
  return callResult;
}

auto Codegen::isBuiltinListBuiltinMethodName(const std::string& methodName) const -> bool {
  return OperatorUtils::isBuiltinListMethodName(methodName);
}

auto Codegen::classHasSingleBufferStorageField(lesma::Type* classTy) const -> bool {
  if (classTy == nullptr || !classTy->is(BaseType::TY_CLASS)) {
    return false;
  }
  auto fields = classTy->getFields();
  if (fields.size() != 1U) {
    return false;
  }
  return fields.front()->type != nullptr && fields.front()->type->is(BaseType::TY_ARRAY);
}

auto Codegen::callListMethodByName(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                                   lesma::Value* receiver, const std::string& methodName,
                                   const std::vector<lesma::Value*>& args,
                                   const std::vector<lesma::Type*>& explicitTypeArgs)
    -> std::unique_ptr<lesma::Value> {
  (void) explicitTypeArgs;
  lesma::Type* receiverType = receiver->getType();
  lesma::Type* listClassType = nullptr;
  lesma::Type* bufferType = nullptr;
  llvm::Value* bufferHandle = receiver->getLlvmValue();

  if (receiverType->is(BaseType::TY_ARRAY)) {
    bufferType = receiverType;
  } else {
    if (receiverType->is(BaseType::TY_PTR) && receiverType->getElementType() != nullptr) {
      receiverType = receiverType->getElementType();
    }
    if (receiverType->is(BaseType::TY_CLASS)) {
      if (!classHasSingleBufferStorageField(receiverType)) {
        throw CodegenError(span, "Function {} not in current scope.", methodName);
      }
      auto fields = receiverType->getFields();
      if (!fields.empty() && fields.front()->type != nullptr &&
          fields.front()->type->is(BaseType::TY_ARRAY)) {
        listClassType = receiverType;
        bufferType = fields.front()->type;
        unsigned const bufIdx = TypeUtils::classDataFieldStructIndex(listClassType, 0U);
        auto* storagePtr =
            builder->CreateStructGEP(cast<llvm::StructType>(getOrCreateLlvmType(listClassType)),
                                     receiver->getLlvmValue(), bufIdx, "list.storage.ptr");
        bufferHandle =
            builder->CreateLoad(getOrCreateLlvmType(bufferType), storagePtr, "list.storage");
      }
    }
  }
  if (bufferType == nullptr || bufferHandle == nullptr) {
    throw CodegenError(span, "Function {} not in current scope.", methodName);
  }

  if (methodName == "len") {
    auto* type = types.integer(64, true, builder->getInt64Ty());
    return std::make_unique<Value>("", type, emitListLength(bufferType, bufferHandle));
  }
  if (methodName == "clear") {
    if (bufferType->getElementType() != nullptr &&
        TypeUtils::containsArcManagedValue(bufferType->getElementType())) {
      llvm::Function* parentFunction = builder->GetInsertBlock()->getParent();
      auto* loopCond =
          llvm::BasicBlock::Create(theModule->getContext(), "list.clear.cond", parentFunction);
      auto* loopBody =
          llvm::BasicBlock::Create(theModule->getContext(), "list.clear.body", parentFunction);
      auto* loopInc =
          llvm::BasicBlock::Create(theModule->getContext(), "list.clear.inc", parentFunction);
      auto* releaseDone = llvm::BasicBlock::Create(theModule->getContext(),
                                                   "list.clear.release.done", parentFunction);
      auto* indexPtr = createAllocaInEntry(parentFunction, builder->getInt64Ty(), "list.clear.idx");
      builder->CreateStore(builder->getInt64(0), indexPtr);
      builder->CreateBr(loopCond);
      builder->SetInsertPoint(loopCond);
      auto* index = builder->CreateLoad(builder->getInt64Ty(), indexPtr);
      auto* length = emitListLength(bufferType, bufferHandle);
      builder->CreateCondBr(builder->CreateICmpSLT(index, length), loopBody, releaseDone);
      builder->SetInsertPoint(loopBody);
      auto* elementPtr = emitListElementPointer(span, bufferType, bufferHandle, index);
      auto* elementVal = builder->CreateLoad(getListStoredElementType(bufferType), elementPtr);
      emitReleaseLoadedValue(bufferType->getElementType(), elementVal, false);
      builder->CreateBr(loopInc);
      builder->SetInsertPoint(loopInc);
      builder->CreateStore(builder->CreateAdd(builder->CreateLoad(builder->getInt64Ty(), indexPtr),
                                              builder->getInt64(1)),
                           indexPtr);
      builder->CreateBr(loopCond);
      builder->SetInsertPoint(releaseDone);
    }
    auto* currentData = emitListDataPtr(bufferType, bufferHandle);
    llvm::Function* parentFunction = builder->GetInsertBlock()->getParent();
    auto* freeBlock =
        llvm::BasicBlock::Create(theModule->getContext(), "list.clear.free", parentFunction);
    auto* doneBlock =
        llvm::BasicBlock::Create(theModule->getContext(), "list.clear.done", parentFunction);
    builder->CreateCondBr(
        builder->CreateICmpNE(currentData, llvm::ConstantPointerNull::get(builder->getPtrTy())),
        freeBlock, doneBlock);
    builder->SetInsertPoint(freeBlock);
    emitFree(currentData);
    builder->CreateBr(doneBlock);
    builder->SetInsertPoint(doneBlock);
    emitStoreListDataPtr(bufferType, bufferHandle,
                         llvm::ConstantPointerNull::get(builder->getPtrTy()));
    emitStoreListLength(bufferType, bufferHandle, builder->getInt64(0));
    emitStoreListCapacity(bufferType, bufferHandle, builder->getInt64(0));
    return std::make_unique<Value>("", types.primitive(BaseType::TY_VOID, builder->getVoidTy()),
                                   nullptr);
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
    bool elementOwned = false;
    auto* storedElement = getListStoredElementValue(result, span, args[0],
                                                    bufferType->getElementType(), elementOwned);
    if (!elementOwned && TypeUtils::containsArcManagedValue(bufferType->getElementType())) {
      emitRetainLoadedValue(bufferType->getElementType(), storedElement,
                            args[0]->getStoresFuncValuePair());
    }
    builder->CreateStore(storedElement, elementPtr);
    emitStoreListLength(bufferType, bufferHandle, nextLength);
    return std::make_unique<Value>("", types.primitive(BaseType::TY_VOID, builder->getVoidTy()),
                                   nullptr);
  }
  if (methodName == "pop") {
    auto* length = emitListLength(bufferType, bufferHandle);
    std::vector<Type*> members = {bufferType->getElementType(),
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
    auto* emptyBlock =
        llvm::BasicBlock::Create(theModule->getContext(), "list.pop.empty", parentFunction);
    auto* valueBlock =
        llvm::BasicBlock::Create(theModule->getContext(), "list.pop.value", parentFunction);
    auto* mergeBlock =
        llvm::BasicBlock::Create(theModule->getContext(), "list.pop.merge", parentFunction);
    builder->CreateCondBr(builder->CreateICmpEQ(length, builder->getInt64(0)), emptyBlock,
                          valueBlock);

    builder->SetInsertPoint(emptyBlock);
    auto* nullType = types.primitive(BaseType::TY_NULL, builder->getPtrTy());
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
    emitStoreListLength(bufferType, bufferHandle, newLength);
    Value popped("", bufferType->getElementType(), poppedValue);
    if (TypeUtils::isFunctionType(bufferType->getElementType())) {
      popped.setStoresFuncValuePair(true);
      popped.setCategory(ValueCategory::DIRECT_VALUE);
    }
    // Moved out of the list (see the __buffer_pop intrinsic): wrapping must not retain it again.
    popped.setArcOwnedValue(TypeUtils::containsArcManagedValue(bufferType->getElementType()));
    auto poppedWrapped = cast(result, span, &popped, popType);
    if (TypeUtils::containsArcManagedValue(bufferType->getElementType()) &&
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
    if (TypeUtils::containsArcManagedValue(bufferType->getElementType())) {
      out->setArcOwnedValue(true);
    }
    return out;
  }
  if (methodName == "copy") {
    auto* copiedBuffer = emitListDeepCopy(result, bufferType, bufferHandle);
    if (listClassType == nullptr) {
      auto out = std::make_unique<Value>("", bufferType, copiedBuffer);
      out->setArcOwnedValue(true);
      return out;
    }
    auto* classLlvmType = getOrCreateLlvmType(listClassType);
    auto* classSize = builder->getInt64(
        theModule->getDataLayout().getTypeAllocSize(classLlvmType).getFixedValue());
    auto* classHandle =
        emitArcAlloc(classSize, getOrCreateArcDestroyFunction(listClassType), "list.copy.obj");
    emitInitClassVtablePointer(listClassType, classHandle);
    unsigned const copyBufIdx = TypeUtils::classDataFieldStructIndex(listClassType, 0U);
    auto* storagePtr = builder->CreateStructGEP(cast<llvm::StructType>(classLlvmType), classHandle,
                                                copyBufIdx, "list.copy.storage.ptr");
    builder->CreateStore(copiedBuffer, storagePtr);
    auto out = std::make_unique<Value>("", listClassType, classHandle);
    out->setArcOwnedValue(true);
    return out;
  }
  if (methodName == std::string{OperatorUtils::SUBSCRIPT_GET_NAME}) {
    if (args.size() != 1U) {
      throw CodegenError(span, "operator [] expects one argument");
    }
    auto* elementPtr =
        emitListElementPointer(span, bufferType, bufferHandle, args[0]->getLlvmValue());
    return std::make_unique<Value>(
        "", bufferType->getElementType(),
        builder->CreateLoad(getListStoredElementType(bufferType), elementPtr));
  }
  if (methodName == std::string{OperatorUtils::SUBSCRIPT_SET_NAME}) {
    if (args.size() != 2U) {
      throw CodegenError(span, "operator []= expects two arguments");
    }
    auto* elementPtr =
        emitListElementPointer(span, bufferType, bufferHandle, args[0]->getLlvmValue());
    bool elementOwned = false;
    auto* storedElement = getListStoredElementValue(result, span, args[1],
                                                    bufferType->getElementType(), elementOwned);
    if (!elementOwned && TypeUtils::containsArcManagedValue(bufferType->getElementType())) {
      emitRetainLoadedValue(bufferType->getElementType(), storedElement,
                            args[1]->getStoresFuncValuePair());
    }
    if (TypeUtils::containsArcManagedValue(bufferType->getElementType())) {
      auto* oldElement = builder->CreateLoad(getListStoredElementType(bufferType), elementPtr);
      emitReleaseLoadedValue(bufferType->getElementType(), oldElement, false);
    }
    builder->CreateStore(storedElement, elementPtr);
    return std::make_unique<Value>("", types.primitive(BaseType::TY_VOID, builder->getVoidTy()),
                                   nullptr);
  }

  throw CodegenError(span, "Function {} not in current scope.", methodName);
}

auto Codegen::emitUnionClassMethodDispatch(std::unique_ptr<lesma::Value>& result,
                                           llvm::SMRange span, lesma::Value* unionValue,
                                           const std::string& methodName,
                                           const std::vector<lesma::Value*>& args,
                                           const std::vector<lesma::Type*>& explicitTypeArgs)
    -> std::unique_ptr<lesma::Value> {
  if (!explicitTypeArgs.empty()) {
    throw CodegenError(span, "Explicit type arguments are not supported on union method calls");
  }
  lesma::Type* unionTy = unionValue->getType();
  if (unionTy == nullptr || !unionTy->is(BaseType::TY_UNION)) {
    throw CodegenError(span, "Internal error: union method dispatch without union type");
  }
  const std::vector<Type*>& members = unionTy->getUnionMembers();
  if (members.empty()) {
    throw CodegenError(span, "Internal error: empty union in method dispatch");
  }
  Type* mem0 = members[0];
  lesma::Type* selfPtr0 = types.pointerTo(mem0, builder->getPtrTy());
  std::vector<lesma::Type*> lookupParams;
  lookupParams.push_back(selfPtr0);
  for (lesma::Value* arg : args) {
    Type* t = arg->getType();
    if (t != nullptr && t->is(BaseType::TY_CLASS)) {
      t = types.pointerTo(t, builder->getPtrTy());
    }
    lookupParams.push_back(t);
  }
  lesma::Value* probeMeth = scope->lookupFunction(methodName, lookupParams);
  if (probeMeth == nullptr || probeMeth->getType() == nullptr ||
      !probeMeth->getType()->is(BaseType::TY_FUNCTION)) {
    throw CodegenError(span, "Internal error: could not resolve union method '{}'", methodName);
  }
  lesma::Type* commonRetTy = probeMeth->getType()->getReturnType();

  llvm::Function* parent = builder->GetInsertBlock()->getParent();
  llvm::Type* st = getOrCreateLlvmType(unionTy);
  auto* structTy = llvm::cast<llvm::StructType>(st);
  llvm::Value* uv = unionValue->getLlvmValue();
  llvm::Value* unionPtr = nullptr;
  if (uv->getType()->isPointerTy()) {
    unionPtr = uv;
  } else {
    llvm::AllocaInst* tmpSlot = createAllocaInEntry(parent, structTy, "union.class.dispatch.slot");
    builder->CreateStore(uv, tmpSlot);
    unionPtr = tmpSlot;
  }

  llvm::Value* tagPtr = builder->CreateStructGEP(structTy, unionPtr, 0U, "union.dispatch.tag.ptr");
  llvm::Type* tagTy = getOrCreateUnionTagLlvmType(unionTy);
  llvm::Value* tagVal = builder->CreateLoad(tagTy, tagPtr, "union.dispatch.tag");

  llvm::BasicBlock* mergeBB =
      llvm::BasicBlock::Create(theModule->getContext(), "union.m.merge", parent);
  llvm::BasicBlock* defBB =
      llvm::BasicBlock::Create(theModule->getContext(), "union.m.bad", parent);

  llvm::SwitchInst* sw =
      builder->CreateSwitch(tagVal, defBB, static_cast<unsigned>(members.size()));
  builder->SetInsertPoint(defBB);
  builder->CreateUnreachable();

  std::vector<llvm::Value*> phiVals;
  std::vector<llvm::BasicBlock*> phiBBs;
  for (unsigned i = 0; i < members.size(); ++i) {
    llvm::BasicBlock* caseBB =
        llvm::BasicBlock::Create(theModule->getContext(), "union.m.case", parent);
    sw->addCase(llvm::cast<llvm::ConstantInt>(llvm::ConstantInt::get(tagTy, i)), caseBB);
    builder->SetInsertPoint(caseBB);
    llvm::Value* payloadVal = emitUnionPayloadLoadFromSlot(unionPtr, unionTy, members[i]);
    auto recv = std::make_unique<lesma::Value>("", members[i], payloadVal);
    std::unique_ptr<lesma::Value> out =
        callMethodByName(result, span, recv.get(), methodName, args, explicitTypeArgs);
    llvm::BasicBlock* currentBB = builder->GetInsertBlock();
    if (currentBB == nullptr) {
      currentBB = caseBB;
    }
    builder->SetInsertPoint(currentBB);
    if (commonRetTy != nullptr && commonRetTy->is(BaseType::TY_VOID)) {
      builder->CreateBr(mergeBB);
    } else {
      llvm::Value* rv = out->getLlvmValue();
      builder->CreateBr(mergeBB);
      phiVals.push_back(rv);
      phiBBs.push_back(currentBB);
    }
  }

  builder->SetInsertPoint(mergeBB);
  if (commonRetTy != nullptr && commonRetTy->is(BaseType::TY_VOID)) {
    return std::make_unique<lesma::Value>(
        "", types.primitive(BaseType::TY_VOID, builder->getVoidTy()), nullptr);
  }
  getOrCreateLlvmType(commonRetTy);
  llvm::Type* retLt = commonRetTy->getLlvmType();
  llvm::PHINode* phi =
      builder->CreatePHI(retLt, static_cast<unsigned>(phiVals.size()), "union.m.phi");
  for (unsigned j = 0; j < phiVals.size(); ++j) {
    phi->addIncoming(phiVals[j], phiBBs[j]);
  }
  auto out = std::make_unique<lesma::Value>("", commonRetTy, phi);
  if (commonRetTy != nullptr && TypeUtils::containsArcManagedValue(commonRetTy)) {
    out->setArcOwnedValue(true);
  }
  return out;
}

auto Codegen::callMethodByName(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                               lesma::Value* receiver, const std::string& methodName,
                               const std::vector<lesma::Value*>& args,
                               const std::vector<lesma::Type*>& explicitTypeArgs,
                               lesma::Value* resolvedCallee, const FuncCall* callSiteForGenericEnv)
    -> std::unique_ptr<lesma::Value> {
  if (receiver->getType()->is(BaseType::TY_ARRAY)) {
    return callListMethodByName(result, span, receiver, methodName, args, explicitTypeArgs);
  }

  lesma::Type* receiverType = receiver->getType();
  if (receiverType->is(BaseType::TY_PTR) && receiverType->getElementType() != nullptr) {
    receiverType = receiverType->getElementType();
  }
  if (receiverType->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
    return callExistentialMethod(span, receiver, methodName, args, explicitTypeArgs);
  }
  if (receiverType->is(BaseType::TY_CLASS) && classHasSingleBufferStorageField(receiverType) &&
      isBuiltinListBuiltinMethodName(methodName)) {
    auto listResult =
        callListMethodByName(result, span, receiver, methodName, args, explicitTypeArgs);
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
  bool emittedEnumMonomorph = false;
  if (receiverType->is(BaseType::TY_ENUM) && !receiverType->getGenericParams().empty()) {
    if (!specializedClassTypeEnvs.contains(receiverType) && callSiteForGenericEnv != nullptr &&
        !callSiteForGenericEnv->getGenericBindingEnv().empty()) {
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
    Type* templateType = receiverType;
    if (auto it = specializedClassTemplateOf.find(receiverType);
        it != specializedClassTemplateOf.end()) {
      templateType = it->second;
    }
    const Enum* templateAst = nullptr;
    if (auto it = codegenEnumAstByType.find(templateType); it != codegenEnumAstByType.end()) {
      templateAst = it->second;
    }
    if (templateAst == nullptr && !templateType->getDisplayName().empty()) {
      auto it = codegenEnumAstByDisplayName.find(templateType->getDisplayName());
      if (it != codegenEnumAstByDisplayName.end()) {
        templateAst = it->second;
      }
    }
    if (templateAst == nullptr) {
      std::string nominalName = templateType->getDisplayName();
      if (nominalName.empty()) {
        nominalName = receiverType->getDisplayName();
      }
      if (!nominalName.empty()) {
        if (size_t anglePos = nominalName.find('<'); anglePos != std::string::npos) {
          nominalName = nominalName.substr(0, anglePos);
        }
        if (auto it = genericEnums.find(nominalName); it != genericEnums.end()) {
          templateAst = it->second;
        }
      }
    }
    if (templateAst != nullptr) {
      emitEnumMonomorph(receiverType, templateAst);
      emittedEnumMonomorph = true;
    }
  }
  auto* cls = receiverType->is(BaseType::TY_CLASS) ? lookupClassStructSymbol(result, receiverType)
                                                   : nullptr;
  if (receiverType->is(BaseType::TY_CLASS) && cls == nullptr) {
    throw CodegenError(span, "Cannot find related class {}",
                       receiverType->getDisplayName().empty() ? "(unknown)"
                                                              : receiverType->getDisplayName());
  }
  Type* canonicalReceiverType = receiverType;
  if (receiverType->is(BaseType::TY_CLASS) && cls != nullptr && cls->getType() != nullptr) {
    canonicalReceiverType = cls->getType();
  }
  const auto* receiverClassEnv = specializedNominalEnvFor(result, receiverType);
  std::vector<std::pair<std::string, lesma::Type*>> receiverGenericBindingsStorage;
  const std::vector<std::pair<std::string, lesma::Type*>>* callSiteGenericBindings =
      (callSiteForGenericEnv != nullptr && !callSiteForGenericEnv->getGenericBindingEnv().empty())
          ? &callSiteForGenericEnv->getGenericBindingEnv()
          : nullptr;
  std::optional<size_t> const requiredGenericArity =
      callSiteForGenericEnv != nullptr && !callSiteForGenericEnv->getExplicitTypeArgs().empty()
          ? std::optional<size_t>(callSiteForGenericEnv->getExplicitTypeArgs().size())
          : std::nullopt;
  if (callSiteGenericBindings == nullptr && receiverClassEnv != nullptr) {
    receiverGenericBindingsStorage.reserve(receiverClassEnv->size());
    for (const auto& [name, type] : *receiverClassEnv) {
      receiverGenericBindingsStorage.emplace_back(name, type);
    }
    callSiteGenericBindings = &receiverGenericBindingsStorage;
  }
  auto* savedSelfSymbol = selfSymbol;
  std::vector<lesma::Type*> paramTypes;
  std::vector<llvm::Value*> paramsLLVM;
  lesma::Value* receiverForCall = receiver;
  std::unique_ptr<lesma::Value> receiverAdapter;
  lesma::Value* directMethod = nullptr;
  auto preferImportedMethodWithBody = [&](lesma::Value* candidate,
                                          Type* declaredInClass = nullptr) -> lesma::Value* {
    if (candidate != nullptr && candidate->getLlvmValue() != nullptr) {
      return candidate;
    }
    for (const auto& importedScope : *importedScopes) {
      if (importedScope == nullptr) {
        continue;
      }
      Value* importedMethod =
          importedScope->lookupFunction(methodName, paramTypes, FunctionLookupKind::VALUE, nullptr,
                                        declaredInClass, requiredGenericArity);
      if (importedMethod != nullptr && importedMethod->getLlvmValue() != nullptr) {
        return importedMethod;
      }
    }
    return candidate;
  };
  bool const staticCall = receiver->getCategory() == ValueCategory::TYPE_SYMBOL;
  Type* requiredDeclaredInClass =
      staticCall && canonicalReceiverType->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM})
          ? canonicalReceiverType
          : nullptr;
  if (staticCall) {
    for (auto* arg : args) {
      appendCallableArgument(arg, paramTypes, paramsLLVM);
    }
    if (emittedEnumMonomorph && receiverType->is(BaseType::TY_ENUM)) {
      if (Value* specializedMethod =
              scope->lookupFunction(methodName, paramTypes, FunctionLookupKind::VALUE, nullptr,
                                    requiredDeclaredInClass, requiredGenericArity);
          specializedMethod != nullptr) {
        directMethod = specializedMethod;
      }
    }
    if (directMethod == nullptr || directMethod->getLlvmValue() == nullptr) {
      directMethod = scope->lookupFunction(methodName, paramTypes, FunctionLookupKind::VALUE,
                                           nullptr, requiredDeclaredInClass, requiredGenericArity);
      directMethod = preferImportedMethodWithBody(directMethod, requiredDeclaredInClass);
    }
  } else {
    // Adapt imported/aliased class pointers to the canonical method-owning class type for overload
    // lookup only; the underlying LLVM pointer value is unchanged.
    receiverForCall = receiver;
    if (receiverType->is(BaseType::TY_CLASS) && receiver->getType()->is(BaseType::TY_PTR) &&
        receiver->getType()->getElementType() != nullptr) {
      lesma::Type* elemTy = receiver->getType()->getElementType();
      if (Value* structSym = lookupClassStructSymbol(result, elemTy);
          structSym != nullptr && structSym->getType() != nullptr &&
          structSym->getType() != elemTy) {
        lesma::Type* specClassTy = structSym->getType();
        lesma::Type* ptrToSpec = types.pointerTo(specClassTy, builder->getPtrTy());
        receiverAdapter = std::make_unique<lesma::Value>("", ptrToSpec, receiver->getLlvmValue());
        receiverForCall = receiverAdapter.get();
      }
    }
    appendCallableArgument(receiverForCall, paramTypes, paramsLLVM);
    for (auto* arg : args) {
      appendCallableArgument(arg, paramTypes, paramsLLVM);
    }
    directMethod = scope->lookupFunction(methodName, paramTypes, FunctionLookupKind::VALUE, nullptr,
                                         nullptr, requiredGenericArity);
    // A free function whose first parameter has the receiver's type also matches (`split(a, b)`
    // for `a.split(b)`): look among the receiver class's members first.
    if (directMethod != nullptr &&
        directMethod->getDeclarationKind() != ValueDeclarationKind::METHOD &&
        canonicalReceiverType->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM})) {
      for (Type* owner = canonicalReceiverType; owner != nullptr;
           owner = owner->getClassSuperclass()) {
        if (Value* member = scope->lookupFunction(methodName, paramTypes, FunctionLookupKind::VALUE,
                                                  nullptr, owner, requiredGenericArity);
            member != nullptr) {
          directMethod = member;
          break;
        }
      }
    }
    directMethod = preferImportedMethodWithBody(directMethod);
  }
  if (emittedEnumMonomorph && receiverType->is(BaseType::TY_ENUM) &&
      (directMethod == nullptr || directMethod->getLlvmValue() == nullptr)) {
    if (Value* specializedMethod =
            scope->lookupFunction(methodName, paramTypes, FunctionLookupKind::VALUE, nullptr,
                                  requiredDeclaredInClass, requiredGenericArity);
        specializedMethod != nullptr) {
      directMethod = specializedMethod;
    }
  }
  if (requiredGenericArity.has_value() && resolvedCallee != nullptr &&
      resolvedCallee->getType() != nullptr &&
      resolvedCallee->getType()->getGenericParams().size() == requiredGenericArity.value()) {
    const bool directMethodHasWrongGenericArity =
        directMethod == nullptr || directMethod->getType() == nullptr ||
        directMethod->getType()->getGenericParams().size() != requiredGenericArity.value();
    if (directMethodHasWrongGenericArity) {
      directMethod = nullptr;
      Value* methodOwner = cls;
      if (methodOwner == nullptr && staticCall && receiverType->is(BaseType::TY_ENUM)) {
        methodOwner = receiver;
      }
      if (methodOwner != nullptr) {
        if (auto* methodMap = this->genericMethodMapForSelf(genericMethods, methodOwner);
            methodMap != nullptr) {
          if (auto mit = methodMap->find(methodName); mit != methodMap->end()) {
            const FuncDecl* templateDecl = mit->second;
            std::vector<std::string> genericNames = templateDecl->getGenericParams();
            std::unordered_map<std::string, Type*> bindingEnv;
            if (callSiteGenericBindings != nullptr) {
              for (const auto& [name, type] : *callSiteGenericBindings) {
                bindingEnv[name] = type;
              }
            }
            directMethod =
                specializeFunction(result, templateDecl, paramTypes, genericNames, explicitTypeArgs,
                                   bindingEnv.empty() ? nullptr : &bindingEnv);
          }
        }
      }
    }
  }
  if (directMethod != nullptr && directMethod->getLlvmValue() != nullptr) {
    // Method symbols may retain template types with TY_GENERIC; call sites are not inside
    // defineFunction(result), so currentGenericTypes is often empty. Prefer the env recorded for
    // this specialization, else the receiver’s class env, else the FuncCall’s binding list (static
    // generic methods), so getOrCreateLlvmType / return substitution see concrete `T`.
    auto savedGenerics = currentGenericTypes;
    if (auto genIt = specializationEnvs.find(directMethod); genIt != specializationEnvs.end()) {
      currentGenericTypes = genIt->second;
    } else if (receiverClassEnv != nullptr) {
      currentGenericTypes = *receiverClassEnv;
    } else if (callSiteGenericBindings != nullptr) {
      currentGenericTypes.clear();
      for (const auto& binding : *callSiteGenericBindings) {
        currentGenericTypes[binding.first] = binding.second;
      }
    }
    try {
      if (staticCall && receiverType->is(BaseType::TY_ENUM)) {
        int const variantIndex = TypeUtils::findIndexInEnumVariants(receiverType, methodName);
        if (variantIndex >= 0) {
          Type* enumCtorType = receiverType;
          if (!currentGenericTypes.empty() && typeContainsUnboundGeneric(enumCtorType)) {
            enumCtorType = substituteTypeForSpecializationEnv(enumCtorType, currentGenericTypes);
          }
          currentGenericTypes = std::move(savedGenerics);
          return emitEnumConstructValue(result, span, enumCtorType,
                                        static_cast<unsigned>(variantIndex), args);
        }
      }
      std::vector<llvm::Value*> finalParams;
      auto fields = directMethod->getType()->getFields();
      finalParams.reserve(paramsLLVM.size());
      // Which parameters reached the callee as the value itself (no conversion that took over
      // ownership, e.g. boxing into a union): those owned temporaries are released after the call.
      std::vector<bool> passedAsIs(paramsLLVM.size(), false);
      std::vector<std::unique_ptr<Value>> convertedTemps;
      for (size_t i = 0; i < paramsLLVM.size(); ++i) {
        auto paramVal = std::make_unique<Value>("", paramTypes[i], paramsLLVM[i]);
        auto castVal = cast(result, span, paramVal.get(), fields[i]->type);
        passedAsIs[i] = castVal->getLlvmValue() == paramsLLVM[i];
        finalParams.push_back(castVal->getLlvmValue());
        if (!passedAsIs[i] && castVal->getArcOwnedValue()) {
          convertedTemps.push_back(std::move(castVal)); // retained by the conversion
        }
      }
      // Trailing parameters the call left out take their defaults, as for free functions.
      for (size_t i = paramsLLVM.size(); i < fields.size(); ++i) {
        finalParams.push_back(
            emitDefaultArgument(result, span, fields[i], methodName, convertedTemps));
      }
      lesma::Type* returnTy = directMethod->getType()->getReturnType();
      if (returnTy != nullptr && !currentGenericTypes.empty() &&
          typeContainsUnboundGeneric(returnTy)) {
        returnTy = substituteTypeForSpecializationEnv(returnTy, currentGenericTypes);
      }
      if (returnTy != nullptr) {
        getOrCreateLlvmType(returnTy);
      }
      selfSymbol = savedSelfSymbol;
      llvm::Function* directFn = llvm::cast<Function>(directMethod->getLlvmValue());
      if (directFn->getParent() != theModule.get()) {
        if (llvm::Function* localFn = theModule->getFunction(directFn->getName())) {
          directFn = localFn;
        } else {
          directFn = llvm::Function::Create(directFn->getFunctionType(), directFn->getLinkage(),
                                            directFn->getName(), *theModule);
        }
      }
      llvm::Value* callResult = nullptr;
      const auto& vtOrder = receiverType->getClassVtableMethodOrder();
      std::string const methodKey = makeResolvedCallableKey(directMethod);
      unsigned vtableSlot = ~0U;
      for (size_t i = 0; i < vtOrder.size(); ++i) {
        if (vtOrder[i] == methodKey) {
          vtableSlot = static_cast<unsigned>(i);
          break;
        }
      }
      unsigned vtableArrayLen = static_cast<unsigned>(vtOrder.size());
      const bool canUseVirtual = receiverType->is(BaseType::TY_CLASS) && methodName != "new" &&
                                 vtableSlot != ~0U && !vtOrder.empty() &&
                                 vtableSlot < vtableArrayLen &&
                                 (receiverType->getClassSuperclass() != nullptr ||
                                  receiverType->getClassHasDerivedClass()) &&
                                 !directMethod->isStaticMethod();
      if (canUseVirtual) {
        llvm::Type* const ptrTy = builder->getPtrTy();
        auto* st = llvm::cast<llvm::StructType>(getOrCreateLlvmType(receiverType));
        llvm::Value* recvPtr = receiverForCall->getLlvmValue();
        llvm::Value* vtablePtrAddr = builder->CreateStructGEP(st, recvPtr, 0, "vtable.ptr.ptr");
        llvm::Value* vtablePtr = builder->CreateLoad(ptrTy, vtablePtrAddr, "vtable.ptr");
        // Objects of a class that had no subclass where they were constructed (another module)
        // carry no vtable (emitInitClassVtablePointer): use the static type's.
        if (llvm::GlobalVariable* staticVtable = getOrEmitClassVtableGlobal(receiverType, nullptr);
            staticVtable != nullptr) {
          vtablePtr = builder->CreateSelect(builder->CreateIsNull(vtablePtr, "vtable.missing"),
                                            staticVtable, vtablePtr, "vtable.ptr.or.static");
        }
        auto* arrTy = llvm::ArrayType::get(ptrTy, vtableArrayLen);
        llvm::Value* fnPtrSlot = builder->CreateGEP(
            arrTy, vtablePtr, {builder->getInt64(0), builder->getInt64(vtableSlot)}, "vt.fn.ptr");
        llvm::Value* fnPtrVal = builder->CreateLoad(ptrTy, fnPtrSlot, "vt.fn");
        auto* calleeFn = llvm::cast<llvm::Function>(directMethod->getLlvmValue());
        llvm::FunctionType* ft = calleeFn->getFunctionType();
        llvm::Value* useVirtual = builder->CreateIsNotNull(fnPtrVal, "vt.fn.has.target");
        llvm::Value* directFnPtr = builder->CreateBitCast(directFn, ptrTy, "direct.fn.ptr");
        llvm::Value* selectedFnPtr =
            builder->CreateSelect(useVirtual, fnPtrVal, directFnPtr, "dispatch.fn.ptr");
        llvm::Value* callee = builder->CreateBitCast(selectedFnPtr, calleeFn->getType());
        spillFuncValuePairArgs(ft, finalParams);
        callResult = builder->CreateCall(llvm::FunctionCallee(ft, callee), finalParams);
      } else {
        spillFuncValuePairArgs(directFn->getFunctionType(), finalParams);
        callResult = builder->CreateCall(directFn, finalParams);
      }
      currentGenericTypes = std::move(savedGenerics);
      auto methodResult = std::make_unique<Value>("", returnTy, callResult);
      // Calls return +1 (a borrowed return is retained in the callee), as genFuncCall marks for
      // functions: without this, binding a method result retained it again and a discarded one
      // was never released.
      if (returnTy != nullptr && TypeUtils::containsArcManagedValue(returnTy)) {
        methodResult->setArcOwnedValue(true);
      }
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
      if (!staticCall && !passedAsIs.empty() && passedAsIs[0] &&
          !TypeUtils::mayBorrowRawStorage(returnTy)) {
        releaseOwnedTemporary(receiver);
      }
      return methodResult;
    } catch (...) {
      currentGenericTypes = std::move(savedGenerics);
      throw;
    }
  }
  selfSymbol = cls;
  auto resultValue =
      callNamedFunction(result, span, methodName, paramTypes, paramsLLVM, explicitTypeArgs,
                        resolvedCallee, nullptr, callSiteGenericBindings);
  selfSymbol = savedSelfSymbol;
  return resultValue;
}

auto Codegen::genFuncCall(std::unique_ptr<lesma::Value>& result, const FuncCall* node,
                          const std::vector<lesma::Value*>& extraParams = {})
    -> std::unique_ptr<lesma::Value> {
  std::vector<lesma::Type*> paramTypes;
  std::vector<llvm::Value*> paramsLLVM;
  std::vector<lesma::Type*> explicitTypeArgs;
  // `m.Item(3)`: this call (not those in its arguments) names module m's class.
  SymbolTable* const qualifiedScope = std::exchange(moduleQualifiedCallScope, nullptr);

  for (auto* arg : extraParams) {
    appendCallableArgument(arg, paramTypes, paramsLLVM);
  }

  std::vector<std::unique_ptr<lesma::Value>> posArgStorage;
  std::vector<lesma::Value*> posArgs;
  evaluateCallArgValues(result, node, posArgStorage, posArgs);
  for (auto* arg : posArgs) {
    appendCallableArgument(arg, paramTypes, paramsLLVM);
  }

  evaluateCallExplicitTypeArgs(result, node, explicitTypeArgs);

  if (Type* contextualEnum = node->getContextualEnumMonomorph(); contextualEnum != nullptr) {
    Type* enumType = contextualEnum;
    if (currentFunction != nullptr && currentFunction->getType() != nullptr &&
        currentFunction->getType()->getReturnType() != nullptr) {
      Type* declaredReturn = currentFunction->getType()->getReturnType();
      Type* declaredShape = declaredReturn;
      if (declaredShape->is(BaseType::TY_PTR) && declaredShape->getElementType() != nullptr) {
        declaredShape = declaredShape->getElementType();
      }
      Type* contextualShape = enumType;
      if (contextualShape->is(BaseType::TY_PTR) && contextualShape->getElementType() != nullptr) {
        contextualShape = contextualShape->getElementType();
      }
      Type* declaredTemplate = declaredShape;
      if (auto it = specializedClassTemplateOf.find(declaredShape);
          it != specializedClassTemplateOf.end()) {
        declaredTemplate = it->second;
      }
      Type* contextualTemplate = contextualShape;
      if (auto it = specializedClassTemplateOf.find(contextualShape);
          it != specializedClassTemplateOf.end()) {
        contextualTemplate = it->second;
      }
      if (declaredShape->is(BaseType::TY_ENUM) && contextualShape->is(BaseType::TY_ENUM) &&
          declaredTemplate->isEqual(contextualTemplate)) {
        enumType = declaredShape;
      }
    }
    if (enumType->is(BaseType::TY_PTR) && enumType->getElementType() != nullptr) {
      enumType = enumType->getElementType();
    }
    if (enumType->is(BaseType::TY_ENUM)) {
      Type* enumTemplate = enumType;
      if (auto it = specializedClassTemplateOf.find(enumType);
          it != specializedClassTemplateOf.end()) {
        enumTemplate = it->second;
      }
      const Enum* enumAst = nullptr;
      if (auto it = codegenEnumAstByType.find(enumTemplate); it != codegenEnumAstByType.end()) {
        enumAst = it->second;
      } else if (auto it = codegenEnumAstByDisplayName.find(enumTemplate->getDisplayName());
                 it != codegenEnumAstByDisplayName.end()) {
        enumAst = it->second;
      }
      if (enumAst != nullptr && enumType != enumTemplate) {
        emitEnumMonomorph(enumType, enumAst);
      }
      int const variantIndex = TypeUtils::findIndexInEnumVariants(enumType, node->getName());
      if (variantIndex >= 0) {
        std::vector<std::unique_ptr<lesma::Value>> payloadStorage;
        std::vector<lesma::Value*> payloadValues;
        payloadStorage.reserve(posArgs.size());
        payloadValues.reserve(posArgs.size());
        for (auto* arg : posArgs) {
          payloadStorage.push_back(std::make_unique<lesma::Value>(*arg));
          payloadValues.push_back(payloadStorage.back().get());
        }
        return emitEnumConstructValue(result, node->getSpan(), enumType,
                                      static_cast<unsigned>(variantIndex), payloadValues);
      }
    }
  }

  setDebugLoc(node->getSpan());
  if (node->isFromAsyncSyntax() && posArgs.size() == 1U && paramsLLVM.size() == 1U) {
    if (node->getName() == "__coro_begin") {
      emitCoroutineBegin(node->getSpan(), posArgs.front(), paramsLLVM.front());
      return std::make_unique<Value>("", types.primitive(BaseType::TY_VOID, builder->getVoidTy()),
                                     nullptr);
    }
    if (node->getName() == "__coro_await") {
      return emitCoroutineAwait(node->getSpan(), posArgs.front(), paramsLLVM.front());
    }
  }
  if (isListIntrinsicName(node->getName())) {
    return genListIntrinsicCall(result, node, paramTypes, paramsLLVM);
  }
  lastCalledFunctionSymbol = nullptr;
  moduleQualifiedCallScope = qualifiedScope;
  auto callResult = callNamedFunction(
      result, node->getSpan(), node->getName(), paramTypes, paramsLLVM, explicitTypeArgs,
      node->getResolvedSymbol(), node->getAllocatedClassMonomorph(), &node->getGenericBindingEnv());
  emitReleaseOwnedCallArgs(posArgs,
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
  SymbolTable* const outer = scope;
  scope = outer->createChildBlock("call_expr");
  auto binding =
      std::make_unique<Value>(node->bindingName(), callee->getType(), callee->getLlvmValue());
  binding->setCategory(callee->getLlvmValue()->getType()->isPointerTy()
                           ? ValueCategory::ADDRESSABLE_STORAGE
                           : ValueCategory::DIRECT_VALUE);
  binding->setDeclarationKind(ValueDeclarationKind::VARIABLE);
  binding->setStoresFuncValuePair(true);
  binding->setClosureCalleeUsesEnvParameter(callee->getClosureCalleeUsesEnvParameter());
  scope->insertSymbol(std::move(binding));
  try {
    result = genFuncCall(result, node->getCall(), {});
  } catch (...) {
    scope = outer;
    throw;
  }
  scope = outer;
  releaseOwnedTemporary(callee.get());
  return result;
}
