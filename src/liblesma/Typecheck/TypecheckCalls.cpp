// Typechecker: function, method, constructor and list-builtin calls, member access and overloads.
#include <exception>
#include <memory>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/Sequence.h"
#include "llvm/Support/SaveAndRestore.h"

#include "Typechecker.h"
#include "fmt/format.h"

#include "liblesma/AST/AST.h"
#include "liblesma/Common/OperatorUtils.h"
#include "liblesma/Common/Stdlib.h"
#include "liblesma/Common/TypeCheckError.h"
#include "liblesma/Symbol/TypeUtils.h"
#include "liblesma/Token/TokenType.h"

namespace lesma {

auto Typechecker::pointeeOrSelf(Type* t) -> Type* {
  return t != nullptr && t->is(BaseType::TY_PTR) && t->getElementType() != nullptr
             ? t->getElementType()
             : t;
}

auto Typechecker::classPointeeOrSelf(Type* t) -> Type* {
  Type* pointee = pointeeOrSelf(t);
  return pointee != nullptr && pointee->is(BaseType::TY_CLASS) ? pointee : t;
}

auto Typechecker::templateOrSelf(Type* t) const -> Type* {
  auto it = specializedTypeToTemplate.find(t);
  return it != specializedTypeToTemplate.end() ? it->second : t;
}

auto Typechecker::specializationEnvOf(Type* t) const
    -> const std::unordered_map<std::string, Type*>* {
  auto it = specializedTypeEnv.find(t);
  return it != specializedTypeEnv.end() ? &it->second : nullptr;
}

auto Typechecker::expectedShape() const -> Type* { return pointeeOrSelf(currentExpectedType()); }

auto Typechecker::expectedEnumSpecialization(Type* enumType) const -> Type* {
  Type* shape = expectedShape();
  if (shape == nullptr || enumType == nullptr || !shape->is(BaseType::TY_ENUM) ||
      !enumType->is(BaseType::TY_ENUM)) {
    return nullptr;
  }
  return templateOrSelf(shape)->isEqual(templateOrSelf(enumType)) ? shape : nullptr;
}

auto Typechecker::traitMethodOverloads(const std::string& traitName, const std::string& methodName)
    -> const std::vector<Type*>* {
  auto traitIt = traitMethodSignatures.find(traitName);
  if (traitIt == traitMethodSignatures.end()) {
    auto declIt = traitRegistry.find(traitName);
    if (declIt == traitRegistry.end() || !declareTraitMethodSignaturesEarly(declIt->second)) {
      return nullptr;
    }
    traitIt = traitMethodSignatures.find(traitName);
  }
  auto methodIt = traitIt->second.find(methodName);
  return methodIt != traitIt->second.end() && !methodIt->second.empty() ? &methodIt->second
                                                                        : nullptr;
}

template <typename Lookup>
auto Typechecker::lookupInImportedModules(Lookup&& lookup) -> Value* {
  for (auto& [_, cachedModule] : importedModuleCache) {
    if (cachedModule == nullptr || cachedModule->rootScope == nullptr) {
      continue;
    }
    if (Value* found = lookup(*cachedModule->rootScope); found != nullptr) {
      return found;
    }
  }
  return nullptr;
}

auto Typechecker::methodsNamed(const std::string& name, Type* declaredInClass)
    -> std::vector<Value*> {
  std::vector<Value*> methods = scope->functionsNamedInChain(name);
  for (auto& [_, cachedModule] : importedModuleCache) {
    if (cachedModule != nullptr && cachedModule->rootScope != nullptr) {
      std::vector<Value*> more = cachedModule->rootScope->functionsNamedInChain(name);
      methods.insert(methods.end(), more.begin(), more.end());
    }
  }
  std::erase_if(methods, [declaredInClass](Value* candidate) {
    Type* declaredIn = candidate->getMemberDeclaredInClass();
    return declaredIn == nullptr || !declaredIn->isEqual(declaredInClass);
  });
  return methods;
}

auto Typechecker::explicitGenericArity(const FuncCall* call) -> std::optional<size_t> {
  size_t const count = call->getExplicitTypeArgs().size();
  return count == 0U ? std::nullopt : std::optional<size_t>(count);
}

auto Typechecker::bindExplicitTypeArgs(std::unique_ptr<lesma::Value>& result, const FuncCall* call,
                                       Type* generic, llvm::SMRange span,
                                       std::unordered_map<std::string, Type*>& env,
                                       bool genericIsClass) -> bool {
  const std::vector<TypeExpr*> typeArgs = call->getExplicitTypeArgs();
  if (typeArgs.empty()) {
    return false;
  }
  if (!genericIsClass && TypeUtils::mentionsPack(generic)) {
    throw TypeCheckError(span,
                         "{} takes a pack (`A...`): its type arguments are inferred from "
                         "the arguments, not written",
                         call->getName());
  }
  std::vector<Type*> explicitTypes;
  explicitTypes.reserve(typeArgs.size());
  for (TypeExpr* typeArg : typeArgs) {
    explicitTypes.push_back(resolveType(result, typeArg));
  }
  const std::vector<std::string>& genericParamNames = getDeclaredGenericParams(generic);
  if (explicitTypes.size() != genericParamNames.size()) {
    throw TypeCheckError(span,
                         "Explicit type argument count {} does not match generic {}parameter "
                         "count {}",
                         explicitTypes.size(), genericIsClass ? "class " : "",
                         genericParamNames.size());
  }
  for (size_t i = 0; i < genericParamNames.size(); ++i) {
    env[genericParamNames[i]] = explicitTypes[i];
  }
  return true;
}

void Typechecker::checkArgsMatchExplicitParams(const std::vector<Field*>& params, size_t firstParam,
                                               const std::vector<Type*>& argTypes,
                                               const std::unordered_map<std::string, Type*>& env,
                                               llvm::SMRange span) {
  for (size_t i = 0; firstParam + i < params.size() && i < argTypes.size(); ++i) {
    Type* expected = substituteInType(params[firstParam + i]->type, env);
    if (expected != nullptr && !isLosslesslyAssignableTo(argTypes[i], expected)) {
      throw TypeCheckError(span, "Argument type {} does not match explicit parameter type {}",
                           argTypes[i]->toString(), expected->toString());
    }
  }
}

void Typechecker::inferGenericBindingsFromArgs(const std::vector<Field*>& params, size_t firstParam,
                                               const std::vector<Type*>& argTypes,
                                               std::unordered_map<std::string, Type*>& bindings,
                                               llvm::SMRange span) {
  for (size_t i = 0; firstParam + i < params.size() && i < argTypes.size(); ++i) {
    inferGenericBindings(params[firstParam + i]->type, argTypes[i], bindings, span);
  }
}

auto Typechecker::visitCallOfFunctionValue(const std::string& name, Type* functionType,
                                           const FuncCall* call) -> std::unique_ptr<lesma::Value> {
  llvm::SaveAndRestore<SymbolTable*> const outerScope(scope, scope->createChildBlock());
  auto binding = std::make_unique<Value>(name, functionType);
  binding->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
  binding->setDeclarationKind(ValueDeclarationKind::VARIABLE);
  binding->setStoresFuncValuePair(true);
  binding->setUsed(true);
  scope->insertSymbol(std::move(binding));
  return visit(call);
}

auto Typechecker::resolveMethodWithTraitEnv(Type* baseType, const std::string& methodName,
                                            const std::vector<Type*>& argTypes, llvm::SMRange span)
    -> ResolvedMethodCallInfo {
  Type* base = pointeeOrSelf(baseType);
  if (base == nullptr) {
    return {};
  }
  // The receiver, then the arguments as overloads take them (classes by pointer).
  auto lookupArgTypes = [this, &argTypes](Type* receiver) -> std::vector<Type*> {
    std::vector<Type*> out;
    out.reserve(argTypes.size() + 1U);
    out.push_back(types.pointerTo(receiver));
    for (Type* argType : argTypes) {
      out.push_back(typeAsPtrIfClassForOverload(argType));
    }
    return out;
  };
  if (base->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
    const std::vector<Type*>* overloads =
        traitMethodOverloads(traitExistentialBaseName(base->getDisplayName()), methodName);
    if (overloads == nullptr) {
      return {};
    }
    auto envIt = specializedTraitExistentialEnv.find(base);
    if (envIt == specializedTraitExistentialEnv.end()) {
      Type* matched = selectBestFunctionTypeMatch(*overloads, lookupArgTypes(base));
      return {matched != nullptr ? matched->getReturnType() : nullptr, nullptr, {}};
    }
    // `Boxed<int>`: the requirements are declared on `Boxed` (`get(self: *Boxed) -> T`); match
    // the arguments against them with the trait's type arguments substituted.
    std::vector<Type*> requirements;
    for (Type* overload : *overloads) {
      const std::vector<Field*> params = overload->getFields();
      if (!params.empty() && params[0]->name == "self") {
        requirements.push_back(substituteInType(overload, envIt->second));
      }
    }
    std::vector<Type*> args;
    args.reserve(argTypes.size());
    for (Type* argType : argTypes) {
      args.push_back(typeAsPtrIfClassForOverload(argType));
    }
    Type* matched = selectBestFunctionTypeMatchTail(requirements, args);
    return {matched != nullptr ? matched->getReturnType() : nullptr, nullptr, {}};
  }
  if (!base->is(BaseType::TY_CLASS) && !base->is(BaseType::TY_ENUM)) {
    return {};
  }

  std::vector<Type*> const methodArgTypes = lookupArgTypes(templateOrSelf(base));
  std::unordered_map<std::string, Type*> methodTypeEnv;
  if (const auto* env = specializationEnvOf(base)) {
    methodTypeEnv = *env;
  }
  auto find = [&](SymbolTable& table) { return table.lookupFunction(methodName, methodArgTypes); };
  Value* method = find(*scope);
  bool const importedMethod = method == nullptr;
  if (importedMethod) {
    method = lookupInImportedModules(find);
  }
  if (method == nullptr || !method->getType()->is(BaseType::TY_FUNCTION)) {
    return {};
  }

  enforcePrivateMemberReadable(span, method);

  Type* methodType = method->getType();
  std::unordered_map<std::string, Type*> inferredFromArgs;
  inferGenericBindingsFromArgs(methodType->getFields(), 0, methodArgTypes, inferredFromArgs, span);
  mergeInferredGenericBindings(methodTypeEnv, inferredFromArgs, span);
  Type* retType = methodType->getReturnType();
  if (!methodTypeEnv.empty() && retType != nullptr) {
    retType = substituteInType(retType, methodTypeEnv);
  }
  if (method->getDeclarationKind() == ValueDeclarationKind::METHOD ||
      method->getDeclarationKind() == ValueDeclarationKind::FUNCTION) {
    method->setUsed(true);
  }
  if (importedMethod && retType != nullptr) {
    retType = materializeImportedType(retType);
  }
  return {retType, method, std::move(methodTypeEnv)};
}

auto Typechecker::resolveMethodReturnType(Type* baseType, const std::string& methodName,
                                          const std::vector<Type*>& argTypes, llvm::SMRange span)
    -> Type* {
  return resolveMethodWithTraitEnv(baseType, methodName, argTypes, span).returnType;
}

auto Typechecker::isMutableListReceiver(const Expression* expr) -> bool {
  if (auto const* lit = llvm::dyn_cast_if_present<Literal>(expr)) {
    return lit->getType() != TokenType::IDENTIFIER ||
           !bindingForbidsContentMutation(scope->lookupValue(lit->getValue()));
  }
  if (auto const* sub = llvm::dyn_cast_if_present<SubscriptOp>(expr)) {
    return isMutableListReceiver(sub->getLeft());
  }
  auto const* dot = llvm::dyn_cast_if_present<DotOp>(expr);
  auto const* rightLit =
      dot != nullptr ? llvm::dyn_cast_if_present<Literal>(dot->getRight()) : nullptr;
  if (rightLit == nullptr || rightLit->getType() != TokenType::IDENTIFIER) {
    return true;
  }
  std::unique_ptr<Value> const left = dot->getLeft()->accept(*this);
  Type* base = pointeeOrSelf(left != nullptr ? left->getType() : nullptr);
  Field* field =
      base != nullptr ? TypeUtils::findFieldInFields(base, rightLit->getValue()) : nullptr;
  Value* decl = field != nullptr ? field->getDeclarationSymbol() : nullptr;
  return decl == nullptr || decl->getMutability();
}

auto Typechecker::isMutatingListFunction(const std::string& functionName) const -> bool {
  return functionName == "push" || functionName == "clear" || functionName == "pop";
}

auto Typechecker::isListIntrinsicName(const std::string& functionName) const -> bool {
  return functionName == "__buffer_new" || functionName == "__buffer_len" ||
         functionName == "__buffer_push" || functionName == "__buffer_pop" ||
         functionName == "__buffer_clear" || functionName == "__buffer_copy" ||
         functionName == "__buffer_get" || functionName == "__buffer_set" ||
         functionName == "__buffer_reserve" || functionName == "__buffer_zeroed" ||
         functionName == "__buffer_get_unchecked" || functionName == "__buffer_init_unchecked" ||
         functionName == "__buffer_set_unchecked" || functionName == "__buffer_set_len" ||
         functionName == "__buffer_take_unchecked" || functionName == "__buffer_move_unchecked" ||
         functionName == "__swiss_init" || functionName == "__swiss_match" ||
         functionName == "__swiss_set_slot" || functionName == "__swiss_find_fast" ||
         functionName == "__swiss_rebuild_fast" || functionName == "__swiss_ctz" ||
         functionName == "__swiss_hash_h2" || functionName == "__buffer_sort_numeric" ||
         functionName == "__buffer_find_numeric" || functionName == "__buffer_count_numeric" ||
         functionName == "__cstr_byte_at" || functionName == "__cstr_byte_set" ||
         functionName == "__cstr_word_at" || functionName == "__cstr_word_set" ||
         functionName == "__str_slice" || functionName == "__cstr_offset" ||
         functionName == "__str_rt_is_native" || functionName == "__str_rt_find" ||
         functionName == "__str_rt_count" || functionName == "__str_rt_split" ||
         functionName == "__str_rt_join" || functionName == "__str_rt_concat" ||
         functionName == "__str_rt_new" || functionName == "__hash_rt_blocks" ||
         functionName == "__hash_rt_crc32" || functionName == "__json_rt_scan" ||
         functionName == "__json_rt_number" || functionName == "__float_text" ||
         functionName == "__int_text" || functionName == "__regex_rt_new" ||
         functionName == "__regex_rt_free" || functionName == "__regex_rt_exec" ||
         functionName == "__regex_rt_replace" || functionName == "__str_rt_tolower" ||
         functionName == "__str_rt_toupper" || functionName == "__str_rt_is_digit" ||
         functionName == "__str_rt_is_alpha" || functionName == "__str_rt_is_alnum" ||
         functionName == "__str_rt_is_space" || functionName == "__hash" ||
         functionName == "__hashable" || functionName == "__thread_spawn" ||
         functionName == "__thread_join" || functionName == "__thread_detach" ||
         functionName == "__thread_at_exit" || functionName == "__cpu_count" ||
         functionName == "__coro_resume" || functionName == "__coro_begin" ||
         functionName == "__coro_await" || functionName == "__atomic_load" ||
         functionName == "__atomic_store" || functionName == "__atomic_add" ||
         functionName == "__atomic_cas" || functionName == "__caller_location" ||
         functionName == "__describe";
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
  if (name == "__caller_location") {
    // __caller_location() -> str: "path:line:column" of the call; as a parameter's default, of
    // the call that leaves the argument out (Codegen::emitDefaultArgument).
    requireArgs(0U);
    result = std::make_unique<Value>(getStdStrType(node->getSpan()));
    return true;
  }
  if (name == "__describe") {
    // __describe(value: T) -> str: its text, or `<Type>` when it has none (Codegen).
    requireArgs(1U);
    result = std::make_unique<Value>(getStdStrType(node->getSpan()));
    return true;
  }
  if (name == "__cpu_count") {
    // __cpu_count() -> int: processors online; 0 where a program cannot start threads.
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
  if (name == "__thread_at_exit") {
    // __thread_at_exit(f: func() -> bool): the program calls f when it ends, before it releases
    // its module variables, which it does only if f returns true (no task runs any more).
    requireArgs(1U);
    Type* fn = argTypes[0];
    if (!fn->is(BaseType::TY_FUNCTION) || !fn->getFields().empty() ||
        fn->getReturnType() == nullptr || !fn->getReturnType()->is(BaseType::TY_BOOL)) {
      throw TypeCheckError(node->getSpan(), "__thread_at_exit expects a func() -> bool");
    }
    result = std::make_unique<Value>(types.primitive(BaseType::TY_VOID));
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
    if (name == "__coro_await" && !isAwaitableType(task) && markAwaitedOperation(node)) {
      // `await ch.recv()`: the operation's own result.
      result = std::make_unique<Value>(argTypes[0]);
      return true;
    }
    if (!isAwaitableType(task)) {
      throw TypeCheckError(node->getSpan(),
                           "`await` needs a task (what calling an `async func` returns) or a "
                           "channel operation, got {}",
                           task->toString());
    }
    if (name == "__coro_begin") {
      result = std::make_unique<Value>(types.primitive(BaseType::TY_VOID));
      return true;
    }
    Type* awaited = resolveMethodReturnType(argTypes[0], "__result", {}, node->getSpan());
    result =
        std::make_unique<Value>(awaited != nullptr ? awaited : types.primitive(BaseType::TY_VOID));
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
  const std::string& name = node->getName();
  if (!isListIntrinsicName(name)) {
    return false;
  }
  llvm::SMRange const span = node->getSpan();
  if (!mainFileIsStdlib() && !node->isFromAsyncSyntax()) {
    throw TypeCheckError(span, "Compiler intrinsic `{}` is only available in the standard library",
                         name);
  }
  if (visitConcurrencyIntrinsicCall(result, node, argTypes)) {
    return true;
  }
  // Each intrinsic states what it requires of its arguments, then yields its result type.
  auto require = [span](bool holds, std::string_view message, const auto&... args) {
    if (!holds) {
      throw TypeCheckError(span, fmt::format(fmt::runtime(message), args...));
    }
  };
  auto argIs = [&argTypes](size_t i, BaseType kind) {
    return argTypes[i] != nullptr && argTypes[i]->is(kind);
  };
  auto yield = [&result](Type* type) {
    result = std::make_unique<Value>(type);
    return true;
  };
  Type* const cstrType = types.primitive(BaseType::TY_STRING);
  Type* const voidType = types.primitive(BaseType::TY_VOID);
  if (name == "__cstr_byte_at") {
    require(argTypes.size() == 2U, "__cstr_byte_at expects exactly two arguments");
    require(argIs(0, BaseType::TY_STRING), "__cstr_byte_at first argument must be cstr");
    require(argIs(1, BaseType::TY_INT), "__cstr_byte_at second argument must be int");
    return yield(types.integer(8, false));
  }
  if (name == "__cstr_byte_set") {
    require(argTypes.size() == 3U, "__cstr_byte_set expects cstr, index, and value");
    require(argIs(0, BaseType::TY_STRING), "__cstr_byte_set first argument must be cstr");
    require(argIs(1, BaseType::TY_INT), "__cstr_byte_set index must be int");
    require(argIs(2, BaseType::TY_INT) && argTypes[2]->getIntWidth() == 8,
            "__cstr_byte_set value must be int8 or uint8");
    return yield(voidType);
  }
  if (name == "__cstr_word_at") {
    require(argTypes.size() == 2U, "__cstr_word_at expects cstr and index");
    require(argIs(0, BaseType::TY_STRING) && argIs(1, BaseType::TY_INT),
            "__cstr_word_at requires (cstr, int)");
    return yield(types.integer(64, false));
  }
  if (name == "__cstr_word_set") {
    require(argTypes.size() == 3U, "__cstr_word_set expects cstr, index, and value");
    require(argIs(0, BaseType::TY_STRING) && argIs(1, BaseType::TY_INT) &&
                argIs(2, BaseType::TY_INT) && argTypes[2]->getIntWidth() == 64,
            "__cstr_word_set requires (cstr, int, uint64)");
    return yield(voidType);
  }
  if (name == "__str_slice") {
    require(argTypes.size() == 3U, "__str_slice expects cstr, start, and length");
    require(argIs(0, BaseType::TY_STRING) && argIs(1, BaseType::TY_INT) &&
                argIs(2, BaseType::TY_INT),
            "__str_slice requires (cstr, int, int)");
    return yield(cstrType);
  }
  if (name == "__hash" || name == "__hashable") {
    // __hash(v): int hash consistent with `==` for the key types __hashable(v) accepts (integers,
    // bool, floats, str); __hashable(v) is a compile-time constant for v's type.
    require(argTypes.size() == 1U && argTypes[0] != nullptr, "{} expects exactly one argument",
            name);
    return yield(name == "__hashable" ? types.primitive(BaseType::TY_BOOL)
                                      : types.integer(64, true));
  }
  if (name == "__cstr_offset") {
    require(argTypes.size() == 2U, "__cstr_offset expects cstr and byte offset");
    require(argIs(0, BaseType::TY_STRING) && argIs(1, BaseType::TY_INT),
            "__cstr_offset requires (cstr, int)");
    return yield(cstrType);
  }
  if (name == "__str_rt_is_native") {
    require(argTypes.empty(), "__str_rt_is_native expects no arguments");
    return yield(types.primitive(BaseType::TY_BOOL));
  }
  if (name == "__str_rt_find" || name == "__str_rt_count") {
    require(argTypes.size() == 4U, "{} expects (cstr, int, cstr, int)", name);
    return yield(types.integer(64, true));
  }
  if (name == "__str_rt_split") {
    require(argTypes.size() == 5U, "__str_rt_split expects (cstr, int, cstr, int, __buffer<str>)");
    return yield(types.primitive(BaseType::TY_BOOL));
  }
  if (name == "__str_rt_join") {
    require(argTypes.size() == 3U, "__str_rt_join expects (__buffer<str>, cstr, int)");
    return yield(getStdStrType(span));
  }
  if (name == "__str_rt_concat") {
    require(argTypes.size() == 4U, "__str_rt_concat expects (cstr, int, cstr, int)");
    return yield(getStdStrType(span));
  }
  if (name == "__hash_rt_blocks") {
    require(argTypes.size() == 5U, "__hash_rt_blocks expects (int, cstr, cstr, cstr, int)");
    return yield(types.primitive(BaseType::TY_BOOL));
  }
  if (name == "__hash_rt_crc32") {
    require(argTypes.size() == 3U, "__hash_rt_crc32 expects (int, cstr, int)");
    return yield(types.integer(64, true));
  }
  if (name == "__json_rt_scan") {
    require(argTypes.size() == 3U, "__json_rt_scan expects (cstr, int, int)");
    return yield(types.integer(64, true));
  }
  if (name == "__json_rt_number") {
    require(argTypes.size() == 5U, "__json_rt_number expects (cstr, int, int, *float, *int)");
    return yield(types.integer(64, true));
  }
  if (name == "__float_text" || name == "__int_text") {
    require(argTypes.size() == 2U, "{} expects (cstr, number)", name);
    return yield(types.integer(64, true));
  }
  if (name == "__regex_rt_new") {
    require(argTypes.size() == 4U && argIs(0, BaseType::TY_ARRAY) && argIs(1, BaseType::TY_ARRAY) &&
                argIs(2, BaseType::TY_ARRAY) && argIs(3, BaseType::TY_INT),
            "__regex_rt_new expects (code, classes, ranges, capture slots)");
    return yield(cstrType);
  }
  if (name == "__regex_rt_free") {
    require(argTypes.size() == 1U && argIs(0, BaseType::TY_STRING),
            "__regex_rt_free expects a matcher");
    return yield(voidType);
  }
  if (name == "__regex_rt_exec") {
    require(argTypes.size() == 6U && argIs(0, BaseType::TY_STRING) &&
                argIs(1, BaseType::TY_STRING) && argIs(2, BaseType::TY_INT) &&
                argIs(3, BaseType::TY_INT) && argIs(4, BaseType::TY_INT) &&
                argIs(5, BaseType::TY_ARRAY),
            "__regex_rt_exec expects (matcher, text, length, start, mode, captures)");
    return yield(types.primitive(BaseType::TY_BOOL));
  }
  if (name == "__regex_rt_replace") {
    require(argTypes.size() == 7U && argIs(0, BaseType::TY_STRING) &&
                argIs(1, BaseType::TY_STRING) && argIs(2, BaseType::TY_INT) &&
                argIs(3, BaseType::TY_STRING) && argIs(4, BaseType::TY_ARRAY) &&
                argIs(5, BaseType::TY_INT) && argIs(6, BaseType::TY_ARRAY),
            "__regex_rt_replace expects (matcher, text, length, template, parts, limit, "
            "captures)");
    return yield(getStdStrType(span));
  }
  if (name == "__str_rt_new") {
    require(argTypes.size() == 2U, "__str_rt_new expects (cstr, int)");
    return yield(getStdStrType(span));
  }
  if (name == "__str_rt_tolower" || name == "__str_rt_toupper") {
    require(argTypes.size() == 2U, "{} expects (cstr, int)", name);
    return yield(getStdStrType(span));
  }
  if (name == "__str_rt_is_digit" || name == "__str_rt_is_alpha" || name == "__str_rt_is_alnum" ||
      name == "__str_rt_is_space") {
    require(argTypes.size() == 2U, "{} expects (cstr, int)", name);
    return yield(types.primitive(BaseType::TY_BOOL));
  }
  if (name == "__swiss_ctz" || name == "__swiss_hash_h2") {
    require(argTypes.size() == 1U && argIs(0, BaseType::TY_INT), "{} expects (int)", name);
    return yield(types.integer(64, true));
  }
  if (name == "__swiss_init") {
    require(argTypes.size() == 3U && argIs(0, BaseType::TY_ARRAY) && argIs(1, BaseType::TY_ARRAY) &&
                argIs(2, BaseType::TY_INT),
            "__swiss_init expects (ctrlBuf, slotsBuf, cap)");
    return yield(voidType);
  }
  if (name == "__swiss_match") {
    require(argTypes.size() == 3U && argIs(0, BaseType::TY_ARRAY) && argIs(1, BaseType::TY_INT) &&
                argIs(2, BaseType::TY_INT),
            "__swiss_match expects (ctrlBuf, pos, h2)");
    return yield(types.integer(64, true));
  }
  if (name == "__swiss_set_slot") {
    require(argTypes.size() == 6U && argIs(0, BaseType::TY_ARRAY) && argIs(1, BaseType::TY_ARRAY) &&
                argIs(2, BaseType::TY_INT) && argIs(3, BaseType::TY_INT) &&
                argIs(4, BaseType::TY_INT) && argIs(5, BaseType::TY_INT),
            "__swiss_set_slot expects (ctrlBuf, slotsBuf, slotMask, pos, h2, entryIdx)");
    return yield(voidType);
  }
  if (name == "__swiss_find_fast") {
    require(argTypes.size() == 5U && argIs(0, BaseType::TY_ARRAY) && argIs(1, BaseType::TY_ARRAY) &&
                argIs(2, BaseType::TY_ARRAY) && argIs(3, BaseType::TY_INT),
            "__swiss_find_fast expects (ctrlBuf, slotsBuf, keyBuf, slotMask, key)");
    return yield(types.integer(64, true));
  }
  if (name == "__swiss_rebuild_fast") {
    require(argTypes.size() == 5U && argIs(0, BaseType::TY_ARRAY) && argIs(1, BaseType::TY_ARRAY) &&
                argIs(2, BaseType::TY_ARRAY) && argIs(3, BaseType::TY_INT) &&
                argIs(4, BaseType::TY_INT),
            "__swiss_rebuild_fast expects (ctrlBuf, slotsBuf, keyBuf, n, cap)");
    return yield(types.primitive(BaseType::TY_BOOL));
  }
  if (name == "__buffer_new" || name == "__buffer_zeroed") {
    Type* elementType = nullptr;
    if (const std::vector<TypeExpr*> typeArgs = node->getExplicitTypeArgs();
        typeArgs.size() == 1U) {
      elementType = resolveType(result, typeArgs.front());
    } else if (name == "__buffer_new" && !argTypes.empty()) {
      elementType = argTypes.front();
    }
    require(elementType != nullptr, "{}<T> requires an explicit element type", name);
    if (name == "__buffer_zeroed") {
      require(argTypes.size() == 1U && argIs(0, BaseType::TY_INT),
              "__buffer_zeroed<T> expects (int)");
    }
    auto* bufferType = cacheType(std::make_unique<Type>(BaseType::TY_ARRAY, nullptr, elementType));
    bufferType->setDisplayName("__buffer");
    return yield(bufferType);
  }
  require(!argTypes.empty() && argIs(0, BaseType::TY_ARRAY) &&
              argTypes[0]->getElementType() != nullptr,
          "{} requires __buffer<T> as first argument", name);
  Type* const elementType = argTypes[0]->getElementType();
  if (name == "__buffer_reserve" || name == "__buffer_set_len") {
    require(argTypes.size() == 2U && argIs(1, BaseType::TY_INT), "{} expects (buffer, int)", name);
    return yield(voidType);
  }
  if (name == "__buffer_take_unchecked") {
    require(argTypes.size() == 2U && argIs(1, BaseType::TY_INT),
            "__buffer_take_unchecked expects (buffer, int)");
    return yield(elementType);
  }
  if (name == "__buffer_move_unchecked") {
    require(argTypes.size() == 3U && argIs(1, BaseType::TY_INT) && argIs(2, BaseType::TY_INT),
            "__buffer_move_unchecked expects (buffer, int, int)");
    return yield(voidType);
  }
  if (name == "__buffer_get_unchecked") {
    require(argTypes.size() == 2U && argIs(1, BaseType::TY_INT),
            "__buffer_get_unchecked expects (buffer, int)");
    return yield(elementType);
  }
  if (name == "__buffer_init_unchecked" || name == "__buffer_set_unchecked") {
    require(argTypes.size() == 3U && argIs(1, BaseType::TY_INT), "{} expects (buffer, int, value)",
            name);
    if (!isAssignableTo(argTypes[2], elementType)) {
      throw TypeCheckError(span, "Cannot assign type {} into buffer element type {}",
                           argTypes[2]->toString(), elementType->toString());
    }
    return yield(voidType);
  }
  if (name == "__buffer_sort_numeric") {
    require(argTypes.size() == 1U, "__buffer_sort_numeric expects (buffer)");
    return yield(types.primitive(BaseType::TY_BOOL));
  }
  if (name == "__buffer_find_numeric" || name == "__buffer_count_numeric") {
    require(argTypes.size() == 2U, "{} expects (buffer, value)", name);
    return yield(types.integer(64, true));
  }
  if (name == "__buffer_push") {
    require(argTypes.size() == 2U, "{} expects buffer and value", name);
    if (!isAssignableTo(argTypes[1], elementType)) {
      throw TypeCheckError(span, "Cannot push type {} into buffer element type {}",
                           argTypes[1]->toString(), elementType->toString());
    }
    return yield(voidType);
  }
  if (name == "__buffer_get") {
    require(argTypes.size() == 2U, "{} expects buffer and index", name);
    require(argIs(1, BaseType::TY_INT), "{} index must be int", name);
    return yield(elementType);
  }
  if (name == "__buffer_set") {
    require(argTypes.size() == 3U, "{} expects buffer, index, and value", name);
    require(argIs(1, BaseType::TY_INT), "{} index must be int", name);
    if (!isAssignableTo(argTypes[2], elementType)) {
      throw TypeCheckError(span, "Cannot assign type {} into buffer element type {}",
                           argTypes[2]->toString(), elementType->toString());
    }
    return yield(voidType);
  }
  // __buffer_len, __buffer_copy, __buffer_clear and __buffer_pop take the buffer alone.
  require(argTypes.size() == 1U, "{} expects exactly one argument", name);
  if (name == "__buffer_len") {
    return yield(types.integer(64, true));
  }
  if (name == "__buffer_copy") {
    return yield(argTypes[0]);
  }
  return yield(name == "__buffer_pop" ? elementType : voidType);
}

auto Typechecker::visitListMethodCall(std::unique_ptr<lesma::Value>& result, Type* listType,
                                      const DotOp* node, const FuncCall* call) -> bool {
  const std::string& name = call->getName();
  const std::vector<Expression*> args = call->getArguments();
  Type* const elemType = listType->getElementType();
  Type* const voidType = types.primitive(BaseType::TY_VOID);
  auto yield = [&result](Type* type) {
    result = std::make_unique<Value>(type);
    return true;
  };
  auto requireMutableReceiver = [this, node, &name]() {
    if (!isMutableListReceiver(node->getLeft())) {
      throw TypeCheckError(node->getSpan(),
                           "Cannot call mutating list method {} on immutable value", name);
    }
  };
  // The type of an argument as overloads take it (a class by pointer).
  auto argType = [this, &args](size_t i) {
    return typeAsPtrIfClassForOverload(args[i]->accept(*this)->getType());
  };
  auto describe = [](Type* type) { return type != nullptr ? type->toString() : "(unknown)"; };
  // Raw __buffer<T> (e.g. dict.keys) is TY_ARRAY; stdlib exposes length via list.len(self), not on
  // the buffer type. Match codegen's callListMethodByName buffer path.
  if (name == "len" && args.empty()) {
    return yield(types.integer(64, true));
  }
  if (name == "copy" && args.empty()) {
    return yield(listType);
  }
  if (name == "clear" && args.empty()) {
    requireMutableReceiver();
    return yield(voidType);
  }
  if (name == "pop") {
    if (!args.empty()) {
      throw TypeCheckError(call->getSpan(), "pop expects no arguments");
    }
    requireMutableReceiver();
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
      return yield(canonical.front());
    }
    auto out = std::make_unique<Type>(BaseType::TY_UNION);
    out->setDisplayName(displayName);
    out->setUnionMembers(std::move(canonical));
    return yield(cacheType(std::move(out)));
  }
  if (name == "push") {
    if (args.size() != 1U) {
      throw TypeCheckError(call->getSpan(), "push expects one argument");
    }
    requireMutableReceiver();
    Type* valueType = argType(0);
    if (elemType == nullptr || valueType == nullptr || !isAssignableTo(valueType, elemType)) {
      throw TypeCheckError(call->getSpan(),
                           "Cannot push value of type {} into buffer element type {}",
                           describe(valueType), describe(elemType));
    }
    return yield(voidType);
  }
  if (name == OperatorUtils::SUBSCRIPT_GET_NAME) {
    if (args.size() != 1U) {
      throw TypeCheckError(call->getSpan(), "operator [] expects one argument");
    }
    if (Type* idxType = argType(0); idxType == nullptr || !idxType->is(BaseType::TY_INT)) {
      throw TypeCheckError(call->getSpan(), "operator [] index must be int");
    }
    return elemType != nullptr && yield(elemType);
  }
  if (name == OperatorUtils::SUBSCRIPT_SET_NAME) {
    if (args.size() != 2U) {
      throw TypeCheckError(call->getSpan(), "operator []= expects two arguments");
    }
    requireMutableReceiver();
    if (Type* idxType = argType(0); idxType == nullptr || !idxType->is(BaseType::TY_INT)) {
      throw TypeCheckError(call->getSpan(), "operator []= index must be int");
    }
    Type* valueType = argType(1);
    if (elemType == nullptr || valueType == nullptr || !isAssignableTo(valueType, elemType)) {
      throw TypeCheckError(call->getSpan(), "Cannot assign type {} into buffer element type {}",
                           describe(valueType), describe(elemType));
    }
    return yield(voidType);
  }
  std::vector<Type*> argTypes = {listType};
  for (size_t i = 0; i < args.size(); ++i) {
    argTypes.push_back(argType(i));
  }
  if (isMutatingListFunction(name)) {
    requireMutableReceiver();
  }

  SymbolTable* importedScope = getOrTypecheckImport(Stdlib::preludePath());
  Value* callee =
      importedScope != nullptr ? importedScope->lookupFunction(name, argTypes) : nullptr;
  if (callee == nullptr || !callee->getType()->is(BaseType::TY_FUNCTION)) {
    return false;
  }

  call->setResolvedSymbol(callee);
  markValueRead(callee);
  Type* funcType = callee->getType();
  std::unordered_map<std::string, Type*> bindings;
  if (bindExplicitTypeArgs(result, call, funcType, call->getSpan(), bindings)) {
    checkArgsMatchExplicitParams(funcType->getFields(), 0, argTypes, bindings, call->getSpan());
  } else {
    inferGenericBindingsFromArgs(funcType->getFields(), 0, argTypes, bindings, call->getSpan());
  }
  recordInstantiatedCalleeType(call, funcType, bindings);
  Type* retType = substituteInType(funcType->getReturnType(), bindings);
  return yield(materializeImportedType(retType != nullptr ? retType : voidType));
}

auto Typechecker::typeAsPtrIfClassForOverload(Type* t) -> Type* {
  return t != nullptr && t->is(BaseType::TY_CLASS) ? types.pointerTo(t) : t;
}

auto Typechecker::overloadArgTypesFromCall(std::unique_ptr<lesma::Value>& result,
                                           const FuncCall* fc) -> std::vector<Type*> {
  const std::vector<Expression*> args = fc->getArguments();
  std::vector<Type*> argTypes;
  argTypes.reserve(args.size());
  for (Expression* arg : args) {
    try {
      visitExprWithExpectedType(result, arg, nullptr);
      argTypes.push_back(typeAsPtrIfClassForOverload(result->getType()));
    } catch (const TypeCheckError&) {
      // `["a", null]` has no type of its own but fits a `list<str?>` parameter:
      // retypeLiteralArgsForCandidates types it, or reports this error if nothing fits.
      if (!llvm::isa_and_present<ListLiteral, DictLiteral>(arg)) {
        throw;
      }
      argTypes.push_back(types.primitive(BaseType::TY_VOID));
    }
  }
  return argTypes;
}

auto Typechecker::lookupFunctionInScopeThenImportedModuleCaches(
    const std::string& name, const std::vector<Type*>& methodArgTypes,
    Type* requiredDeclaredInClass, std::optional<size_t> requiredGenericArity) -> Value* {
  auto find = [&](SymbolTable& table) {
    return table.lookupFunction(name, methodArgTypes, FunctionLookupKind::VALUE, nullptr,
                                requiredDeclaredInClass, requiredGenericArity);
  };
  Value* method = find(*scope);
  return method != nullptr ? method : lookupInImportedModules(find);
}

auto Typechecker::lookupSpecializedMethod(const std::string& name,
                                          const std::vector<Type*>& methodArgTypes,
                                          Type* receiverTemplate,
                                          const std::unordered_map<std::string, Type*>& env)
    -> Value* {
  for (Value* candidate : methodsNamed(name, receiverTemplate)) {
    if (candidate->getType()->isVarArgs() ||
        !SymbolTable::variadicCallAdmits(&name, candidate->getType(), 0, methodArgTypes.size(),
                                         FunctionLookupKind::VALUE)) {
      continue;
    }
    std::vector<Field*> const formals = candidate->getType()->getFields();
    if (formals.size() != methodArgTypes.size() || formals.empty()) {
      continue;
    }
    // formals[0] / methodArgTypes[0] are the receiver, already known to be this class.
    bool const matches = llvm::all_of(llvm::seq<size_t>(1, formals.size()), [&](size_t i) {
      Type* formalCls = pointeeOrSelf(substituteInType(formals[i]->type, env));
      Type* argCls = pointeeOrSelf(methodArgTypes[i]);
      return formalCls != nullptr && argCls != nullptr &&
             (argCls->isEqual(formalCls) || isAssignableTo(argCls, formalCls));
    });
    if (matches) {
      SymbolTable::noteVariadicCallMatch(&name, candidate->getType());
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
  // A name imported from a module, else a module alias.
  const std::string* modulePath = nullptr;
  if (auto srcIt = importedNameToSource.find(leftLit->getValue());
      srcIt != importedNameToSource.end()) {
    modulePath = &srcIt->second.first;
  } else if (auto ap = importAliasToPath.find(leftLit->getValue()); ap != importAliasToPath.end()) {
    modulePath = &ap->second;
  }
  SymbolTable* imp = modulePath != nullptr ? getOrTypecheckImport(*modulePath) : nullptr;
  return imp != nullptr ? imp->lookupFunction(name, methodArgTypes) : nullptr;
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
  inferGenericBindingsFromArgs(methodType->getFields(), 0, methodArgTypes, inferredFromArgs, span);
  for (const std::string& gn : classGenParams) {
    auto inferredIt = inferredFromArgs.find(gn);
    if (auto existingIt = traitBoundSubs.find(gn); existingIt != traitBoundSubs.end()) {
      if (inferredIt != inferredFromArgs.end() &&
          !existingIt->second->isEqual(inferredIt->second) &&
          !isAssignableTo(inferredIt->second, existingIt->second)) {
        throw TypeCheckError(span, "Conflicting types for class type parameter `{}`: {} vs {}", gn,
                             existingIt->second->toString(), inferredIt->second->toString());
      }
      continue;
    }
    if (inferredIt != inferredFromArgs.end()) {
      traitBoundSubs[gn] = inferredIt->second;
      continue;
    }
    // The expected type, when it is a specialization of this class (`let b: Box<int> =
    // Box.make()`).
    Type* shape = classPointeeOrSelf(currentExpectedType());
    auto templateIt = specializedTypeToTemplate.find(shape);
    const auto* contextEnv = templateIt != specializedTypeToTemplate.end() &&
                                     templateIt->second->isEqual(receiverForLookup)
                                 ? specializationEnvOf(shape)
                                 : nullptr;
    if (contextEnv != nullptr) {
      if (auto contextIt = contextEnv->find(gn); contextIt != contextEnv->end()) {
        traitBoundSubs[gn] = contextIt->second;
        continue;
      }
    }
    throw TypeCheckError(
        span,
        "Cannot infer type parameter `{}` from this static method call; use "
        "arguments that determine `{}`, a contextual type (e.g. variable annotation), or "
        "call through a specialized type",
        gn, gn);
  }
}

auto Typechecker::lookupSuperDispatchMethodInScopeThenImports(
    SymbolTable* insertScope, Type* superTy, const std::string& methodName,
    const std::vector<Type*>& argTypes, const std::unordered_map<std::string, Type*>* superSeed)
    -> Value* {
  auto receiverMatches = [this, superTy](Type* recvCls) {
    return superMethodReceiverMatchesFormal(recvCls, superTy);
  };
  auto find = [&](SymbolTable& table) -> Value* {
    Value* method =
        table.lookupSuperClassMethod(methodName, argTypes, receiverMatches, superTy, superSeed);
    return method != nullptr ? method
                             : table.lookupFunction(methodName, argTypes, FunctionLookupKind::VALUE,
                                                    currentClassType);
  };
  Value* method = find(*insertScope);
  return method != nullptr ? method : lookupInImportedModules(find);
}

void Typechecker::recordInstantiatedCalleeType(
    const FuncCall* call, Type* calleeType,
    const std::unordered_map<std::string, Type*>& bindings) {
  call->setInstantiatedCalleeType(buildImportIndexes && !bindings.empty() &&
                                          calleeType != nullptr &&
                                          calleeType->is(BaseType::TY_FUNCTION)
                                      ? substituteInType(calleeType, bindings)
                                      : nullptr);
}

void Typechecker::finalizeResolvedMethodCallTyping(
    std::unique_ptr<lesma::Value>& result, FuncCall* fc, Value* method,
    std::unordered_map<std::string, Type*>& methodTypeEnv, const std::vector<Type*>& methodArgTypes,
    llvm::SMRange span, Type* staticReceiverTemplate) {
  Type* methodType = method->getType();
  const std::vector<Field*> params = methodType->getFields();
  bool const explicitTypeArgs = bindExplicitTypeArgs(result, fc, methodType, span, methodTypeEnv);
  if (explicitTypeArgs) {
    checkArgsMatchExplicitParams(params, 0, methodArgTypes, methodTypeEnv, span);
  }
  if (staticReceiverTemplate != nullptr) {
    inferClassTemplateParamsForStaticMethodCallOnTemplate(span, staticReceiverTemplate, methodType,
                                                          methodArgTypes, methodTypeEnv);
  }
  if (!explicitTypeArgs && !methodType->getGenericParams().empty()) {
    std::unordered_map<std::string, Type*> inferredFromArgs;
    inferGenericBindingsFromArgs(params, 0, methodArgTypes, inferredFromArgs, span);
    mergeInferredGenericBindings(methodTypeEnv, inferredFromArgs, span,
                                 &methodType->getGenericParams());
  }
  Type* retType = methodType->getReturnType();
  inferGenericBindingsFromExpected(retType, currentExpectedType(), methodTypeEnv, span);
  verifyGenericTraitBounds(method, methodTypeEnv, span);
  if (!methodTypeEnv.empty() && retType != nullptr) {
    retType = substituteInType(retType, methodTypeEnv);
  }
  if (Type* monomorph = expectedEnumSpecialization(retType)) {
    retType = monomorph;
  }
  if (!methodTypeEnv.empty()) {
    fc->setGenericBindingEnv(methodTypeEnv);
  }
  recordInstantiatedCalleeType(fc, methodType, methodTypeEnv);
  result = std::make_unique<Value>(retType);
}

void Typechecker::handleDotOpTyImportReceiver(std::unique_ptr<lesma::Value>& result,
                                              const DotOp* node) {
  if (auto* leftLit = llvm::dyn_cast_if_present<Literal>(node->getLeft());
      leftLit != nullptr && leftLit->getType() == TokenType::IDENTIFIER) {
    markValueRead(scope->lookup(leftLit->getValue()));
  }
  auto* fc = llvm::dyn_cast_if_present<FuncCall>(node->getRight());
  auto* idLit = llvm::dyn_cast_if_present<Literal>(node->getRight());
  bool const memberAccess = idLit != nullptr && idLit->getType() == TokenType::IDENTIFIER;
  Type* const voidType = types.primitive(BaseType::TY_VOID);
  auto pathIt = fc != nullptr || memberAccess ? importAliasToPath.find(result->getName())
                                              : importAliasToPath.end();
  SymbolTable* importScope =
      pathIt != importAliasToPath.end() ? getOrTypecheckImport(pathIt->second) : nullptr;
  if (importScope == nullptr) {
    if (fc != nullptr) {
      visitCallArgumentsIgnoringResult(fc);
    }
    result = std::make_unique<Value>(voidType);
    return;
  }
  const std::string& modulePath = pathIt->second;
  if (memberAccess) {
    const std::string& memberName = idLit->getValue();
    Value* member = importScope->lookup(memberName);
    bool const exportedVariable = member != nullptr && member->isExported() &&
                                  member->getDeclarationKind() == ValueDeclarationKind::VARIABLE;
    if (!exportedVariable) {
      // `module.Type` as a receiver (`net.TcpListener.bind(...)`, `mod.Color.Red`).
      Value* typeMember = importScope->lookupStruct(memberName);
      member =
          typeMember != nullptr && isTypeSymbolForCustomTypeName(typeMember) ? typeMember : member;
      if (member == nullptr || !isTypeSymbolForCustomTypeName(member) ||
          member->getType() == nullptr ||
          (!member->getType()->is(BaseType::TY_CLASS) &&
           !member->getType()->is(BaseType::TY_ENUM))) {
        result = std::make_unique<Value>(voidType);
        return;
      }
      if (!member->isExported()) {
        throw TypeCheckError(node->getSpan(), "Type '{}' is not exported by module `{}`",
                             memberName, pathIt->first);
      }
    }
    markImportNameStubUsedForQualifiedAccess(modulePath, memberName);
    idLit->setResolvedSymbol(member);
    auto out = std::make_unique<Value>(*member);
    out->setType(materializeImportedType(member->getType()));
    if (!exportedVariable) {
      out->setCategory(ValueCategory::TYPE_SYMBOL);
    }
    result = std::move(out);
    return;
  }

  const std::string& name = fc->getName();
  std::vector<Type*> argTypes = overloadArgTypesFromCall(result, fc);
  // A module's functions, not its types' methods: `json.parse` is not `json.Json.parse`.
  Value* func = importScope->lookupFreeFunction(name, argTypes);
  // `m.f([1, 2])` with `f(xs: list<uint8>)`: type the literal by f's parameter, as for an
  // unqualified call.
  if (func == nullptr && retypeLiteralArgsForCandidates(
                             result, fc, importScope->freeFunctionsNamedInChain(name), argTypes)) {
    func = importScope->lookupFreeFunction(name, argTypes);
  }
  if (func == nullptr) {
    Value* sym = importScope->lookup(name);
    Type* symType = sym != nullptr ? sym->getType() : nullptr;
    if (sym == nullptr) {
      throw TypeCheckError(fc->getSpan(), "Function '{}' not found in module `{}`", name,
                           pathIt->first);
    }
    if (symType == nullptr ||
        !symType->isOneOf({BaseType::TY_FUNCTION, BaseType::TY_CLASS, BaseType::TY_ENUM})) {
      visitCallArgumentsIgnoringResult(fc);
      result = std::make_unique<Value>(voidType);
      return;
    }
    if (!sym->isExported()) {
      throw TypeCheckError(fc->getSpan(), "{} '{}' is not exported by module `{}`",
                           symType->is(BaseType::TY_FUNCTION) ? "Function" : "Type", name,
                           pathIt->first);
    }
    if (symType->is(BaseType::TY_CLASS)) {
      fc->setResolvedSymbol(sym);
      Type* classType = materializeImportedType(symType);
      if (!fc->getExplicitTypeArgs().empty()) {
        finishGenericClassCallWithExplicitTypeArgs(result, fc, classType, argTypes, importScope,
                                                   false);
      } else if (!tryFinishGenericClassCallWithInferredTypeArgs(result, fc, classType, argTypes,
                                                                importScope, false)) {
        // `m.Bag("a", "b")` for `new(items: str...)`: checked again with the list.
        if (SymbolTable::VariadicCall::turnedVariadicAway()) {
          throw TypeCheckError(fc->getSpan(), "Constructor not found for {}", name);
        }
        result = std::make_unique<Value>(materializeImportedType(classType));
      }
    } else if (symType->is(BaseType::TY_ENUM)) {
      result = std::make_unique<Value>(materializeImportedType(symType));
    }
    if (!symType->is(BaseType::TY_FUNCTION)) {
      markImportNameStubUsedForQualifiedAccess(modulePath, name);
      return;
    }
    // The module has functions of that name, and none takes these arguments: say so here, as for
    // an unqualified call (it used to be found only when code was generated, so an editor showed
    // nothing).
    std::vector<Type*> const givenTypes = argTypes; // the retry below sees string literals as C's
    if (maybeRetypeCallArgsForStringLiteralOverload(result, fc, argTypes)) {
      func = importScope->lookupFreeFunction(name, argTypes);
    }
    if (func == nullptr) {
      if (!sym->isExported()) {
        throw TypeCheckError(fc->getSpan(), "Function '{}' is not exported by module `{}`", name,
                             pathIt->first);
      }
      throwNoMatchingModuleFunction(fc, pathIt->first, givenTypes,
                                    importScope->freeFunctionsNamedInChain(name));
    }
  }
  // `export` is what makes a function part of its module's interface (it used to be checked
  // for `import *`, variables and type annotations only).
  if (!func->isExported()) {
    throw TypeCheckError(fc->getSpan(), "Function '{}' is not exported by module `{}`", name,
                         pathIt->first);
  }
  markImportNameStubUsedForQualifiedAccess(modulePath, name);
  fc->setResolvedSymbol(func);
  Type* funcType = materializeImportedType(func->getType());
  Type* retType = funcType->getReturnType();
  if (const auto& genericNames = funcType->getGenericParams();
      !genericNames.empty() && retType != nullptr) {
    // `mod.f<T>(xs: list<T>) -> T`: bind T from the arguments as for an unqualified call.
    std::unordered_map<std::string, Type*> env;
    const std::vector<TypeExpr*> typeArgs = fc->getExplicitTypeArgs();
    for (size_t i = 0; i < typeArgs.size(); ++i) {
      Type* typeArg = resolveType(result, typeArgs[i]);
      if (i < genericNames.size()) {
        env[genericNames[i]] = typeArg;
      }
    }
    if (typeArgs.empty()) {
      inferGenericBindingsFromArgs(funcType->getFields(), 0, argTypes, env, fc->getSpan());
    }
    retType = wrapReturnTypeIfNominal(substituteInType(retType, env));
  }
  result = std::make_unique<Value>(retType != nullptr ? retType : voidType);
}

void Typechecker::throwNoMatchingModuleFunction(const FuncCall* call, const std::string& module,
                                                const std::vector<Type*>& argTypes,
                                                const std::vector<Value*>& candidates) {
  auto describe = [](Type* type) -> std::string {
    return type != nullptr ? type->toString() : "?";
  };
  std::string given;
  for (Type* argType : argTypes) {
    given += (given.empty() ? "" : ", ") + describe(classPointeeOrSelf(argType));
  }
  // What the function does take, when there is one to name (overloads would be a list).
  std::string expected;
  if (candidates.size() == 1U && candidates.front() != nullptr &&
      candidates.front()->getType() != nullptr) {
    std::string params;
    for (const Field* param : candidates.front()->getType()->getFields()) {
      params += (params.empty() ? "" : ", ") + param->name + ": " +
                describe(classPointeeOrSelf(param->type));
    }
    expected = fmt::format(": it takes ({})", params);
  }
  throw TypeCheckError(call->getSpan(), "Function '{}' of module `{}` does not take ({}){}",
                       call->getName(), module, given, expected);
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
    // `f(250 + 5)`: a constant integer expression takes the parameter's type like a literal.
    if (llvm::isa_and_present<ListLiteral, DictLiteral>(args[i]) ||
        numericLiteralOf(args[i]) != nullptr || isConstantIntegerExpression(args[i])) {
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
  const std::vector<TypeExpr*> explicitTypeArgs = call->getExplicitTypeArgs();
  for (Value* candidate : candidates) {
    Type* fnType = candidate != nullptr ? candidate->getType() : nullptr;
    if (fnType == nullptr || !fnType->is(BaseType::TY_FUNCTION)) {
      continue;
    }
    std::vector<Field*> const formals = fnType->getFields();
    // Parameters the call leaves out must have defaults (`encode({"a": 1})` for
    // `encode(value: JsonValue, indent: int = 0)`).
    if (formals.size() < argTypesOffset + args.size() ||
        !std::all_of(formals.begin() + static_cast<std::ptrdiff_t>(argTypesOffset + args.size()),
                     formals.end(), [](const Field* formal) {
                       return formal != nullptr && formal->defaultValue != nullptr;
                     })) {
      continue;
    }
    // A generic function's parameters are known from the type arguments the call names
    // (`f<int>([])`), or from its other arguments (`largest(1, [])` for
    // `largest<T>(first: T, rest: list<T>)`).
    std::unordered_map<std::string, Type*> typeArgEnv;
    if (const std::vector<std::string>& generics = fnType->getGenericParams(); !generics.empty()) {
      if (!explicitTypeArgs.empty() && explicitTypeArgs.size() != generics.size()) {
        continue;
      }
      for (size_t i = 0; i < explicitTypeArgs.size(); ++i) {
        typeArgEnv[generics[i]] = resolveType(result, explicitTypeArgs[i]);
      }
      bool const bound =
          !explicitTypeArgs.empty() ||
          llvm::all_of(llvm::seq<size_t>(0, args.size()), [&](size_t i) {
            return llvm::isa_and_present<ListLiteral, DictLiteral>(args[i]) ||
                   SymbolTable::matchGenericParameter(formals[argTypesOffset + i]->type,
                                                      argTypes[argTypesOffset + i], typeArgEnv,
                                                      FunctionLookupKind::VALUE);
          });
      // A type parameter no argument binds is not known for the literals either.
      if (!bound || !llvm::all_of(generics, [&](const std::string& generic) {
            return typeArgEnv.contains(generic);
          })) {
        continue;
      }
    }
    ++candidatesWithArity;
    std::vector<Type*> retyped = argTypes;
    // Number literals that take a floating-point parameter's type, marked once this candidate is
    // the one chosen.
    std::vector<std::pair<const Literal*, Type*>> floatLiterals;
    // Integer literals that take a sized integer parameter's type, likewise.
    std::vector<std::pair<const Literal*, Type*>> integerLiterals;
    bool fits = true;
    for (size_t i : literalArgs) {
      Type* formal = formals[argTypesOffset + i]->type;
      if (env != nullptr && !env->empty() && formal != nullptr) {
        formal = substituteInType(formal, *env); // `list<K>` of `Set<int>` is `list<int>`
      }
      if (!typeArgEnv.empty() && formal != nullptr) {
        formal = substituteInType(formal, typeArgEnv);
      }
      formal = classPointeeOrSelf(formal);
      if (formal == nullptr || formal->is(BaseType::TY_GENERIC)) {
        fits = false; // a type parameter is inferred from the argument, not the other way round
        break;
      }
      if (const Literal* number = numericLiteralOf(args[i])) {
        // `area(2)` with `area(r: float)`, `scale(0.5)` with `scale(f: float32)`: a number
        // literal takes a floating-point parameter's type.
        if (Type* floatType = floatTypeForNumericLiteral(formal)) {
          floatLiterals.emplace_back(number, floatType);
          retyped[argTypesOffset + i] = floatType;
          continue;
        }
        // `f(5)` with `f(b: uint8)`: the literal takes the parameter's integer type if it fits.
        Type* integerType = integerTypeForLiteral(formal);
        if (number->getType() != TokenType::INTEGER || integerType == nullptr) {
          fits = false;
          break;
        }
        try {
          checkIntegerLiteralFits(args[i], integerType);
        } catch (const TypeCheckError& error) {
          if (!literalRangeError.has_value()) {
            literalRangeError = error;
          }
          fits = false;
          break;
        }
        integerLiterals.emplace_back(number, sizedIntegerTypeForLiteral(number, integerType));
        retyped[argTypesOffset + i] = integerType;
        continue;
      }
      try {
        visitExprWithExpectedType(result, args[i], formal);
      } catch (const TypeCheckError& error) {
        if (!literalRangeError.has_value() && isConstantIntegerExpression(args[i])) {
          literalRangeError = error; // `f(250 + 6)` with `f(b: uint8)`
        }
        fits = false;
        break;
      }
      retyped[argTypesOffset + i] = typeAsPtrIfClassForOverload(result->getType());
    }
    if (fits) {
      for (auto [literal, floatType] : floatLiterals) {
        literal->setFloatLiteralType(floatType);
      }
      for (auto [literal, integerType] : integerLiterals) {
        literal->setIntegerLiteralType(integerType);
      }
      argTypes = std::move(retyped);
      return true;
    }
  }
  // None fits: type the literals on their own again (as the failed lookup saw them); one that
  // has no type of its own reports why here.
  if (literalRangeError.has_value() && candidatesWithArity == 1) {
    throw *literalRangeError;
  }
  if (candidatesWithArity == 0U) {
    // Nothing of this name takes these arguments: `Q([1, "x"])` names a class, whose
    // constructors are tried next, with the literal still to be typed by their parameters.
    return false;
  }
  for (size_t i : literalArgs) {
    if (numericLiteralOf(args[i]) == nullptr) {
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

auto Typechecker::numericLiteralOf(const Expression* node) -> const Literal* {
  if (const auto* unary = llvm::dyn_cast_if_present<UnaryOp>(node);
      unary != nullptr && unary->getOperator() == TokenType::MINUS) {
    node = unary->getExpression();
  }
  const auto* literal = llvm::dyn_cast_if_present<Literal>(node);
  return literal != nullptr && (literal->getType() == TokenType::INTEGER ||
                                literal->getType() == TokenType::DOUBLE)
             ? literal
             : nullptr;
}

auto Typechecker::floatTypeForNumericLiteral(Type* expected) -> Type* {
  if (expected == nullptr) {
    return nullptr;
  }
  if (expected->isOneOf({BaseType::TY_FLOAT, BaseType::TY_FLOAT32})) {
    return expected;
  }
  Type* payload = getOptionalPayloadType(expected);
  return payload != nullptr && payload->isOneOf({BaseType::TY_FLOAT, BaseType::TY_FLOAT32})
             ? payload
             : nullptr;
}

auto Typechecker::integerTypeForLiteral(Type* expected) -> Type* {
  if (expected == nullptr || expected->is(BaseType::TY_INT)) {
    return expected;
  }
  if (!expected->is(BaseType::TY_UNION)) {
    return nullptr;
  }
  // `let level: uint8? = 3`, `int32 | str`: the union's integer member, when it has one.
  Type* integer = nullptr;
  for (Type* member : expected->getUnionMembers()) {
    if (member != nullptr && member->is(BaseType::TY_INT)) {
      if (integer != nullptr) {
        return nullptr;
      }
      integer = member;
    }
  }
  return integer;
}

auto Typechecker::sizedIntegerTypeForLiteral(const Literal* literal, Type* expected) -> Type* {
  if (literal == nullptr || literal->getType() != TokenType::INTEGER) {
    return nullptr;
  }
  Type* integer = integerTypeForLiteral(expected);
  // A plain `int` is what the literal is anyway (or a `uint64`, when only that holds it).
  if (integer == nullptr || (integer->getIntWidth() == 64U && integer->isSigned())) {
    return nullptr;
  }
  return integer;
}

auto Typechecker::isIntegerLiteral(const Expression* node) -> bool {
  const Literal* literal = numericLiteralOf(node);
  return literal != nullptr && literal->getType() == TokenType::INTEGER;
}

auto Typechecker::maybeRetypeCallArgsForStringLiteralOverload(std::unique_ptr<lesma::Value>& result,
                                                              const FuncCall* node,
                                                              std::vector<Type*>& argTypes)
    -> bool {
  auto stringLiteral = [](Expression* arg) -> Literal* {
    auto* lit = llvm::dyn_cast_if_present<Literal>(arg);
    return lit != nullptr && lit->getType() == TokenType::STRING ? lit : nullptr;
  };
  const std::vector<Expression*> args = node->getArguments();
  if (llvm::none_of(args, stringLiteral)) {
    return false;
  }
  argTypes.clear();
  for (Expression* arg : args) {
    if (Literal* lit = stringLiteral(arg)) {
      visitExprWithExpectedType(result, lit, types.primitive(BaseType::TY_STRING));
      lit->setResolvedStrClassType(nullptr);
    } else {
      result = arg->accept(*this);
    }
    argTypes.push_back(typeAsPtrIfClassForOverload(result->getType()));
  }
  return true;
}

auto Typechecker::deferGenericClassInferenceToContextualExpected(Type* classType) const -> bool {
  // Non-generic classes must keep using tryFinishGenericClassCallWithInferredTypeArgs (or the
  // later lookupConstructor path). Deferring skips that early return and leaves callee unset.
  Type* shape = expectedShape();
  return shape != nullptr && !getDeclaredGenericParams(classType).empty() &&
         templateOrSelf(classType)->isEqual(templateOrSelf(shape));
}

auto Typechecker::materializeForCallSite(Type* t, SymbolTable* importedScope) -> Type* {
  return t != nullptr && importedScope != nullptr ? materializeImportedType(t) : t;
}

void Typechecker::visitCallArgumentsIgnoringResult(const FuncCall* fc) {
  for (Expression* arg : fc->getArguments()) {
    arg->accept(*this);
  }
}

void Typechecker::tryPeelDotReceiverFromNamedImportStub(std::unique_ptr<lesma::Value>& result,
                                                        const DotOp* node, Type*& base,
                                                        bool& dotLeftDenotesTypeName) {
  // `alias.Type` (a module imported as `alias`) is a type receiver for the enclosing dot too:
  // handleDotOpTyImportReceiver yields it.
  auto* leftLit = llvm::dyn_cast_if_present<Literal>(node->getLeft());
  if (leftLit == nullptr || leftLit->getType() != TokenType::IDENTIFIER ||
      result->getCategory() != ValueCategory::MODULE_SYMBOL || base == nullptr ||
      !base->is(BaseType::TY_IMPORT)) {
    return;
  }
  auto srcIt = importedNameToSource.find(leftLit->getValue());
  SymbolTable* imp =
      srcIt != importedNameToSource.end() ? getOrTypecheckImport(srcIt->second.first) : nullptr;
  Value* exported = imp != nullptr ? imp->lookup(srcIt->second.second) : nullptr;
  if (exported != nullptr && exported->getType() != nullptr &&
      exported->getType()->isOneOf(
          {BaseType::TY_CLASS, BaseType::TY_ENUM, BaseType::TY_TRAIT_EXISTENTIAL})) {
    base = materializeImportedType(exported->getType());
    dotLeftDenotesTypeName = true;
  }
}

void Typechecker::typecheckDotUnionMethodCall(std::unique_ptr<lesma::Value>& result, Type* unionTy,
                                              const DotOp* node, FuncCall* fc) {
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
    // `u.get<int>()`: each member's method takes the type arguments, as a call on that member
    // would.
    if (bindExplicitTypeArgs(result, fc, resolved.method->getType(), node->getSpan(),
                             resolved.traitBoundSubs)) {
      checkArgsMatchExplicitParams(resolved.method->getType()->getFields(), 1U, argTypes,
                                   resolved.traitBoundSubs, node->getSpan());
      resolved.returnType = substituteInType(resolved.returnType, resolved.traitBoundSubs);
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

void Typechecker::typecheckDotUnionFieldAccess(std::unique_ptr<lesma::Value>& result, Type* unionTy,
                                               const DotOp* node) {
  auto* rightLit = llvm::dyn_cast_if_present<Literal>(node->getRight());
  if (rightLit == nullptr || rightLit->getType() != TokenType::IDENTIFIER) {
    throw TypeCheckError(node->getSpan(), "Expected field name or method call after dot");
  }
  const std::string& name = rightLit->getValue();
  Type* commonType = nullptr;
  Value* resolvedSymbol = nullptr;
  for (Type* mem : unionTy->getUnionMembers()) {
    if (mem == nullptr || !mem->is(BaseType::TY_CLASS)) {
      throw TypeCheckError(node->getSpan(),
                           "Reading a field of a union requires every variant to be a class "
                           "type");
    }
    Field* field = TypeUtils::findFieldInFields(mem, name);
    if (field == nullptr || field->type == nullptr) {
      throw TypeCheckError(node->getSpan(), "Field '{}' is not available on all union members",
                           name);
    }
    if (commonType == nullptr) {
      commonType = field->type;
    } else if (!commonType->isEqual(field->type)) {
      throw TypeCheckError(node->getSpan(),
                           "Field '{}' has different types across union members ({} and {})", name,
                           commonType->toString(), field->type->toString());
    }
    if (Value* decl = field->getDeclarationSymbol()) {
      enforcePrivateMemberReadable(node->getSpan(), decl);
      markValueRead(decl);
      // An assignment through the union may only target fields every member lets it change.
      if (resolvedSymbol == nullptr || !decl->getMutability()) {
        resolvedSymbol = decl;
      }
    }
  }
  rightLit->setResolvedSymbol(resolvedSymbol);
  result = std::make_unique<Value>(commonType);
}

auto Typechecker::constructorLookupTypes(Type* classType, const std::vector<Type*>& argTypes)
    -> std::vector<Type*> {
  std::vector<Type*> lookupTypes;
  lookupTypes.reserve(argTypes.size() + 1U);
  lookupTypes.push_back(typeAsPtrIfClassForOverload(classType));
  lookupTypes.insert(lookupTypes.end(), argTypes.begin(), argTypes.end());
  return lookupTypes;
}

void Typechecker::finishGenericClassCallWithExplicitTypeArgs(std::unique_ptr<lesma::Value>& result,
                                                             const FuncCall* callSite,
                                                             Type* classType,
                                                             const std::vector<Type*>& argTypes,
                                                             SymbolTable* ctorLookupScope,
                                                             bool markConstructorSymbolRead) {
  llvm::SMRange const span = callSite->getSpan();
  std::unordered_map<std::string, Type*> env;
  bindExplicitTypeArgs(result, callSite, classType, span, env, true);
  Type* specialized =
      getOrCreateSpecializedClassType(classType, getDeclaredGenericParams(classType), env);
  Value* constructor = nullptr;
  if (!argTypes.empty()) {
    std::vector<Type*> lookupTypes = constructorLookupTypes(classType, argTypes);
    constructor = lookupConstructorForAllocatedClass(ctorLookupScope, lookupTypes, classType);
    // `Bag<uint8>([1, 2])`, `Bag<str>([]...)`: a list or dict literal takes its parameter's type.
    if (constructor == nullptr &&
        retypeLiteralArgsForCandidates(
            result, callSite, methodsNamed("new", templateOrSelf(classType)), lookupTypes, &env)) {
      constructor = lookupConstructorForAllocatedClass(ctorLookupScope, lookupTypes, classType);
    }
    if (constructor == nullptr) {
      throw TypeCheckError(span, "Constructor not found for {} with given type arguments",
                           callSite->getName());
    }
    enforcePrivateMemberReadable(span, constructor);
    // `Box<float32>(1.5)`: a number literal takes its parameter's type, as in any other call.
    std::vector<Type*> checkedArgTypes(std::next(lookupTypes.begin()), lookupTypes.end());
    const std::vector<Expression*> args = callSite->getArguments();
    const std::vector<Field*> params = constructor->getType()->getFields();
    for (size_t i = 0; i < args.size() && i < checkedArgTypes.size() && i + 1U < params.size();
         ++i) {
      if (numericLiteralOf(args[i]) != nullptr) {
        visitExprWithExpectedType(result, args[i], substituteInType(params[i + 1U]->type, env));
        checkedArgTypes[i] = result->getType();
      }
    }
    checkArgsMatchExplicitParams(params, 1, checkedArgTypes, env, span);
  } else if (auto astIt = classAstByType.find(templateOrSelf(classType));
             astIt != classAstByType.end()) {
    Type* templateClass = astIt->first;
    // A class that declares `new` must declare one without parameters to be built without
    // arguments.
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
        throw TypeCheckError(span, "Cannot access private member '{}' from this context", "new");
      }
      constructor = lookupConstructorForAllocatedClass(
          ctorLookupScope, {typeAsPtrIfClassForOverload(classType)}, classType);
    } else if (hasAnyExplicitNew) {
      // A variadic `new(xs: T...)` the lookup turns away is called with an empty list instead.
      std::ignore = lookupConstructorForAllocatedClass(
          ctorLookupScope, {typeAsPtrIfClassForOverload(classType)}, classType);
      throw TypeCheckError(span, "Constructor not found for {} with given type arguments",
                           callSite->getName());
    }
  }
  if (markConstructorSymbolRead) {
    markValueRead(constructor);
  }
  result = std::make_unique<Value>(specialized);
  callSite->setAllocatedClassMonomorph(specialized);
}

auto Typechecker::tryFinishGenericClassCallWithInferredTypeArgs(
    std::unique_ptr<lesma::Value>& result, const FuncCall* callSite, Type* classType,
    const std::vector<Type*>& argTypes, SymbolTable* ctorLookupScope,
    bool markConstructorSymbolRead) -> bool {
  if (argTypes.empty()) {
    return false;
  }
  Value* constructor = lookupConstructorForAllocatedClass(
      ctorLookupScope, constructorLookupTypes(classType, argTypes), classType);
  if (constructor == nullptr) {
    return false;
  }
  enforcePrivateMemberReadable(callSite->getSpan(), constructor);
  std::unordered_map<std::string, Type*> env;
  inferGenericBindingsFromArgs(constructor->getType()->getFields(), 1, argTypes, env,
                               callSite->getSpan());
  Type* specialized =
      getOrCreateSpecializedClassType(classType, getDeclaredGenericParams(classType), env);
  if (markConstructorSymbolRead) {
    markValueRead(constructor);
  }
  result = std::make_unique<Value>(specialized);
  callSite->setAllocatedClassMonomorph(specialized);
  return true;
}

void Typechecker::mergeInferredGenericBindings(
    std::unordered_map<std::string, Type*>& targetBindings,
    const std::unordered_map<std::string, Type*>& inferredBindings, llvm::SMRange span,
    const std::vector<std::string>* allowedGenericNames) {
  for (const auto& [name, inferred] : inferredBindings) {
    if (allowedGenericNames != nullptr && !llvm::is_contained(*allowedGenericNames, name)) {
      continue;
    }
    auto [existingIt, inserted] = targetBindings.try_emplace(name, inferred);
    Type*& existing = existingIt->second;
    if (inserted || existing == inferred) {
      continue;
    }
    if (existing != nullptr && inferred != nullptr) {
      if (existing->isEqual(inferred) ||
          (isAssignableTo(inferred, existing) && !isLossyImplicitConversion(inferred, existing))) {
        continue;
      }
      if (isAssignableTo(existing, inferred) && !isLossyImplicitConversion(existing, inferred)) {
        existing = inferred;
        continue;
      }
    }
    throw TypeCheckError(span, "Conflicting inferred types for generic parameter {}: {} and {}",
                         name, existing != nullptr ? existing->toString() : "void",
                         inferred != nullptr ? inferred->toString() : "void");
  }
}

auto Typechecker::superMethodReceiverMatchesFormal(Type* formalReceiverClass, Type* staticSuperType)
    -> bool {
  if (formalReceiverClass == nullptr || staticSuperType == nullptr) {
    return false;
  }
  auto specIt = specializedTypeToTemplate.find(staticSuperType);
  return formalReceiverClass->isEqual(staticSuperType) ||
         (specIt != specializedTypeToTemplate.end() &&
          formalReceiverClass->isEqual(specIt->second));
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
  Type* classTemplate = templateOrSelf(classType);
  std::string const constructorName = "new";
  for (SymbolTable* cursor = tab; cursor != nullptr; cursor = cursor->getParent()) {
    for (Value* candidate : cursor->getSymbols()) {
      if (candidate == nullptr || candidate->getName() != constructorName ||
          candidate->getType() == nullptr) {
        continue;
      }
      auto const& fields = candidate->getType()->getFields();
      if (fields.empty() || fields[0] == nullptr || fields[0]->type == nullptr) {
        continue;
      }
      Type* selfTy = fields[0]->type;
      if (!selfTy->is(BaseType::TY_PTR) || selfTy->getElementType() == nullptr ||
          !templateOrSelf(selfTy->getElementType())->isEqual(classTemplate)) {
        continue;
      }
      // `new(self)`, or one whose other parameters all have defaults (`Shape()` for
      // `new(name: str = "shape")`); a variadic one (`new(xs: int...)`) is called with an empty
      // list, once the call is checked again with it (checkCallGatheringVariadicArguments).
      bool const variadic = candidate->getType()->isVariadic();
      if (llvm::all_of(llvm::drop_end(llvm::drop_begin(fields), variadic ? 1 : 0),
                       [](const Field* field) -> bool {
                         return field != nullptr && field->defaultValue != nullptr;
                       }) &&
          SymbolTable::variadicCallAdmits(&constructorName, candidate->getType(), 0, 1U,
                                          FunctionLookupKind::VALUE)) {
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
  const std::string& name = node->getName();
  llvm::SMRange const span = node->getSpan();
  // The import stub the name is bound to, if any (marked read when the call resolves through it).
  Value* importStub = nullptr;
  Value* sym = scope->lookup(name);
  std::string importedName;
  if (auto importedIt = importedNameToSource.find(name); importedIt != importedNameToSource.end()) {
    importedScope = getOrTypecheckImport(importedIt->second.first);
    importedName = importedIt->second.second;
    // `from m import total as sum`: the lookups below are for `total`.
    SymbolTable::VariadicCall::alsoNamed(importedName);
  }
  if (sym == nullptr || sym->getType()->is(BaseType::TY_IMPORT)) {
    importStub = sym;
    if (importedScope != nullptr) {
      sym = importedScope->lookup(importedName);
      callee = importedScope->lookupFreeFunction(importedName, argTypes);
      if (callee == nullptr &&
          retypeLiteralArgsForCandidates(
              result, node, importedScope->freeFunctionsNamedInChain(importedName), argTypes)) {
        callee = importedScope->lookupFreeFunction(importedName, argTypes);
      }
      funcCallResolvedViaImportedNameBinding = callee != nullptr;
    }
  }
  SymbolTable* const ctorScope = importedScope != nullptr ? importedScope : scope;
  if (callee == nullptr && sym != nullptr) {
    node->setResolvedSymbol(sym);
    Type* symType = sym->getType();
    if (symType->is(BaseType::TY_CLASS)) {
      Type* classType = materializeForCallSite(symType, importedScope);
      if (!node->getExplicitTypeArgs().empty()) {
        finishGenericClassCallWithExplicitTypeArgs(result, node, classType, argTypes, ctorScope,
                                                   true);
        markValueRead(importStub);
        return true;
      }
      if (node->getArguments().empty()) {
        Value* constructor = lookupZeroArgConstructorForAllocatedClass(ctorScope, classType);
        if (constructor == nullptr) {
          throw TypeCheckError(span, "Constructor not found for {}", name);
        }
        enforcePrivateMemberReadable(span, constructor);
        markValueRead(constructor);
        markValueRead(importStub);
        result = std::make_unique<Value>(classType);
        return true;
      }
      if (deferGenericClassInferenceToContextualExpected(classType)) {
        if (Value* ctor = lookupConstructorForAllocatedClass(
                ctorScope, constructorLookupTypes(classType, argTypes), classType);
            ctor != nullptr) {
          enforcePrivateMemberReadable(span, ctor);
          markValueRead(ctor);
          markValueRead(importStub);
          callee = ctor;
        }
      }
      if (callee == nullptr) {
        // `Point(1, 2)` with `new(x: float, y: float)`: type the literals by the parameters.
        std::vector<Type*> lookupTypes = constructorLookupTypes(classType, argTypes);
        if (lookupConstructorForAllocatedClass(ctorScope, lookupTypes, classType) == nullptr &&
            retypeLiteralArgsForCandidates(
                result, node, methodsNamed("new", templateOrSelf(classType)), lookupTypes)) {
          argTypes.assign(std::next(lookupTypes.begin()), lookupTypes.end());
        }
      }
      if (callee == nullptr && tryFinishGenericClassCallWithInferredTypeArgs(
                                   result, node, classType, argTypes, ctorScope, true)) {
        markValueRead(importStub);
        return true;
      }
      // `Particle(4.0)` with `new(speed: float32)`: literal arguments take the parameters' types.
      if (std::vector<Type*> ctorArgTypes = constructorLookupTypes(classType, argTypes);
          callee == nullptr &&
          retypeLiteralArgsForCandidates(
              result, node, methodsNamed("new", templateOrSelf(classType)), ctorArgTypes)) {
        std::vector<Type*> const retyped(std::next(ctorArgTypes.begin()), ctorArgTypes.end());
        if (tryFinishGenericClassCallWithInferredTypeArgs(result, node, classType, retyped,
                                                          ctorScope, true)) {
          markValueRead(importStub);
          return true;
        }
      }
    } else if (symType->is(BaseType::TY_ENUM)) {
      markValueRead(importStub);
      result = std::make_unique<Value>(materializeForCallSite(symType, importedScope));
      return true;
    } else if (symType->is(BaseType::TY_IMPORT)) {
      result = std::make_unique<Value>(types.primitive(BaseType::TY_VOID));
      return true;
    }
  }
  if (callee == nullptr && maybeRetypeCallArgsForStringLiteralOverload(result, node, argTypes)) {
    callee = scope->lookupFreeFunction(name, argTypes, explicitGenericArity(node));
    if (callee == nullptr) {
      Value* classSym = scope->lookupStruct(name);
      if (classSym == nullptr && importedScope != nullptr) {
        classSym = importedScope->lookupStruct(importedName);
      }
      if (classSym != nullptr && classSym->getType()->is(BaseType::TY_CLASS)) {
        Type* classType = materializeForCallSite(classSym->getType(), importedScope);
        std::vector<Type*> const lookupTypes = constructorLookupTypes(classType, argTypes);
        callee = lookupConstructorForAllocatedClass(scope, lookupTypes, classType);
        if (callee == nullptr && importedScope != nullptr) {
          callee = lookupConstructorForAllocatedClass(importedScope, lookupTypes, classType);
          funcCallResolvedViaImportedNameBinding = callee != nullptr;
        }
        if (callee != nullptr) {
          enforcePrivateMemberReadable(span, callee);
        }
      }
    }
    if (callee == nullptr && importedScope != nullptr) {
      callee =
          importedScope->lookupFreeFunction(importedName, argTypes, explicitGenericArity(node));
      funcCallResolvedViaImportedNameBinding = callee != nullptr;
    }
  }
  if (callee != nullptr) {
    return false;
  }
  if (Value* broken =
          functionWithSignatureErrorsNamed(scope->functionsNamedInChain(name), nullptr)) {
    // Its declaration already reported why; don't add "Function not found" for every call.
    node->setResolvedSymbol(broken);
    Type* ret = broken->getType()->getReturnType();
    result = std::make_unique<Value>(ret != nullptr ? ret : types.primitive(BaseType::TY_VOID));
    return true;
  }
  std::vector<Value*> candidates = scope->functionsNamedInChain(name);
  if (importedScope != nullptr) {
    llvm::append_range(candidates, importedScope->functionsNamedInChain(importedName));
  }
  if (sym != nullptr && sym->getType()->is(BaseType::TY_CLASS)) {
    llvm::append_range(candidates, methodsNamed("new", templateOrSelf(sym->getType())));
  }
  throw noMatchingCallError(node, false, span, name, candidates, argTypes);
}

auto Typechecker::rejectCallOfUnnarrowedFunctionUnion(llvm::SMRange span, const std::string& name,
                                                      Type* unionType) -> void {
  if (unionType == nullptr || !unionType->is(BaseType::TY_UNION) ||
      std::ranges::none_of(unionType->getUnionMembers(), [](Type* member) -> bool {
        return member != nullptr && member->is(BaseType::TY_FUNCTION);
      })) {
    return;
  }
  throw TypeCheckError(span,
                       "`{}` is a `{}`, not a function: check what it holds before calling it "
                       "(`if {} != null {{ ... }}` or `if {} is ...`)",
                       name, unionType->toString(), name, name);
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
  return checkCallGatheringVariadicArguments(
      node, [this, node] { return visitFuncCallResolvingCallee(node); });
}

auto Typechecker::checkCallGatheringVariadicArguments(
    const FuncCall* call, llvm::function_ref<std::unique_ptr<lesma::Value>()> check)
    -> std::unique_ptr<lesma::Value> {
  if (call->passesVariadicList()) {
    SymbolTable::VariadicCall const resolving(call->getName(), true);
    std::unique_ptr<lesma::Value> checked = check();
    checkSpreadReachesVariadicParameter(call);
    return checked;
  }
  std::exception_ptr asWritten;
  std::vector<size_t> splits;
  {
    SymbolTable::VariadicCall const resolving(call->getName(), false);
    try {
      return check();
    } catch (const TypeCheckError&) {
      splits = resolving.rejectedSplits(call->getArguments().size());
      if (splits.empty()) {
        throw;
      }
      asWritten = std::current_exception();
    }
  }
  for (size_t split : splits) {
    call->gatherVariadicArguments(split);
    SymbolTable::VariadicCall const resolving(call->getName(), true);
    try {
      return check();
    } catch (const TypeCheckError&) {
      call->scatterVariadicArguments();
      // A variadic function took the list, and the call is wrong for another reason (a type
      // argument's bound): that is the error. Otherwise the arguments as written say best
      // what fits.
      if (resolving.matchedVariadic()) {
        throw;
      }
    }
  }
  std::rethrow_exception(asWritten);
}

auto Typechecker::checkSpreadReachesVariadicParameter(const FuncCall* call) -> void {
  const Value* callee = call->getResolvedSymbol();
  Type* calleeType = callee != nullptr ? callee->getType() : nullptr;
  if (calleeType != nullptr && calleeType->endsInPackSpread()) {
    call->markForwardsPack(); // codegen resolves it as a call with the pack's values
    return;
  }
  if (!call->spreadsLastArgument() || calleeType == nullptr ||
      !calleeType->is(BaseType::TY_FUNCTION) || calleeType->isVariadic()) {
    return;
  }
  throw TypeCheckError(call->getArguments().back()->getSpan(),
                       "`...` spreads a list into a variadic parameter (`xs: T...`), and {} has "
                       "none",
                       call->getName());
}

auto Typechecker::visitFuncCallResolvingCallee(const FuncCall* node)
    -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  const std::string& name = node->getName();
  // Once the call is resolved: a `@deprecated` function, or the constructor of such a class.
  llvm::scope_exit const noteDeprecated([this, node, &name] {
    const Value* callee = node->getResolvedSymbol();
    if (callee != nullptr && callee->getName() == "new" &&
        callee->getMemberDeclaredInClass() != nullptr) {
      callee = scope->lookupStruct(name);
    }
    noteDeprecatedUse(node->getSpan(), callee);
  });
  node->clearGenericBindingEnv();
  node->setInstantiatedCalleeType(nullptr);
  node->setContextualEnumMonomorph(nullptr);
  node->setNarrowedCalleeType(nullptr);
  // `f(x)` with `f: func(int) -> int?` narrowed to the function: checked as a call of a function
  // variable `f` of the narrowed type (codegen binds the narrowed value the same way).
  if (Value* holder = scope->lookup(name);
      holder != nullptr && holder->getType() != nullptr &&
      holder->getType()->is(BaseType::TY_UNION) &&
      (holder->getDeclarationKind() == ValueDeclarationKind::VARIABLE ||
       holder->getDeclarationKind() == ValueDeclarationKind::PARAMETER ||
       holder->isLoopVariable())) {
    if (Type* narrowed = lookupUnionNarrowedType(holder);
        narrowed != nullptr && narrowed->is(BaseType::TY_FUNCTION)) {
      markValueRead(holder);
      noteModuleVariableUse(name, holder);
      result = visitCallOfFunctionValue(name, narrowed, node);
      node->setNarrowedCalleeType(narrowed);
      return result;
    }
    rejectCallOfUnnarrowedFunctionUnion(node->getSpan(), name, holder->getType());
  }
  std::vector<Type*> argTypes = overloadArgTypesFromCall(result, node);
  if (visitListIntrinsicCall(result, node, argTypes)) {
    return result;
  }
  if (!node->getExplicitTypeArgs().empty()) {
    if (Value* classSym = scope->lookup(name);
        classSym != nullptr && classSym->getType()->is(BaseType::TY_CLASS)) {
      node->setResolvedSymbol(classSym);
      finishGenericClassCallWithExplicitTypeArgs(result, node, classSym->getType(), argTypes, scope,
                                                 true);
      return result;
    }
  }

  SymbolTable* importedScope = nullptr;
  Value* callee = scope->lookupFreeFunction(name, argTypes, explicitGenericArity(node));
  if (callee == nullptr && !importedNameToSource.contains(name) &&
      retypeLiteralArgsForCandidates(result, node, scope->freeFunctionsNamedInChain(name),
                                     argTypes)) {
    callee = scope->lookupFreeFunction(name, argTypes, explicitGenericArity(node));
  }
  bool funcCallResolvedViaImportedNameBinding = false;
  if (callee == nullptr &&
      resolveFuncCallCalleeOrEarlyReturn(result, node, argTypes, importedScope,
                                         funcCallResolvedViaImportedNameBinding, callee)) {
    return result;
  }
  if (!callee->getType()->is(BaseType::TY_FUNCTION)) {
    throw TypeCheckError(node->getSpan(), "Not a function: {}", name);
  }
  checkLambdaSelfReferenceUse(callee, name, node->getSpan());
  // Calling a closure held by an enclosing function's variable or parameter captures it too.
  if (Value* shadow = lambdaCaptureShadowFor(callee, name, node->getSpan())) {
    markValueRead(callee);
    callee = shadow;
  }
  // A function calling a closure held by a top-level variable uses the variable (it then lives
  // in module storage).
  noteModuleVariableUse(name, callee);
  node->setResolvedSymbol(callee);
  markPrivateFunctionsCalledFromGenericCode(name);
  if (Type* monomorph = expectedEnumSpecialization(callee->getType()->getReturnType())) {
    node->setContextualEnumMonomorph(monomorph);
  }
  markValueRead(callee);
  if (funcCallResolvedViaImportedNameBinding) {
    if (Value* importStub = scope->lookup(name);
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
  Type* funcType = callee->getType();
  checkPackForwarding(node, funcType, argTypes);
  const std::vector<Field*> fields = funcType->getFields();
  llvm::SMRange const span = node->getSpan();
  bool const isConstructor = callee->getName() == "new";
  // `new(self: *C, ...)` builds a C: its type arguments come from the call, as a function's do.
  Type* allocatedClass = isConstructor && !fields.empty() && fields[0]->type->is(BaseType::TY_PTR)
                             ? fields[0]->type->getElementType()
                             : nullptr;
  std::unordered_map<std::string, Type*> bindings;
  bool const explicitTypeArgs = bindExplicitTypeArgs(result, node, funcType, span, bindings);
  if (explicitTypeArgs) {
    retypeCallArgumentsWithExpectedParams(result, node, funcType, bindings, argTypes);
    checkArgsMatchExplicitParams(fields, 0, argTypes, bindings, span);
  } else {
    // What the context expects of the constructed class or the return value binds type
    // parameters too (`let xs: list<int> = make()`), before and after the arguments do.
    Type* shape = expectedShape();
    Type* pattern = allocatedClass;
    if (pattern == nullptr && funcType->getReturnType() != nullptr &&
        !funcType->getReturnType()->is(BaseType::TY_VOID)) {
      pattern = funcType->getReturnType();
    }
    if (shape != nullptr && pattern != nullptr) {
      std::unordered_map<std::string, Type*> hinted;
      inferGenericBindingsFromExpected(pattern, shape, hinted, span);
      retypeCallArgumentsWithExpectedParams(result, node, funcType, hinted, argTypes);
    }
    size_t const firstParam = !fields.empty() && fields[0]->name == "self" ? 1U : 0U;
    inferGenericBindingsFromArgs(fields, firstParam, argTypes, bindings, span);
    inferGenericBindingsFromExpected(pattern, shape, bindings, span);
  }
  if (allocatedClass != nullptr) {
    Type* valueType = nullptr;
    if (explicitTypeArgs) {
      valueType = substituteInType(allocatedClass, bindings);
      if (importedScope != nullptr && valueType != nullptr &&
          !specializedTypeToTemplate.contains(valueType) &&
          !specializedTypeEnv.contains(valueType) &&
          !llvm::any_of(specializedClassTypes,
                        [valueType](const auto& entry) { return entry.second == valueType; })) {
        valueType = materializeImportedType(valueType);
      }
    } else {
      valueType = getOrCreateSpecializedClassType(
          allocatedClass, getDeclaredGenericParams(allocatedClass), bindings);
    }
    result = std::make_unique<Value>(valueType);
    node->setAllocatedClassMonomorph(valueType);
  } else {
    Type* retType = substituteInType(funcType->getReturnType(), bindings);
    if (Type* monomorph = explicitTypeArgs ? nullptr : expectedEnumSpecialization(retType)) {
      retType = monomorph;
    }
    result = std::make_unique<Value>(materializeForCallSite(retType, importedScope));
  }
  if (!isConstructor && !funcType->getGenericParams().empty()) {
    node->setGenericBindingEnv(bindings);
  }
  recordInstantiatedCalleeType(node, isConstructor ? nullptr : funcType, bindings);
  verifyGenericTraitBounds(callee, bindings, span);
}

auto Typechecker::checkPackForwarding(const FuncCall* node, Type* funcType,
                                      const std::vector<Type*>& argTypes) -> void {
  bool const takesPack = funcType != nullptr && funcType->endsInPackSpread();
  if (!node->spreadsLastArgument()) {
    if (takesPack) {
      throw TypeCheckError(
          node->getSpan(), "{} takes the pack `{}`: forward one with `...` (`{}(args...)`)",
          node->getName(), funcType->getFields().back()->type->toString(), node->getName());
    }
    return;
  }
  Type* last = argTypes.empty() ? nullptr : argTypes.back();
  if (!takesPack) {
    if (funcType != nullptr && funcType->isVariadic()) {
      return; // `f(xs...)`: the list of a variadic parameter
    }
    throw TypeCheckError(node->getSpan(),
                         "`...` spreads a list into a variadic parameter (`f(xs: T...)`), or "
                         "forwards a pack to a function value whose parameters end with it "
                         "(`f: func(A...) -> R`)");
  }
  std::string const& pack = funcType->getFields().back()->type->getGenericName();
  if (last == nullptr || !last->is(BaseType::TY_GENERIC) || last->isPackSpread() ||
      last->getGenericName() != pack || argTypes.size() != funcType->getFieldCount()) {
    throw TypeCheckError(node->getArguments().back()->getSpan(),
                         "`...` forwards the pack `{0}`: the last argument must be a parameter "
                         "declared `args: {0}...`",
                         pack);
  }
}

void Typechecker::retypeCallArgumentsWithExpectedParams(
    std::unique_ptr<lesma::Value>& result, const FuncCall* node, Type* funcType,
    const std::unordered_map<std::string, Type*>& genericBindings, std::vector<Type*>& argTypes) {
  if (genericBindings.empty()) {
    return;
  }
  const std::vector<Field*> fields = funcType->getFields();
  const std::vector<Expression*> args = node->getArguments();
  size_t const firstParam = !fields.empty() && fields[0]->name == "self" ? 1U : 0U;
  for (size_t i = 0; i < args.size() && firstParam + i < fields.size(); ++i) {
    Type* expectedParamType =
        classPointeeOrSelf(substituteInType(fields[firstParam + i]->type, genericBindings));
    visitExprWithExpectedType(result, args[i], expectedParamType);
    Type* argType = typeAsPtrIfClassForOverload(result->getType());
    if (i < argTypes.size()) {
      argTypes[i] = argType;
    } else {
      argTypes.push_back(argType);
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
  // `super.method(...)` (`super.new(...)` too) passes the receiver itself (as codegen does), so
  // the lookup sees it as the first argument. The older `super.new(self, ...)` passed it.
  if (fc->passesSelfToSuperConstructor()) {
    emitWarning(fc->getArguments().front()->getSpan(),
                "`super.new` passes `self` itself: remove this argument");
  } else {
    argTypes.insert(argTypes.begin(), typeAsPtrIfClassForOverload(currentClassType));
  }
  SymbolTable* insertScope =
      currentMethodInsertScope != nullptr ? currentMethodInsertScope : scope->getParent();
  if (insertScope == nullptr) {
    insertScope = scope;
  }
  const std::unordered_map<std::string, Type*>* superSeed = specializationEnvOf(superTy);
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
  if (superSeed != nullptr) {
    methodTypeEnv = *superSeed;
  }
  finalizeResolvedMethodCallTyping(result, fc, method, methodTypeEnv, argTypes, node->getSpan());
}

void Typechecker::typecheckDotOpMethodCall(std::unique_ptr<lesma::Value>& result, const DotOp* node,
                                           FuncCall* fc, Type* base, bool dotLeftDenotesTypeName) {
  const std::string& name = fc->getName();
  llvm::SMRange const span = node->getSpan();
  if (isStdListClassType(base)) {
    if (isMutatingListFunction(name) && !isMutableListReceiver(node->getLeft())) {
      throw TypeCheckError(span, "Cannot call mutating list method {} on immutable value", name);
    }
    if (Type* elemType = name == "pop" ? getStdListElementType(base) : nullptr;
        elemType != nullptr && isNullableType(elemType)) {
      throw TypeCheckError(span,
                           "pop() does not support nullable list element type {} because nil "
                           "marks an empty list",
                           elemType->toString());
    }
  }
  std::vector<Type*> argTypes = overloadArgTypesFromCall(result, fc);
  Type* receiverForLookup = templateOrSelf(base);
  bool const typeNameReceiver =
      dotLeftDenotesTypeName && receiverForLookup->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM});
  // A static call on a type name passes no receiver; any other call passes it first.
  bool const staticCall = typeNameReceiver && name != "new";
  std::vector<Type*> methodArgTypes;
  if (!staticCall) {
    methodArgTypes.reserve(argTypes.size() + 1U);
    methodArgTypes.push_back(typeAsPtrIfClassForOverload(receiverForLookup));
  }
  methodArgTypes.insert(methodArgTypes.end(), argTypes.begin(), argTypes.end());
  std::unordered_map<std::string, Type*> methodTypeEnv;
  if (const auto* env = specializationEnvOf(base)) {
    methodTypeEnv = *env;
  }
  Type* requiredDeclaredInClass = staticCall ? receiverForLookup : nullptr;
  std::optional<size_t> const genericArity = explicitGenericArity(fc);
  Value* method = lookupFunctionInScopeThenImportedModuleCaches(
      name, methodArgTypes, requiredDeclaredInClass, genericArity);
  if (method == nullptr) {
    method = tryLookupFunctionViaDotImportLiterals(node, name, methodArgTypes);
  }
  // `"a,b".split(",")` must call `str.split`, even when a free `split(a: str, b: str)` exists:
  // the receiver counts as its first argument, so a plain lookup can match the free function.
  if (method != nullptr && !typeNameReceiver &&
      method->getDeclarationKind() != ValueDeclarationKind::METHOD &&
      receiverForLookup->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM})) {
    for (Type* cls = receiverForLookup; cls != nullptr; cls = cls->getClassSuperclass()) {
      if (Value* member = lookupFunctionInScopeThenImportedModuleCaches(name, methodArgTypes, cls,
                                                                        genericArity);
          member != nullptr) {
        method = member;
        break;
      }
    }
  }
  if (method == nullptr && !typeNameReceiver && !methodTypeEnv.empty()) {
    method = lookupSpecializedMethod(name, methodArgTypes, receiverForLookup, methodTypeEnv);
  }
  // Inherited from a generic base specialization (`class Child : Base<int>` calling `get()`):
  // the method is declared on the template, with the specialization's bindings.
  if (method == nullptr && !typeNameReceiver && receiverForLookup->is(BaseType::TY_CLASS)) {
    for (Type* sup = receiverForLookup->getClassSuperclass(); sup != nullptr && method == nullptr;
         sup = sup->getClassSuperclass()) {
      auto supTemplate = specializedTypeToTemplate.find(sup);
      const auto* supEnv = specializationEnvOf(sup);
      if (supTemplate == specializedTypeToTemplate.end() || supEnv == nullptr) {
        continue;
      }
      method = lookupSpecializedMethod(name, methodArgTypes, supTemplate->second, *supEnv);
      if (method != nullptr) {
        methodTypeEnv = *supEnv;
      }
    }
  }
  // `obj.f([1, 2])` with `f(xs: list<uint8>)`: type the literal by the method's parameter.
  if (method == nullptr &&
      retypeLiteralArgsForCandidates(result, fc, methodsNamed(name, receiverForLookup),
                                     methodArgTypes, &methodTypeEnv)) {
    method = lookupFunctionInScopeThenImportedModuleCaches(name, methodArgTypes,
                                                           requiredDeclaredInClass, genericArity);
    if (method == nullptr && !typeNameReceiver && !methodTypeEnv.empty()) {
      method = lookupSpecializedMethod(name, methodArgTypes, receiverForLookup, methodTypeEnv);
    }
  }
  if (method == nullptr && !typeNameReceiver && receiverForLookup->is(BaseType::TY_CLASS)) {
    // `obj.f(x)` with a field `f` holding a function: a call of the field's value, checked as
    // a call of a function variable named `f` (codegen binds the loaded field the same way).
    Field* field = TypeUtils::findFieldInFields(base, name);
    if (field == nullptr) {
      field = TypeUtils::findFieldInFields(receiverForLookup, name);
    }
    Type* fieldType = field != nullptr ? field->type : nullptr;
    // Calling the field's function reads the field.
    if (fieldType != nullptr && fieldType->isOneOf({BaseType::TY_FUNCTION, BaseType::TY_UNION})) {
      markValueRead(field->getDeclarationSymbol());
    }
    if (fieldType != nullptr && fieldType->is(BaseType::TY_FUNCTION)) {
      result = visitCallOfFunctionValue(name, fieldType, fc);
      fc->setCallsFieldValue(true);
      return;
    }
    // An optional function field narrowed to its function (`if obj.f != null { obj.f(x) }`).
    if (fieldType != nullptr && fieldType->is(BaseType::TY_UNION)) {
      if (auto key = tryGetUnionNarrowingKey(node->getLeft()); key.has_value()) {
        key->accessPath += "." + name;
        if (Type* narrowed = lookupUnionNarrowedType(*key);
            narrowed != nullptr && narrowed->is(BaseType::TY_FUNCTION)) {
          result = visitCallOfFunctionValue(name, narrowed, fc);
          fc->setCallsFieldValue(true);
          fc->setNarrowedCalleeType(narrowed);
          return;
        }
      }
      rejectCallOfUnnarrowedFunctionUnion(span, name, fieldType);
    }
  }
  if (method == nullptr) {
    if (Value* broken = functionWithSignatureErrorsNamed(scope->functionsNamedInChain(name),
                                                         receiverForLookup)) {
      // Its declaration already reported why.
      fc->setResolvedSymbol(broken);
      Type* ret = broken->getType()->getReturnType();
      result = std::make_unique<Value>(ret != nullptr ? ret : types.primitive(BaseType::TY_VOID));
      return;
    }
    std::vector<Value*> candidates;
    for (Type* cls = receiverForLookup; cls != nullptr;
         cls = cls->is(BaseType::TY_CLASS) ? cls->getClassSuperclass() : nullptr) {
      llvm::append_range(candidates, methodsNamed(name, templateOrSelf(cls)));
    }
    if (candidates.empty() && receiverForLookup->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM})) {
      throw TypeCheckError(span, "`{}` has no {}method `{}`", callDiagnosticTypeName(base),
                           staticCall ? "static " : "", name);
    }
    throw noMatchingCallError(fc, !staticCall, span, name, candidates, argTypes);
  }
  // On a specialized receiver (`Set<uint8>`), a literal argument the lookup accepted as
  // `list<int>` for `list<uint8>` must still be built as the parameter's type.
  if (!typeNameReceiver && !methodTypeEnv.empty()) {
    (void) retypeLiteralArgsForCandidates(result, fc, {method}, methodArgTypes, &methodTypeEnv);
  }
  if (staticCall && !method->isStaticMethod()) {
    throw TypeCheckError(span,
                         "Cannot call instance method `{}` on a type name; call it on a value, "
                         "or declare the method `static`",
                         name);
  }
  fc->setResolvedSymbol(method);
  enforcePrivateMemberReadable(span, method);
  markValueRead(method);
  finalizeResolvedMethodCallTyping(result, fc, method, methodTypeEnv, methodArgTypes, span,
                                   staticCall ? receiverForLookup : nullptr);
}

void Typechecker::typecheckDotOpClassOrEnumMemberAccess(std::unique_ptr<lesma::Value>& result,
                                                        const DotOp* node, Type* base,
                                                        bool dotLeftDenotesTypeName) {
  if (auto* fc = llvm::dyn_cast_if_present<FuncCall>(node->getRight())) {
    typecheckDotOpMethodCall(result, node, fc, base, dotLeftDenotesTypeName);
    return;
  }
  auto* rightLit = llvm::dyn_cast_if_present<Literal>(node->getRight());
  if (rightLit == nullptr || rightLit->getType() != TokenType::IDENTIFIER) {
    throw TypeCheckError(node->getSpan(), "Expected field name or method call after dot");
  }
  const std::string& memberName = rightLit->getValue();
  if (base->is(BaseType::TY_ENUM) && dotLeftDenotesTypeName) {
    const EnumVariant* variant = TypeUtils::findEnumVariant(base, memberName);
    if (variant == nullptr) {
      throw TypeCheckError(node->getSpan(), "Unknown enum variant: {}", memberName);
    }
    if (!variant->payloadTypes.empty()) {
      throw TypeCheckError(node->getSpan(),
                           "Payload-bearing enum variant '{}' must be constructed with arguments",
                           memberName);
    }
    if (Field* variantField = TypeUtils::findFieldInFields(base, memberName);
        variantField != nullptr && variantField->getDeclarationSymbol() != nullptr) {
      rightLit->setResolvedSymbol(variantField->getDeclarationSymbol());
      markValueRead(variantField->getDeclarationSymbol());
    }
    // `Option.None` where an `Option<int>` is expected is that specialization.
    Type* enumResultType = base;
    if (Type* shape = expectedShape();
        !base->getGenericParams().empty() && shape != nullptr && shape->is(BaseType::TY_ENUM)) {
      if (auto templateIt = specializedTypeToTemplate.find(shape);
          templateIt != specializedTypeToTemplate.end() && templateIt->second->isEqual(base)) {
        enumResultType = shape;
      }
    }
    result = std::make_unique<Value>(enumResultType);
    return;
  }
  bool const onClassName = base->is(BaseType::TY_CLASS) && dotLeftDenotesTypeName;
  Field* staticPart = onClassName ? TypeUtils::findStaticFieldInClass(base, memberName) : nullptr;
  Field* field =
      staticPart != nullptr ? staticPart : TypeUtils::findFieldInFields(base, memberName);
  if (field == nullptr || field->type == nullptr) {
    throw TypeCheckError(node->getSpan(), "Unknown field: {}", memberName);
  }
  if (onClassName && staticPart == nullptr) {
    throw TypeCheckError(node->getSpan(),
                         "Cannot access instance field `{}` on a type name; use a value, "
                         "or declare the field `static`",
                         memberName);
  }
  if (Value* decl = field->getDeclarationSymbol()) {
    rightLit->setResolvedSymbol(decl);
    enforcePrivateMemberReadable(node->getSpan(), decl);
    markValueRead(decl);
  }
  result = std::make_unique<Value>(field->type);
}

auto Typechecker::hasAwaitableOperation(Type* receiver, const std::string& operation,
                                        llvm::SMRange span) -> bool {
  // `__await_<op>(handle, word, args...) -> bool` starts the operation for a coroutine and says
  // whether it must suspend; `__await_<op>_result(word)` finishes it (see Channel).
  Type* base = pointeeOrSelf(receiver);
  if (base == nullptr || !base->is(BaseType::TY_CLASS)) {
    return false;
  }
  Type* word = types.integer(64, true);
  return resolveMethodReturnType(base, "__await_" + operation + "_result", {word}, span) != nullptr;
}

auto Typechecker::markAwaitedOperation(const FuncCall* await) -> bool {
  // `await recv.op(args)` where the receiver's class implements `op` as an awaitable operation.
  if (await->getArguments().size() != 1U) {
    return false;
  }
  auto const* dot = llvm::dyn_cast_if_present<DotOp>(await->getArguments().front());
  auto const* operation =
      dot != nullptr ? llvm::dyn_cast_if_present<FuncCall>(dot->getRight()) : nullptr;
  if (operation == nullptr || dot->getOperator() != TokenType::DOT) {
    return false;
  }
  std::unique_ptr<Value> const left = dot->getLeft()->accept(*this);
  if (left == nullptr ||
      !hasAwaitableOperation(left->getType(), operation->getName(), await->getSpan())) {
    return false;
  }
  operation->setAwaitedOperation(true);
  return true;
}

auto Typechecker::awaitsOperationAtTopLevel(const DotOp* join) -> bool {
  // The parser's `ch.recv().join()` for `await ch.recv()` outside an async function.
  auto const* dot = llvm::dyn_cast_if_present<DotOp>(join->getLeft());
  auto const* operation =
      dot != nullptr ? llvm::dyn_cast_if_present<FuncCall>(dot->getRight()) : nullptr;
  if (operation == nullptr || dot->getOperator() != TokenType::DOT) {
    return false;
  }
  std::unique_ptr<Value> const left = dot->getLeft()->accept(*this);
  return left != nullptr &&
         hasAwaitableOperation(left->getType(), operation->getName(), join->getSpan());
}

auto Typechecker::isAwaitableType(Type* type) -> bool {
  // The `thread` module's `Task<T>`.
  if (type == nullptr || !type->is(BaseType::TY_CLASS)) {
    return false;
  }
  std::string const name = type->getDisplayName();
  if (!name.starts_with("Task<")) {
    return false;
  }
  std::string const& declaredIn = type->getDeclarationFilePath();
  return declaredIn.empty() || Stdlib::contains(declaredIn);
}

auto Typechecker::visit(const DotOp* node) -> std::unique_ptr<lesma::Value> {
  if (const auto* call = llvm::dyn_cast_if_present<FuncCall>(node->getRight())) {
    return checkCallGatheringVariadicArguments(call, [this, node] { return visitDotOp(node); });
  }
  return visitDotOp(node);
}

auto Typechecker::visitDotOp(const DotOp* node) -> std::unique_ptr<lesma::Value> {
  node->setLspFlowSensitiveType(nullptr);
  std::unique_ptr<lesma::Value> result;
  // `object.method(...)`, `m.f(...)`: once the call is resolved.
  llvm::scope_exit const noteDeprecated([this, node] {
    if (const auto* call = llvm::dyn_cast_if_present<FuncCall>(node->getRight())) {
      noteDeprecatedUse(call->getSpan(), call->getResolvedSymbol());
    }
  });
  if (llvm::isa_and_present<SuperExpr>(node->getLeft())) {
    typecheckDotOpSuperDispatch(result, node);
    return result;
  }
  // The result read through flow narrowing of this member (`if a.b is int`).
  auto narrowed = [this, node, &result]() {
    if (Type* narrowedType = result != nullptr ? lookupUnionNarrowedType(node) : nullptr) {
      result->setType(narrowedType);
      node->setLspFlowSensitiveType(narrowedType);
    }
    return std::move(result);
  };

  // The expected type is the member's (`return words.map(...).reduce(..., 0).str()` in a function
  // returning `str`), not the receiver's: it must not bind the receiver's generics.
  expectedTypes.push_back(nullptr);
  result = node->getLeft()->accept(*this);
  expectedTypes.pop_back();
  bool dotLeftDenotesTypeName = result->getCategory() == ValueCategory::TYPE_SYMBOL;
  Type* base = result->getType();
  tryPeelDotReceiverFromNamedImportStub(result, node, base, dotLeftDenotesTypeName);
  if (base == nullptr) {
    throw TypeCheckError(node->getSpan(), "Dot operator on unknown type");
  }
  auto* fc = llvm::dyn_cast_if_present<FuncCall>(node->getRight());
  if (fc != nullptr && fc->isFromAsyncSyntax() && !isAwaitableType(pointeeOrSelf(base)) &&
      awaitsOperationAtTopLevel(node)) {
    // `await ch.recv()` at the top level: the operation itself, which waits.
    fc->setAwaitedOperation(true);
    return result;
  }
  if (base->is(BaseType::TY_VOID)) {
    if (fc != nullptr) {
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
  base = pointeeOrSelf(base);
  if (base->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
    if (fc == nullptr) {
      throw TypeCheckError(node->getSpan(), "Expected method call after dot on trait value");
    }
    std::vector<Type*> argTypes = overloadArgTypesFromCall(result, fc);
    registerTraitOfType(base);
    Type* retType = resolveMethodReturnType(base, fc->getName(), argTypes, node->getSpan());
    if (retType == nullptr) {
      throw TypeCheckError(node->getSpan(), "Method '{}' not found on trait '{}'", fc->getName(),
                           base->getDisplayName());
    }
    fc->setResolvedSymbol(nullptr);
    result = std::make_unique<Value>(retType);
    return narrowed();
  }
  if (base->is(BaseType::TY_UNION)) {
    if (fc == nullptr) {
      typecheckDotUnionFieldAccess(result, base, node);
    } else {
      typecheckDotUnionMethodCall(result, base, node, fc);
    }
    return narrowed();
  }
  if (base->is(BaseType::TY_ARRAY)) {
    if (fc == nullptr || !visitListMethodCall(result, base, node, fc)) {
      throw TypeCheckError(node->getSpan(), "Expected supported list method after dot");
    }
    return narrowed();
  }
  if (base->is(BaseType::TY_GENERIC) && fc != nullptr) {
    const std::string& gname = base->getGenericName();
    if (auto bit = currentGenericParamTraitBounds.find(gname);
        bit != currentGenericParamTraitBounds.end()) {
      std::vector<Type*> argTypes = overloadArgTypesFromCall(result, fc);
      for (const std::string& traitName : bit->second) {
        const std::vector<Type*>* overloads = traitMethodOverloads(traitName, fc->getName());
        if (overloads == nullptr) {
          continue;
        }
        // On a value the receiver is generic `T` and the formal self ptr(trait): match the
        // overloads on the arguments only.
        if (Type* matched = dotLeftDenotesTypeName
                                ? selectBestFunctionTypeMatch(*overloads, argTypes)
                                : selectBestFunctionTypeMatchTail(*overloads, argTypes)) {
          fc->setResolvedSymbol(nullptr);
          result = std::make_unique<Value>(matched->getReturnType());
          return narrowed();
        }
      }
      if (dotLeftDenotesTypeName) {
        throw TypeCheckError(node->getSpan(),
                             "Static method '{}' not found on generic parameter '{}' via trait "
                             "bounds",
                             fc->getName(), gname);
      }
      throw TypeCheckError(node->getSpan(),
                           "Method '{}' not found on generic parameter '{}' via trait bounds",
                           fc->getName(), gname);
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
    return narrowed();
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
  return narrowed();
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
  throw TypeCheckError(node->getSpan(), "`super` must be used as super.method(...)");
}

auto Typechecker::visit(const CallExpr* node) -> std::unique_ptr<lesma::Value> {
  // The callee's value, bound under the call's own name, then the call checked as one of that
  // function variable (codegen binds and calls it the same way).
  std::unique_ptr<lesma::Value> const callee = node->getCallee()->accept(*this);
  Type* calleeType = callee != nullptr ? callee->getType() : nullptr;
  if (calleeType == nullptr || !calleeType->is(BaseType::TY_FUNCTION)) {
    throw TypeCheckError(node->getCallee()->getSpan(), "Cannot call a value of type {}",
                         calleeType != nullptr ? calleeType->toString() : "unknown");
  }
  return visitCallOfFunctionValue(node->bindingName(), calleeType, node->getCall());
}

} // namespace lesma
