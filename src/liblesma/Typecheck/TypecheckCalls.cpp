// Typechecker: function, method, constructor and list-builtin calls, member access and overloads.
#include <exception>
#include <filesystem>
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
#include "liblesma/Common/Intrinsics.h"
#include "liblesma/Common/OperatorUtils.h"
#include "liblesma/Common/Stdlib.h"
#include "liblesma/Common/TypeCheckError.h"
#include "liblesma/Common/Utils.h"
#include "liblesma/Symbol/TypeUtils.h"
#include "liblesma/Token/TokenType.h"

namespace lesma {

auto Typechecker::pointeeOrSelf(Type* t) -> Type* { return TypeUtils::pointeeOrSelf(t); }

auto Typechecker::classPointeeOrSelf(Type* t) -> Type* { return TypeUtils::classPointeeOrSelf(t); }

auto Typechecker::templateOrSelf(Type* t) const -> Type* {
  auto it = specializedTypeToTemplate.find(t);
  if (it != specializedTypeToTemplate.end()) {
    return it->second;
  }
  // A specialization another module's check made (reached through checkInstantiation): the type
  // itself says what it specializes.
  return t != nullptr && t->getSpecializationTemplate() != nullptr ? t->getSpecializationTemplate()
                                                                   : t;
}

auto Typechecker::specializationEnvOf(Type* t) const
    -> const std::unordered_map<std::string, Type*>* {
  auto it = specializedTypeEnv.find(t);
  if (it != specializedTypeEnv.end()) {
    return &it->second;
  }
  Type* const tmpl = t != nullptr ? t->getSpecializationTemplate() : nullptr;
  if (tmpl == nullptr) {
    return nullptr;
  }
  const auto& names = tmpl->getGenericParams();
  const auto& args = t->getSpecializationArgs();
  if (names.size() != args.size()) {
    return nullptr;
  }
  std::unordered_map<std::string, Type*> env;
  for (size_t i = 0; i < names.size(); ++i) {
    env[names[i]] = args[i];
  }
  return &specializedTypeEnv.emplace(t, std::move(env)).first->second;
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

auto Typechecker::traitMethodOverloads(const std::string& traitKey, const std::string& methodName)
    -> const std::vector<Type*>* {
  std::string const key = registeredTraitKey(traitKey);
  auto traitIt = traitMethodSignatures.find(key);
  if (traitIt == traitMethodSignatures.end()) {
    const TraitDecl* const decl = registeredTrait(key);
    if (decl == nullptr || !declareTraitMethodSignaturesEarly(decl)) {
      return nullptr;
    }
    traitIt = traitMethodSignatures.find(key);
    if (traitIt == traitMethodSignatures.end()) {
      return nullptr;
    }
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
  for (SymbolTable* home : typeArgumentScopes) {
    if (Value* found = lookup(*home); found != nullptr) {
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
  for (SymbolTable* home : typeArgumentScopes) {
    std::vector<Value*> more = home->functionsNamedInChain(name);
    methods.insert(methods.end(), more.begin(), more.end());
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

auto Typechecker::bindExplicitTypeArgs(const FuncCall* call, Type* generic, llvm::SMRange span,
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
    explicitTypes.push_back(resolveType(typeArg));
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
                                           const FuncCall* call) -> ExprResult {
  llvm::SaveAndRestore<SymbolTable*> const outerScope(scope, scope->createChildBlock());
  auto binding = std::make_unique<Value>(name, functionType);
  binding->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
  binding->setDeclarationKind(ValueDeclarationKind::VARIABLE);
  binding->setUsed(true);
  scope->insertSymbol(std::move(binding));
  return evalExpr(call);
}

auto Typechecker::resolveMethodWithTraitEnv(Type* baseType, const std::string& methodName,
                                            const std::vector<Type*>& argTypes, llvm::SMRange span)
    -> ResolvedMethodCallInfo {
  Type* base = pointeeOrSelf(baseType);
  if (base == nullptr) {
    return {};
  }
  // The receiver, then the arguments as overloads take them (classes by pointer, enums by value).
  auto lookupArgTypes = [this, &argTypes](Type* receiver) -> std::vector<Type*> {
    std::vector<Type*> out;
    out.reserve(argTypes.size() + 1U);
    out.push_back(receiver->is(BaseType::TY_ENUM) ? receiver : types.pointerTo(receiver));
    for (Type* argType : argTypes) {
      out.push_back(typeAsPtrIfClassForOverload(argType));
    }
    return out;
  };
  if (base->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
    const std::vector<Type*>* overloads = traitMethodOverloads(traitKeyOf(base), methodName);
    if (overloads == nullptr) {
      return {};
    }
    auto envIt = specializedTraitExistentialEnv.find(base);
    if (envIt == specializedTraitExistentialEnv.end()) {
      Type* matched = selectBestFunctionTypeMatch(*overloads, lookupArgTypes(base));
      lastTraitRequirementMatched = matched;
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
    lastTraitRequirementMatched = matched;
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
  rejectArgumentsAgainstReceiverTypeArguments(span, methodName, base, inferredFromArgs,
                                              methodTypeEnv);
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

auto Typechecker::rejectArgumentsAgainstReceiverTypeArguments(
    llvm::SMRange span, const std::string& methodName, Type* receiver,
    const std::unordered_map<std::string, Type*>& fromArguments,
    const std::unordered_map<std::string, Type*>& ofReceiver) -> void {
  // The class's own type parameters are the receiver's (`list<A>`): an argument that would bind
  // one of them to something else (`push(b)` with an unrelated `B`) does not fit.
  for (const auto& [name, fromArgument] : fromArguments) {
    auto bound = ofReceiver.find(name);
    if (bound == ofReceiver.end() || bound->second == nullptr || fromArgument == nullptr ||
        SymbolTable::typeContainsGeneric(bound->second) ||
        SymbolTable::typeContainsGeneric(fromArgument) ||
        isAssignableTo(fromArgument, bound->second)) {
      continue;
    }
    throw TypeCheckError(span, "`{}` of {} takes a {} here, not a {}", methodName,
                         callDiagnosticTypeName(receiver), callDiagnosticTypeName(bound->second),
                         callDiagnosticTypeName(fromArgument));
  }
}

auto Typechecker::resolveMethodReturnType(Type* baseType, const std::string& methodName,
                                          const std::vector<Type*>& argTypes, llvm::SMRange span)
    -> Type* {
  ResolvedMethodCallInfo const resolved =
      resolveMethodWithTraitEnv(baseType, methodName, argTypes, span);
  return resolved.returnType;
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
  ExprResult const left = evalExpr(dot->getLeft());
  Type* base = pointeeOrSelf(left.type);
  Field* field =
      base != nullptr ? TypeUtils::findFieldInFields(base, rightLit->getValue()) : nullptr;
  Value* decl = field != nullptr ? field->getDeclarationSymbol() : nullptr;
  return decl == nullptr || decl->getMutability();
}

auto Typechecker::isMutatingListFunction(const std::string& functionName) const -> bool {
  return functionName == "push" || functionName == "clear" || functionName == "pop";
}

auto Typechecker::isListIntrinsicName(const std::string& functionName) const -> bool {
  return lookupIntrinsic(functionName) != nullptr;
}

auto Typechecker::visitListIntrinsicCall(const FuncCall* node, const std::vector<Type*>& argTypes)
    -> std::optional<ExprResult> {
  const IntrinsicSpec* spec = lookupIntrinsic(node->getName());
  if (spec == nullptr) {
    return std::nullopt;
  }
  const std::string& name = node->getName();
  llvm::SMRange const span = node->getSpan();
  if (!mainFileIsStdlib() && !(spec->allowFromAsyncSyntax && node->isFromAsyncSyntax())) {
    throw TypeCheckError(span, "Compiler intrinsic `{}` is only available in the standard library",
                         name);
  }
  auto require = [span](bool holds, std::string_view message, const auto&... args) {
    if (!holds) {
      throw TypeCheckError(span, fmt::format(fmt::runtime(message), args...));
    }
  };
  auto yield = [](Type* type) -> std::optional<ExprResult> { return ExprResult::of(type); };

  // Custom intrinsics with type arguments or syntax-specific rules.
  if (spec->id == IntrinsicId::BufferNew || spec->id == IntrinsicId::BufferZeroed) {
    Type* elementType = nullptr;
    if (const std::vector<TypeExpr*> typeArgs = node->getExplicitTypeArgs();
        typeArgs.size() == 1U) {
      elementType = resolveType(typeArgs.front());
    } else if (spec->id == IntrinsicId::BufferNew && !argTypes.empty()) {
      elementType = argTypes.front();
    }
    require(elementType != nullptr, "{}<T> requires an explicit element type", name);
    if (spec->id == IntrinsicId::BufferZeroed) {
      require(argTypes.size() == 1U && argTypes[0] != nullptr && argTypes[0]->is(BaseType::TY_INT),
              "__buffer_zeroed<T> expects (int)");
    }
    auto* bufferType = cacheType(std::make_unique<Type>(BaseType::TY_ARRAY, nullptr, elementType));
    bufferType->setDisplayName("__buffer");
    return yield(bufferType);
  }
  if (spec->id == IntrinsicId::CoroBegin || spec->id == IntrinsicId::CoroAwait) {
    require(argTypes.size() == 1U && argTypes[0] != nullptr, "{} expects 1 argument(s)", name);
    if (!node->isFromAsyncSyntax()) {
      throw TypeCheckError(span, "{} is reserved for `async` and `await`", name);
    }
    Type* task = pointeeOrSelf(argTypes[0]);
    if (spec->id == IntrinsicId::CoroAwait && !isAwaitableType(task) && markAwaitedOperation(node)) {
      return yield(argTypes[0]);
    }
    if (!isAwaitableType(task)) {
      throw TypeCheckError(span,
                           "`await` needs a task (what calling an `async func` returns) or a "
                           "channel operation, got {}",
                           task->toString());
    }
    if (spec->id == IntrinsicId::CoroBegin) {
      return yield(types.primitive(BaseType::TY_VOID));
    }
    Type* awaited = resolveMethodReturnType(argTypes[0], "__result", {}, span);
    if (task->getDisplayName().starts_with("ThrowingTask<")) {
      // The task of an `async func ... throws`: awaiting it throws what the function did.
      node->setRequirementCalled(functionTypeThrowing(errorSpecOfTask(task)));
    }
    return yield(awaited != nullptr ? awaited : types.primitive(BaseType::TY_VOID));
  }

  // Table-driven arity and parameter type validation.
  require(argTypes.size() == spec->arity &&
              std::ranges::all_of(argTypes, [](Type* t) -> bool { return t != nullptr; }),
          "{} expects {} argument(s)", name, spec->arity);
  Type* bufferElemType = nullptr;
  for (size_t i = 0; i < spec->arity; ++i) {
    Type* argTy = argTypes[i];
    switch (spec->params[i]) {
    case IntrinsicParamKind::None:
    case IntrinsicParamKind::Any:
      break;
    case IntrinsicParamKind::Int:
      require(argTy->is(BaseType::TY_INT), "{} argument {} must be int", name, i + 1U);
      break;
    case IntrinsicParamKind::Int8:
      require(argTy->is(BaseType::TY_INT) && argTy->getIntWidth() == 8U,
              "{} argument {} must be int8 or uint8", name, i + 1U);
      break;
    case IntrinsicParamKind::Int64:
      require(argTy->is(BaseType::TY_INT) && argTy->getIntWidth() == 64U,
              "{} argument {} must be 64-bit int", name, i + 1U);
      break;
    case IntrinsicParamKind::Cstr:
      require(argTy->is(BaseType::TY_STRING), "{} argument {} must be cstr", name, i + 1U);
      break;
    case IntrinsicParamKind::Ptr:
      require(argTy->is(BaseType::TY_PTR), "{} argument {} must be a pointer", name, i + 1U);
      break;
    case IntrinsicParamKind::Buffer:
      require(argTy->is(BaseType::TY_ARRAY) && argTy->getElementType() != nullptr,
              "{} argument {} must be __buffer<T>", name, i + 1U);
      if (i == 0U) {
        bufferElemType = argTy->getElementType();
      }
      break;
    case IntrinsicParamKind::BufferElem:
      require(bufferElemType != nullptr && isAssignableTo(argTy, bufferElemType),
              "Cannot store type {} into buffer element type {}", argTy->toString(),
              bufferElemType != nullptr ? bufferElemType->toString() : "unknown");
      break;
    case IntrinsicParamKind::FuncVoid:
      require(argTy->is(BaseType::TY_FUNCTION) && argTy->getFields().empty() &&
                  (argTy->getReturnType() == nullptr ||
                   argTy->getReturnType()->is(BaseType::TY_VOID)),
              "{} expects a func() closure", name);
      break;
    case IntrinsicParamKind::FuncBool:
      require(argTy->is(BaseType::TY_FUNCTION) && argTy->getFields().empty() &&
                  argTy->getReturnType() != nullptr &&
                  argTy->getReturnType()->is(BaseType::TY_BOOL),
              "{} expects a func() -> bool", name);
      break;
    }
  }

  switch (spec->ret) {
  case IntrinsicReturnKind::Void:
    return yield(types.primitive(BaseType::TY_VOID));
  case IntrinsicReturnKind::Bool:
    return yield(types.primitive(BaseType::TY_BOOL));
  case IntrinsicReturnKind::Int64:
    return yield(types.integer(64, true));
  case IntrinsicReturnKind::UInt8:
    return yield(types.integer(8, false));
  case IntrinsicReturnKind::UInt64:
    return yield(types.integer(64, false));
  case IntrinsicReturnKind::Cstr:
    return yield(types.primitive(BaseType::TY_STRING));
  case IntrinsicReturnKind::Str:
    return yield(getStdStrType(span));
  case IntrinsicReturnKind::Buffer:
    return yield(argTypes[0]);
  case IntrinsicReturnKind::BufferElem:
    return yield(bufferElemType);
  case IntrinsicReturnKind::Custom:
    break;
  }
  return std::nullopt;
}

auto Typechecker::visitListMethodCall(Type* listType, const DotOp* node, const FuncCall* call)
    -> std::optional<ExprResult> {
  const std::string& name = call->getName();
  const std::vector<Expression*> args = call->getArguments();
  Type* const elemType = listType->getElementType();
  Type* const voidType = types.primitive(BaseType::TY_VOID);
  auto yield = [](Type* type) -> std::optional<ExprResult> { return ExprResult::of(type); };
  auto requireMutableReceiver = [this, node, &name]() {
    if (!isMutableListReceiver(node->getLeft())) {
      throw TypeCheckError(node->getSpan(),
                           "Cannot call mutating list method {} on immutable value", name);
    }
  };
  // The type of an argument as overloads take it (a class by pointer).
  auto argType = [this, &args](size_t i) {
    return typeAsPtrIfClassForOverload(evalExpr(args[i]).type);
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
      return std::nullopt;
    }
    if (isNullableType(elemType)) {
      throw TypeCheckError(call->getSpan(),
                           "pop() does not support nullable list element type {} because nil "
                           "marks an empty list",
                           elemType->toString());
    }
    return yield(makeUnionType({elemType, types.primitive(BaseType::TY_NULL)}));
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
    return elemType != nullptr ? yield(elemType) : std::nullopt;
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
    return std::nullopt;
  }

  call->setResolvedSymbol(callee);
  markValueRead(callee);
  Type* funcType = callee->getType();
  std::unordered_map<std::string, Type*> bindings;
  if (bindExplicitTypeArgs(call, funcType, call->getSpan(), bindings)) {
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

auto Typechecker::overloadArgTypesFromCall(const FuncCall* fc) -> std::vector<Type*> {
  const std::vector<Expression*> args = fc->getArguments();
  std::vector<Type*> argTypes;
  argTypes.reserve(args.size());
  Type* lastArgType = nullptr;
  for (Expression* arg : args) {
    try {
      lastArgType = visitExprWithExpectedType(arg, nullptr).type;
      argTypes.push_back(typeAsPtrIfClassForOverload(lastArgType));
    } catch (const TypeCheckError&) {
      // `["a", null]` has no type of its own but fits a `list<str?>` parameter:
      // retypeLiteralArgsForCandidates types it, or reports this error if nothing fits.
      if (!llvm::isa_and_present<ListLiteral, DictLiteral>(arg)) {
        throw;
      }
      lastArgType = nullptr;
      argTypes.push_back(types.primitive(BaseType::TY_VOID));
    }
  }
  // `g(args...)` in an instantiation: the pack is bound to a tuple, whose elements the call
  // passes one by one.
  if (checkingInstantiation && fc->forwardsPackValues() && !argTypes.empty() &&
      lastArgType != nullptr && lastArgType->is(BaseType::TY_TUPLE)) {
    argTypes.pop_back();
    for (Type* element : TypeUtils::packParameterTypes(
             lastArgType, [this](Type* cls) { return types.pointerTo(cls); })) {
      argTypes.push_back(element);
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

auto Typechecker::lookupBuiltinTypeMethod(const std::string& name,
                                          const std::vector<Type*>& methodArgTypes, Type* receiver,
                                          std::optional<size_t> requiredGenericArity) -> Value* {
  auto find = [&](SymbolTable& table) {
    return table.lookupFunction(name, methodArgTypes, FunctionLookupKind::VALUE, nullptr, receiver,
                                requiredGenericArity);
  };
  if (Value* own = find(*scope)) {
    return own;
  }
  for (auto& [path, module] : importedModuleCache) {
    if (module == nullptr || module->rootScope == nullptr ||
        (!Stdlib::isPrelude(path) && !directImports.contains(path))) {
      continue;
    }
    if (Value* found = find(*module->rootScope);
        found != nullptr && isBuiltinTypeMethodVisible(found)) {
      modulesWithUsedExtensionMethods.insert(path);
      return found;
    }
  }
  return nullptr;
}

auto Typechecker::builtinTypeMethods(Type* receiver) -> std::vector<Value*> {
  std::vector<Value*> methods;
  auto collect = [&](SymbolTable* table) {
    for (; table != nullptr; table = table->getParent()) {
      for (Value* symbol : table->getSymbols()) {
        Type* const owner = symbol->getMemberDeclaredInClass();
        if (owner != nullptr && owner->isEqual(receiver) && isBuiltinTypeMethodVisible(symbol)) {
          methods.push_back(symbol);
        }
      }
    }
  };
  collect(moduleScope);
  for (auto& [path, module] : importedModuleCache) {
    if (module != nullptr && (Stdlib::isPrelude(path) || directImports.contains(path))) {
      collect(module->rootScope.get());
    }
  }
  return methods;
}

auto Typechecker::isBuiltinTypeMethodVisible(const Value* method) -> bool {
  std::string const path = normalizeResolvedFilesystemPath(method->getDeclarationFilePath());
  return path == normalizeResolvedFilesystemPath(mainFilePath) ||
         (method->isExported() && (Stdlib::isPrelude(path) || directImports.contains(path)));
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

auto Typechecker::finalizeResolvedMethodCallTyping(
    FuncCall* fc, Value* method, std::unordered_map<std::string, Type*>& methodTypeEnv,
    const std::vector<Type*>& methodArgTypes, llvm::SMRange span, Type* staticReceiverTemplate)
    -> ExprResult {
  Type* methodType = method->getType();
  const std::vector<Field*> params = methodType->getFields();
  bool const explicitTypeArgs = bindExplicitTypeArgs(fc, methodType, span, methodTypeEnv);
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
  return ExprResult::of(retType);
}

auto Typechecker::handleDotOpTyImportReceiver(const ExprResult& left, const DotOp* node)
    -> ExprResult {
  if (auto* leftLit = llvm::dyn_cast_if_present<Literal>(node->getLeft());
      leftLit != nullptr && leftLit->getType() == TokenType::IDENTIFIER) {
    markValueRead(scope->lookup(leftLit->getValue()));
  }
  auto* fc = llvm::dyn_cast_if_present<FuncCall>(node->getRight());
  auto* idLit = llvm::dyn_cast_if_present<Literal>(node->getRight());
  bool const memberAccess = idLit != nullptr && idLit->getType() == TokenType::IDENTIFIER;
  Type* const voidType = types.primitive(BaseType::TY_VOID);
  auto pathIt = fc != nullptr || memberAccess ? importAliasToPath.find(left.name)
                                              : importAliasToPath.end();
  SymbolTable* importScope =
      pathIt != importAliasToPath.end() ? getOrTypecheckImport(pathIt->second) : nullptr;
  if (importScope == nullptr) {
    if (fc != nullptr) {
      visitCallArgumentsIgnoringResult(fc);
    }
    return ExprResult::of(voidType);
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
        return ExprResult::of(voidType);
      }
      if (!member->isExported()) {
        throw TypeCheckError(node->getSpan(), "Type '{}' is not exported by module `{}`",
                             memberName, pathIt->first);
      }
    }
    markImportNameStubUsedForQualifiedAccess(modulePath, memberName);
    idLit->setResolvedSymbol(member);
    ExprResult out = ExprResult::fromSymbol(member, materializeImportedType(member->getType()));
    if (!exportedVariable) {
      out.category = ValueCategory::TYPE_SYMBOL;
    }
    return out;
  }

  const std::string& name = fc->getName();
  std::vector<Type*> argTypes = overloadArgTypesFromCall(fc);
  // A module's functions, not its types' methods: `json.parse` is not `json.Json.parse`.
  Value* func = importScope->lookupFreeFunction(name, argTypes);
  // `m.f([1, 2])` with `f(xs: list<uint8>)`: type the literal by f's parameter, as for an
  // unqualified call.
  if (func == nullptr &&
      retypeLiteralArgsForCandidates(fc, importScope->freeFunctionsNamedInChain(name), argTypes)) {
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
      return ExprResult::of(voidType);
    }
    if (!sym->isExported()) {
      throw TypeCheckError(fc->getSpan(), "{} '{}' is not exported by module `{}`",
                           symType->is(BaseType::TY_FUNCTION) ? "Function" : "Type", name,
                           pathIt->first);
    }
    if (symType->is(BaseType::TY_CLASS)) {
      fc->setResolvedSymbol(sym);
      Type* classType = materializeImportedType(symType);
      ExprResult classRes;
      if (!fc->getExplicitTypeArgs().empty()) {
        classRes =
            finishGenericClassCallWithExplicitTypeArgs(fc, classType, argTypes, importScope, false);
      } else if (auto inferred = tryFinishGenericClassCallWithInferredTypeArgs(
                     fc, classType, argTypes, importScope, false)) {
        classRes = std::move(*inferred);
      } else {
        // `m.Bag("a", "b")` for `new(items: str...)`: checked again with the list.
        if (SymbolTable::VariadicCall::turnedVariadicAway()) {
          throw TypeCheckError(fc->getSpan(), "Constructor not found for {}", name);
        }
        classRes = ExprResult::of(materializeImportedType(classType));
      }
      markImportNameStubUsedForQualifiedAccess(modulePath, name);
      return classRes;
    }
    if (symType->is(BaseType::TY_ENUM)) {
      markImportNameStubUsedForQualifiedAccess(modulePath, name);
      return ExprResult::of(materializeImportedType(symType));
    }
    // The module has functions of that name, and none takes these arguments: say so here, as for
    // an unqualified call (it used to be found only when code was generated, so an editor showed
    // nothing).
    std::vector<Type*> const givenTypes = argTypes; // the retry below sees string literals as C's
    if (maybeRetypeCallArgsForStringLiteralOverload(fc, argTypes)) {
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
  fc->clearGenericBindingEnv();
  if (const auto& genericNames = funcType->getGenericParams(); !genericNames.empty()) {
    // `mod.f<T>(xs: list<T>) -> T`: bind T from the arguments as for an unqualified call.
    std::unordered_map<std::string, Type*> env;
    const std::vector<TypeExpr*> typeArgs = fc->getExplicitTypeArgs();
    for (size_t i = 0; i < typeArgs.size(); ++i) {
      Type* typeArg = resolveType(typeArgs[i]);
      if (i < genericNames.size()) {
        env[genericNames[i]] = typeArg;
      }
    }
    if (typeArgs.empty()) {
      inferGenericBindingsFromArgs(funcType->getFields(), 0, argTypes, env, fc->getSpan());
      if (retType != nullptr && !retType->is(BaseType::TY_VOID)) {
        inferGenericBindingsFromExpected(retType, expectedShape(), env, fc->getSpan());
      }
    }
    fc->setGenericBindingEnv(env);
    if (retType != nullptr) {
      retType = wrapReturnTypeIfNominal(substituteInType(retType, env));
    }
  }
  return ExprResult::of(retType != nullptr ? retType : voidType);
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
    std::vector<std::string> displayed;
    displayed.reserve(argTypes.size());
    for (Type* argType : argTypes) {
      displayed.push_back(callDiagnosticTypeName(argType));
    }
    expected = fmt::format(": it takes ({}): {}", params,
                           describeCallMismatch(candidates.front(), false, argTypes, displayed));
  }
  throw TypeCheckError(call->getSpan(), "Function '{}' of module `{}` does not take ({}){}",
                       call->getName(), module, given, expected);
}

auto Typechecker::retypeLiteralArgsForCandidates(const FuncCall* call,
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
        typeArgEnv[generics[i]] = resolveType(explicitTypeArgs[i]);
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
      ExprResult argRes;
      try {
        argRes = visitExprWithExpectedType(args[i], formal);
      } catch (const TypeCheckError& error) {
        if (!literalRangeError.has_value() && isConstantIntegerExpression(args[i])) {
          literalRangeError = error; // `f(250 + 6)` with `f(b: uint8)`
        }
        fits = false;
        break;
      }
      retyped[argTypesOffset + i] = typeAsPtrIfClassForOverload(argRes.type);
    }
    if (fits) {
      for (auto [literal, floatType] : floatLiterals) {
        literal->setFloatLiteralType(floatType);
      }
      for (auto [literal, integerType] : integerLiterals) {
        literal->setIntegerLiteralType(integerType);
      }
      // The argument is of the type it took (the literal, and the `-` in front of one).
      for (size_t i : literalArgs) {
        if (const Literal* number = numericLiteralOf(args[i])) {
          number->setCheckedType(retyped[argTypesOffset + i]);
          args[i]->setCheckedType(retyped[argTypesOffset + i]);
        }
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
      (void) visitExprWithExpectedType(args[i], nullptr);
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

auto Typechecker::maybeRetypeCallArgsForStringLiteralOverload(const FuncCall* node,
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
    Type* argType = nullptr;
    if (Literal* lit = stringLiteral(arg)) {
      argType = visitExprWithExpectedType(lit, types.primitive(BaseType::TY_STRING)).type;
      lit->setResolvedStrClassType(nullptr);
    } else {
      argType = evalExpr(arg).type;
    }
    argTypes.push_back(typeAsPtrIfClassForOverload(argType));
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
    evalExpr(arg);
  }
}

void Typechecker::tryPeelDotReceiverFromNamedImportStub(const ExprResult& left, const DotOp* node,
                                                        Type*& base, bool& dotLeftDenotesTypeName) {
  // `alias.Type` (a module imported as `alias`) is a type receiver for the enclosing dot too:
  // handleDotOpTyImportReceiver yields it.
  auto* leftLit = llvm::dyn_cast_if_present<Literal>(node->getLeft());
  if (leftLit == nullptr || leftLit->getType() != TokenType::IDENTIFIER ||
      left.category != ValueCategory::MODULE_SYMBOL || base == nullptr ||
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

auto Typechecker::typecheckDotUnionMethodCall(Type* unionTy, const DotOp* node, FuncCall* fc)
    -> ExprResult {
  std::vector<Type*> argTypes = overloadArgTypesFromCall(fc);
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
    if (bindExplicitTypeArgs(fc, resolved.method->getType(), node->getSpan(),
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
  return ExprResult::of(commonRet);
}

auto Typechecker::typecheckDotUnionFieldAccess(Type* unionTy, const DotOp* node) -> ExprResult {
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
  return ExprResult::of(commonType);
}

auto Typechecker::constructorLookupTypes(Type* classType, const std::vector<Type*>& argTypes)
    -> std::vector<Type*> {
  std::vector<Type*> lookupTypes;
  lookupTypes.reserve(argTypes.size() + 1U);
  lookupTypes.push_back(typeAsPtrIfClassForOverload(classType));
  lookupTypes.insert(lookupTypes.end(), argTypes.begin(), argTypes.end());
  return lookupTypes;
}

auto Typechecker::finishGenericClassCallWithExplicitTypeArgs(const FuncCall* callSite,
                                                             Type* classType,
                                                             const std::vector<Type*>& argTypes,
                                                             SymbolTable* ctorLookupScope,
                                                             bool markConstructorSymbolRead)
    -> ExprResult {
  llvm::SMRange const span = callSite->getSpan();
  std::unordered_map<std::string, Type*> env;
  bindExplicitTypeArgs(callSite, classType, span, env, true);
  verifyTypeArgumentBounds(templateOrSelf(classType), env, span);
  Type* specialized =
      getOrCreateSpecializedClassType(classType, getDeclaredGenericParams(classType), env);
  Value* constructor = nullptr;
  if (!argTypes.empty()) {
    std::vector<Type*> lookupTypes = constructorLookupTypes(classType, argTypes);
    constructor = lookupConstructorForAllocatedClass(ctorLookupScope, lookupTypes, classType);
    // `Bag<uint8>([1, 2])`, `Bag<str>([]...)`: a list or dict literal takes its parameter's type.
    if (constructor == nullptr &&
        retypeLiteralArgsForCandidates(callSite, methodsNamed("new", templateOrSelf(classType)),
                                       lookupTypes, &env)) {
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
        checkedArgTypes[i] =
            visitExprWithExpectedType(args[i], substituteInType(params[i + 1U]->type, env)).type;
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
  callSite->setAllocatedClassMonomorph(specialized);
  return ExprResult::of(specialized);
}

auto Typechecker::tryFinishGenericClassCallWithInferredTypeArgs(
    const FuncCall* callSite, Type* classType, const std::vector<Type*>& argTypes,
    SymbolTable* ctorLookupScope, bool markConstructorSymbolRead) -> std::optional<ExprResult> {
  if (argTypes.empty()) {
    return std::nullopt;
  }
  Value* constructor = lookupConstructorForAllocatedClass(
      ctorLookupScope, constructorLookupTypes(classType, argTypes), classType);
  if (constructor == nullptr) {
    return std::nullopt;
  }
  enforcePrivateMemberReadable(callSite->getSpan(), constructor);
  std::unordered_map<std::string, Type*> env;
  inferGenericBindingsFromArgs(constructor->getType()->getFields(), 1, argTypes, env,
                               callSite->getSpan());
  verifyTypeArgumentBounds(templateOrSelf(classType), env, callSite->getSpan());
  Type* specialized =
      getOrCreateSpecializedClassType(classType, getDeclaredGenericParams(classType), env);
  if (markConstructorSymbolRead) {
    markValueRead(constructor);
  }
  callSite->setAllocatedClassMonomorph(specialized);
  return ExprResult::of(specialized);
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

auto Typechecker::resolveFuncCallCalleeOrEarlyReturn(const FuncCall* node,
                                                     std::vector<Type*>& argTypes,
                                                     SymbolTable*& importedScope,
                                                     bool& funcCallResolvedViaImportedNameBinding,
                                                     Value*& callee) -> std::optional<ExprResult> {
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
          retypeLiteralArgsForCandidates(node, importedScope->freeFunctionsNamedInChain(importedName),
                                         argTypes)) {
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
        ExprResult res =
            finishGenericClassCallWithExplicitTypeArgs(node, classType, argTypes, ctorScope, true);
        markValueRead(importStub);
        return res;
      }
      if (node->getArguments().empty()) {
        Value* constructor = lookupZeroArgConstructorForAllocatedClass(ctorScope, classType);
        if (constructor == nullptr) {
          throw TypeCheckError(span, "Constructor not found for {}", name);
        }
        enforcePrivateMemberReadable(span, constructor);
        markValueRead(constructor);
        markValueRead(importStub);
        return ExprResult::of(classType);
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
            retypeLiteralArgsForCandidates(node, methodsNamed("new", templateOrSelf(classType)),
                                           lookupTypes)) {
          argTypes.assign(std::next(lookupTypes.begin()), lookupTypes.end());
        }
      }
      if (callee == nullptr) {
        if (auto inferred = tryFinishGenericClassCallWithInferredTypeArgs(node, classType, argTypes,
                                                                          ctorScope, true)) {
          markValueRead(importStub);
          return *inferred;
        }
      }
      // `Particle(4.0)` with `new(speed: float32)`: literal arguments take the parameters' types.
      if (std::vector<Type*> ctorArgTypes = constructorLookupTypes(classType, argTypes);
          callee == nullptr &&
          retypeLiteralArgsForCandidates(node, methodsNamed("new", templateOrSelf(classType)),
                                         ctorArgTypes)) {
        std::vector<Type*> const retyped(std::next(ctorArgTypes.begin()), ctorArgTypes.end());
        if (auto inferred = tryFinishGenericClassCallWithInferredTypeArgs(node, classType, retyped,
                                                                          ctorScope, true)) {
          markValueRead(importStub);
          return *inferred;
        }
      }
    } else if (symType->is(BaseType::TY_ENUM)) {
      markValueRead(importStub);
      return ExprResult::of(materializeForCallSite(symType, importedScope));
    } else if (symType->is(BaseType::TY_IMPORT)) {
      return ExprResult::of(types.primitive(BaseType::TY_VOID));
    }
  }
  if (callee == nullptr && maybeRetypeCallArgsForStringLiteralOverload(node, argTypes)) {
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
    return std::nullopt;
  }
  if (Value* broken =
          functionWithSignatureErrorsNamed(scope->functionsNamedInChain(name), nullptr)) {
    // Its declaration already reported why; don't add "Function not found" for every call.
    node->setResolvedSymbol(broken);
    Type* ret = broken->getType()->getReturnType();
    return ExprResult::of(ret != nullptr ? ret : types.primitive(BaseType::TY_VOID));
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

auto Typechecker::visit(const FuncCall* node) -> ExprResult {
  node->setRequirementCalled(nullptr);
  ExprResult result = checkCallGatheringVariadicArguments(
      node, [this, node] { return visitFuncCallResolvingCallee(node); });
  noteCallMayThrow(node);
  return finishFailableConstruction(node, result);
}

auto Typechecker::checkCallGatheringVariadicArguments(const FuncCall* call,
                                                      llvm::function_ref<ExprResult()> check)
    -> ExprResult {
  if (call->passesVariadicList()) {
    SymbolTable::VariadicCall const resolving(call->getName(), true);
    ExprResult checked = check();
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
      !calleeType->is(BaseType::TY_FUNCTION) || calleeType->isVariadic() ||
      (checkingInstantiation && call->forwardsPackValues())) {
    return;
  }
  throw TypeCheckError(call->getArguments().back()->getSpan(),
                       "`...` spreads a list into a variadic parameter (`xs: T...`), and {} has "
                       "none",
                       call->getName());
}

auto Typechecker::visitFuncCallResolvingCallee(const FuncCall* node) -> ExprResult {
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
      ExprResult res = visitCallOfFunctionValue(name, narrowed, node);
      node->setNarrowedCalleeType(narrowed);
      // The call was checked against a stand-in of the narrowed type: the callee is the variable.
      node->setResolvedSymbol(holder);
      return res;
    }
    rejectCallOfUnnarrowedFunctionUnion(node->getSpan(), name, holder->getType());
  }
  std::vector<Type*> argTypes = overloadArgTypesFromCall(node);
  if (auto intrinsicRes = visitListIntrinsicCall(node, argTypes)) {
    return *intrinsicRes;
  }
  if (!node->getExplicitTypeArgs().empty()) {
    if (Value* classSym = scope->lookup(name);
        classSym != nullptr && classSym->getType()->is(BaseType::TY_CLASS)) {
      node->setResolvedSymbol(classSym);
      return finishGenericClassCallWithExplicitTypeArgs(node, classSym->getType(), argTypes, scope,
                                                        true);
    }
  }

  SymbolTable* importedScope = nullptr;
  Value* callee = scope->lookupFreeFunction(name, argTypes, explicitGenericArity(node));
  if (callee == nullptr && !importedNameToSource.contains(name) &&
      retypeLiteralArgsForCandidates(node, scope->freeFunctionsNamedInChain(name), argTypes)) {
    callee = scope->lookupFreeFunction(name, argTypes, explicitGenericArity(node));
  }
  bool funcCallResolvedViaImportedNameBinding = false;
  if (callee == nullptr) {
    if (auto early = resolveFuncCallCalleeOrEarlyReturn(node, argTypes, importedScope,
                                                        funcCallResolvedViaImportedNameBinding,
                                                        callee)) {
      return *early;
    }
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

  return completeOrdinaryFuncCallTyping(node, callee, importedScope, argTypes);
}

auto Typechecker::completeOrdinaryFuncCallTyping(const FuncCall* node, Value* callee,
                                                 SymbolTable* importedScope,
                                                 std::vector<Type*> argTypes) -> ExprResult {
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
  bool const explicitTypeArgs = bindExplicitTypeArgs(node, funcType, span, bindings);
  if (explicitTypeArgs) {
    retypeCallArgumentsWithExpectedParams(node, funcType, bindings, argTypes);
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
      retypeCallArgumentsWithExpectedParams(node, funcType, hinted, argTypes);
    }
    size_t const firstParam = !fields.empty() && fields[0]->name == "self" ? 1U : 0U;
    inferGenericBindingsFromArgs(fields, firstParam, argTypes, bindings, span);
    inferGenericBindingsFromExpected(pattern, shape, bindings, span);
  }
  ExprResult out;
  if (allocatedClass != nullptr) {
    verifyTypeArgumentBounds(templateOrSelf(allocatedClass), bindings, span);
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
    out = ExprResult::of(valueType);
    node->setAllocatedClassMonomorph(valueType);
  } else {
    Type* retType = substituteInType(funcType->getReturnType(), bindings);
    if (Type* monomorph = explicitTypeArgs ? nullptr : expectedEnumSpecialization(retType)) {
      retType = monomorph;
    }
    out = ExprResult::of(materializeForCallSite(retType, importedScope));
  }
  if (!isConstructor && !funcType->getGenericParams().empty()) {
    node->setGenericBindingEnv(bindings);
  }
  recordInstantiatedCalleeType(node, isConstructor ? nullptr : funcType, bindings);
  verifyGenericTraitBounds(callee, bindings, span);
  return out;
}

auto Typechecker::checkPackForwarding(const FuncCall* node, Type* funcType,
                                      const std::vector<Type*>& argTypes) -> void {
  bool const takesPack = funcType != nullptr && funcType->endsInPackSpread();
  if (checkingInstantiation && node->forwardsPackValues() && !takesPack) {
    return; // the pack's values were passed one by one (overloadArgTypesFromCall)
  }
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
    const FuncCall* node, Type* funcType,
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
    Type* argType =
        typeAsPtrIfClassForOverload(visitExprWithExpectedType(args[i], expectedParamType).type);
    if (i < argTypes.size()) {
      argTypes[i] = argType;
    } else {
      argTypes.push_back(argType);
    }
  }
}

auto Typechecker::typecheckDotOpSuperDispatch(const DotOp* node) -> ExprResult {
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
  std::vector<Type*> argTypes = overloadArgTypesFromCall(fc);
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
  return finalizeResolvedMethodCallTyping(fc, method, methodTypeEnv, argTypes, node->getSpan());
}

auto Typechecker::typecheckDotOpMethodCall(const DotOp* node, FuncCall* fc, Type* base,
                                           bool dotLeftDenotesTypeName) -> ExprResult {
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
  std::vector<Type*> argTypes = overloadArgTypesFromCall(fc);
  Type* receiverForLookup = templateOrSelf(base);
  // A number or `bool` has the methods extensions give its exact type: `uint8` does not take
  // `int`'s, and no free function stands in for one.
  bool const builtinReceiver = isExtensibleBuiltinType(receiverForLookup);
  bool const typeNameReceiver =
      dotLeftDenotesTypeName &&
      (builtinReceiver || receiverForLookup->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM}));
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
  Type* requiredDeclaredInClass = staticCall || builtinReceiver ? receiverForLookup : nullptr;
  std::optional<size_t> const genericArity = explicitGenericArity(fc);
  auto lookupMethod = [&]() -> Value* {
    return builtinReceiver
               ? lookupBuiltinTypeMethod(name, methodArgTypes, receiverForLookup, genericArity)
               : lookupFunctionInScopeThenImportedModuleCaches(
                     name, methodArgTypes, requiredDeclaredInClass, genericArity);
  };
  Value* method = lookupMethod();
  if (method == nullptr && !builtinReceiver) {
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
      retypeLiteralArgsForCandidates(fc, methodsNamed(name, receiverForLookup), methodArgTypes,
                                     &methodTypeEnv)) {
    method = lookupMethod();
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
      ExprResult res = visitCallOfFunctionValue(name, fieldType, fc);
      fc->setCallsFieldValue(true);
      return res;
    }
    // An optional function field narrowed to its function (`if obj.f != null { obj.f(x) }`).
    if (fieldType != nullptr && fieldType->is(BaseType::TY_UNION)) {
      if (auto key = tryGetUnionNarrowingKey(node->getLeft()); key.has_value()) {
        key->accessPath += "." + name;
        if (Type* narrowed = lookupUnionNarrowedType(*key);
            narrowed != nullptr && narrowed->is(BaseType::TY_FUNCTION)) {
          ExprResult res = visitCallOfFunctionValue(name, narrowed, fc);
          fc->setCallsFieldValue(true);
          fc->setNarrowedCalleeType(narrowed);
          return res;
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
      return ExprResult::of(ret != nullptr ? ret : types.primitive(BaseType::TY_VOID));
    }
    std::vector<Value*> candidates;
    for (Type* cls = receiverForLookup; cls != nullptr;
         cls = cls->is(BaseType::TY_CLASS) ? cls->getClassSuperclass() : nullptr) {
      llvm::append_range(candidates, methodsNamed(name, templateOrSelf(cls)));
    }
    if (builtinReceiver) {
      // Only the methods this module sees are candidates; name a module whose extension has one.
      std::string elsewhere;
      std::erase_if(candidates, [&](Value* candidate) {
        if (isBuiltinTypeMethodVisible(candidate)) {
          return false;
        }
        elsewhere = candidate->getDeclarationFilePath();
        return true;
      });
      if (candidates.empty() && !elsewhere.empty()) {
        throw TypeCheckError(span,
                             "`{}` has no method `{}` here: the extension in {} that declares one "
                             "must be `export extension`, in a module this one imports",
                             callDiagnosticTypeName(base), name,
                             std::filesystem::path(elsewhere).filename().string());
      }
    }
    if (candidates.empty() &&
        (builtinReceiver || receiverForLookup->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM}))) {
      throw TypeCheckError(span, "`{}` has no {}method `{}`", callDiagnosticTypeName(base),
                           staticCall ? "static " : "", name);
    }
    throw noMatchingCallError(fc, !staticCall, span, name, candidates, argTypes);
  }
  // On a specialized receiver (`Set<uint8>`), a literal argument the lookup accepted as
  // `list<int>` for `list<uint8>` must still be built as the parameter's type.
  if (!typeNameReceiver && !methodTypeEnv.empty()) {
    (void) retypeLiteralArgsForCandidates(fc, {method}, methodArgTypes, &methodTypeEnv);
  }
  if (staticCall && !method->isStaticMethod()) {
    throw TypeCheckError(span,
                         "Cannot call instance method `{}` on a type name; call it on a value, "
                         "or declare the method `static`",
                         name);
  }
  if (!staticCall && !typeNameReceiver && !methodTypeEnv.empty()) {
    std::unordered_map<std::string, Type*> fromArguments;
    inferGenericBindingsFromArgs(method->getType()->getFields(), 0, methodArgTypes, fromArguments,
                                 span);
    rejectArgumentsAgainstReceiverTypeArguments(span, name, base, fromArguments, methodTypeEnv);
  }
  fc->setResolvedSymbol(method);
  enforcePrivateMemberReadable(span, method);
  markValueRead(method);
  return finalizeResolvedMethodCallTyping(fc, method, methodTypeEnv, methodArgTypes, span,
                                          staticCall ? receiverForLookup : nullptr);
}

auto Typechecker::typecheckDotOpClassOrEnumMemberAccess(const DotOp* node, Type* base,
                                                        bool dotLeftDenotesTypeName) -> ExprResult {
  if (auto* fc = llvm::dyn_cast_if_present<FuncCall>(node->getRight())) {
    return typecheckDotOpMethodCall(node, fc, base, dotLeftDenotesTypeName);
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
    return ExprResult::of(enumResultType);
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
  return ExprResult::of(field->type);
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
  ExprResult const left = evalExpr(dot->getLeft());
  if (!left.valid() ||
      !hasAwaitableOperation(left.type, operation->getName(), await->getSpan())) {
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
  ExprResult const left = evalExpr(dot->getLeft());
  return left.valid() && hasAwaitableOperation(left.type, operation->getName(), join->getSpan());
}

auto Typechecker::isAwaitableType(Type* type) -> bool {
  // The `thread` module's `Task<T>`.
  if (type == nullptr || !type->is(BaseType::TY_CLASS)) {
    return false;
  }
  std::string const name = type->getDisplayName();
  if (!name.starts_with("Task<") && !name.starts_with("ThrowingTask<")) {
    return false;
  }
  std::string const& declaredIn = type->getDeclarationFilePath();
  return declaredIn.empty() || Stdlib::contains(declaredIn);
}

auto Typechecker::visit(const DotOp* node) -> ExprResult {
  if (const auto* call = llvm::dyn_cast_if_present<FuncCall>(node->getRight())) {
    call->setRequirementCalled(nullptr);
    auto result =
        checkCallGatheringVariadicArguments(call, [this, node] { return visitDotOp(node); });
    noteCallMayThrow(call);
    return finishFailableConstruction(call, result);
  }
  return visitDotOp(node);
}

auto Typechecker::visitDotOp(const DotOp* node) -> ExprResult {
  node->setLspFlowSensitiveType(nullptr);
  // `object.method(...)`, `m.f(...)`: once the call is resolved.
  llvm::scope_exit const noteDeprecated([this, node] {
    if (const auto* call = llvm::dyn_cast_if_present<FuncCall>(node->getRight())) {
      noteDeprecatedUse(call->getSpan(), call->getResolvedSymbol());
    }
  });
  if (llvm::isa_and_present<SuperExpr>(node->getLeft())) {
    return typecheckDotOpSuperDispatch(node);
  }
  // The result read through flow narrowing of this member (`if a.b is int`).
  auto narrowed = [this, node](ExprResult res) -> ExprResult {
    if (Type* narrowedType = res.valid() ? lookupUnionNarrowedType(node) : nullptr) {
      res.type = narrowedType;
      node->setLspFlowSensitiveType(narrowedType);
    }
    return res;
  };

  // The expected type is the member's (`return words.map(...).reduce(..., 0).str()` in a function
  // returning `str`), not the receiver's: it must not bind the receiver's generics.
  expectedTypes.push_back(nullptr);
  ExprResult left = evalExpr(node->getLeft());
  expectedTypes.pop_back();
  bool dotLeftDenotesTypeName = left.category == ValueCategory::TYPE_SYMBOL;
  Type* base = left.type;
  tryPeelDotReceiverFromNamedImportStub(left, node, base, dotLeftDenotesTypeName);
  if (base == nullptr) {
    throw TypeCheckError(node->getSpan(), "Dot operator on unknown type");
  }
  auto* fc = llvm::dyn_cast_if_present<FuncCall>(node->getRight());
  if (fc != nullptr) {
    fc->setReceiverType(pointeeOrSelf(base));
  }
  if (fc != nullptr && fc->isFromAsyncSyntax() && !isAwaitableType(pointeeOrSelf(base)) &&
      awaitsOperationAtTopLevel(node)) {
    // `await ch.recv()` at the top level: the operation itself, which waits.
    fc->setAwaitedOperation(true);
    return left;
  }
  if (base->is(BaseType::TY_VOID)) {
    if (fc != nullptr) {
      visitCallArgumentsIgnoringResult(fc);
    }
    return ExprResult::of(types.primitive(BaseType::TY_VOID));
  }
  if (base->is(BaseType::TY_IMPORT)) {
    return handleDotOpTyImportReceiver(left, node);
  }
  rejectExplicitDeinitCall(node);
  base = pointeeOrSelf(base);
  if (base->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
    if (fc == nullptr) {
      throw TypeCheckError(node->getSpan(), "Expected method call after dot on trait value");
    }
    std::vector<Type*> argTypes = overloadArgTypesFromCall(fc);
    registerTraitOfType(base);
    lastTraitRequirementMatched = nullptr;
    Type* retType = resolveMethodReturnType(base, fc->getName(), argTypes, node->getSpan());
    if (retType == nullptr) {
      throw TypeCheckError(node->getSpan(), "Method '{}' not found on trait '{}'", fc->getName(),
                           base->getDisplayName());
    }
    fc->setResolvedSymbol(nullptr);
    fc->setRequirementCalled(lastTraitRequirementMatched);
    return narrowed(ExprResult::of(retType));
  }
  if (fc != nullptr) {
    fc->setStructuralText(false);
    // `value.str()` where this instantiation's `T: Display` is a tuple, a union or an enum
    // without a `str` of its own: its text, as interpolation writes it.
    if (checkingInstantiation && !dotLeftDenotesTypeName && fc->getName() == "str" &&
        fc->getArguments().empty() &&
        (base->isOneOf({BaseType::TY_TUPLE, BaseType::TY_UNION}) ||
         (base->is(BaseType::TY_ENUM) &&
          resolveMethodWithTraitEnv(base, "str", {}, node->getSpan()).method == nullptr)) &&
        isAllowedStringInterpolationExprType(base)) {
      fc->setStructuralText(true);
      fc->setResolvedSymbol(nullptr);
      return narrowed(ExprResult::of(getStdStrType(node->getSpan())));
    }
  }
  if (base->is(BaseType::TY_UNION)) {
    return narrowed(fc == nullptr ? typecheckDotUnionFieldAccess(base, node)
                                  : typecheckDotUnionMethodCall(base, node, fc));
  }
  if (base->is(BaseType::TY_ARRAY)) {
    if (fc != nullptr) {
      if (auto listRes = visitListMethodCall(base, node, fc)) {
        return narrowed(std::move(*listRes));
      }
    }
    throw TypeCheckError(node->getSpan(), "Expected supported list method after dot");
  }
  if (base->is(BaseType::TY_GENERIC) && fc != nullptr) {
    const std::string& gname = base->getGenericName();
    if (auto bit = currentGenericParamTraitBounds.find(gname);
        bit != currentGenericParamTraitBounds.end()) {
      std::vector<Type*> argTypes = overloadArgTypesFromCall(fc);
      for (const std::string& traitKey : bit->second) {
        const std::vector<Type*>* overloads = traitMethodOverloads(traitKey, fc->getName());
        if (overloads == nullptr) {
          continue;
        }
        // On a value the receiver is generic `T` and the formal self ptr(trait): match the
        // overloads on the arguments only.
        if (Type* matched = dotLeftDenotesTypeName
                                ? selectBestFunctionTypeMatch(*overloads, argTypes)
                                : selectBestFunctionTypeMatchTail(*overloads, argTypes)) {
          fc->setResolvedSymbol(nullptr);
          fc->setRequirementCalled(matched);
          return narrowed(ExprResult::of(matched->getReturnType()));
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
    Type* actual = visitExprWithExpectedType(stored->getArguments().front(), declared).type;
    if (declared != nullptr && actual != nullptr && !isAssignableTo(actual, declared)) {
      throw TypeCheckError(stored->getSpan(), "Return type does not match: expected {}, got {}",
                           declared->toString(), actual->toString());
    }
    expectedTypes.push_back(declared);
    llvm::scope_exit restoreExpected([this] { expectedTypes.pop_back(); });
    return narrowed(typecheckDotOpClassOrEnumMemberAccess(node, base, dotLeftDenotesTypeName));
  }
  if (auto const* awaited = llvm::dyn_cast_if_present<FuncCall>(node->getRight());
      awaited != nullptr && awaited->isFromAsyncSyntax() && !isAwaitableType(base)) {
    throw TypeCheckError(node->getSpan(),
                         "`await` needs a task (what calling an `async func` returns), got {}",
                         base->toString());
  }
  if (fc != nullptr && isExtensibleBuiltinType(base)) {
    // Every number and `bool` is `Display`: `str()` is its text, as interpolation writes it,
    // unless an extension this module sees declares one (the prelude's for `int`, `float`, `bool`).
    if (!dotLeftDenotesTypeName && fc->getName() == "str" && fc->getArguments().empty() &&
        lookupBuiltinTypeMethod("str", {base}, base, std::nullopt) == nullptr) {
      fc->setStructuralText(true);
      fc->setResolvedSymbol(nullptr);
      return narrowed(ExprResult::of(getStdStrType(node->getSpan())));
    }
    // `n.abs()`, `int.parse(text)`: a method of an extension.
    return narrowed(typecheckDotOpMethodCall(node, fc, base, dotLeftDenotesTypeName));
  }
  if (!base->is(BaseType::TY_CLASS) && !base->is(BaseType::TY_ENUM)) {
    throw TypeCheckError(node->getSpan(), "Dot operator requires class or enum type, got {}",
                         base->toString());
  }
  return narrowed(typecheckDotOpClassOrEnumMemberAccess(node, base, dotLeftDenotesTypeName));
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

auto Typechecker::visit(const SuperExpr* node) -> ExprResult {
  throw TypeCheckError(node->getSpan(), "`super` must be used as super.method(...)");
}

auto Typechecker::visit(const CallExpr* node) -> ExprResult {
  // The callee's value, bound under the call's own name, then the call checked as one of that
  // function variable (codegen binds and calls it the same way).
  Type* calleeType = evalExpr(node->getCallee()).type;
  if (calleeType == nullptr || !calleeType->is(BaseType::TY_FUNCTION)) {
    throw TypeCheckError(node->getCallee()->getSpan(), "Cannot call a value of type {}",
                         calleeType != nullptr ? calleeType->toString() : "unknown");
  }
  return visitCallOfFunctionValue(node->bindingName(), calleeType, node->getCall());
}

} // namespace lesma
