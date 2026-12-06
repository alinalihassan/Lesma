// Typechecker: function, method, constructor and list-builtin calls, member access and overloads.
#include <algorithm>
#include <filesystem>
#include <memory>
#include <optional>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/SMLoc.h"
#include "llvm/Support/SourceMgr.h"

#include "Typechecker.h"
#include "fmt/format.h"
#include "nameof.hpp"

#include "liblesma/AST/AST.h"
#include "liblesma/Common/IntegerLiteralParse.h"
#include "liblesma/Common/OperatorUtils.h"
#include "liblesma/Common/Stdlib.h"
#include "liblesma/Common/TypeCheckError.h"
#include "liblesma/Common/Utils.h"
#include "liblesma/Driver/AnalysisDiagnostic.h"
#include "liblesma/Frontend/Lexer.h"
#include "liblesma/Frontend/Parser.h"
#include "liblesma/Symbol/TypeUtils.h"
#include "liblesma/Token/TokenType.h"

namespace lesma {

auto Typechecker::resolveMethodWithTraitEnv(Type* baseType, const std::string& methodName,
                                            const std::vector<Type*>& argTypes, llvm::SMRange span)
    -> ResolvedMethodCallInfo {
  if (baseType == nullptr) {
    return {};
  }
  Type* base = baseType;
  if (base->is(BaseType::TY_PTR) && base->getElementType() != nullptr) {
    base = base->getElementType();
  }
  if (base->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
    const std::string traitKey = traitExistentialBaseName(base->getDisplayName());
    auto trIt = traitMethodSignatures.find(traitKey);
    if (trIt == traitMethodSignatures.end()) {
      return {};
    }
    auto methIt = trIt->second.find(methodName);
    if (methIt == trIt->second.end() || methIt->second.empty()) {
      return {};
    }
    Type* selfType = base->is(BaseType::TY_PTR) ? base : types.pointerTo(base);
    std::vector<Type*> methodArgTypes = {selfType};
    for (Type* argType : argTypes) {
      methodArgTypes.push_back(typeAsPtrIfClassForOverload(argType));
    }
    Type* matched = selectBestFunctionTypeMatch(methIt->second, methodArgTypes);
    if (matched == nullptr) {
      return {};
    }
    Type* ret = matched->getReturnType();
    if (auto envIt = specializedTraitExistentialEnv.find(base);
        envIt != specializedTraitExistentialEnv.end() && ret != nullptr) {
      ret = substituteInType(ret, envIt->second);
    }
    return {ret, nullptr, {}};
  }
  if (!base->is(BaseType::TY_CLASS) && !base->is(BaseType::TY_ENUM)) {
    return {};
  }

  Type* receiverForLookup = base;
  if (auto templateIt = specializedTypeToTemplate.find(base);
      templateIt != specializedTypeToTemplate.end()) {
    receiverForLookup = templateIt->second;
  }
  Type* selfType = receiverForLookup->is(BaseType::TY_PTR) ? receiverForLookup
                                                           : types.pointerTo(receiverForLookup);
  std::vector<Type*> methodArgTypes = {selfType};
  for (Type* argType : argTypes) {
    methodArgTypes.push_back(typeAsPtrIfClassForOverload(argType));
  }

  std::unordered_map<std::string, Type*> methodTypeEnv;
  if (auto specializedIt = specializedTypeEnv.find(base);
      specializedIt != specializedTypeEnv.end()) {
    methodTypeEnv = specializedIt->second;
  }

  bool importedMethod = false;
  Value* method = scope->lookupFunction(methodName, methodArgTypes);
  if (method == nullptr) {
    for (auto& [_, cachedModule] : importedModuleCache) {
      if (cachedModule == nullptr || cachedModule->rootScope == nullptr) {
        continue;
      }
      method = cachedModule->rootScope->lookupFunction(methodName, methodArgTypes);
      if (method != nullptr) {
        importedMethod = true;
        break;
      }
    }
  }
  if (method == nullptr || !method->getType()->is(BaseType::TY_FUNCTION)) {
    return {};
  }

  enforcePrivateMemberReadable(span, method);

  auto* methodType = method->getType();
  auto fields = methodType->getFields();
  std::unordered_map<std::string, Type*> inferredFromArgs;
  for (size_t i = 0; i < fields.size() && i < methodArgTypes.size(); ++i) {
    inferGenericBindings(fields[i]->type, methodArgTypes[i], inferredFromArgs, span);
  }
  mergeInferredGenericBindings(methodTypeEnv, inferredFromArgs, span);
  Type* retType = methodType->getReturnType();
  if (!methodTypeEnv.empty() && retType != nullptr) {
    retType = substituteInType(retType, methodTypeEnv);
  }

  std::unordered_map<std::string, Type*> traitBoundSubs = methodTypeEnv;

  if (method->getDeclarationKind() == ValueDeclarationKind::METHOD ||
      method->getDeclarationKind() == ValueDeclarationKind::FUNCTION) {
    method->setUsed(true);
  }
  if (importedMethod && retType != nullptr) {
    retType = materializeImportedType(retType);
  }
  return {retType, method, std::move(traitBoundSubs)};
}

auto Typechecker::resolveMethodReturnType(Type* baseType, const std::string& methodName,
                                          const std::vector<Type*>& argTypes, llvm::SMRange span)
    -> Type* {
  return resolveMethodWithTraitEnv(baseType, methodName, argTypes, span).returnType;
}

auto Typechecker::isMutableListReceiver(std::unique_ptr<lesma::Value>& result,
                                        const Expression* expr) -> bool {
  if (expr == nullptr) {
    return true;
  }
  if (auto const* lit = llvm::dyn_cast_if_present<Literal>(expr)) {
    if (lit->getType() != TokenType::IDENTIFIER) {
      return true;
    }
    return !bindingForbidsContentMutation(scope->lookup(lit->getValue()));
  }
  if (auto const* sub = llvm::dyn_cast_if_present<SubscriptOp>(expr)) {
    return isMutableListReceiver(result, sub->getLeft());
  }
  if (auto const* dot = llvm::dyn_cast_if_present<DotOp>(expr)) {
    auto const* rightLit = llvm::dyn_cast_if_present<Literal>(dot->getRight());
    if (rightLit == nullptr || rightLit->getType() != TokenType::IDENTIFIER) {
      return true;
    }
    std::unique_ptr<Value> savedResult = std::move(result);
    try {
      result = dot->getLeft()->accept(*this);
    } catch (...) {
      result = std::move(savedResult);
      throw;
    }
    Type* base = result != nullptr ? result->getType() : nullptr;
    result = std::move(savedResult);
    if (base == nullptr) {
      return true;
    }
    if (base->is(BaseType::TY_PTR) && base->getElementType() != nullptr) {
      base = base->getElementType();
    }
    Field* field = TypeUtils::findFieldInFields(base, rightLit->getValue());
    if (field == nullptr) {
      return true;
    }
    Value* decl = field->getDeclarationSymbol();
    if (decl == nullptr) {
      return true;
    }
    return decl->getMutability();
  }
  return true;
}

auto Typechecker::isMutatingListFunction(const std::string& functionName) const -> bool {
  return functionName == "push" || functionName == "clear" || functionName == "pop";
}

auto Typechecker::isListIntrinsicName(const std::string& functionName) const -> bool {
  return functionName == "__buffer_new" || functionName == "__buffer_len" ||
         functionName == "__buffer_push" || functionName == "__buffer_pop" ||
         functionName == "__buffer_clear" || functionName == "__buffer_copy" ||
         functionName == "__buffer_get" || functionName == "__buffer_set" ||
         functionName == "__cstr_byte_at" || functionName == "__cstr_byte_set" ||
         functionName == "__str_concat" || functionName == "__str_slice" ||
         functionName == "__cstr_index_of" || functionName == "__cstr_offset" ||
         functionName == "__hash" || functionName == "__hashable" ||
         functionName == "__thread_spawn" || functionName == "__thread_join" ||
         functionName == "__thread_detach" || functionName == "__cpu_count" ||
         functionName == "__coro_resume" || functionName == "__coro_begin" ||
         functionName == "__coro_await" ||
         functionName == "__atomic_load" || functionName == "__atomic_store" ||
         functionName == "__atomic_add" || functionName == "__atomic_cas";
}

auto Typechecker::visitConcurrencyIntrinsicCall(std::unique_ptr<lesma::Value>& result,
                                                const FuncCall* node,
                                                const std::vector<Type*>& argTypes) -> bool {
  std::string const& name = node->getName();
  auto requireArgs = [&](size_t count) -> void {
    if (argTypes.size() != count ||
        std::ranges::any_of(argTypes, [](Type* t) -> bool { return t == nullptr; })) {
      throw TypeCheckError(node->getSpan(), "{} expects {} argument(s)", name, count);
    }
  };
  auto requireInt = [&](size_t index) -> void {
    if (!argTypes[index]->is(BaseType::TY_INT)) {
      throw TypeCheckError(node->getSpan(), "{} argument {} must be int", name, index + 1U);
    }
  };
  if (name == "__cpu_count") {
    // __cpu_count() -> int: processors online.
    requireArgs(0U);
    result = std::make_unique<Value>(types.integer(64, true));
    return true;
  }
  if (name == "__thread_spawn") {
    // __thread_spawn(body: func()) -> int: the new thread's handle.
    requireArgs(1U);
    Type* fn = argTypes[0];
    if (!fn->is(BaseType::TY_FUNCTION) || !fn->getFields().empty() ||
        (fn->getReturnType() != nullptr && !fn->getReturnType()->is(BaseType::TY_VOID))) {
      throw TypeCheckError(node->getSpan(), "__thread_spawn expects a func() closure");
    }
    result = std::make_unique<Value>(types.integer(64, true));
    return true;
  }
  if (name == "__coro_begin" || name == "__coro_await") {
    // The parser's lowering of `async func` and of `await` inside one.
    requireArgs(1U);
    Type* task = argTypes[0];
    if (task->is(BaseType::TY_PTR) && task->getElementType() != nullptr) {
      task = task->getElementType();
    }
    if (!node->isFromAsyncSyntax()) {
      throw TypeCheckError(node->getSpan(), "{} is reserved for `async` and `await`", name);
    }
    if (!isAwaitableType(task)) {
      throw TypeCheckError(node->getSpan(),
                           "`await` needs a task (what calling an `async func` returns), got {}",
                           task->toString());
    }
    if (name == "__coro_begin") {
      result = std::make_unique<Value>(types.primitive(BaseType::TY_VOID));
      return true;
    }
    Type* awaited = resolveMethodReturnType(argTypes[0], "__result", {}, node->getSpan());
    result = std::make_unique<Value>(awaited != nullptr ? awaited
                                                        : types.primitive(BaseType::TY_VOID));
    return true;
  }
  if (name == "__thread_join" || name == "__thread_detach" || name == "__coro_resume") {
    requireArgs(1U);
    requireInt(0U);
    result = std::make_unique<Value>(types.primitive(BaseType::TY_VOID));
    return true;
  }
  if (!name.starts_with("__atomic_")) {
    return false;
  }
  // __atomic_*(cell: *T, ...) on an 8-byte, 8-aligned cell (e.g. from calloc).
  size_t const arity = name == "__atomic_load" ? 1U : name == "__atomic_cas" ? 3U : 2U;
  requireArgs(arity);
  if (!argTypes[0]->is(BaseType::TY_PTR)) {
    throw TypeCheckError(node->getSpan(), "{} expects a pointer to an 8-byte cell first", name);
  }
  for (size_t i = 1; i < arity; ++i) {
    requireInt(i);
  }
  if (name == "__atomic_store") {
    result = std::make_unique<Value>(types.primitive(BaseType::TY_VOID));
  } else if (name == "__atomic_cas") {
    result = std::make_unique<Value>(types.primitive(BaseType::TY_BOOL));
  } else {
    result = std::make_unique<Value>(types.integer(64, true));
  }
  return true;
}

auto Typechecker::visitListIntrinsicCall(std::unique_ptr<lesma::Value>& result,
                                         const FuncCall* node, const std::vector<Type*>& argTypes)
    -> bool {
  if (!isListIntrinsicName(node->getName())) {
    return false;
  }
  if (!mainFileIsStdlib() && !node->isFromAsyncSyntax()) {
    throw TypeCheckError(node->getSpan(),
                         "Compiler intrinsic `{}` is only available in the standard library",
                         node->getName());
  }
  if (visitConcurrencyIntrinsicCall(result, node, argTypes)) {
    return true;
  }
  if (node->getName() == "__cstr_byte_at") {
    if (argTypes.size() != 2U) {
      throw TypeCheckError(node->getSpan(), "__cstr_byte_at expects exactly two arguments");
    }
    if (argTypes[0] == nullptr || !argTypes[0]->is(BaseType::TY_STRING)) {
      throw TypeCheckError(node->getSpan(), "__cstr_byte_at first argument must be cstr");
    }
    if (argTypes[1] == nullptr || !argTypes[1]->is(BaseType::TY_INT)) {
      throw TypeCheckError(node->getSpan(), "__cstr_byte_at second argument must be int");
    }
    Type* intRet = types.integer(8, false);
    result = std::make_unique<Value>(intRet);
    return true;
  }
  if (node->getName() == "__cstr_byte_set") {
    if (argTypes.size() != 3U) {
      throw TypeCheckError(node->getSpan(), "__cstr_byte_set expects cstr, index, and value");
    }
    if (argTypes[0] == nullptr || !argTypes[0]->is(BaseType::TY_STRING)) {
      throw TypeCheckError(node->getSpan(), "__cstr_byte_set first argument must be cstr");
    }
    if (argTypes[1] == nullptr || !argTypes[1]->is(BaseType::TY_INT)) {
      throw TypeCheckError(node->getSpan(), "__cstr_byte_set index must be int");
    }
    if (argTypes[2] == nullptr || !argTypes[2]->is(BaseType::TY_INT) ||
        argTypes[2]->getIntWidth() != 8) {
      throw TypeCheckError(node->getSpan(), "__cstr_byte_set value must be int8 or uint8");
    }
    result = std::make_unique<Value>(types.primitive(BaseType::TY_VOID));
    return true;
  }
  if (node->getName() == "__str_concat") {
    if (argTypes.size() != 2U) {
      throw TypeCheckError(node->getSpan(), "__str_concat expects two cstr arguments");
    }
    if (argTypes[0] == nullptr || !argTypes[0]->is(BaseType::TY_STRING) || argTypes[1] == nullptr ||
        !argTypes[1]->is(BaseType::TY_STRING)) {
      throw TypeCheckError(node->getSpan(), "__str_concat requires cstr arguments");
    }
    result = std::make_unique<Value>(types.primitive(BaseType::TY_STRING));
    return true;
  }
  if (node->getName() == "__str_slice") {
    if (argTypes.size() != 3U) {
      throw TypeCheckError(node->getSpan(), "__str_slice expects cstr, start, and length");
    }
    if (argTypes[0] == nullptr || !argTypes[0]->is(BaseType::TY_STRING) || argTypes[1] == nullptr ||
        !argTypes[1]->is(BaseType::TY_INT) || argTypes[2] == nullptr ||
        !argTypes[2]->is(BaseType::TY_INT)) {
      throw TypeCheckError(node->getSpan(), "__str_slice requires (cstr, int, int)");
    }
    result = std::make_unique<Value>(types.primitive(BaseType::TY_STRING));
    return true;
  }
  if (node->getName() == "__cstr_index_of") {
    if (argTypes.size() != 2U) {
      throw TypeCheckError(node->getSpan(), "__cstr_index_of expects haystack and needle cstr");
    }
    if (argTypes[0] == nullptr || !argTypes[0]->is(BaseType::TY_STRING) || argTypes[1] == nullptr ||
        !argTypes[1]->is(BaseType::TY_STRING)) {
      throw TypeCheckError(node->getSpan(), "__cstr_index_of requires cstr arguments");
    }
    Type* intRet = types.integer(64, true);
    result = std::make_unique<Value>(intRet);
    return true;
  }
  if (node->getName() == "__hash" || node->getName() == "__hashable") {
    // __hash(v): int hash consistent with `==` for the key types __hashable(v) accepts (integers,
    // bool, floats, str); __hashable(v) is a compile-time constant for v's type.
    if (argTypes.size() != 1U || argTypes[0] == nullptr) {
      throw TypeCheckError(node->getSpan(), "{} expects exactly one argument", node->getName());
    }
    if (node->getName() == "__hashable") {
      result = std::make_unique<Value>(types.primitive(BaseType::TY_BOOL));
      return true;
    }
    Type* intRet = types.integer(64, true);
    result = std::make_unique<Value>(intRet);
    return true;
  }
  if (node->getName() == "__cstr_offset") {
    if (argTypes.size() != 2U) {
      throw TypeCheckError(node->getSpan(), "__cstr_offset expects cstr and byte offset");
    }
    if (argTypes[0] == nullptr || !argTypes[0]->is(BaseType::TY_STRING) || argTypes[1] == nullptr ||
        !argTypes[1]->is(BaseType::TY_INT)) {
      throw TypeCheckError(node->getSpan(), "__cstr_offset requires (cstr, int)");
    }
    result = std::make_unique<Value>(types.primitive(BaseType::TY_STRING));
    return true;
  }
  if (node->getName() == "__buffer_new") {
    Type* elementType = nullptr;
    auto explicitTypeArgs = node->getExplicitTypeArgs();
    if (explicitTypeArgs.size() == 1U) {
      elementType = (result = explicitTypeArgs.front()->accept(*this))->getType();
    } else if (!argTypes.empty() && argTypes.front() != nullptr) {
      elementType = argTypes.front();
    }
    if (elementType == nullptr) {
      throw TypeCheckError(node->getSpan(), "__buffer_new<T> requires an explicit element type");
    }
    auto* bufferType = cacheType(std::make_unique<Type>(BaseType::TY_ARRAY, nullptr, elementType));
    bufferType->setDisplayName("__buffer");
    result = std::make_unique<Value>(bufferType);
    return true;
  }
  if (argTypes.empty() || argTypes.front() == nullptr ||
      !argTypes.front()->is(BaseType::TY_ARRAY) || argTypes.front()->getElementType() == nullptr) {
    throw TypeCheckError(node->getSpan(), "{} requires __buffer<T> as first argument",
                         node->getName());
  }
  Type* listType = argTypes.front();
  if (node->getName() == "__buffer_len") {
    if (argTypes.size() != 1U) {
      throw TypeCheckError(node->getSpan(), "{} expects exactly one argument", node->getName());
    }
    Type* intLen = types.integer(64, true);
    result = std::make_unique<Value>(intLen);
    return true;
  }
  if (node->getName() == "__buffer_copy") {
    if (argTypes.size() != 1U) {
      throw TypeCheckError(node->getSpan(), "{} expects exactly one argument", node->getName());
    }
    result = std::make_unique<Value>(listType);
    return true;
  }
  if (node->getName() == "__buffer_clear") {
    if (argTypes.size() != 1U) {
      throw TypeCheckError(node->getSpan(), "{} expects exactly one argument", node->getName());
    }
    result = std::make_unique<Value>(types.primitive(BaseType::TY_VOID));
    return true;
  }
  if (node->getName() == "__buffer_pop") {
    if (argTypes.size() != 1U) {
      throw TypeCheckError(node->getSpan(), "{} expects exactly one argument", node->getName());
    }
    result = std::make_unique<Value>(listType->getElementType());
    return true;
  }
  if (node->getName() == "__buffer_push") {
    if (argTypes.size() != 2U) {
      throw TypeCheckError(node->getSpan(), "{} expects buffer and value", node->getName());
    }
    if (!isAssignableTo(argTypes[1], listType->getElementType())) {
      throw TypeCheckError(node->getSpan(), "Cannot push type {} into buffer element type {}",
                           argTypes[1]->toString(), listType->getElementType()->toString());
    }
    result = std::make_unique<Value>(types.primitive(BaseType::TY_VOID));
    return true;
  }
  if (node->getName() == "__buffer_get") {
    if (argTypes.size() != 2U) {
      throw TypeCheckError(node->getSpan(), "{} expects buffer and index", node->getName());
    }
    if (argTypes[1] == nullptr || !argTypes[1]->is(BaseType::TY_INT)) {
      throw TypeCheckError(node->getSpan(), "{} index must be int", node->getName());
    }
    result = std::make_unique<Value>(listType->getElementType());
    return true;
  }
  if (node->getName() == "__buffer_set") {
    if (argTypes.size() != 3U) {
      throw TypeCheckError(node->getSpan(), "{} expects buffer, index, and value", node->getName());
    }
    if (argTypes[1] == nullptr || !argTypes[1]->is(BaseType::TY_INT)) {
      throw TypeCheckError(node->getSpan(), "{} index must be int", node->getName());
    }
    if (!isAssignableTo(argTypes[2], listType->getElementType())) {
      throw TypeCheckError(node->getSpan(), "Cannot assign type {} into buffer element type {}",
                           argTypes[2]->toString(), listType->getElementType()->toString());
    }
    result = std::make_unique<Value>(types.primitive(BaseType::TY_VOID));
    return true;
  }
  return false;
}

auto Typechecker::visitListMethodCall(std::unique_ptr<lesma::Value>& result, Type* listType,
                                      const DotOp* node, const FuncCall* call) -> bool {
  if (listType == nullptr || !listType->is(BaseType::TY_ARRAY) || call == nullptr) {
    return false;
  }
  // Raw __buffer<T> (e.g. dict.keys) is TY_ARRAY; stdlib exposes length via list.len(self), not on
  // the buffer type. Match codegen's callListMethodByName buffer path.
  if (call->getName() == "len" && call->getArguments().empty()) {
    Type* intLen = types.integer(64, true);
    result = std::make_unique<Value>(intLen);
    return true;
  }
  Type* const elemType = listType->getElementType();
  if (call->getName() == "copy" && call->getArguments().empty()) {
    result = std::make_unique<Value>(listType);
    return true;
  }
  if (call->getName() == "clear" && call->getArguments().empty()) {
    if (!isMutableListReceiver(result, node->getLeft())) {
      throw TypeCheckError(node->getSpan(),
                           "Cannot call mutating list method {} on immutable value",
                           call->getName());
    }
    result = std::make_unique<Value>(types.primitive(BaseType::TY_VOID));
    return true;
  }
  if (call->getName() == "pop") {
    if (!call->getArguments().empty()) {
      throw TypeCheckError(call->getSpan(), "pop expects no arguments");
    }
    if (!isMutableListReceiver(result, node->getLeft())) {
      throw TypeCheckError(node->getSpan(),
                           "Cannot call mutating list method {} on immutable value",
                           call->getName());
    }
    if (elemType == nullptr) {
      return false;
    }
    if (isNullableType(elemType)) {
      throw TypeCheckError(call->getSpan(),
                           "pop() does not support nullable list element type {} because nil "
                           "marks an empty list",
                           elemType->toString());
    }
    std::vector<Type*> members = {elemType, types.primitive(BaseType::TY_NULL)};
    auto [canonical, displayName] = TypeUtils::canonicalizeUnionMembers(std::move(members));
    if (canonical.size() == 1U) {
      result = std::make_unique<Value>(canonical.front());
    } else {
      auto out = std::make_unique<Type>(BaseType::TY_UNION);
      out->setDisplayName(displayName);
      out->setUnionMembers(std::move(canonical));
      result = std::make_unique<Value>(cacheType(std::move(out)));
    }
    return true;
  }
  if (call->getName() == "push") {
    if (call->getArguments().size() != 1U) {
      throw TypeCheckError(call->getSpan(), "push expects one argument");
    }
    if (!isMutableListReceiver(result, node->getLeft())) {
      throw TypeCheckError(node->getSpan(),
                           "Cannot call mutating list method {} on immutable value",
                           call->getName());
    }
    Type* argType = (result = call->getArguments()[0]->accept(*this))->getType();
    if (argType != nullptr && argType->is(BaseType::TY_CLASS)) {
      argType = types.pointerTo(argType);
    }
    if (elemType == nullptr || argType == nullptr || !isAssignableTo(argType, elemType)) {
      throw TypeCheckError(call->getSpan(),
                           "Cannot push value of type {} into buffer element type {}",
                           argType != nullptr ? argType->toString() : "(unknown)",
                           elemType != nullptr ? elemType->toString() : "(unknown)");
    }
    result = std::make_unique<Value>(types.primitive(BaseType::TY_VOID));
    return true;
  }
  if (call->getName() == std::string{OperatorUtils::SUBSCRIPT_GET_NAME}) {
    if (call->getArguments().size() != 1U) {
      throw TypeCheckError(call->getSpan(), "operator [] expects one argument");
    }
    Type* idxType = (result = call->getArguments()[0]->accept(*this))->getType();
    if (idxType == nullptr || !idxType->is(BaseType::TY_INT)) {
      throw TypeCheckError(call->getSpan(), "operator [] index must be int");
    }
    if (elemType == nullptr) {
      return false;
    }
    result = std::make_unique<Value>(elemType);
    return true;
  }
  if (call->getName() == std::string{OperatorUtils::SUBSCRIPT_SET_NAME}) {
    if (call->getArguments().size() != 2U) {
      throw TypeCheckError(call->getSpan(), "operator []= expects two arguments");
    }
    if (!isMutableListReceiver(result, node->getLeft())) {
      throw TypeCheckError(node->getSpan(),
                           "Cannot call mutating list method {} on immutable value",
                           call->getName());
    }
    Type* idxType = (result = call->getArguments()[0]->accept(*this))->getType();
    if (idxType == nullptr || !idxType->is(BaseType::TY_INT)) {
      throw TypeCheckError(call->getSpan(), "operator []= index must be int");
    }
    Type* valType = (result = call->getArguments()[1]->accept(*this))->getType();
    if (valType != nullptr && valType->is(BaseType::TY_CLASS)) {
      valType = types.pointerTo(valType);
    }
    if (elemType == nullptr || valType == nullptr || !isAssignableTo(valType, elemType)) {
      throw TypeCheckError(call->getSpan(), "Cannot assign type {} into buffer element type {}",
                           valType != nullptr ? valType->toString() : "(unknown)",
                           elemType != nullptr ? elemType->toString() : "(unknown)");
    }
    result = std::make_unique<Value>(types.primitive(BaseType::TY_VOID));
    return true;
  }
  std::vector<Type*> argTypes = {listType};
  for (Expression* arg : call->getArguments()) {
    Type* argType = (result = arg->accept(*this))->getType();
    if (argType != nullptr && argType->is(BaseType::TY_CLASS)) {
      argType = types.pointerTo(argType);
    }
    argTypes.push_back(argType);
  }
  if (isMutatingListFunction(call->getName()) && !isMutableListReceiver(result, node->getLeft())) {
    throw TypeCheckError(node->getSpan(), "Cannot call mutating list method {} on immutable value",
                         call->getName());
  }

  SymbolTable* importedScope = getOrTypecheckImport(Stdlib::preludePath());
  Value* callee =
      importedScope != nullptr ? importedScope->lookupFunction(call->getName(), argTypes) : nullptr;
  if (callee == nullptr || !callee->getType()->is(BaseType::TY_FUNCTION)) {
    return false;
  }

  call->setResolvedSymbol(callee);
  markValueRead(callee);
  auto* funcType = callee->getType();
  auto fields = funcType->getFields();
  if (!call->getExplicitTypeArgs().empty()) {
    std::vector<Type*> explicitTypes;
    collectExplicitTypesFromCallByVisit(result, call, explicitTypes);
    const std::vector<std::string>& genericParamNames = getDeclaredGenericParams(funcType);
    if (explicitTypes.size() != genericParamNames.size()) {
      throw TypeCheckError(
          call->getSpan(),
          "Explicit type argument count {} does not match generic parameter count {}",
          explicitTypes.size(), genericParamNames.size());
    }
    std::unordered_map<std::string, Type*> explicitSubst;
    for (size_t i = 0; i < genericParamNames.size(); ++i) {
      explicitSubst[genericParamNames[i]] = explicitTypes[i];
    }
    for (size_t i = 0; i < fields.size() && i < argTypes.size(); ++i) {
      Type* expected = substituteInType(fields[i]->type, explicitSubst);
      if (expected != nullptr && !isLosslesslyAssignableTo(argTypes[i], expected)) {
        throw TypeCheckError(call->getSpan(),
                             "Argument type {} does not match explicit parameter type {}",
                             argTypes[i]->toString(), expected->toString());
      }
    }
    Type* retType = substituteInType(funcType->getReturnType(), explicitSubst);
    Type* finalType = retType != nullptr ? retType : types.primitive(BaseType::TY_VOID);
    result = std::make_unique<Value>(materializeForCallSite(finalType, importedScope));
    return true;
  }

  std::unordered_map<std::string, Type*> localGenericTypes;
  for (size_t i = 0; i < fields.size() && i < argTypes.size(); ++i) {
    inferGenericBindings(fields[i]->type, argTypes[i], localGenericTypes, call->getSpan());
  }
  Type* retType = substituteInType(funcType->getReturnType(), localGenericTypes);
  if (retType == nullptr) {
    retType = funcType->getReturnType();
  }
  Type* finalType = retType != nullptr ? retType : types.primitive(BaseType::TY_VOID);
  result = std::make_unique<Value>(materializeForCallSite(finalType, importedScope));
  return true;
}

auto Typechecker::typeAsPtrIfClassForOverload(Type* t) -> Type* {
  if (t != nullptr && t->is(BaseType::TY_CLASS)) {
    return types.pointerTo(t);
  }
  return t;
}

auto Typechecker::overloadArgTypesFromCall(std::unique_ptr<lesma::Value>& result,
                                           const FuncCall* fc) -> std::vector<Type*> {
  std::vector<Type*> argTypes;
  if (fc == nullptr) {
    return argTypes;
  }
  argTypes.reserve(fc->getArguments().size());
  for (Expression* arg : fc->getArguments()) {
    if (llvm::isa_and_present<ListLiteral, DictLiteral>(arg)) {
      // `["a", null]` has no type of its own but fits a `list<str?>` parameter:
      // retypeLiteralArgsForCandidates types it, or reports this error if nothing fits.
      try {
        visitExprWithExpectedType(result, arg, nullptr);
      } catch (const TypeCheckError&) {
        argTypes.push_back(types.primitive(BaseType::TY_VOID));
        continue;
      }
    } else {
      visitExprWithExpectedType(result, arg, nullptr);
    }
    argTypes.push_back(typeAsPtrIfClassForOverload(result->getType()));
  }
  return argTypes;
}

void Typechecker::collectExplicitTypesFromCallByVisit(std::unique_ptr<lesma::Value>& result,
                                                      const FuncCall* call,
                                                      std::vector<Type*>& out) {
  out.clear();
  for (TypeExpr* texpr : call->getExplicitTypeArgs()) {
    result = texpr->accept(*this);
    out.push_back(result->getType());
  }
}

auto Typechecker::lookupFunctionInScopeThenImportedModuleCaches(
    const std::string& name, const std::vector<Type*>& methodArgTypes,
    Type* requiredDeclaredInClass, std::optional<size_t> requiredGenericArity) -> Value* {
  Value* method = scope->lookupFunction(name, methodArgTypes, FunctionLookupKind::VALUE, nullptr,
                                        requiredDeclaredInClass, requiredGenericArity);
  if (method != nullptr) {
    return method;
  }
  for (auto& [_, cachedModule] : importedModuleCache) {
    if (cachedModule == nullptr || cachedModule->rootScope == nullptr) {
      continue;
    }
    method = cachedModule->rootScope->lookupFunction(name, methodArgTypes,
                                                     FunctionLookupKind::VALUE, nullptr,
                                                     requiredDeclaredInClass, requiredGenericArity);
    if (method != nullptr) {
      return method;
    }
  }
  return nullptr;
}

auto Typechecker::lookupSpecializedMethod(const std::string& name,
                                          const std::vector<Type*>& methodArgTypes,
                                          Type* receiverTemplate,
                                          const std::unordered_map<std::string, Type*>& env)
    -> Value* {
  std::vector<Value*> candidates = scope->functionsNamedInChain(name);
  for (auto& [_, cachedModule] : importedModuleCache) {
    if (cachedModule != nullptr && cachedModule->rootScope != nullptr) {
      std::vector<Value*> more = cachedModule->rootScope->functionsNamedInChain(name);
      candidates.insert(candidates.end(), more.begin(), more.end());
    }
  }
  auto classOf = [](Type* t) -> Type* {
    if (t != nullptr && t->is(BaseType::TY_PTR) && t->getElementType() != nullptr) {
      return t->getElementType();
    }
    return t;
  };
  for (Value* candidate : candidates) {
    Type* declaredIn = candidate->getMemberDeclaredInClass();
    if (declaredIn == nullptr || !declaredIn->isEqual(receiverTemplate) ||
        candidate->getType()->isVarArgs()) {
      continue;
    }
    std::vector<Field*> const formals = candidate->getType()->getFields();
    if (formals.size() != methodArgTypes.size() || formals.empty()) {
      continue;
    }
    bool matches = true;
    // formals[0] / methodArgTypes[0] are the receiver, already known to be this class.
    for (size_t i = 1; i < formals.size() && matches; ++i) {
      Type* formal = substituteInType(formals[i]->type, env);
      Type* formalCls = classOf(formal);
      Type* argCls = classOf(methodArgTypes[i]);
      matches = formalCls != nullptr && argCls != nullptr &&
                (argCls->isEqual(formalCls) || isAssignableTo(argCls, formalCls));
    }
    if (matches) {
      return candidate;
    }
  }
  return nullptr;
}

auto Typechecker::tryLookupFunctionViaDotImportLiterals(const DotOp* node, const std::string& name,
                                                        const std::vector<Type*>& methodArgTypes)
    -> Value* {
  auto* leftLit = llvm::dyn_cast_if_present<Literal>(node->getLeft());
  if (leftLit == nullptr || leftLit->getType() != TokenType::IDENTIFIER) {
    return nullptr;
  }
  if (auto srcIt = importedNameToSource.find(leftLit->getValue());
      srcIt != importedNameToSource.end()) {
    if (SymbolTable* imp = getOrTypecheckImport(srcIt->second.first)) {
      return imp->lookupFunction(name, methodArgTypes);
    }
    return nullptr;
  }
  if (auto ap = importAliasToPath.find(leftLit->getValue()); ap != importAliasToPath.end()) {
    if (SymbolTable* imp = getOrTypecheckImport(ap->second)) {
      return imp->lookupFunction(name, methodArgTypes);
    }
  }
  return nullptr;
}

void Typechecker::inferClassTemplateParamsForStaticMethodCallOnTemplate(
    llvm::SMRange span, Type* receiverForLookup, Type* methodType,
    const std::vector<Type*>& methodArgTypes,
    std::unordered_map<std::string, Type*>& traitBoundSubs) {
  const auto& classGenParams = getDeclaredGenericParams(receiverForLookup);
  if (classGenParams.empty()) {
    return;
  }
  std::unordered_map<std::string, Type*> inferredFromArgs;
  std::vector<Field*> const& mtFields = methodType->getFields();
  for (size_t i = 0; i < methodArgTypes.size() && i < mtFields.size(); ++i) {
    inferGenericBindings(mtFields[i]->type, methodArgTypes[i], inferredFromArgs, span);
  }
  for (const std::string& gn : classGenParams) {
    auto inferredIt = inferredFromArgs.find(gn);
    auto existingIt = traitBoundSubs.find(gn);
    if (existingIt != traitBoundSubs.end()) {
      if (inferredIt != inferredFromArgs.end() &&
          !existingIt->second->isEqual(inferredIt->second)) {
        if (isAssignableTo(inferredIt->second, existingIt->second)) {
          continue;
        }
        throw TypeCheckError(span, "Conflicting types for class type parameter `{}`: {} vs {}", gn,
                             existingIt->second->toString(), inferredIt->second->toString());
      }
      continue;
    }
    if (inferredIt == inferredFromArgs.end()) {
      Type* ctxClass = nullptr;
      if (Type* exp = currentExpectedType(); exp != nullptr) {
        Type* shape = exp;
        if (shape->is(BaseType::TY_PTR) && shape->getElementType() != nullptr &&
            shape->getElementType()->is(BaseType::TY_CLASS)) {
          shape = shape->getElementType();
        }
        if (shape->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM})) {
          if (auto tit = specializedTypeToTemplate.find(shape);
              tit != specializedTypeToTemplate.end() && tit->second->isEqual(receiverForLookup)) {
            ctxClass = shape;
          }
        }
      }
      if (ctxClass != nullptr) {
        if (auto eit = specializedTypeEnv.find(ctxClass); eit != specializedTypeEnv.end()) {
          auto cit = eit->second.find(gn);
          if (cit != eit->second.end()) {
            traitBoundSubs[gn] = cit->second;
            continue;
          }
        }
      }
      throw TypeCheckError(
          span,
          "Cannot infer type parameter `{}` from this static method call; use "
          "arguments that determine `{}`, a contextual type (e.g. variable annotation), or "
          "call through a specialized type",
          gn, gn);
    }
    traitBoundSubs[gn] = inferredIt->second;
  }
}

auto Typechecker::lookupSuperDispatchMethodInScopeThenImports(
    SymbolTable* insertScope, Type* superTy, const std::string& methodName,
    const std::vector<Type*>& argTypes, const std::unordered_map<std::string, Type*>* superSeed)
    -> Value* {
  auto receiverMatches = [this, superTy](Type* recvCls) {
    return superMethodReceiverMatchesFormal(recvCls, superTy);
  };
  Value* method = insertScope->lookupSuperClassMethod(methodName, argTypes, receiverMatches,
                                                      superTy, superSeed);
  if (method == nullptr) {
    method = insertScope->lookupFunction(methodName, argTypes, FunctionLookupKind::VALUE,
                                         currentClassType);
  }
  if (method != nullptr) {
    return method;
  }
  for (auto& [_, cachedModule] : importedModuleCache) {
    if (cachedModule == nullptr || cachedModule->rootScope == nullptr) {
      continue;
    }
    SymbolTable* root = cachedModule->rootScope.get();
    method =
        root->lookupSuperClassMethod(methodName, argTypes, receiverMatches, superTy, superSeed);
    if (method == nullptr) {
      method =
          root->lookupFunction(methodName, argTypes, FunctionLookupKind::VALUE, currentClassType);
    }
    if (method != nullptr) {
      return method;
    }
  }
  return nullptr;
}

void Typechecker::finalizeResolvedMethodCallTyping(
    std::unique_ptr<lesma::Value>& result, FuncCall* fc, Value* method,
    std::unordered_map<std::string, Type*>& methodTypeEnv, const std::vector<Type*>& methodArgTypes,
    llvm::SMRange span,
    const std::function<void(std::unordered_map<std::string, Type*>&)>& afterExplicitBindings) {
  Type* methodType = method->getType();
  typecheckExplicitResolvedMethodTypeArgsIfPresent(result, fc, methodType, methodTypeEnv,
                                                   methodArgTypes, span);
  if (static_cast<bool>(afterExplicitBindings)) {
    afterExplicitBindings(methodTypeEnv);
  }
  mergeMethodGenericParamsFromArgumentsWhenNoExplicitTypeArgs(fc, methodType, methodArgTypes,
                                                              methodTypeEnv, span);
  if (Type* expected = currentExpectedType();
      expected != nullptr && methodType->getReturnType() != nullptr) {
    inferGenericBindings(methodType->getReturnType(), expected, methodTypeEnv, span);
  }
  verifyGenericTraitBounds(method, methodTypeEnv, span);
  Type* retType = methodType->getReturnType();
  if (!methodTypeEnv.empty() && retType != nullptr) {
    retType = substituteInType(retType, methodTypeEnv);
  }
  if (Type* expected = currentExpectedType();
      expected != nullptr && retType != nullptr && retType->is(BaseType::TY_ENUM)) {
    Type* expectedShape = expected;
    if (expectedShape->is(BaseType::TY_PTR) && expectedShape->getElementType() != nullptr) {
      expectedShape = expectedShape->getElementType();
    }
    if (expectedShape->is(BaseType::TY_ENUM)) {
      Type* retTemplate = retType;
      if (auto it = specializedTypeToTemplate.find(retType);
          it != specializedTypeToTemplate.end()) {
        retTemplate = it->second;
      }
      Type* expectedTemplate = expectedShape;
      if (auto it = specializedTypeToTemplate.find(expectedShape);
          it != specializedTypeToTemplate.end()) {
        expectedTemplate = it->second;
      }
      if (retTemplate->isEqual(expectedTemplate)) {
        retType = expectedShape;
      }
    }
  }
  if (!methodTypeEnv.empty()) {
    fc->setGenericBindingEnv(methodTypeEnv);
  }
  result = std::make_unique<Value>(retType);
}

void Typechecker::handleDotOpTyImportReceiver(std::unique_ptr<lesma::Value>& result,
                                              const DotOp* node) {
  if (auto* leftLit = llvm::dyn_cast_if_present<Literal>(node->getLeft());
      leftLit != nullptr && leftLit->getType() == TokenType::IDENTIFIER) {
    if (Value* modSym = scope->lookup(leftLit->getValue())) {
      markValueRead(modSym);
    }
  }
  if (auto* idLit = llvm::dyn_cast_if_present<Literal>(node->getRight());
      idLit != nullptr && idLit->getType() == TokenType::IDENTIFIER) {
    std::string const alias = result->getName();
    auto pathIt = importAliasToPath.find(alias);
    if (pathIt != importAliasToPath.end()) {
      SymbolTable* importScope = getOrTypecheckImport(pathIt->second);
      if (importScope != nullptr) {
        Value* member = importScope->lookup(idLit->getValue());
        if (member != nullptr && member->getDeclarationKind() == ValueDeclarationKind::VARIABLE &&
            member->isExported()) {
          markImportNameStubUsedForQualifiedAccess(pathIt->second, idLit->getValue());
          idLit->setResolvedSymbol(member);
          Type* vt = materializeImportedType(member->getType());
          auto out = std::make_unique<Value>(*member);
          out->setType(vt);
          result = std::move(out);
          return;
        }
        // `module.Type` as a receiver (`net.TcpListener.bind(...)`, `mod.Color.Red`).
        Value* typeMember = importScope->lookupStruct(idLit->getValue());
        if (typeMember == nullptr || !isTypeSymbolForCustomTypeName(typeMember)) {
          typeMember = importScope->lookup(idLit->getValue());
        }
        if (typeMember != nullptr && isTypeSymbolForCustomTypeName(typeMember) &&
            typeMember->getType() != nullptr &&
            typeMember->getType()->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM})) {
          if (!typeMember->isExported()) {
            throw TypeCheckError(node->getSpan(), "Type '{}' is not exported by module `{}`",
                                 idLit->getValue(), alias);
          }
          markImportNameStubUsedForQualifiedAccess(pathIt->second, idLit->getValue());
          idLit->setResolvedSymbol(typeMember);
          auto out = std::make_unique<Value>(*typeMember);
          out->setType(materializeImportedType(typeMember->getType()));
          out->setCategory(ValueCategory::TYPE_SYMBOL);
          result = std::move(out);
          return;
        }
      }
    }
  }
  if (auto* fc = llvm::dyn_cast_if_present<FuncCall>(node->getRight())) {
    std::string alias = result->getName();
    auto pathIt = importAliasToPath.find(alias);
    if (pathIt != importAliasToPath.end()) {
      SymbolTable* importScope = getOrTypecheckImport(pathIt->second);
      if (importScope != nullptr) {
        std::vector<Type*> argTypes = overloadArgTypesFromCall(result, fc);
        Value* func = importScope->lookupFunction(fc->getName(), argTypes);
        // `m.f([1, 2])` with `f(xs: list<uint8>)`: type the literal by f's parameter, as for an
        // unqualified call.
        if (func == nullptr &&
            retypeLiteralArgsForCandidates(
                result, fc, importScope->functionsNamedInChain(fc->getName()), argTypes)) {
          func = importScope->lookupFunction(fc->getName(), argTypes);
        }
        if (func == nullptr) {
          Value* sym = importScope->lookup(fc->getName());
          if (sym != nullptr && sym->getType()->is(BaseType::TY_FUNCTION)) {
            func = sym;
          } else if (sym != nullptr && sym->getType()->is(BaseType::TY_CLASS)) {
            fc->setResolvedSymbol(sym);
            Type* classType = materializeImportedType(sym->getType());
            if (!fc->getExplicitTypeArgs().empty()) {
              finishGenericClassCallWithExplicitTypeArgs(
                  result, fc, classType, argTypes, importScope, false,
                  [&] { markImportNameStubUsedForQualifiedAccess(pathIt->second, fc->getName()); });
              return;
            }
            if (tryFinishGenericClassCallWithInferredTypeArgs(
                    result, fc, classType, argTypes, importScope, false, [&] {
                      markImportNameStubUsedForQualifiedAccess(pathIt->second, fc->getName());
                    })) {
              return;
            }
            markImportNameStubUsedForQualifiedAccess(pathIt->second, fc->getName());
            result = std::make_unique<Value>(materializeImportedType(classType));
            return;
          } else if (sym != nullptr && sym->getType()->is(BaseType::TY_ENUM)) {
            markImportNameStubUsedForQualifiedAccess(pathIt->second, fc->getName());
            result = std::make_unique<Value>(materializeImportedType(sym->getType()));
            return;
          }
        }
        if (func != nullptr) {
          markImportNameStubUsedForQualifiedAccess(pathIt->second, fc->getName());
          fc->setResolvedSymbol(func);
          Type* funcType = materializeImportedType(func->getType());
          Type* retType = funcType->getReturnType();
          if (!funcType->getGenericParams().empty() && retType != nullptr) {
            // `mod.f<T>(xs: list<T>) -> T`: bind T from the arguments as for an unqualified call.
            std::unordered_map<std::string, Type*> env;
            if (!fc->getExplicitTypeArgs().empty()) {
              std::vector<Type*> explicitTypes;
              collectExplicitTypesFromCallByVisit(result, fc, explicitTypes);
              const auto& names = funcType->getGenericParams();
              for (size_t i = 0; i < names.size() && i < explicitTypes.size(); ++i) {
                env[names[i]] = explicitTypes[i];
              }
            } else {
              auto fields = funcType->getFields();
              for (size_t i = 0; i < fields.size() && i < argTypes.size(); ++i) {
                inferGenericBindings(fields[i]->type, argTypes[i], env, fc->getSpan());
              }
            }
            retType = wrapReturnTypeIfNominal(substituteInType(retType, env));
          }
          result = std::make_unique<Value>(retType != nullptr ? retType
                                                              : types.primitive(BaseType::TY_VOID));
          return;
        }
      }
    }
    visitCallArgumentsIgnoringResult(fc);
  }
  result = std::make_unique<Value>(types.primitive(BaseType::TY_VOID));
}

auto Typechecker::retypeLiteralArgsForCandidates(std::unique_ptr<lesma::Value>& result,
                                                 const FuncCall* call,
                                                 const std::vector<Value*>& candidates,
                                                 std::vector<Type*>& argTypes,
                                                 const std::unordered_map<std::string, Type*>* env)
    -> bool {
  const std::vector<Expression*> args = call->getArguments();
  std::vector<size_t> literalArgs;
  for (size_t i = 0; i < args.size(); ++i) {
    if (llvm::isa_and_present<ListLiteral, DictLiteral>(args[i]) || isIntegerLiteral(args[i])) {
      literalArgs.push_back(i);
    }
  }
  if (literalArgs.empty() || argTypes.size() < args.size()) {
    return false;
  }
  // argTypes may start with the receiver (`self`), which the call's arguments do not list.
  size_t const argTypesOffset = argTypes.size() - args.size();
  // Why an integer literal did not fit the only candidate that takes this many arguments: a
  // better error than "Function not found" (`f(256)` with `f(b: uint8)`).
  std::optional<TypeCheckError> literalRangeError;
  size_t candidatesWithArity = 0;
  for (Value* candidate : candidates) {
    Type* fnType = candidate != nullptr ? candidate->getType() : nullptr;
    if (fnType == nullptr || !fnType->is(BaseType::TY_FUNCTION) ||
        !fnType->getGenericParams().empty()) {
      continue;
    }
    std::vector<Field*> const formals = fnType->getFields();
    if (formals.size() != argTypesOffset + args.size()) {
      continue;
    }
    ++candidatesWithArity;
    std::vector<Type*> retyped = argTypes;
    bool fits = true;
    for (size_t i : literalArgs) {
      Type* formal = formals[argTypesOffset + i]->type;
      if (env != nullptr && !env->empty() && formal != nullptr) {
        formal = substituteInType(formal, *env); // `list<K>` of `Set<int>` is `list<int>`
      }
      if (formal != nullptr && formal->is(BaseType::TY_PTR) &&
          formal->getElementType() != nullptr && formal->getElementType()->is(BaseType::TY_CLASS)) {
        formal = formal->getElementType();
      }
      if (formal == nullptr || formal->is(BaseType::TY_GENERIC)) {
        fits = false; // a type parameter is inferred from the argument, not the other way round
        break;
      }
      if (isIntegerLiteral(args[i])) {
        // `f(5)` with `f(b: uint8)`: the literal takes the parameter's integer type if it fits.
        if (!formal->is(BaseType::TY_INT)) {
          fits = false;
          break;
        }
        try {
          checkIntegerLiteralFits(args[i], formal);
        } catch (const TypeCheckError& error) {
          if (!literalRangeError.has_value()) {
            literalRangeError = error;
          }
          fits = false;
          break;
        }
        retyped[argTypesOffset + i] = formal;
        continue;
      }
      try {
        visitExprWithExpectedType(result, args[i], formal);
      } catch (const TypeCheckError&) {
        fits = false;
        break;
      }
      retyped[argTypesOffset + i] = typeAsPtrIfClassForOverload(result->getType());
    }
    if (fits) {
      argTypes = std::move(retyped);
      return true;
    }
  }
  // None fits: type the literals on their own again (as the failed lookup saw them); one that
  // has no type of its own reports why here.
  if (literalRangeError.has_value() && candidatesWithArity == 1) {
    throw *literalRangeError;
  }
  for (size_t i : literalArgs) {
    if (!isIntegerLiteral(args[i])) {
      visitExprWithExpectedType(result, args[i], nullptr);
    }
  }
  return false;
}

auto Typechecker::markPrivateFunctionsCalledFromGenericCode(const std::string& name) -> void {
  if (currentGenericTypes.empty()) {
    return;
  }
  // Every overload: a specialization picks its own (`__display_element(text: str)` for
  // `list<str>`, though the template's call resolved to the generic one).
  for (Value* fn : scope->functionsNamedInChain(name)) {
    if (fn != nullptr && !fn->isExported() && fn->getMemberDeclaredInClass() == nullptr &&
        fn->getDeclarationFilePath() == mainFilePath) {
      fn->setCalledFromGenericCode(true);
    }
  }
}

auto Typechecker::isIntegerLiteral(const Expression* node) -> bool {
  if (const auto* unary = llvm::dyn_cast_if_present<UnaryOp>(node);
      unary != nullptr && unary->getOperator() == TokenType::MINUS) {
    node = unary->getExpression();
  }
  const auto* literal = llvm::dyn_cast_if_present<Literal>(node);
  return literal != nullptr && literal->getType() == TokenType::INTEGER;
}

auto Typechecker::maybeRetypeCallArgsForStringLiteralOverload(std::unique_ptr<lesma::Value>& result,
                                                              const FuncCall* node,
                                                              std::vector<Type*>& argTypes)
    -> bool {
  bool hasStringLit = false;
  for (Expression* arg : node->getArguments()) {
    if (auto* lit = llvm::dyn_cast_if_present<Literal>(arg);
        lit != nullptr && lit->getType() == TokenType::STRING) {
      hasStringLit = true;
      break;
    }
  }
  if (!hasStringLit) {
    return false;
  }
  argTypes.clear();
  for (Expression* arg : node->getArguments()) {
    if (auto* lit = llvm::dyn_cast_if_present<Literal>(arg);
        lit != nullptr && lit->getType() == TokenType::STRING) {
      Type* cstrT = types.primitive(BaseType::TY_STRING);
      visitExprWithExpectedType(result, lit, cstrT);
      lit->setResolvedStrClassType(nullptr);
    } else {
      result = arg->accept(*this);
    }
    argTypes.push_back(typeAsPtrIfClassForOverload(result->getType()));
  }
  return true;
}

auto Typechecker::deferGenericClassInferenceToContextualExpected(Type* classType) const -> bool {
  if (classType == nullptr) {
    return false;
  }
  // Non-generic classes must keep using tryFinishGenericClassCallWithInferredTypeArgs (or the
  // later lookupConstructor path). Deferring skips that early return and leaves callee unset.
  if (getDeclaredGenericParams(classType).empty()) {
    return false;
  }
  Type* expected = currentExpectedType();
  if (expected == nullptr) {
    return false;
  }
  Type* shape = expected;
  if (shape->is(BaseType::TY_PTR) && shape->getElementType() != nullptr) {
    shape = shape->getElementType();
  }
  Type* classTmpl = classType;
  if (auto it = specializedTypeToTemplate.find(classType); it != specializedTypeToTemplate.end()) {
    classTmpl = it->second;
  }
  Type* expTmpl = shape;
  if (auto it = specializedTypeToTemplate.find(shape); it != specializedTypeToTemplate.end()) {
    expTmpl = it->second;
  }
  return classTmpl->isEqual(expTmpl);
}

auto Typechecker::materializeForCallSite(Type* t, SymbolTable* importedScope) -> Type* {
  if (t == nullptr) {
    return nullptr;
  }
  return importedScope != nullptr ? materializeImportedType(t) : t;
}

void Typechecker::visitCallArgumentsIgnoringResult(const FuncCall* fc) {
  if (fc == nullptr) {
    return;
  }
  for (Expression* arg : fc->getArguments()) {
    arg->accept(*this);
  }
}

void Typechecker::tryPeelDotReceiverFromNamedImportStub(std::unique_ptr<lesma::Value>& result,
                                                        const DotOp* node, Type*& base,
                                                        bool& dotLeftDenotesTypeName) {
  auto* leftLit = llvm::dyn_cast_if_present<Literal>(node->getLeft());
  if (leftLit == nullptr || leftLit->getType() != TokenType::IDENTIFIER ||
      result->getCategory() != ValueCategory::MODULE_SYMBOL || base == nullptr ||
      !base->is(BaseType::TY_IMPORT)) {
    return;
  }
  if (auto srcIt = importedNameToSource.find(leftLit->getValue());
      srcIt != importedNameToSource.end()) {
    if (SymbolTable* imp = getOrTypecheckImport(srcIt->second.first)) {
      if (Value* exported = imp->lookup(srcIt->second.second);
          exported != nullptr && exported->getType() != nullptr &&
          exported->getType()->isOneOf(
              {BaseType::TY_CLASS, BaseType::TY_ENUM, BaseType::TY_TRAIT_EXISTENTIAL})) {
        base = materializeImportedType(exported->getType());
        dotLeftDenotesTypeName = true;
      }
    }
  }
  // `alias.Type` (a module imported as `alias`) is a type receiver for the enclosing dot:
  // handleDotOpTyImportReceiver yields it.
}

void Typechecker::typecheckDotUnionMethodCall(std::unique_ptr<lesma::Value>& result, Type* unionTy,
                                              const DotOp* node, FuncCall* fc) {
  if (!fc->getExplicitTypeArgs().empty()) {
    throw TypeCheckError(node->getSpan(),
                         "Explicit type arguments are not supported on union method calls");
  }
  std::vector<Type*> argTypes = overloadArgTypesFromCall(result, fc);
  Type* commonRet = nullptr;
  Value* resolvedSymbol = nullptr;
  for (Type* mem : unionTy->getUnionMembers()) {
    if (mem == nullptr || !mem->is(BaseType::TY_CLASS)) {
      throw TypeCheckError(node->getSpan(),
                           "Calling a method on a union requires every variant to be a class "
                           "type");
    }
    ResolvedMethodCallInfo resolved =
        resolveMethodWithTraitEnv(mem, fc->getName(), argTypes, node->getSpan());
    if (resolved.returnType == nullptr) {
      throw TypeCheckError(node->getSpan(), "Method '{}' is not available on all union members",
                           fc->getName());
    }
    verifyGenericTraitBounds(resolved.method, resolved.traitBoundSubs, node->getSpan());
    if (commonRet == nullptr) {
      commonRet = resolved.returnType;
    } else if (!commonRet->isEqual(resolved.returnType)) {
      throw TypeCheckError(node->getSpan(),
                           "Method '{}' has incompatible return types across union members",
                           fc->getName());
    }
    resolvedSymbol = resolved.method;
  }
  fc->setResolvedSymbol(resolvedSymbol);
  result = std::make_unique<Value>(commonRet);
}

void Typechecker::finishGenericClassCallWithExplicitTypeArgs(
    std::unique_ptr<lesma::Value>& result, const FuncCall* callSite, Type* classType,
    const std::vector<Type*>& argTypes, SymbolTable* ctorLookupScope,
    bool markConstructorSymbolRead, const std::function<void()>& afterSpecialize) {
  const std::vector<std::string>& genericParamNames = getDeclaredGenericParams(classType);
  std::vector<Type*> explicitTypes;
  collectExplicitTypesFromCallByVisit(result, callSite, explicitTypes);
  if (explicitTypes.size() != genericParamNames.size()) {
    throw TypeCheckError(callSite->getSpan(),
                         "Explicit type argument count {} does not match "
                         "generic class parameter count {}",
                         explicitTypes.size(), genericParamNames.size());
  }
  std::unordered_map<std::string, Type*> env;
  for (size_t i = 0; i < genericParamNames.size(); ++i) {
    env[genericParamNames[i]] = explicitTypes[i];
  }
  Type* specialized = getOrCreateSpecializedClassType(classType, genericParamNames, env);
  Value* constructor = nullptr;
  if (!argTypes.empty()) {
    Type* ptrToClass = typeAsPtrIfClassForOverload(classType);
    std::vector<Type*> constructorParamTypes = {ptrToClass};
    constructorParamTypes.insert(constructorParamTypes.end(), argTypes.begin(), argTypes.end());
    constructor =
        lookupConstructorForAllocatedClass(ctorLookupScope, constructorParamTypes, classType);
    if (constructor == nullptr) {
      throw TypeCheckError(callSite->getSpan(),
                           "Constructor not found for {} with given type arguments",
                           callSite->getName());
    }
    enforcePrivateMemberReadable(callSite->getSpan(), constructor);
  } else {
    Type* templateClass = classType;
    if (auto it = specializedTypeToTemplate.find(classType);
        it != specializedTypeToTemplate.end()) {
      templateClass = it->second;
    }
    auto astIt = classAstByType.find(templateClass);
    if (astIt != classAstByType.end()) {
      bool hasAnyExplicitNew = false;
      const FuncDecl* zeroArgCtor = nullptr;
      for (FuncDecl* method : astIt->second->getMethods()) {
        if (method == nullptr || method->getName() != "new") {
          continue;
        }
        hasAnyExplicitNew = true;
        if (method->getParameters().empty()) {
          zeroArgCtor = method;
          break;
        }
      }
      if (zeroArgCtor != nullptr) {
        if (zeroArgCtor->getIsPrivate() &&
            !classLexicalScopeMatchesForPrivate(currentClassType, templateClass)) {
          throw TypeCheckError(callSite->getSpan(),
                               "Cannot access private member '{}' from this context", "new");
        }
        Type* ptrToClass = typeAsPtrIfClassForOverload(classType);
        std::vector<Type*> constructorParamTypes = {ptrToClass};
        constructor =
            lookupConstructorForAllocatedClass(ctorLookupScope, constructorParamTypes, classType);
      } else if (hasAnyExplicitNew) {
        throw TypeCheckError(callSite->getSpan(),
                             "Constructor not found for {} with given type arguments",
                             callSite->getName());
      }
    }
  }
  Value* constructorForMark = constructor;
  if (!argTypes.empty()) {
    auto ctorParams = constructor->getType()->getFields();
    for (size_t i = 1; i < ctorParams.size() && i - 1 < argTypes.size(); ++i) {
      Type* expected = substituteInType(ctorParams[i]->type, env);
      if (expected != nullptr && !isLosslesslyAssignableTo(argTypes[i - 1], expected)) {
        throw TypeCheckError(callSite->getSpan(),
                             "Argument type {} does not match explicit parameter type {}",
                             argTypes[i - 1]->toString(), expected->toString());
      }
    }
  }
  if (markConstructorSymbolRead && constructorForMark != nullptr) {
    markValueRead(constructorForMark);
  }
  if (afterSpecialize) {
    afterSpecialize();
  }
  result = std::make_unique<Value>(specialized);
  callSite->setAllocatedClassMonomorph(specialized);
}

auto Typechecker::tryFinishGenericClassCallWithInferredTypeArgs(
    std::unique_ptr<lesma::Value>& result, const FuncCall* callSite, Type* classType,
    const std::vector<Type*>& argTypes, SymbolTable* ctorLookupScope,
    bool markConstructorSymbolRead, const std::function<void()>& afterSuccess) -> bool {
  if (argTypes.empty()) {
    return false;
  }
  const std::vector<std::string>& genericParamNames = getDeclaredGenericParams(classType);
  Type* ptrToClass = typeAsPtrIfClassForOverload(classType);
  std::vector<Type*> constructorParamTypes = {ptrToClass};
  constructorParamTypes.insert(constructorParamTypes.end(), argTypes.begin(), argTypes.end());
  Value* constructor =
      lookupConstructorForAllocatedClass(ctorLookupScope, constructorParamTypes, classType);
  if (constructor == nullptr) {
    return false;
  }
  enforcePrivateMemberReadable(callSite->getSpan(), constructor);
  std::unordered_map<std::string, Type*> env;
  auto* funcType = constructor->getType();
  auto ctorParams = funcType->getFields();
  for (size_t i = 1; i < ctorParams.size() && i - 1 < argTypes.size(); ++i) {
    inferGenericBindings(ctorParams[i]->type, argTypes[i - 1], env, callSite->getSpan());
  }
  Type* specialized = getOrCreateSpecializedClassType(classType, genericParamNames, env);
  if (markConstructorSymbolRead) {
    markValueRead(constructor);
  }
  if (afterSuccess) {
    afterSuccess();
  }
  result = std::make_unique<Value>(specialized);
  callSite->setAllocatedClassMonomorph(specialized);
  return true;
}

void Typechecker::typecheckExplicitResolvedMethodTypeArgsIfPresent(
    std::unique_ptr<lesma::Value>& result, const FuncCall* fc, Type* methodType,
    std::unordered_map<std::string, Type*>& methodTypeEnv, const std::vector<Type*>& methodArgTypes,
    llvm::SMRange span) {
  if (fc->getExplicitTypeArgs().empty()) {
    return;
  }
  std::vector<Type*> explicitTypes;
  std::vector<TypeExpr*> const tas = fc->getExplicitTypeArgs();
  explicitTypes.reserve(tas.size());
  for (TypeExpr* texpr : tas) {
    explicitTypes.push_back(resolveType(result, texpr));
  }
  const std::vector<std::string>& genericParamNames = getDeclaredGenericParams(methodType);
  if (explicitTypes.size() != genericParamNames.size()) {
    throw TypeCheckError(span,
                         "Explicit type argument count {} does not match "
                         "generic parameter count {}",
                         explicitTypes.size(), genericParamNames.size());
  }
  for (size_t i = 0; i < genericParamNames.size(); ++i) {
    methodTypeEnv[genericParamNames[i]] = explicitTypes[i];
  }
  auto fields = methodType->getFields();
  for (size_t i = 0; i < fields.size() && i < methodArgTypes.size(); ++i) {
    Type* expected = substituteInType(fields[i]->type, methodTypeEnv);
    if (expected != nullptr && !isLosslesslyAssignableTo(methodArgTypes[i], expected)) {
      throw TypeCheckError(span,
                           "Argument type {} does not match explicit "
                           "parameter type {}",
                           methodArgTypes[i]->toString(), expected->toString());
    }
  }
}

void Typechecker::mergeMethodGenericParamsFromArgumentsWhenNoExplicitTypeArgs(
    const FuncCall* fc, Type* methodType, const std::vector<Type*>& methodArgTypes,
    std::unordered_map<std::string, Type*>& traitBoundSubs, llvm::SMRange span) {
  if (!fc->getExplicitTypeArgs().empty()) {
    return;
  }
  const auto& methodGenericNames = methodType->getGenericParams();
  if (methodGenericNames.empty()) {
    return;
  }
  std::unordered_map<std::string, Type*> extraInferred;
  auto fields = methodType->getFields();
  for (size_t i = 0; i < fields.size() && i < methodArgTypes.size(); ++i) {
    inferGenericBindings(fields[i]->type, methodArgTypes[i], extraInferred, span);
  }
  mergeInferredGenericBindings(traitBoundSubs, extraInferred, span, &methodGenericNames);
}

void Typechecker::mergeInferredGenericBindings(
    std::unordered_map<std::string, Type*>& targetBindings,
    const std::unordered_map<std::string, Type*>& inferredBindings, llvm::SMRange span,
    const std::vector<std::string>* allowedGenericNames) {
  for (const auto& kv : inferredBindings) {
    if (allowedGenericNames != nullptr &&
        std::find(allowedGenericNames->begin(), allowedGenericNames->end(), kv.first) ==
            allowedGenericNames->end()) {
      continue;
    }
    auto existingIt = targetBindings.find(kv.first);
    if (existingIt == targetBindings.end()) {
      targetBindings[kv.first] = kv.second;
      continue;
    }
    if (existingIt->second == nullptr || kv.second == nullptr) {
      if (existingIt->second == kv.second) {
        continue;
      }
      throw TypeCheckError(span, "Conflicting inferred types for generic parameter {}: {} and {}",
                           kv.first,
                           existingIt->second != nullptr ? existingIt->second->toString() : "void",
                           kv.second != nullptr ? kv.second->toString() : "void");
    }
    if (existingIt->second->isEqual(kv.second) ||
        (isAssignableTo(kv.second, existingIt->second) &&
         !isLossyImplicitConversion(kv.second, existingIt->second))) {
      continue;
    }
    if (isAssignableTo(existingIt->second, kv.second) &&
        !isLossyImplicitConversion(existingIt->second, kv.second)) {
      existingIt->second = kv.second;
      continue;
    }
    throw TypeCheckError(span, "Conflicting inferred types for generic parameter {}: {} and {}",
                         kv.first, existingIt->second->toString(), kv.second->toString());
  }
}

auto Typechecker::superMethodReceiverMatchesFormal(Type* formalReceiverClass, Type* staticSuperType)
    -> bool {
  if (formalReceiverClass == nullptr || staticSuperType == nullptr) {
    return false;
  }
  if (formalReceiverClass->isEqual(staticSuperType)) {
    return true;
  }
  if (auto specIt = specializedTypeToTemplate.find(staticSuperType);
      specIt != specializedTypeToTemplate.end() && formalReceiverClass->isEqual(specIt->second)) {
    return true;
  }
  return false;
}

auto Typechecker::lookupConstructorForAllocatedClass(SymbolTable* tab,
                                                     const std::vector<Type*>& ctorParamTypes,
                                                     Type* classType) -> Value* {
  if (tab == nullptr) {
    return nullptr;
  }
  if (classType != nullptr && getDeclaredGenericParams(classType).empty()) {
    if (Value* exact =
            tab->lookupFunction("new", ctorParamTypes, FunctionLookupKind::OVERLOAD_IDENTITY);
        exact != nullptr) {
      return exact;
    }
  }
  return tab->lookupFunction("new", ctorParamTypes);
}

auto Typechecker::lookupZeroArgConstructorForAllocatedClass(SymbolTable* tab, Type* classType)
    -> Value* {
  if (tab == nullptr || classType == nullptr) {
    return nullptr;
  }
  Type* classTemplate = classType;
  if (auto it = specializedTypeToTemplate.find(classType); it != specializedTypeToTemplate.end()) {
    classTemplate = it->second;
  }
  for (SymbolTable* cursor = tab; cursor != nullptr; cursor = cursor->getParent()) {
    for (Value* candidate : cursor->getSymbols()) {
      if (candidate == nullptr || candidate->getName() != "new" ||
          candidate->getType() == nullptr) {
        continue;
      }
      auto const& fields = candidate->getType()->getFields();
      if (fields.empty() || fields[0] == nullptr || fields[0]->type == nullptr) {
        continue;
      }
      // `new(self)`, or one whose other parameters all have defaults (`Shape()` for
      // `new(name: str = "shape")`).
      if (!llvm::all_of(llvm::drop_begin(fields), [](const Field* field) -> bool {
            return field != nullptr && field->defaultValue != nullptr;
          })) {
        continue;
      }
      Type* selfTy = fields[0]->type;
      if (!selfTy->is(BaseType::TY_PTR) || selfTy->getElementType() == nullptr) {
        continue;
      }
      Type* formalClass = selfTy->getElementType();
      Type* formalTemplate = formalClass;
      if (auto it = specializedTypeToTemplate.find(formalClass);
          it != specializedTypeToTemplate.end()) {
        formalTemplate = it->second;
      }
      if (formalTemplate->isEqual(classTemplate)) {
        return candidate;
      }
    }
  }
  return nullptr;
}

auto Typechecker::resolveFuncCallCalleeOrEarlyReturn(std::unique_ptr<lesma::Value>& result,
                                                     const FuncCall* node,
                                                     std::vector<Type*>& argTypes,
                                                     SymbolTable*& importedScope,
                                                     bool& funcCallResolvedViaImportedNameBinding,
                                                     Value*& callee) -> bool {
  if (callee != nullptr) {
    return false;
  }
  Value* importStubForCalleeName = nullptr;
  Value* sym = scope->lookup(node->getName());
  std::string importedName;
  if (auto importedIt = importedNameToSource.find(node->getName());
      importedIt != importedNameToSource.end()) {
    importedScope = getOrTypecheckImport(importedIt->second.first);
    importedName = importedIt->second.second;
  }
  if (sym == nullptr || sym->getType()->is(BaseType::TY_IMPORT)) {
    if (sym != nullptr && sym->getType()->is(BaseType::TY_IMPORT)) {
      importStubForCalleeName = sym;
    }
    if (importedScope != nullptr) {
      sym = importedScope->lookup(importedName);
      callee = importedScope->lookupFunction(importedName, argTypes);
      if (callee == nullptr &&
          retypeLiteralArgsForCandidates(
              result, node, importedScope->functionsNamedInChain(importedName), argTypes)) {
        callee = importedScope->lookupFunction(importedName, argTypes);
      }
      if (callee != nullptr) {
        funcCallResolvedViaImportedNameBinding = true;
      }
    }
  }
  auto markImportStubIfCalleeWasNamedImport = [&]() {
    if (importStubForCalleeName != nullptr) {
      markValueRead(importStubForCalleeName);
    }
  };
  if (callee == nullptr && sym != nullptr) {
    node->setResolvedSymbol(sym);
    if (sym->getType()->is(BaseType::TY_CLASS)) {
      Type* classType = materializeForCallSite(sym->getType(), importedScope);
      if (!node->getExplicitTypeArgs().empty()) {
        SymbolTable* ctorScope = importedScope != nullptr ? importedScope : scope;
        finishGenericClassCallWithExplicitTypeArgs(result, node, classType, argTypes, ctorScope,
                                                   true,
                                                   [&] { markImportStubIfCalleeWasNamedImport(); });
        return true;
      }
      if (!node->getArguments().empty()) {
        SymbolTable* ctorScope = importedScope != nullptr ? importedScope : scope;
        if (deferGenericClassInferenceToContextualExpected(classType)) {
          Type* ptrToClass = typeAsPtrIfClassForOverload(classType);
          std::vector<Type*> constructorParamTypes = {ptrToClass};
          constructorParamTypes.insert(constructorParamTypes.end(), argTypes.begin(),
                                       argTypes.end());
          if (Value* ctor =
                  lookupConstructorForAllocatedClass(ctorScope, constructorParamTypes, classType);
              ctor != nullptr) {
            enforcePrivateMemberReadable(node->getSpan(), ctor);
            markValueRead(ctor);
            markImportStubIfCalleeWasNamedImport();
            callee = ctor;
          }
        }
        if (callee == nullptr && tryFinishGenericClassCallWithInferredTypeArgs(
                                     result, node, classType, argTypes, ctorScope, true,
                                     [&] { markImportStubIfCalleeWasNamedImport(); })) {
          return true;
        }
      }
      if (node->getArguments().empty()) {
        SymbolTable* ctorScope = importedScope != nullptr ? importedScope : scope;
        Value* constructor = lookupZeroArgConstructorForAllocatedClass(ctorScope, classType);
        if (constructor == nullptr) {
          throw TypeCheckError(node->getSpan(), "Constructor not found for {}", node->getName());
        }
        enforcePrivateMemberReadable(node->getSpan(), constructor);
        markValueRead(constructor);
        markImportStubIfCalleeWasNamedImport();
        result = std::make_unique<Value>(classType);
        return true;
      }
    }
    if (sym->getType()->is(BaseType::TY_ENUM)) {
      markImportStubIfCalleeWasNamedImport();
      result = std::make_unique<Value>(materializeForCallSite(sym->getType(), importedScope));
      return true;
    }
    if (sym->getType()->is(BaseType::TY_IMPORT)) {
      result = std::make_unique<Value>(types.primitive(BaseType::TY_VOID));
      return true;
    }
  }
  if (callee == nullptr && maybeRetypeCallArgsForStringLiteralOverload(result, node, argTypes)) {
    std::optional<size_t> const explicitGenericArity =
        node->getExplicitTypeArgs().empty()
            ? std::nullopt
            : std::optional<size_t>(node->getExplicitTypeArgs().size());
    callee = scope->lookupFunction(node->getName(), argTypes, FunctionLookupKind::VALUE, nullptr,
                                   nullptr, explicitGenericArity);
    if (callee == nullptr) {
      Value* classSym = scope->lookupStruct(node->getName());
      if (classSym == nullptr) {
        auto classImportedIt = importedNameToSource.find(node->getName());
        if (classImportedIt != importedNameToSource.end()) {
          SymbolTable* imp = getOrTypecheckImport(classImportedIt->second.first);
          if (imp != nullptr) {
            classSym = imp->lookupStruct(classImportedIt->second.second);
          }
        }
      }
      if (classSym != nullptr && classSym->getType()->is(BaseType::TY_CLASS)) {
        Type* classType = materializeForCallSite(classSym->getType(), importedScope);
        Type* ptrToClass = typeAsPtrIfClassForOverload(classType);
        std::vector<Type*> constructorParamTypes = {ptrToClass};
        constructorParamTypes.insert(constructorParamTypes.end(), argTypes.begin(), argTypes.end());
        callee = lookupConstructorForAllocatedClass(scope, constructorParamTypes, classType);
        if (callee != nullptr) {
          enforcePrivateMemberReadable(node->getSpan(), callee);
        }
        if (callee == nullptr) {
          auto ctorImportedIt = importedNameToSource.find(node->getName());
          if (ctorImportedIt != importedNameToSource.end()) {
            SymbolTable* imp = getOrTypecheckImport(ctorImportedIt->second.first);
            if (imp != nullptr) {
              callee = lookupConstructorForAllocatedClass(imp, constructorParamTypes, classType);
              if (callee != nullptr) {
                funcCallResolvedViaImportedNameBinding = true;
                enforcePrivateMemberReadable(node->getSpan(), callee);
              }
            }
          }
        }
      }
    }
    if (callee == nullptr) {
      auto importedIt = importedNameToSource.find(node->getName());
      if (importedIt != importedNameToSource.end()) {
        importedScope = getOrTypecheckImport(importedIt->second.first);
        if (importedScope != nullptr) {
          std::optional<size_t> const explicitGenericArity =
              node->getExplicitTypeArgs().empty()
                  ? std::nullopt
                  : std::optional<size_t>(node->getExplicitTypeArgs().size());
          callee = importedScope->lookupFunction(importedIt->second.second, argTypes,
                                                 FunctionLookupKind::VALUE, nullptr, nullptr,
                                                 explicitGenericArity);
          if (callee != nullptr) {
            funcCallResolvedViaImportedNameBinding = true;
          }
        }
      }
    }
  }
  if (callee == nullptr) {
    if (Value* broken = functionWithSignatureErrorsNamed(
            scope->functionsNamedInChain(node->getName()), nullptr)) {
      // Its declaration already reported why; don't add "Function not found" for every call.
      node->setResolvedSymbol(broken);
      Type* ret = broken->getType()->getReturnType();
      result = std::make_unique<Value>(ret != nullptr ? ret : types.primitive(BaseType::TY_VOID));
      return true;
    }
    throw TypeCheckError(node->getSpan(), "Function not found: {}", node->getName());
  }
  return false;
}

auto Typechecker::functionWithSignatureErrorsNamed(const std::vector<Value*>& candidates,
                                                   Type* declaredInClass) const -> Value* {
  for (Value* candidate : candidates) {
    if (candidate == nullptr || !functionsWithSignatureErrors.contains(candidate)) {
      continue;
    }
    Type* memberOf = candidate->getMemberDeclaredInClass();
    if ((declaredInClass == nullptr && memberOf == nullptr) ||
        (declaredInClass != nullptr && memberOf != nullptr && memberOf->isEqual(declaredInClass))) {
      return candidate;
    }
  }
  return nullptr;
}

auto Typechecker::visit(const FuncCall* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  node->clearGenericBindingEnv();
  node->setContextualEnumMonomorph(nullptr);
  node->setNarrowedCalleeType(nullptr);
  // `f(x)` with `f: func(int) -> int?` narrowed to the function: checked as a call of a function
  // variable `f` of the narrowed type (codegen binds the narrowed value the same way).
  if (Value* holder = scope->lookup(node->getName());
      holder != nullptr && holder->getType() != nullptr &&
      holder->getType()->is(BaseType::TY_UNION) &&
      (holder->getDeclarationKind() == ValueDeclarationKind::VARIABLE ||
       holder->getDeclarationKind() == ValueDeclarationKind::PARAMETER)) {
    if (Type* narrowed = lookupUnionNarrowedType(holder);
        narrowed != nullptr && narrowed->is(BaseType::TY_FUNCTION)) {
      markValueRead(holder);
      SymbolTable* const outer = scope;
      scope = outer->createChildBlock("narrowed_call");
      auto binding = std::make_unique<Value>(node->getName(), narrowed);
      binding->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
      binding->setDeclarationKind(ValueDeclarationKind::VARIABLE);
      binding->setStoresFuncValuePair(true);
      binding->setUsed(true);
      scope->insertSymbol(std::move(binding));
      try {
        result = visit(node);
      } catch (...) {
        scope = outer;
        throw;
      }
      scope = outer;
      node->setNarrowedCalleeType(narrowed);
      return result;
    }
  }
  std::vector<Type*> argTypes = overloadArgTypesFromCall(result, node);
  if (visitListIntrinsicCall(result, node, argTypes)) {
    return result;
  }
  if (!node->getExplicitTypeArgs().empty()) {
    Value* classSym = scope->lookup(node->getName());
    if (classSym != nullptr && classSym->getType()->is(BaseType::TY_CLASS)) {
      node->setResolvedSymbol(classSym);
      Type* classType = classSym->getType();
      finishGenericClassCallWithExplicitTypeArgs(result, node, classType, argTypes, scope, true,
                                                 {});
      return result;
    }
  }

  SymbolTable* importedScope = nullptr;
  std::optional<size_t> const explicitGenericArity =
      node->getExplicitTypeArgs().empty()
          ? std::nullopt
          : std::optional<size_t>(node->getExplicitTypeArgs().size());
  Value* callee = scope->lookupFunction(node->getName(), argTypes, FunctionLookupKind::VALUE,
                                        nullptr, nullptr, explicitGenericArity);
  if (callee == nullptr && !importedNameToSource.contains(node->getName()) &&
      retypeLiteralArgsForCandidates(result, node, scope->functionsNamedInChain(node->getName()),
                                     argTypes)) {
    callee = scope->lookupFunction(node->getName(), argTypes, FunctionLookupKind::VALUE, nullptr,
                                   nullptr, explicitGenericArity);
  }
  bool funcCallResolvedViaImportedNameBinding = false;
  if (resolveFuncCallCalleeOrEarlyReturn(result, node, argTypes, importedScope,
                                         funcCallResolvedViaImportedNameBinding, callee)) {
    return result;
  }
  if (!callee->getType()->is(BaseType::TY_FUNCTION)) {
    throw TypeCheckError(node->getSpan(), "Not a function: {}", node->getName());
  }
  // Calling a closure held by an enclosing function's variable or parameter captures it too.
  if (Value* shadow = lambdaCaptureShadowFor(callee, node->getName(), node->getSpan())) {
    markValueRead(callee);
    callee = shadow;
  }
  node->setResolvedSymbol(callee);
  markPrivateFunctionsCalledFromGenericCode(node->getName());
  if (Type* expected = currentExpectedType(); expected != nullptr) {
    Type* expectedShape = expected;
    if (expectedShape->is(BaseType::TY_PTR) && expectedShape->getElementType() != nullptr) {
      expectedShape = expectedShape->getElementType();
    }
    Type* calleeReturn = callee->getType()->getReturnType();
    if (expectedShape != nullptr && calleeReturn != nullptr &&
        expectedShape->is(BaseType::TY_ENUM) && calleeReturn->is(BaseType::TY_ENUM)) {
      Type* expectedTemplate = expectedShape;
      if (auto it = specializedTypeToTemplate.find(expectedShape);
          it != specializedTypeToTemplate.end()) {
        expectedTemplate = it->second;
      }
      Type* returnTemplate = calleeReturn;
      if (auto it = specializedTypeToTemplate.find(calleeReturn);
          it != specializedTypeToTemplate.end()) {
        returnTemplate = it->second;
      }
      if (expectedTemplate->isEqual(returnTemplate)) {
        node->setContextualEnumMonomorph(expectedShape);
      }
    }
  }
  markValueRead(callee);
  if (funcCallResolvedViaImportedNameBinding) {
    if (Value* importStub = scope->lookup(node->getName());
        importStub != nullptr && importStub->getCategory() == ValueCategory::MODULE_SYMBOL &&
        importStub->getType() != nullptr && importStub->getType()->is(BaseType::TY_IMPORT)) {
      markValueRead(importStub);
    }
  }

  completeOrdinaryFuncCallTyping(result, node, callee, importedScope, argTypes);
  return result;
}

void Typechecker::completeOrdinaryFuncCallTyping(std::unique_ptr<lesma::Value>& result,
                                                 const FuncCall* node, Value* callee,
                                                 SymbolTable* importedScope,
                                                 std::vector<Type*> argTypes) {
  auto* funcType = callee->getType();
  auto fields = funcType->getFields();

  if (!node->getExplicitTypeArgs().empty()) {
    std::vector<Type*> explicitTypes;
    collectExplicitTypesFromCallByVisit(result, node, explicitTypes);
    const std::vector<std::string>& genericParamNames = getDeclaredGenericParams(funcType);
    if (explicitTypes.size() != genericParamNames.size()) {
      throw TypeCheckError(node->getSpan(),
                           "Explicit type argument count {} does not match "
                           "generic parameter count {}",
                           explicitTypes.size(), genericParamNames.size());
    }
    std::unordered_map<std::string, Type*> explicitSubst;
    for (size_t i = 0; i < genericParamNames.size(); ++i) {
      explicitSubst[genericParamNames[i]] = explicitTypes[i];
    }
    retypeCallArgumentsWithExpectedParams(result, node, funcType, explicitSubst, argTypes);
    for (size_t i = 0; i < fields.size() && i < argTypes.size(); ++i) {
      Type* expected = substituteInType(fields[i]->type, explicitSubst);
      if (expected != nullptr && !isLosslesslyAssignableTo(argTypes[i], expected)) {
        throw TypeCheckError(node->getSpan(),
                             "Argument type {} does not match explicit "
                             "parameter type {}",
                             argTypes[i]->toString(), expected->toString());
      }
    }
    if (callee->getName() == "new" && !fields.empty() && fields[0]->type->is(BaseType::TY_PTR)) {
      Type* monomorph = substituteInType(fields[0]->type->getElementType(), explicitSubst);
      Type* valueType = monomorph;
      if (importedScope != nullptr && monomorph != nullptr) {
        const bool alreadyRegisteredSpecialized =
            specializedTypeToTemplate.contains(monomorph) ||
            specializedTypeEnv.contains(monomorph) ||
            std::ranges::any_of(specializedClassTypes, [monomorph](const auto& entry) {
              return entry.second == monomorph;
            });
        if (!alreadyRegisteredSpecialized) {
          valueType = materializeImportedType(monomorph);
        }
      }
      result = std::make_unique<Value>(valueType);
      node->setAllocatedClassMonomorph(valueType);
    } else {
      Type* retType = substituteInType(funcType->getReturnType(), explicitSubst);
      result = std::make_unique<Value>(materializeForCallSite(retType, importedScope));
    }
    if (callee->getName() != "new" && !funcType->getGenericParams().empty()) {
      node->setGenericBindingEnv(explicitSubst);
    }
    verifyGenericTraitBounds(callee, explicitSubst, node->getSpan());
    return;
  }

  std::unordered_map<std::string, Type*> localGenericTypes;

  Type* expectedShape = nullptr;
  if (Type* expected = currentExpectedType(); expected != nullptr) {
    expectedShape = expected;
    if (expectedShape->is(BaseType::TY_PTR) && expectedShape->getElementType() != nullptr) {
      expectedShape = expectedShape->getElementType();
    }
  }

  Type* patternForExpectedInference = nullptr;
  if (callee->getName() == "new" && !fields.empty() && fields[0]->type != nullptr &&
      fields[0]->type->is(BaseType::TY_PTR) && fields[0]->type->getElementType() != nullptr) {
    patternForExpectedInference = fields[0]->type->getElementType();
  } else if (funcType->getReturnType() != nullptr &&
             !funcType->getReturnType()->is(BaseType::TY_VOID)) {
    patternForExpectedInference = funcType->getReturnType();
  }

  if (expectedShape != nullptr && patternForExpectedInference != nullptr) {
    inferGenericBindings(patternForExpectedInference, expectedShape, localGenericTypes,
                         node->getSpan());
    retypeCallArgumentsWithExpectedParams(result, node, funcType, localGenericTypes, argTypes);
  }
  size_t fieldBegin = 0;
  if (!fields.empty() && fields[0]->name == "self") {
    fieldBegin = 1;
  }
  for (size_t i = 0; i < argTypes.size(); ++i) {
    size_t const fi = fieldBegin + i;
    if (fi >= fields.size()) {
      break;
    }
    inferGenericBindings(fields[fi]->type, argTypes[i], localGenericTypes, node->getSpan());
  }
  if (expectedShape != nullptr && patternForExpectedInference != nullptr) {
    inferGenericBindings(patternForExpectedInference, expectedShape, localGenericTypes,
                         node->getSpan());
  }
  if (callee->getName() == "new" && !funcType->getFields().empty() &&
      funcType->getFields()[0]->type->is(BaseType::TY_PTR)) {
    Type* classType = funcType->getFields()[0]->type->getElementType();
    const std::vector<std::string>& genericParamNames = getDeclaredGenericParams(classType);
    Type* specialized =
        getOrCreateSpecializedClassType(classType, genericParamNames, localGenericTypes);
    Type* valueType = specialized;
    result = std::make_unique<Value>(valueType);
    node->setAllocatedClassMonomorph(valueType);
  } else {
    Type* retType = substituteInType(funcType->getReturnType(), localGenericTypes);
    if (retType == nullptr) {
      retType = funcType->getReturnType();
    }
    if (Type* expected = currentExpectedType();
        expected != nullptr && retType != nullptr && retType->is(BaseType::TY_ENUM)) {
      Type* expectedShape = expected;
      if (expectedShape->is(BaseType::TY_PTR) && expectedShape->getElementType() != nullptr) {
        expectedShape = expectedShape->getElementType();
      }
      if (expectedShape->is(BaseType::TY_ENUM)) {
        Type* retTemplate = retType;
        if (auto it = specializedTypeToTemplate.find(retType);
            it != specializedTypeToTemplate.end()) {
          retTemplate = it->second;
        }
        Type* expectedTemplate = expectedShape;
        if (auto it = specializedTypeToTemplate.find(expectedShape);
            it != specializedTypeToTemplate.end()) {
          expectedTemplate = it->second;
        }
        if (retTemplate->isEqual(expectedTemplate)) {
          retType = expectedShape;
        }
      }
    }
    result = std::make_unique<Value>(materializeForCallSite(retType, importedScope));
  }
  if (callee->getName() != "new" && !funcType->getGenericParams().empty()) {
    node->setGenericBindingEnv(localGenericTypes);
  }
  verifyGenericTraitBounds(callee, localGenericTypes, node->getSpan());
}

void Typechecker::retypeCallArgumentsWithExpectedParams(
    std::unique_ptr<lesma::Value>& result, const FuncCall* node, Type* funcType,
    const std::unordered_map<std::string, Type*>& genericBindings, std::vector<Type*>& argTypes) {
  if (node == nullptr || funcType == nullptr || genericBindings.empty()) {
    return;
  }
  auto fields = funcType->getFields();
  size_t fieldBegin = 0;
  if (!fields.empty() && fields[0]->name == "self") {
    fieldBegin = 1;
  }
  for (size_t i = 0; i < node->getArguments().size(); ++i) {
    size_t const fi = fieldBegin + i;
    if (fi >= fields.size()) {
      break;
    }
    Type* expectedParamType = substituteInType(fields[fi]->type, genericBindings);
    if (expectedParamType == nullptr) {
      expectedParamType = fields[fi]->type;
    }
    if (expectedParamType != nullptr && expectedParamType->is(BaseType::TY_PTR) &&
        expectedParamType->getElementType() != nullptr &&
        expectedParamType->getElementType()->is(BaseType::TY_CLASS)) {
      expectedParamType = expectedParamType->getElementType();
    }
    visitExprWithExpectedType(result, node->getArguments()[i], expectedParamType);
    if (i < argTypes.size()) {
      argTypes[i] = typeAsPtrIfClassForOverload(result->getType());
    } else {
      argTypes.push_back(typeAsPtrIfClassForOverload(result->getType()));
    }
  }
}

void Typechecker::typecheckDotOpSuperDispatch(std::unique_ptr<lesma::Value>& result,
                                              const DotOp* node) {
  rejectExplicitDeinitCall(node);
  if (currentClassType == nullptr || currentClassType->getClassSuperclass() == nullptr) {
    throw TypeCheckError(node->getSpan(),
                         "`super` is only valid in a method of a class that has a superclass");
  }
  auto* fc = llvm::dyn_cast_if_present<FuncCall>(node->getRight());
  if (fc == nullptr) {
    throw TypeCheckError(node->getSpan(), "`super` must be used in a call: super.method(...)");
  }
  Type* superTy = currentClassType->getClassSuperclass();
  std::vector<Type*> argTypes = overloadArgTypesFromCall(result, fc);
  // `super.new(self, ...)` passes the receiver; any other `super.method(...)` passes it implicitly
  // (as codegen does), so the lookup sees it as the first argument either way.
  if (fc->getName() != "new" || fc->getArguments().empty()) {
    argTypes.insert(argTypes.begin(), typeAsPtrIfClassForOverload(currentClassType));
  }
  SymbolTable* insertScope =
      currentMethodInsertScope != nullptr ? currentMethodInsertScope : scope->getParent();
  if (insertScope == nullptr) {
    insertScope = scope;
  }
  const std::unordered_map<std::string, Type*>* superSeed = nullptr;
  if (auto envIt = specializedTypeEnv.find(superTy); envIt != specializedTypeEnv.end()) {
    superSeed = &envIt->second;
  }
  Value* method = lookupSuperDispatchMethodInScopeThenImports(insertScope, superTy, fc->getName(),
                                                              argTypes, superSeed);
  if (method == nullptr) {
    throw TypeCheckError(node->getSpan(), "Super method not found: {}", fc->getName());
  }
  fc->setResolvedSymbol(method);
  fc->setSuperDispatch(true);
  enforcePrivateMemberReadable(node->getSpan(), method);
  markValueRead(method);
  std::unordered_map<std::string, Type*> methodTypeEnv;
  if (auto specializedIt = specializedTypeEnv.find(superTy);
      specializedIt != specializedTypeEnv.end()) {
    methodTypeEnv = specializedIt->second;
  }
  finalizeResolvedMethodCallTyping(result, fc, method, methodTypeEnv, argTypes, node->getSpan());
}

void Typechecker::typecheckDotOpClassOrEnumMemberAccess(std::unique_ptr<lesma::Value>& result,
                                                        const DotOp* node, Type* base,
                                                        bool dotLeftDenotesTypeName) {
  if (auto* fc = llvm::dyn_cast_if_present<FuncCall>(node->getRight())) {
    if (isStdListClassType(base) && isMutatingListFunction(fc->getName()) &&
        !isMutableListReceiver(result, node->getLeft())) {
      throw TypeCheckError(node->getSpan(),
                           "Cannot call mutating list method {} on immutable value", fc->getName());
    }
    if (isStdListClassType(base) && fc->getName() == "pop") {
      if (Type* elemType = getStdListElementType(base);
          elemType != nullptr && isNullableType(elemType)) {
        throw TypeCheckError(node->getSpan(),
                             "pop() does not support nullable list element type {} because nil "
                             "marks an empty list",
                             elemType->toString());
      }
    }
    std::vector<Type*> argTypes = overloadArgTypesFromCall(result, fc);
    Type* receiverForLookup = base;
    auto templateIt = specializedTypeToTemplate.find(base);
    if (templateIt != specializedTypeToTemplate.end()) {
      receiverForLookup = templateIt->second;
    }
    std::vector<Type*> methodArgTypes;
    bool const typeNameReceiver =
        dotLeftDenotesTypeName &&
        receiverForLookup->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM});
    if (typeNameReceiver && fc->getName() != "new") {
      methodArgTypes = argTypes;
    } else {
      Type* selfType = receiverForLookup;
      if (receiverForLookup->is(BaseType::TY_CLASS)) {
        selfType = receiverForLookup->is(BaseType::TY_PTR) ? receiverForLookup
                                                           : types.pointerTo(receiverForLookup);
      }
      methodArgTypes.push_back(selfType);
      methodArgTypes.insert(methodArgTypes.end(), argTypes.begin(), argTypes.end());
    }
    std::unordered_map<std::string, Type*> methodTypeEnv;
    auto specializedIt = specializedTypeEnv.find(base);
    if (specializedIt != specializedTypeEnv.end()) {
      methodTypeEnv = specializedIt->second;
    }
    Type* requiredDeclaredInClass =
        typeNameReceiver && fc->getName() != "new" ? receiverForLookup : nullptr;
    std::optional<size_t> const explicitMethodGenericArity =
        fc->getExplicitTypeArgs().empty() ? std::nullopt
                                          : std::optional<size_t>(fc->getExplicitTypeArgs().size());
    Value* method = lookupFunctionInScopeThenImportedModuleCaches(
        fc->getName(), methodArgTypes, requiredDeclaredInClass, explicitMethodGenericArity);
    if (method == nullptr) {
      method = tryLookupFunctionViaDotImportLiterals(node, fc->getName(), methodArgTypes);
    }
    // `"a,b".split(",")` must call `str.split`, even when a free `split(a: str, b: str)` exists:
    // the receiver counts as its first argument, so a plain lookup can match the free function.
    if (method != nullptr && !typeNameReceiver &&
        method->getDeclarationKind() != ValueDeclarationKind::METHOD &&
        receiverForLookup->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM})) {
      for (Type* cls = receiverForLookup; cls != nullptr; cls = cls->getClassSuperclass()) {
        if (Value* member = lookupFunctionInScopeThenImportedModuleCaches(
                fc->getName(), methodArgTypes, cls, explicitMethodGenericArity);
            member != nullptr) {
          method = member;
          break;
        }
      }
    }
    if (method == nullptr && !typeNameReceiver && !methodTypeEnv.empty()) {
      method =
          lookupSpecializedMethod(fc->getName(), methodArgTypes, receiverForLookup, methodTypeEnv);
    }
    // Inherited from a generic base specialization (`class Child : Base<int>` calling `get()`):
    // the method is declared on the template, with the specialization's bindings.
    if (method == nullptr && !typeNameReceiver && receiverForLookup->is(BaseType::TY_CLASS)) {
      for (Type* sup = receiverForLookup->getClassSuperclass(); sup != nullptr && method == nullptr;
           sup = sup->getClassSuperclass()) {
        auto supTemplate = specializedTypeToTemplate.find(sup);
        auto supEnv = specializedTypeEnv.find(sup);
        if (supTemplate == specializedTypeToTemplate.end() || supEnv == specializedTypeEnv.end()) {
          continue;
        }
        method = lookupSpecializedMethod(fc->getName(), methodArgTypes, supTemplate->second,
                                         supEnv->second);
        if (method != nullptr) {
          methodTypeEnv = supEnv->second;
        }
      }
    }
    if (method == nullptr) {
      // `obj.f([1, 2])` with `f(xs: list<uint8>)`: type the literal by the method's parameter.
      std::vector<Value*> candidates;
      for (Value* candidate : scope->functionsNamedInChain(fc->getName())) {
        candidates.push_back(candidate);
      }
      for (auto& [_, cachedModule] : importedModuleCache) {
        if (cachedModule != nullptr && cachedModule->rootScope != nullptr) {
          std::vector<Value*> more = cachedModule->rootScope->functionsNamedInChain(fc->getName());
          candidates.insert(candidates.end(), more.begin(), more.end());
        }
      }
      std::erase_if(candidates, [receiverForLookup](Value* candidate) {
        Type* declaredIn = candidate->getMemberDeclaredInClass();
        return declaredIn == nullptr || !declaredIn->isEqual(receiverForLookup);
      });
      if (retypeLiteralArgsForCandidates(result, fc, candidates, methodArgTypes, &methodTypeEnv)) {
        method = lookupFunctionInScopeThenImportedModuleCaches(
            fc->getName(), methodArgTypes, requiredDeclaredInClass, explicitMethodGenericArity);
        if (method == nullptr && !typeNameReceiver && !methodTypeEnv.empty()) {
          method = lookupSpecializedMethod(fc->getName(), methodArgTypes, receiverForLookup,
                                           methodTypeEnv);
        }
      }
    }
    if (method == nullptr && !typeNameReceiver && receiverForLookup->is(BaseType::TY_CLASS)) {
      // `obj.f(x)` with a field `f` holding a function: a call of the field's value, checked as
      // a call of a function variable named `f` (codegen binds the loaded field the same way).
      Type* fieldType = TypeUtils::findTypeInFields(base, fc->getName());
      if (fieldType == nullptr) {
        fieldType = TypeUtils::findTypeInFields(receiverForLookup, fc->getName());
      }
      if (fieldType != nullptr && fieldType->is(BaseType::TY_FUNCTION)) {
        SymbolTable* const outer = scope;
        scope = outer->createChildBlock("field_call");
        auto binding = std::make_unique<Value>(fc->getName(), fieldType);
        binding->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
        binding->setDeclarationKind(ValueDeclarationKind::VARIABLE);
        binding->setStoresFuncValuePair(true);
        binding->setUsed(true);
        scope->insertSymbol(std::move(binding));
        try {
          result = fc->accept(*this);
        } catch (...) {
          scope = outer;
          throw;
        }
        scope = outer;
        fc->setCallsFieldValue(true);
        return;
      }
    }
    if (method == nullptr) {
      if (Value* broken = functionWithSignatureErrorsNamed(
              scope->functionsNamedInChain(fc->getName()), receiverForLookup)) {
        // Its declaration already reported why.
        fc->setResolvedSymbol(broken);
        Type* ret = broken->getType()->getReturnType();
        result = std::make_unique<Value>(ret != nullptr ? ret : types.primitive(BaseType::TY_VOID));
        return;
      }
      throw TypeCheckError(node->getSpan(), "Function not found: {}", fc->getName());
    }
    // On a specialized receiver (`Set<uint8>`), a literal argument the lookup accepted as
    // `list<int>` for `list<uint8>` must still be built as the parameter's type.
    if (!typeNameReceiver && !methodTypeEnv.empty()) {
      (void) retypeLiteralArgsForCandidates(result, fc, {method}, methodArgTypes, &methodTypeEnv);
    }
    if (typeNameReceiver && fc->getName() != "new" && !method->isStaticMethod()) {
      throw TypeCheckError(node->getSpan(),
                           "Cannot call instance method `{}` on a type name; call it on a value, "
                           "or declare the method `static`",
                           fc->getName());
    }
    fc->setResolvedSymbol(method);
    enforcePrivateMemberReadable(node->getSpan(), method);
    markValueRead(method);
    Type* methodType = method->getType();
    finalizeResolvedMethodCallTyping(
        result, fc, method, methodTypeEnv, methodArgTypes, node->getSpan(),
        [&](std::unordered_map<std::string, Type*>& subs) {
          if (typeNameReceiver && fc->getName() != "new" && method->isStaticMethod() &&
              receiverForLookup->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM})) {
            inferClassTemplateParamsForStaticMethodCallOnTemplate(
                node->getSpan(), receiverForLookup, methodType, methodArgTypes, subs);
          }
        });
    return;
  }
  auto* rightLit = llvm::dyn_cast_if_present<Literal>(node->getRight());
  if (rightLit == nullptr || rightLit->getType() != TokenType::IDENTIFIER) {
    throw TypeCheckError(node->getSpan(), "Expected field name or method call after dot");
  }
  Field* staticPart = nullptr;
  if (base->is(BaseType::TY_CLASS) && dotLeftDenotesTypeName) {
    staticPart = TypeUtils::findStaticFieldInClass(base, rightLit->getValue());
  }
  if (base->is(BaseType::TY_ENUM) && dotLeftDenotesTypeName) {
    const EnumVariant* variant = TypeUtils::findEnumVariant(base, rightLit->getValue());
    if (variant == nullptr) {
      throw TypeCheckError(node->getSpan(), "Unknown enum variant: {}", rightLit->getValue());
    }
    if (!variant->payloadTypes.empty()) {
      throw TypeCheckError(node->getSpan(),
                           "Payload-bearing enum variant '{}' must be constructed with arguments",
                           rightLit->getValue());
    }
    if (Field* variantField = TypeUtils::findFieldInFields(base, rightLit->getValue());
        variantField != nullptr && variantField->getDeclarationSymbol() != nullptr) {
      rightLit->setResolvedSymbol(variantField->getDeclarationSymbol());
      markValueRead(variantField->getDeclarationSymbol());
    }
    Type* enumResultType = base;
    if (!base->getGenericParams().empty()) {
      if (Type* expected = currentExpectedType(); expected != nullptr) {
        Type* expectedShape = expected;
        if (expectedShape->is(BaseType::TY_PTR) && expectedShape->getElementType() != nullptr) {
          expectedShape = expectedShape->getElementType();
        }
        if (expectedShape->is(BaseType::TY_ENUM)) {
          if (auto templateIt = specializedTypeToTemplate.find(expectedShape);
              templateIt != specializedTypeToTemplate.end() && templateIt->second->isEqual(base)) {
            enumResultType = expectedShape;
          }
        }
      }
    }
    result = std::make_unique<Value>(enumResultType);
    return;
  }
  Field* field = staticPart;
  if (field == nullptr) {
    field = TypeUtils::findFieldInFields(base, rightLit->getValue());
  }
  if (field == nullptr || field->type == nullptr) {
    throw TypeCheckError(node->getSpan(), "Unknown field: {}", rightLit->getValue());
  }
  if (dotLeftDenotesTypeName && base->is(BaseType::TY_CLASS) && staticPart == nullptr) {
    throw TypeCheckError(node->getSpan(),
                         "Cannot access instance field `{}` on a type name; use a value, "
                         "or declare the field `static`",
                         rightLit->getValue());
  }
  if (field->getDeclarationSymbol() != nullptr) {
    rightLit->setResolvedSymbol(field->getDeclarationSymbol());
    enforcePrivateMemberReadable(node->getSpan(), field->getDeclarationSymbol());
    markValueRead(field->getDeclarationSymbol());
  }
  result = std::make_unique<Value>(field->type);
}

auto Typechecker::isAwaitableType(Type* type) -> bool {
  // The `thread` module's `Task<T>` and `VoidTask`.
  if (type == nullptr || !type->is(BaseType::TY_CLASS)) {
    return false;
  }
  std::string const name = type->getDisplayName();
  if (name != "VoidTask" && !name.starts_with("Task<")) {
    return false;
  }
  std::string const& declaredIn = type->getDeclarationFilePath();
  return declaredIn.empty() || Stdlib::contains(declaredIn);
}

auto Typechecker::visit(const DotOp* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  node->setLspFlowSensitiveType(nullptr);
  if (llvm::dyn_cast_if_present<SuperExpr>(node->getLeft()) != nullptr) {
    typecheckDotOpSuperDispatch(result, node);
    return result;
  }

  auto applyFlowNarrowing = [this, node, &result]() {
    node->setLspFlowSensitiveType(nullptr);
    if (result != nullptr) {
      if (Type* narrowed = lookupUnionNarrowedType(node)) {
        result->setType(narrowed);
        node->setLspFlowSensitiveType(narrowed);
      }
    }
  };

  result = node->getLeft()->accept(*this);
  bool dotLeftDenotesTypeName = result->getCategory() == ValueCategory::TYPE_SYMBOL;
  Type* base = result->getType();
  tryPeelDotReceiverFromNamedImportStub(result, node, base, dotLeftDenotesTypeName);
  if (base == nullptr) {
    throw TypeCheckError(node->getSpan(), "Dot operator on unknown type");
  }
  if (base->is(BaseType::TY_VOID)) {
    if (auto* fc = llvm::dyn_cast_if_present<FuncCall>(node->getRight())) {
      visitCallArgumentsIgnoringResult(fc);
    }
    result = std::make_unique<Value>(types.primitive(BaseType::TY_VOID));
    return result;
  }
  if (base->is(BaseType::TY_IMPORT)) {
    handleDotOpTyImportReceiver(result, node);
    return result;
  }
  rejectExplicitDeinitCall(node);
  if (base->is(BaseType::TY_PTR) && base->getElementType() != nullptr) {
    base = base->getElementType();
  }
  if (base->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
    if (auto* fc = llvm::dyn_cast_if_present<FuncCall>(node->getRight())) {
      std::vector<Type*> argTypes = overloadArgTypesFromCall(result, fc);
      Type* retType = resolveMethodReturnType(base, fc->getName(), argTypes, node->getSpan());
      if (retType == nullptr) {
        throw TypeCheckError(node->getSpan(), "Method '{}' not found on trait '{}'", fc->getName(),
                             base->getDisplayName());
      }
      fc->setResolvedSymbol(nullptr);
      result = std::make_unique<Value>(retType);
      applyFlowNarrowing();
      return result;
    }
    throw TypeCheckError(node->getSpan(), "Expected method call after dot on trait value");
  }
  if (base->is(BaseType::TY_UNION)) {
    auto* fc = llvm::dyn_cast_if_present<FuncCall>(node->getRight());
    if (fc == nullptr) {
      throw TypeCheckError(node->getSpan(),
                           "Dot on a union requires a method call (fields are not supported)");
    }
    typecheckDotUnionMethodCall(result, base, node, fc);
    applyFlowNarrowing();
    return result;
  }
  if (base->is(BaseType::TY_ARRAY)) {
    if (auto* call = llvm::dyn_cast_if_present<FuncCall>(node->getRight())) {
      if (visitListMethodCall(result, base, node, call)) {
        applyFlowNarrowing();
        return result;
      }
    }
    throw TypeCheckError(node->getSpan(), "Expected supported list method after dot");
  }
  if (base->is(BaseType::TY_GENERIC)) {
    if (auto* fc = llvm::dyn_cast_if_present<FuncCall>(node->getRight())) {
      const std::string& gname = base->getGenericName();
      auto bit = currentGenericParamTraitBounds.find(gname);
      if (bit != currentGenericParamTraitBounds.end()) {
        std::vector<Type*> argTypes = overloadArgTypesFromCall(result, fc);
        for (const std::string& traitName : bit->second) {
          auto trIt = traitMethodSignatures.find(traitName);
          if (trIt == traitMethodSignatures.end()) {
            continue;
          }
          auto mIt = trIt->second.find(fc->getName());
          if (mIt == trIt->second.end() || mIt->second.empty()) {
            continue;
          }
          Type* matched = nullptr;
          if (dotLeftDenotesTypeName) {
            matched = selectBestFunctionTypeMatch(mIt->second, argTypes);
          } else {
            // Receiver is generic `T`; formal self is ptr(trait). Match overloads on args only.
            matched = selectBestFunctionTypeMatchTail(mIt->second, argTypes);
          }
          if (matched != nullptr) {
            fc->setResolvedSymbol(nullptr);
            result = std::make_unique<Value>(matched->getReturnType());
            applyFlowNarrowing();
            return result;
          }
        }
        if (dotLeftDenotesTypeName) {
          throw TypeCheckError(node->getSpan(),
                               "Static method '{}' not found on generic parameter '{}' via "
                               "trait bounds",
                               fc->getName(), gname);
        }
        throw TypeCheckError(node->getSpan(),
                             "Method '{}' not found on generic parameter '{}' via trait bounds",
                             fc->getName(), gname);
      }
    }
  }
  if (auto const* stored = llvm::dyn_cast_if_present<FuncCall>(node->getRight());
      stored != nullptr && stored->isFromAsyncSyntax() && stored->getName() == "__set" &&
      base->getSpecializationArgs().size() == 1U && stored->getArguments().size() == 1U) {
    // `return x` in an async function stores x in the function's `Task<R>`.
    // The declared type is what the value is checked against, and what a literal in it takes
    // its type from (not the function's own return type, the task).
    Type* declared = base->getSpecializationArgs().front();
    std::unique_ptr<lesma::Value> returned;
    visitExprWithExpectedType(returned, stored->getArguments().front(), declared);
    Type* actual = returned != nullptr ? returned->getType() : nullptr;
    if (declared != nullptr && actual != nullptr && !isAssignableTo(actual, declared)) {
      throw TypeCheckError(stored->getSpan(), "Return type does not match: expected {}, got {}",
                           declared->toString(), actual->toString());
    }
    expectedTypes.push_back(declared);
    llvm::scope_exit restoreExpected([this] { expectedTypes.pop_back(); });
    typecheckDotOpClassOrEnumMemberAccess(result, node, base, dotLeftDenotesTypeName);
    applyFlowNarrowing();
    return result;
  }
  if (auto const* awaited = llvm::dyn_cast_if_present<FuncCall>(node->getRight());
      awaited != nullptr && awaited->isFromAsyncSyntax() && !isAwaitableType(base)) {
    throw TypeCheckError(node->getSpan(),
                         "`await` needs a task (what calling an `async func` returns), got {}",
                         base->toString());
  }
  if (!base->is(BaseType::TY_CLASS) && !base->is(BaseType::TY_ENUM)) {
    throw TypeCheckError(node->getSpan(), "Dot operator requires class or enum type, got {}",
                         base->toString());
  }
  typecheckDotOpClassOrEnumMemberAccess(result, node, base, dotLeftDenotesTypeName);
  applyFlowNarrowing();
  return result;
}

void Typechecker::rejectExplicitDeinitCall(const DotOp* node) {
  // The runtime calls `deinit` once, when the last reference goes away; a call by hand would run
  // it twice (and `super.deinit()` runs anyway, after the subclass's).
  if (const auto* fc = llvm::dyn_cast_if_present<FuncCall>(node->getRight());
      fc != nullptr && fc->getName() == "deinit") {
    throw TypeCheckError(node->getSpan(),
                         "`deinit` runs by itself when the last reference to an object goes "
                         "away; it cannot be called");
  }
}

auto Typechecker::visit(const SuperExpr* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  throw TypeCheckError(node->getSpan(), "`super` must be used as super.method(...)");
}

auto Typechecker::visit(const CallExpr* node) -> std::unique_ptr<lesma::Value> {
  // The callee's value, bound under the call's own name, then the call checked as one of that
  // function variable (codegen binds and calls it the same way).
  std::unique_ptr<lesma::Value> result = node->getCallee()->accept(*this);
  Type* calleeType = result != nullptr ? result->getType() : nullptr;
  if (calleeType == nullptr || !calleeType->is(BaseType::TY_FUNCTION)) {
    throw TypeCheckError(node->getCallee()->getSpan(), "Cannot call a value of type {}",
                         calleeType != nullptr ? calleeType->toString() : "unknown");
  }
  SymbolTable* const outer = scope;
  scope = outer->createChildBlock("call_expr");
  auto binding = std::make_unique<Value>(node->bindingName(), calleeType);
  binding->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
  binding->setDeclarationKind(ValueDeclarationKind::VARIABLE);
  binding->setStoresFuncValuePair(true);
  binding->setUsed(true);
  scope->insertSymbol(std::move(binding));
  try {
    result = node->getCall()->accept(*this);
  } catch (...) {
    scope = outer;
    throw;
  }
  scope = outer;
  return result;
}
} // namespace lesma
