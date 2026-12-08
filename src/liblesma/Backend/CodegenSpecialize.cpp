#include <algorithm>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <llvm/ADT/STLExtras.h>
#include <llvm/ADT/StringRef.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalValue.h>

#include "Codegen.h"

#include "liblesma/AST/AST.h"
#include "liblesma/Backend/CodegenError.h"
#include "liblesma/Backend/MangleUtils.h"
#include "liblesma/Symbol/Type.h"
#include "liblesma/Symbol/TypeUtils.h"
#include "liblesma/Symbol/Value.h"
#include "liblesma/Token/TokenType.h"

using namespace lesma;
using namespace llvm;

auto Codegen::findGenericClassAstForTemplateType(Type* classTemplateTy) const -> const Class* {
  if (classTemplateTy == nullptr) {
    return nullptr;
  }
  auto declares = [classTemplateTy](SymbolTable* table, const std::string& id) -> bool {
    lesma::Value* sym = table != nullptr ? table->lookupStruct(id) : nullptr;
    return sym != nullptr && sym->getType() != nullptr && sym->getType()->isEqual(classTemplateTy);
  };
  for (const auto& [id, ast] : genericClasses) {
    if (declares(rootScope.get(), id)) {
      return ast;
    }
  }
  // A template this module did not import by name (a private helper of an imported generic,
  // e.g. `__TaskSlot<T>` inside `Task<T>`) lives in its own module's scope.
  for (const auto& [id, ast] : genericClasses) {
    for (const auto& imported : *importedScopes) {
      if (declares(imported.get(), id)) {
        return ast;
      }
    }
  }
  return nullptr;
}

auto Codegen::templateOfSpecialization(Type* type) const -> Type* {
  auto it = specializedClassTemplateOf.find(type);
  return it != specializedClassTemplateOf.end() ? it->second : type;
}

auto Codegen::isTypeFullyConcrete(Type* t) const -> bool {
  std::unordered_set<Type*> active;
  auto isConcreteImpl = [&](auto&& self, Type* cur) -> bool {
    if (cur == nullptr || cur->is(BaseType::TY_GENERIC)) {
      return false;
    }
    if (!active.insert(cur).second) {
      return true;
    }
    auto allConcrete = [&](const std::vector<Type*>& members) -> bool {
      return llvm::all_of(members, [&](Type* member) -> bool { return self(self, member); });
    };
    auto fieldsConcrete = [&]() -> bool {
      return llvm::all_of(cur->getFields(),
                          [&](Field* field) -> bool { return self(self, field->type); });
    };
    // A specialization is as concrete as its type arguments; a generic template never is.
    auto typeArgumentsConcrete = [&]() -> bool {
      auto envIt = specializedClassTypeEnvs.find(cur);
      if (envIt == specializedClassTypeEnvs.end()) {
        return cur->getGenericParams().empty();
      }
      return llvm::all_of(envIt->second,
                          [&](const auto& binding) -> bool { return self(self, binding.second); });
    };
    bool isConcrete = true;
    switch (cur->getBaseType()) {
    case BaseType::TY_PTR:
    case BaseType::TY_ARRAY:
      isConcrete = self(self, cur->getElementType());
      break;
    case BaseType::TY_FUNCTION:
      isConcrete = fieldsConcrete() && self(self, cur->getReturnType());
      break;
    case BaseType::TY_TUPLE:
      isConcrete = fieldsConcrete();
      break;
    case BaseType::TY_ENUM:
      isConcrete = typeArgumentsConcrete() &&
                   llvm::all_of(cur->getEnumVariants(), [&](EnumVariant* variant) -> bool {
                     return variant == nullptr || allConcrete(variant->payloadTypes);
                   });
      break;
    case BaseType::TY_UNION:
      isConcrete = allConcrete(cur->getUnionMembers());
      break;
    case BaseType::TY_CLASS:
      isConcrete =
          typeArgumentsConcrete() &&
          (cur->getClassSuperclass() == nullptr || self(self, cur->getClassSuperclass())) &&
          fieldsConcrete();
      break;
    default:
      break;
    }
    active.erase(cur);
    return isConcrete;
  };
  return isConcreteImpl(isConcreteImpl, t);
}

auto Codegen::typeWithSingletonUnionsCollapsed(Type* t) -> Type* {
  if (t == nullptr) {
    return nullptr;
  }
  while (t->is(BaseType::TY_UNION) && t->getUnionMembers().size() == 1U) {
    Type* inner = t->getUnionMembers()[0];
    if (inner == nullptr) {
      break;
    }
    t = inner;
  }
  if (t->is(BaseType::TY_PTR) && t->getElementType() != nullptr) {
    Type* inner = typeWithSingletonUnionsCollapsed(t->getElementType());
    if (inner != t->getElementType()) {
      return types.pointerTo(inner, builder->getPtrTy());
    }
  } else if (t->is(BaseType::TY_ARRAY) && t->getElementType() != nullptr) {
    Type* inner = typeWithSingletonUnionsCollapsed(t->getElementType());
    if (inner != t->getElementType()) {
      auto* arr = cacheType(std::make_unique<Type>(BaseType::TY_ARRAY, nullptr, inner));
      arr->setDisplayName(t->getDisplayName());
      return arr;
    }
  }
  return t;
}

auto Codegen::emitClassMonomorph(std::unique_ptr<lesma::Value>& result, Type* specialized,
                                 const Class* templateAst) -> lesma::Value* {
  if (specialized == nullptr || templateAst == nullptr) {
    throw CodegenError({}, "Internal error: emitClassMonomorph requires specialized class input");
  }
  if (auto it = specializedClassSymbolsByType.find(specialized);
      it != specializedClassSymbolsByType.end()) {
    return it->second;
  }

  auto envIt = specializedClassTypeEnvs.find(specialized);
  if (envIt == specializedClassTypeEnvs.end()) {
    throw CodegenError(templateAst->getSpan(), "Internal error: missing specialization env for {}",
                       specialized->getDisplayName());
  }

  for (auto& nameAndTy : envIt->second) {
    nameAndTy.second = typeWithSingletonUnionsCollapsed(nameAndTy.second);
  }
  for (Field* field : specialized->getFields()) {
    if (field->type != nullptr) {
      field->type = typeWithSingletonUnionsCollapsed(field->type);
    }
  }

  const auto& env = envIt->second;
  const auto& genericNames = templateAst->getGenericParams();

  SpecializationScope const specialization{*this, env};
  // The monomorph and its methods belong to the module, not to the body being emitted when the
  // instantiation is first needed (`self.items.has(k)` inside another class's method).
  ScopeRestore const moduleScope{scope, rootScope.get()};

  for (const auto& [name, ty] : env) {
    (void) name;
    if (ty != nullptr) {
      getOrCreateLlvmType(ty);
    }
  }

  std::string concreteName = (alias.empty() ? "" : alias + "_") + templateAst->getIdentifier();
  for (const auto& name : genericNames) {
    concreteName += "_" + MangleUtils::getTypeMangledName(templateAst->getSpan(), env.at(name));
  }

  auto* structType = llvm::StructType::create(theModule->getContext(), concreteName);
  specialized->setLlvmType(structType);
  scope->insertTypeRef(concreteName, specialized);

  auto structSymbol = std::make_unique<Value>(concreteName, specialized);
  structSymbol->setCategory(ValueCategory::TYPE_SYMBOL);
  structSymbol->setExported(templateAst->isExported());
  auto* structSymbolPtr = structSymbol.get();
  scope->insertSymbol(std::move(structSymbol));
  specializedClassSymbolsByType[specialized] = structSymbolPtr;
  codegenClassAstByType[specialized] = templateAst;
  if (!specialized->getDisplayName().empty()) {
    codegenClassAstByDisplayName.insert({specialized->getDisplayName(), templateAst});
  }

  std::string specializationKey =
      (alias.empty() ? "" : "&" + alias + "=>") + templateAst->getIdentifier();
  for (const auto& name : genericNames) {
    specializationKey +=
        "|" + MangleUtils::getTypeMangledName(templateAst->getSpan(), env.at(name));
  }
  specializedClasses[specializationKey] = structSymbolPtr;

  std::vector<llvm::Type*> elementLLVMTypes;
  elementLLVMTypes.push_back(builder->getPtrTy());
  for (Field* field : specialized->getFields()) {
    // Function fields hold (code, env) pairs, as in non-generic classes.
    elementLLVMTypes.push_back(getStoredAggregateFieldLlvmType(field->type));
  }
  if (elementLLVMTypes.size() == 1U) {
    elementLLVMTypes.push_back(builder->getInt8Ty());
  }
  structType->setBody(elementLLVMTypes, false);
  specialized->setLlvmType(unifySharedStruct(concreteName, structType));

  if (specialized->getClassVtableMethodOrder().empty()) {
    if (auto* tmplSym = scope->lookupStruct(templateAst->getIdentifier());
        tmplSym != nullptr && tmplSym->getType() != nullptr) {
      specialized->setClassVtableMethodOrder(tmplSym->getType()->getClassVtableMethodOrder());
      specialized->setClassHasDerivedClass(tmplSym->getType()->getClassHasDerivedClass());
    }
  }

  if (Type* superTy = specialized->getClassSuperclass();
      superTy != nullptr && superTy->is(BaseType::TY_CLASS)) {
    if (const Class* superAst =
            findGenericClassAstForTemplateType(templateOfSpecialization(superTy));
        superAst != nullptr) {
      emitClassMonomorph(result, superTy, superAst);
    }
  }

  emitSpecializedClassMembers(result, templateAst, specialized, structSymbolPtr, concreteName);
  return structSymbolPtr;
}

auto Codegen::emitSpecializedClassMembers(std::unique_ptr<lesma::Value>& result, const Class* node,
                                          Type* classType, Value* structSymbol,
                                          const std::string& concreteName) -> void {
  pushMethodSelfSymbol(concreteName, types.pointerTo(classType, builder->getPtrTy()),
                       node->isExported());

  bool hasConstructor = false;
  // `deinit` first: another method may allocate this class (`copy()`), which makes its destroy
  // function, and that must call the deinit.
  std::vector<FuncDecl*> methods = node->getMethods();
  std::ranges::stable_partition(methods, [](const FuncDecl* method) -> bool {
    return method->getName() == "deinit" && !method->getIsStatic();
  });
  for (auto* method : methods) {
    result = method->accept(*this);
    if (method->getName() == "new") {
      hasConstructor = true;
      std::vector<lesma::Type*> constructorParams =
          buildClassMethodParamTypesForLookup(result, method);
      structSymbol->setConstructor(
          scope->lookupFunction("new", constructorParams, FunctionLookupKind::OVERLOAD_IDENTITY));
    } else if (method->getName() == "deinit" && !method->getIsStatic()) {
      specializedClassDeinits[classType] =
          scope->lookupFunction("deinit", buildClassMethodParamTypesForLookup(result, method),
                                FunctionLookupKind::OVERLOAD_IDENTITY);
    }
  }
  if (!hasConstructor) {
    selfSymbol = structSymbol;
    structSymbol->setConstructor(declareSynthesizedClassConstructor(node, classType, structSymbol));
  }
  selfSymbol = nullptr;
  getOrEmitClassVtableGlobal(classType, node);
}
auto Codegen::substituteTypeForSpecializationEnv(Type* t,
                                                 const std::unordered_map<std::string, Type*>& env)
    -> Type* {
  std::set<Type const*> active;
  return substituteTypeForSpecializationEnv(t, env, active);
}

auto Codegen::classTypeArgument(Type* arg) -> Type* {
  return isLesmaPtrToClass(arg) ? arg->getElementType() : arg;
}

auto Codegen::substitutedNominalArguments(Type* t,
                                          const std::unordered_map<std::string, Type*>& env,
                                          std::set<Type const*>& active)
    -> std::pair<Type*, std::unordered_map<std::string, Type*>> {
  Type* nominalTemplate = t;
  std::unordered_map<std::string, Type*> args;
  if (auto tmplIt = specializedClassTemplateOf.find(t);
      tmplIt != specializedClassTemplateOf.end()) {
    nominalTemplate = tmplIt->second;
    if (auto envIt = specializedClassTypeEnvs.find(t); envIt != specializedClassTypeEnvs.end()) {
      for (const auto& name : nominalTemplate->getGenericParams()) {
        if (auto b = envIt->second.find(name); b != envIt->second.end()) {
          args[name] =
              classTypeArgument(substituteTypeForSpecializationEnv(b->second, env, active));
        }
      }
    }
    return {nominalTemplate, std::move(args)};
  }
  if (Type* tmpl = t->getSpecializationTemplate(); tmpl != nullptr) {
    // A specialization the typechecker made (`dict<K, int>` in a field) that codegen has not
    // registered.
    const auto& names = tmpl->getGenericParams();
    const auto& bound = t->getSpecializationArgs();
    for (size_t i = 0; i < names.size() && i < bound.size(); ++i) {
      args[names[i]] = classTypeArgument(substituteTypeForSpecializationEnv(bound[i], env, active));
    }
    return {tmpl, std::move(args)};
  }
  for (const auto& name : nominalTemplate->getGenericParams()) {
    if (auto it = env.find(name); it != env.end()) {
      args[name] = classTypeArgument(it->second);
    }
  }
  return {nominalTemplate, std::move(args)};
}

auto Codegen::tryReuseActiveSpecializedNominalType(
    Type* t, const std::unordered_map<std::string, Type*>& env, std::set<Type const*>& active)
    -> Type* {
  if (t == nullptr || !active.contains(t) || !t->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM})) {
    return nullptr;
  }
  auto [nominalTemplate, nominalEnv] = substitutedNominalArguments(t, env, active);
  const auto& genericParamNames = nominalTemplate->getGenericParams();
  if (genericParamNames.empty() || !llvm::all_of(genericParamNames, [&](const std::string& name) {
        return nominalEnv.contains(name);
      })) {
    return nullptr;
  }
  auto it = specializedClassTypesByKey.find(
      TypeUtils::makeSpecializedClassKey(nominalTemplate, genericParamNames, nominalEnv));
  return it != specializedClassTypesByKey.end() ? it->second : nullptr;
}

auto Codegen::instantiateGenericEnumType(Type* templateType,
                                         const std::unordered_map<std::string, Type*>& env,
                                         const std::string& registryKey,
                                         const std::string& displayName,
                                         std::set<Type const*>& active) -> Type* {
  const auto& genericParamNames = templateType->getGenericParams();
  auto specialized =
      std::make_unique<Type>(BaseType::TY_ENUM, nullptr, std::vector<std::unique_ptr<Field>>{});
  specialized->setDisplayName(displayName);
  specialized->setGenericParams(genericParamNames);
  specialized->setDeclarationSpan(templateType->getDeclarationSpan());
  specialized->setDeclarationFilePath(templateType->getDeclarationFilePath());
  // Registered before its fields and payloads are substituted, which may name it again.
  Type* specializedPtr = cacheType(std::move(specialized));
  specializedClassTypeEnvs[specializedPtr] = env;
  specializedClassTemplateOf[specializedPtr] = templateType;
  specializedClassTypesByKey[registryKey] = specializedPtr;
  TypeUtils::recordSpecialization(specializedPtr, templateType, genericParamNames, env);

  std::vector<std::unique_ptr<Field>> newFields;
  for (Field* field : templateType->getFields()) {
    Type* subst = substituteTypeForSpecializationEnv(field->type, env, active);
    auto newField = std::make_unique<Field>(field->name, subst);
    newField->setDeclarationSpan(field->getDeclarationSpan());
    newField->setDeclarationFilePath(field->getDeclarationFilePath());
    if (Value* ds = field->getDeclarationSymbol()) {
      auto symCopy = std::make_unique<Value>(*ds);
      symCopy->setType(subst);
      newField->setDeclarationSymbol(std::move(symCopy));
    }
    newFields.push_back(std::move(newField));
  }
  specializedPtr->replaceFields(std::move(newFields));

  std::vector<std::unique_ptr<EnumVariant>> newVariants;
  for (EnumVariant* variant : templateType->getEnumVariants()) {
    if (variant == nullptr) {
      continue;
    }
    std::vector<Type*> payloadTypes;
    payloadTypes.reserve(variant->payloadTypes.size());
    for (Type* payload : variant->payloadTypes) {
      payloadTypes.push_back(substituteTypeForSpecializationEnv(payload, env, active));
    }
    auto newVariant = std::make_unique<EnumVariant>(variant->name, std::move(payloadTypes));
    newVariant->setDeclarationSpan(variant->getDeclarationSpan());
    newVariant->setDeclarationFilePath(variant->getDeclarationFilePath());
    newVariants.push_back(std::move(newVariant));
  }
  specializedPtr->replaceEnumVariants(std::move(newVariants));
  return specializedPtr;
}
auto Codegen::substituteTypeForSpecializationEnv(Type* t,
                                                 const std::unordered_map<std::string, Type*>& env,
                                                 std::set<Type const*>& active) -> Type* {
  if (t == nullptr) {
    return nullptr;
  }
  if (isTypeFullyConcrete(t)) {
    return t;
  }
  if (Type* reused = tryReuseActiveSpecializedNominalType(t, env, active); reused != nullptr) {
    return reused;
  }
  if (!active.insert(t).second) {
    return t;
  }
  struct ActiveGuard {
    std::set<Type const*>* setPtr;
    Type const* key;
    ~ActiveGuard() { setPtr->erase(key); }
  } guard{.setPtr = &active, .key = t};
  if (t->is(BaseType::TY_INVALID)) {
    return t;
  }
  if (t->is(BaseType::TY_GENERIC)) {
    auto it = env.find(t->getGenericName());
    if (it != env.end()) {
      return it->second;
    }
    return t;
  }
  if (t->is(BaseType::TY_PTR) && t->getElementType() != nullptr) {
    Type* elem = substituteTypeForSpecializationEnv(t->getElementType(), env, active);
    return types.pointerTo(elem, builder->getPtrTy());
  }
  if (t->is(BaseType::TY_ARRAY) && t->getElementType() != nullptr) {
    Type* elem = substituteTypeForSpecializationEnv(t->getElementType(), env, active);
    auto* arr = cacheType(std::make_unique<Type>(BaseType::TY_ARRAY, nullptr, elem));
    arr->setDisplayName(t->getDisplayName());
    return arr;
  }
  if (t->is(BaseType::TY_FUNCTION)) {
    std::vector<std::unique_ptr<Field>> fields;
    // Class parameters and results are passed by pointer (`func(T) -> T` with T = V is
    // `func(*V) -> *V`), as in Typechecker::substituteInType.
    for (Field* field : t->getFields()) {
      if (field->type != nullptr && field->type->isPackSpread()) {
        // `func(A...) -> R` with A = `(int, str)`: `func(int, str) -> R`.
        if (auto bound = env.find(field->type->getGenericName());
            bound != env.end() && bound->second != nullptr &&
            bound->second->is(BaseType::TY_TUPLE)) {
          size_t index = 0;
          for (Type* packParam : packParameterTypes(bound->second)) {
            fields.push_back(std::make_unique<Field>(
                TypeUtils::packParameterName(field->name, index++), packParam));
          }
          continue;
        }
        fields.push_back(std::make_unique<Field>(field->name, field->type));
        continue;
      }
      Type* paramType = substituteTypeForSpecializationEnv(field->type, env, active);
      fields.push_back(std::make_unique<Field>(field->name, wrapNominalReturnAsPointer(paramType)));
    }
    auto funcType = std::make_unique<Type>(BaseType::TY_FUNCTION, nullptr, std::move(fields));
    funcType->setReturnType(wrapNominalReturnAsPointer(
        substituteTypeForSpecializationEnv(t->getReturnType(), env, active)));
    funcType->setGenericParams(t->getGenericParams());
    funcType->setGenericParamTraitBounds(
        std::vector<std::vector<std::string>>(t->getGenericParamTraitBounds()));
    funcType->setVarArgs(t->isVarArgs());
    funcType->setVariadic(t->isVariadic());
    return cacheType(std::move(funcType));
  }
  if (t->is(BaseType::TY_TUPLE)) {
    std::vector<std::unique_ptr<Field>> fields;
    for (Field* field : t->getFields()) {
      fields.push_back(std::make_unique<Field>(
          field->name, substituteTypeForSpecializationEnv(field->type, env, active)));
    }
    auto tupleType = std::make_unique<Type>(BaseType::TY_TUPLE, nullptr, std::move(fields));
    // No display name: the template's (`tuple<K, V>`) names the LLVM struct, so every
    // specialization would share the first one's layout. toString() spells the fields.
    return cacheType(std::move(tupleType));
  }
  if (t->is(BaseType::TY_UNION)) {
    std::vector<Type*> arms;
    arms.reserve(t->getUnionMembers().size());
    for (Type* m : t->getUnionMembers()) {
      arms.push_back(substituteTypeForSpecializationEnv(m, env, active));
    }
    auto [members, dn] = TypeUtils::canonicalizeUnionMembers(std::move(arms));
    if (members.size() == 1U) {
      return members.front();
    }
    auto u = std::make_unique<Type>(BaseType::TY_UNION);
    u->setUnionMembers(std::move(members));
    // An alias keeps its name; otherwise spelled from the substituted arms (not `V | null`).
    u->setDisplayName(TypeUtils::isNamedUnion(t) ? t->getDisplayName() : dn);
    u->setDeclarationSpan(t->getDeclarationSpan());
    u->setDeclarationFilePath(t->getDeclarationFilePath());
    return cacheType(std::move(u));
  }
  if (t->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM})) {
    auto [nominalTemplate, nominalEnv] = substitutedNominalArguments(t, env, active);
    const auto& genericParamNames = nominalTemplate->getGenericParams();
    if (genericParamNames.empty() || !llvm::all_of(genericParamNames, [&](const std::string& name) {
          return nominalEnv.contains(name);
        })) {
      return t;
    }
    const std::string registryKey =
        TypeUtils::makeSpecializedClassKey(nominalTemplate, genericParamNames, nominalEnv);
    if (auto it = specializedClassTypesByKey.find(registryKey);
        it != specializedClassTypesByKey.end()) {
      return it->second;
    }
    if (nominalTemplate->is(BaseType::TY_CLASS) && t->getSpecializationTemplate() != nullptr) {
      // A class specialization no TypeExpr has named yet in this module (`dict<str, int>` from
      // `dict<K, int>` with K = str): instantiate it as `dict<str, int>` would.
      std::vector<Type*> typeArgs;
      typeArgs.reserve(genericParamNames.size());
      for (const auto& name : genericParamNames) {
        typeArgs.push_back(nominalEnv[name]);
      }
      if (std::ranges::all_of(typeArgs, [this](Type* a) { return isTypeFullyConcrete(a); })) {
        if (const Class* classAst = findGenericClassAstForTemplateType(nominalTemplate);
            classAst != nullptr) {
          std::unique_ptr<lesma::Value> scratch;
          if (Value* sym = specializeClass(scratch, classAst, {}, typeArgs);
              sym != nullptr && sym->getType() != nullptr) {
            return sym->getType();
          }
        }
      }
    }
    if (nominalTemplate->is(BaseType::TY_ENUM)) {
      const std::string& templateName = nominalTemplate->getDisplayName();
      std::string displayName =
          templateName.empty() ? "enum" : templateName.substr(0U, templateName.find('<'));
      displayName += "<";
      for (size_t i = 0; i < genericParamNames.size(); ++i) {
        if (i > 0U) {
          displayName += ", ";
        }
        displayName += nominalEnv[genericParamNames[i]]->toString();
      }
      displayName += ">";
      return instantiateGenericEnumType(nominalTemplate, nominalEnv, registryKey, displayName,
                                        active);
    }
  }
  return t;
}

auto Codegen::bindGenericsFromTypePair(std::unique_ptr<lesma::Value>& result,
                                       const TypeExpr* declared, lesma::Type* actual,
                                       const std::unordered_set<std::string>& genericNameSet,
                                       std::unordered_map<std::string, lesma::Type*>& env,
                                       bool* bindingConflict) -> void {
  if (declared == nullptr || actual == nullptr) {
    return;
  }
  auto conflict = [bindingConflict]() -> void {
    if (bindingConflict != nullptr) {
      *bindingConflict = true;
    }
  };
  if (auto builtin = builtinTypeSpec(declared->getType()); builtin.has_value()) {
    // A builtin type binds nothing: \p actual only has to be the type visit(TypeExpr) lowers it
    // to (`int` is the 64-bit signed TY_INT; `cstr` is TY_STRING, not the stdlib `str` class).
    if (!actual->is(builtin->base) ||
        (builtin->base == BaseType::TY_INT &&
         (actual->getIntWidth() != builtin->intWidth || actual->isSigned() != builtin->isSigned))) {
      conflict();
    }
    return;
  }
  if (declared->getType() == TokenType::UNION_TYPE && actual->is(BaseType::TY_UNION)) {
    const auto declArms = declared->getParams();
    const auto& actualMem = actual->getUnionMembers();
    if (declArms.size() != actualMem.size()) {
      conflict();
      return;
    }
    std::unordered_map<std::string, lesma::Type*> genericPlaceholders;
    for (const auto& name : genericNameSet) {
      genericPlaceholders.emplace(name, cacheType(std::make_unique<lesma::Type>(name)));
    }
    std::vector<bool> used(actualMem.size(), false);
    auto tryBind = [&](auto&& self, size_t fi,
                       std::unordered_map<std::string, lesma::Type*> trial) -> bool {
      if (fi == declArms.size()) {
        env = std::move(trial);
        return true;
      }
      for (size_t aj = 0; aj < actualMem.size(); ++aj) {
        if (used[aj]) {
          continue;
        }
        // Match Typechecker::inferGenericBindings: only pair arms with pmem[fi]->isEqual(amem[aj])
        // before inferring. Lower the declared arm under trial + TY_GENERIC placeholders for
        // unbound params (same idea as resolveType with currentGenericTypes).
        auto savedGenerics = currentGenericTypes;
        auto savedResult = std::move(result);
        std::unordered_map<std::string, lesma::Type*> merged = savedGenerics;
        for (const auto& kv : trial) {
          merged[kv.first] = kv.second;
        }
        for (const auto& name : genericNameSet) {
          if (!merged.contains(name)) {
            merged[name] = genericPlaceholders.at(name);
          }
        }
        currentGenericTypes = std::move(merged);
        lesma::Type* declArmTy = nullptr;
        try {
          result = declArms[fi]->accept(*this);
          declArmTy = result != nullptr ? result->getType() : nullptr;
        } catch (const CodegenError&) {
          declArmTy = nullptr;
        }
        result = std::move(savedResult);
        currentGenericTypes = std::move(savedGenerics);
        if (declArmTy == nullptr) {
          continue;
        }
        // Typechecker::inferGenericBindings tests pmem[fi]->isEqual(amem[aj]) before recursing;
        // that is false for TY_GENERIC vs concrete, so viable pairings are discovered via infer,
        // not structural equality on the open arm. Require isEqual only when the declared arm is
        // already concrete so we do not pair e.g. `int` with `str` before bindGenericsFromTypePair
        // runs.
        if (!declArmTy->is(BaseType::TY_GENERIC) && !declArmTy->isEqual(actualMem[aj])) {
          continue;
        }
        auto probe = trial;
        bool c = false;
        bindGenericsFromTypePair(result, declArms[fi], actualMem[aj], genericNameSet, probe, &c);
        if (c) {
          continue;
        }
        used[aj] = true;
        if (self(self, fi + 1, std::move(probe))) {
          return true;
        }
        used[aj] = false;
      }
      return false;
    };
    if (!tryBind(tryBind, 0, env)) {
      conflict();
    }
    return;
  }
  if (declared->getType() == TokenType::CUSTOM_TYPE) {
    const std::string name = declared->getLookupName();
    const auto declTypeArgs = declared->getTypeArgs();
    lesma::Type* classActual = isLesmaPtrToClass(actual) ? actual->getElementType() : actual;
    if (!declTypeArgs.empty() && classActual->is(BaseType::TY_CLASS)) {
      if (name == llvm::StringRef(classActual->getDisplayName()).split('<').first) {
        if (const auto* envMap = specializedClassEnvFor(result, classActual); envMap != nullptr) {
          const Class* templateClass = nullptr;
          if (auto git = genericClasses.find(name); git != genericClasses.end()) {
            templateClass = git->second;
          } else if (scope != nullptr) {
            if (auto* sym = scope->lookupStruct(name);
                sym != nullptr && sym->getGenericClassTemplate() != nullptr) {
              templateClass = static_cast<const Class*>(sym->getGenericClassTemplate());
            }
          }
          if (templateClass != nullptr) {
            const std::vector<std::string> templateGenericParams =
                templateClass->getGenericParams();
            if (templateGenericParams.size() == declTypeArgs.size()) {
              for (size_t i = 0; i < declTypeArgs.size(); ++i) {
                if (auto concreteIt = envMap->find(templateGenericParams[i]);
                    concreteIt != envMap->end() && concreteIt->second != nullptr) {
                  bindGenericsFromTypePair(result, declTypeArgs[i], concreteIt->second,
                                           genericNameSet, env, bindingConflict);
                }
              }
              return;
            }
          }
        }
      }
    }
    if (genericNameSet.contains(name)) {
      if (auto [it, inserted] = env.try_emplace(name, actual);
          !inserted && !it->second->isEqual(actual)) {
        conflict();
      }
      return;
    }
    if (name == "__buffer" && actual->is(BaseType::TY_ARRAY) &&
        actual->getElementType() != nullptr) {
      if (declTypeArgs.size() == 1U) {
        bindGenericsFromTypePair(result, declTypeArgs.front(), actual->getElementType(),
                                 genericNameSet, env, bindingConflict);
      }
    }
    return;
  }
  if (declared->getType() == TokenType::PTR_TYPE && actual->is(BaseType::TY_PTR) &&
      declared->getElementType() != nullptr && actual->getElementType() != nullptr) {
    bindGenericsFromTypePair(result, declared->getElementType(), actual->getElementType(),
                             genericNameSet, env, bindingConflict);
    return;
  }
  if (declared->getType() == TokenType::FUNC_TYPE && actual->is(BaseType::TY_FUNCTION)) {
    if (declared->getReturnType() != nullptr && actual->getReturnType() != nullptr) {
      bindGenericsFromTypePair(result, declared->getReturnType(), actual->getReturnType(),
                               genericNameSet, env, bindingConflict);
    }
    auto declParams = declared->getParams();
    auto actualFields = actual->getFields();
    if (!declParams.empty() && declParams.back()->isSpread() && !actual->endsInPackSpread()) {
      // `func(S, A...) -> R` for `func(*Account, int) -> int`: S, then A = `(int)`.
      size_t const fixed = declParams.size() - 1U;
      if (actualFields.size() < fixed) {
        conflict();
        return;
      }
      std::vector<lesma::Type*> rest;
      for (size_t i = 0; i < actualFields.size(); ++i) {
        if (i < fixed) {
          bindGenericsFromTypePair(result, declParams[i], actualFields[i]->type, genericNameSet,
                                   env, bindingConflict);
        } else {
          rest.push_back(actualFields[i]->type);
        }
      }
      lesma::Type* tuple = cacheType(TypeUtils::makePackTuple(rest));
      if (auto [it, inserted] = env.try_emplace(declParams.back()->getLookupName(), tuple);
          !inserted && !it->second->isEqual(tuple)) {
        conflict();
      }
      return;
    }
    for (size_t i = 0; i < declParams.size() && i < actualFields.size(); ++i) {
      bindGenericsFromTypePair(result, declParams[i], actualFields[i]->type, genericNameSet, env,
                               bindingConflict);
    }
  }
}

auto Codegen::wrapNominalReturnAsPointer(Type* t) -> Type* {
  if (t == nullptr) {
    return nullptr;
  }
  // A trait value is the pair of a reference and a table, passed and returned by value.
  if (t->isOneOf({BaseType::TY_PTR, BaseType::TY_TRAIT_EXISTENTIAL})) {
    return t;
  }
  if (TypeUtils::passesByPointerInAbi(t)) {
    return types.pointerTo(t, builder->getPtrTy());
  }
  return t;
}

auto Codegen::bindingEnvFromParameters(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                                       const std::vector<Parameter*>& parameters, size_t offset,
                                       const std::vector<lesma::Type*>& paramTypes,
                                       const std::vector<std::string>& genericNames,
                                       const std::vector<lesma::Type*>& explicitTypeArgs)
    -> std::unordered_map<std::string, lesma::Type*> {
  // The callee's type parameters are its own: a caller's parameter of the same name (`T` of
  // `parallelMap<T, U>` calling `spawn<T>`) must not bind them, or `spawn` was specialized for
  // the caller's `T`. Only one the arguments leave unbound falls back to the caller's.
  std::unordered_map<std::string, lesma::Type*> env = currentGenericTypes;
  std::unordered_map<std::string, lesma::Type*> shadowed;
  for (const std::string& name : genericNames) {
    if (auto it = env.find(name); it != env.end()) {
      shadowed.emplace(name, it->second);
      env.erase(it);
    }
  }
  if (!explicitTypeArgs.empty()) {
    if (explicitTypeArgs.size() != genericNames.size()) {
      throw CodegenError(
          span, "Explicit type argument count {} does not match generic parameter count {}",
          explicitTypeArgs.size(), genericNames.size());
    }
    for (size_t i = 0; i < genericNames.size(); ++i) {
      env[genericNames[i]] = explicitTypeArgs[i];
    }
  }
  std::unordered_set<std::string> genericNameSet(genericNames.begin(), genericNames.end());
  for (size_t i = 0; i < parameters.size() && (i + offset) < paramTypes.size(); ++i) {
    if (TypeExpr* declType = parameters[i]->type.get(); declType != nullptr) {
      bindGenericsFromTypePair(result, declType, paramTypes[i + offset], genericNameSet, env);
    }
  }
  for (auto& [name, type] : shadowed) {
    env.try_emplace(name, type);
  }
  return env;
}

auto Codegen::computeGenericFunctionBindingEnv(std::unique_ptr<lesma::Value>& result,
                                               const FuncDecl* node,
                                               const std::vector<lesma::Type*>& paramTypes,
                                               const std::vector<std::string>& genericNames,
                                               const std::vector<lesma::Type*>& explicitTypeArgs)
    -> std::unordered_map<std::string, lesma::Type*> {
  return bindingEnvFromParameters(result, node->getSpan(), node->getParameters(),
                                  specializationTakesSelf(node) ? 1U : 0U, paramTypes, genericNames,
                                  explicitTypeArgs);
}

auto Codegen::lowerLlvmTypes(const std::vector<lesma::Type*>& typesToLower) -> void {
  for (lesma::Type* type : typesToLower) {
    if (type != nullptr) {
      getOrCreateLlvmType(type);
    }
  }
}

auto Codegen::appendGenericBindingSuffix(llvm::SMRange span, std::string& base,
                                         const std::vector<std::string>& genericNames,
                                         const std::unordered_map<std::string, lesma::Type*>& env)
    -> void {
  for (const auto& gn : genericNames) {
    auto it = env.find(gn);
    if (it == env.end() || it->second == nullptr) {
      continue;
    }
    getOrCreateLlvmType(it->second);
    base += "|" + MangleUtils::getTypeMangledName(span, it->second);
  }
}

auto Codegen::specializationTakesSelf(const FuncDecl* node) const -> bool {
  if (selfSymbol == nullptr || node->getIsStatic()) {
    return false;
  }
  std::string key = makeResolvedCallableKey(node->getResolvedSymbol());
  if (key.empty()) {
    key = node->getName();
  }
  auto it = genericFunctions.find(key);
  return it == genericFunctions.end() || it->second != node;
}

auto Codegen::makeSpecializedFunctionSymbol(const std::string& name, const std::string& mangledName,
                                            std::vector<std::unique_ptr<Field>> fields,
                                            lesma::Type* returnType, bool varArgs,
                                            llvm::GlobalValue::LinkageTypes linkage,
                                            bool takesEnvironment)
    -> std::unique_ptr<lesma::Value> {
  std::vector<llvm::Type*> paramLLVMTypes;
  paramLLVMTypes.reserve(fields.size() + 1U);
  if (takesEnvironment) {
    paramLLVMTypes.push_back(builder->getPtrTy());
  }
  for (const auto& field : fields) {
    paramLLVMTypes.push_back(getValueLlvmType(field->type));
  }
  llvm::Type* llvmReturnType = getOrCreateLlvmType(returnType);
  if (returnType->is(BaseType::TY_FUNCTION)) {
    llvmReturnType = getFuncValuePairLlvmType(); // closures are returned as (code, env) pairs
  } else if (returnType->is(BaseType::TY_PTR) || returnType->is(BaseType::TY_CLASS)) {
    llvmReturnType = builder->getPtrTy();
  }
  auto* llvmFuncType = FunctionType::get(llvmReturnType, paramLLVMTypes, varArgs);
  auto funcType = std::make_unique<Type>(BaseType::TY_FUNCTION, llvmFuncType, std::move(fields));
  funcType->setReturnType(returnType);
  funcType->setVarArgs(varArgs);
  auto func = std::make_unique<Value>(name, cacheType(std::move(funcType)));
  func->setCategory(ValueCategory::CALLABLE_SYMBOL);
  func->setMangledName(mangledName);
  func->setLlvmValue(Function::Create(llvmFuncType, linkage, mangledName, *theModule));
  return func;
}

auto Codegen::specializeFunction(
    std::unique_ptr<lesma::Value>& result, const FuncDecl* node,
    const std::vector<lesma::Type*>& paramTypes, const std::vector<std::string>& genericNames,
    const std::vector<lesma::Type*>& explicitTypeArgs,
    const std::unordered_map<std::string, lesma::Type*>* bindingEnvHint) -> lesma::Value* {
  Value* templateSym = node->getResolvedSymbol();
  auto env = bindingEnvHint != nullptr
                 ? *bindingEnvHint
                 : computeGenericFunctionBindingEnv(result, node, paramTypes, genericNames,
                                                    explicitTypeArgs);
  SpecializationScope const specialization{*this, env};
  lowerLlvmTypes(paramTypes);
  lowerLlvmTypes(explicitTypeArgs);
  bool const takesSelf = specializationTakesSelf(node);
  std::string key = getMangledName(node->getSpan(), node->getName(), paramTypes, takesSelf);
  appendGenericBindingSuffix(node->getSpan(), key, genericNames, env);
  if (auto it = specializedFunctions.find(key); it != specializedFunctions.end()) {
    return it->second;
  }

  std::vector<std::unique_ptr<Field>> fields;
  if (takesSelf) {
    fields.push_back(std::make_unique<Field>("self", classAsPointerType(selfSymbol->getType())));
  }
  for (auto* param : node->getParameters()) {
    // Keeps the parameter's default: a specialization is called with the same arguments.
    fields.push_back(lowerParameterField(result, node->getSpan(), param));
  }
  result = node->getReturnType()->accept(*this);
  Type* returnType = wrapNominalReturnAsPointer(result->getType());
  std::vector<lesma::Type*> concreteParamTypes;
  concreteParamTypes.reserve(fields.size());
  for (const auto& field : fields) {
    getOrCreateLlvmType(field->type);
    concreteParamTypes.push_back(field->type);
  }
  getOrCreateLlvmType(returnType);
  auto mangledName =
      getMangledName(node->getSpan(), node->getName(), concreteParamTypes, takesSelf);
  appendGenericBindingSuffix(node->getSpan(), mangledName, genericNames, env);
  auto linkage = node->isExported() ? Function::ExternalLinkage : Function::PrivateLinkage;
  auto func = makeSpecializedFunctionSymbol(node->getName(), mangledName, std::move(fields),
                                            returnType, node->getVarArgs(), linkage);
  func->getType()->setVariadic(node->takesVariadic());
  if (templateSym != nullptr) {
    func->setDeclarationKind(templateSym->getDeclarationKind());
    func->setBodyScope(templateSym->getBodyScope());
  } else {
    func->setDeclarationKind(selfSymbol != nullptr ? ValueDeclarationKind::METHOD
                                                   : ValueDeclarationKind::FUNCTION);
  }
  func->setStaticMethod(node->getIsStatic());
  func->setExported(node->isExported());
  attachFunctionDebugInfo(llvm::cast<Function>(func->getLlvmValue()), node->getName(), mangledName,
                          node->getSpan(), linkage, false);
  auto* funcPtr = func.get();
  scope->insertSymbol(std::move(func));
  prototypes.emplace_back(funcPtr, node, selfSymbol);
  if (mangledName != key) {
    specializedFunctions[mangledName] = funcPtr;
  }
  specializedFunctions.emplace(std::move(key), funcPtr);
  specializationEnvs.emplace(funcPtr, std::move(env));
  return funcPtr;
}

auto Codegen::specializeLambda(std::unique_ptr<lesma::Value>& result, const LambdaExpr* node,
                               const std::vector<lesma::Type*>& paramTypes,
                               const std::vector<std::string>& genericNames,
                               const std::vector<lesma::Type*>& explicitTypeArgs,
                               const std::unordered_map<std::string, lesma::Type*>* bindingEnvHint)
    -> lesma::Value* {
  Value* templateSym = node->getResolvedSymbol();
  if (templateSym == nullptr) {
    throw CodegenError(node->getSpan(), "Generic lambda is missing its template symbol");
  }
  auto env = bindingEnvHint != nullptr
                 ? *bindingEnvHint
                 : bindingEnvFromParameters(result, node->getSpan(), node->getParameters(), 0U,
                                            paramTypes, genericNames, explicitTypeArgs);
  // Inside a specialization of a generic function or class, the lambda also sees its bindings
  // (the type of a captured `value: U`): they are part of what the specialization is.
  std::vector<std::string> enclosingNames;
  for (const auto& [name, type] : currentGenericTypes) {
    if (!llvm::is_contained(genericNames, name) && env.try_emplace(name, type).second) {
      enclosingNames.push_back(name);
    }
  }
  std::ranges::sort(enclosingNames);
  SpecializationScope const specialization{*this, env};
  lowerLlvmTypes(paramTypes);
  lowerLlvmTypes(explicitTypeArgs);
  // Also the specialization's symbol name: a lambda's name is unique, whatever its parameters.
  std::string key = templateSym->getName();
  appendGenericBindingSuffix(node->getSpan(), key, genericNames, env);
  if (!enclosingNames.empty()) {
    appendGenericBindingSuffix(node->getSpan(), key, enclosingNames, env);
  }
  // A lambda that captures is called with the environment its creation made (held by the
  // variable it initialized): one layout of it per creation site emitted, so per enclosing
  // specialization too.
  LambdaCaptureLayout captures;
  if (auto it = genericLambdaCaptures.find(templateSym); it != genericLambdaCaptures.end()) {
    captures = it->second;
    key += "|" + captures.envStructTy->getName().str();
  }
  if (auto it = specializedFunctions.find(key); it != specializedFunctions.end()) {
    return it->second;
  }

  std::vector<std::unique_ptr<Field>> fields;
  for (auto* param : node->getParameters()) {
    // Keeps the parameter's default: a specialization is called with the same arguments.
    fields.push_back(lowerParameterField(result, node->getSpan(), param));
  }
  Type* returnType = nullptr;
  if (node->getReturnType() != nullptr) {
    result = node->getReturnType()->accept(*this);
    returnType = wrapNominalReturnAsPointer(result->getType());
  } else {
    returnType = substituteTypeForSpecializationEnv(templateSym->getType()->getReturnType(), env);
  }
  bool const takesEnvironment = !captures.empty();
  auto func =
      makeSpecializedFunctionSymbol(templateSym->getName(), key, std::move(fields), returnType,
                                    false, Function::PrivateLinkage, takesEnvironment);
  func->setDeclarationKind(ValueDeclarationKind::FUNCTION);
  func->setClosureCalleeUsesEnvParameter(takesEnvironment);
  func->setBodyScope(templateSym->getBodyScope());
  auto* funcPtr = func.get();
  scope->insertSymbol(std::move(func));
  lambdaPrototypes.emplace_back(funcPtr, node);
  specializedFunctions.emplace(std::move(key), funcPtr);
  specializationEnvs.emplace(funcPtr, std::move(env));
  if (takesEnvironment) {
    specializedLambdaCaptures.emplace(funcPtr, std::move(captures));
  }
  return funcPtr;
}

auto Codegen::inferClassTypeArguments(std::unique_ptr<lesma::Value>& result, const Class* node,
                                      const std::vector<std::string>& genericNames,
                                      const std::vector<lesma::Type*>& constructorArgTypes,
                                      std::unordered_map<std::string, lesma::Type*>& env) -> void {
  std::unordered_set<std::string> genericNameSet(genericNames.begin(), genericNames.end());
  const FuncDecl* firstConstructor = nullptr;
  for (auto* method : node->getMethods()) {
    if (method->getName() != "new") {
      continue;
    }
    if (firstConstructor == nullptr) {
      firstConstructor = method;
    }
    // The overload these arguments call: its parameters bind every type parameter.
    const auto& params = method->getParameters();
    if (params.size() != constructorArgTypes.size()) {
      continue;
    }
    std::unordered_map<std::string, lesma::Type*> trialEnv = env;
    bool bindingConflict = false;
    for (size_t i = 0; i < params.size(); ++i) {
      if (TypeExpr* declType = params[i]->type.get(); declType != nullptr) {
        bindGenericsFromTypePair(result, declType, constructorArgTypes[i], genericNameSet, trialEnv,
                                 &bindingConflict);
      }
    }
    if (!bindingConflict && llvm::all_of(genericNames, [&](const std::string& gn) -> bool {
          return trialEnv.contains(gn);
        })) {
      env = std::move(trialEnv);
      return;
    }
  }
  if (firstConstructor != nullptr) {
    auto params = firstConstructor->getParameters();
    for (size_t i = 0; i < params.size() && i < constructorArgTypes.size(); ++i) {
      if (TypeExpr* declType = params[i]->type.get(); declType != nullptr) {
        bindGenericsFromTypePair(result, declType, constructorArgTypes[i], genericNameSet, env);
      }
    }
    return;
  }
  // No constructor: the synthesized one takes the fields without a default, in order.
  std::vector<VarDecl*> requiredFields;
  for (VarDecl* fd : node->getFields()) {
    if (!fd->getIsStatic() && fd->getValue() == nullptr) {
      requiredFields.push_back(fd);
    }
  }
  if (constructorArgTypes.size() != requiredFields.size()) {
    throw CodegenError(node->getSpan(),
                       "Generic class {}: expected {} constructor argument(s) for synthesized "
                       "constructor, got {}",
                       node->getIdentifier(), requiredFields.size(), constructorArgTypes.size());
  }
  for (size_t i = 0; i < requiredFields.size(); ++i) {
    if (TypeExpr* declType = requiredFields[i]->getType(); declType != nullptr) {
      bindGenericsFromTypePair(result, declType, constructorArgTypes[i], genericNameSet, env);
    }
  }
}

auto Codegen::specializeClass(std::unique_ptr<lesma::Value>& result, const Class* node,
                              const std::vector<lesma::Type*>& constructorArgTypes,
                              const std::vector<lesma::Type*>& explicitTypeArgs,
                              const std::unordered_map<std::string, lesma::Type*>* prebuiltClassEnv)
    -> lesma::Value* {
  auto genericNames = node->getGenericParams();
  std::unordered_map<std::string, lesma::Type*> env;
  if (prebuiltClassEnv != nullptr) {
    env = *prebuiltClassEnv;
    for (const auto& gn : genericNames) {
      auto it = env.find(gn);
      if (it == env.end() || it->second == nullptr) {
        throw CodegenError(
            node->getSpan(),
            "Internal error: incomplete specialization env for class {} parameter {}",
            node->getIdentifier(), gn);
      }
    }
  } else if (!explicitTypeArgs.empty()) {
    if (explicitTypeArgs.size() != genericNames.size()) {
      throw CodegenError(node->getSpan(),
                         "Explicit type argument count {} does not match generic class parameter "
                         "count {}",
                         explicitTypeArgs.size(), genericNames.size());
    }
    for (size_t i = 0; i < genericNames.size(); ++i) {
      env[genericNames[i]] = explicitTypeArgs[i];
    }
  } else {
    inferClassTypeArguments(result, node, genericNames, constructorArgTypes, env);
  }
  for (const auto& gn : genericNames) {
    if (!env.contains(gn)) {
      throw CodegenError(node->getSpan(),
                         "Generic class {} requires type arguments for all parameters; "
                         "could not infer {} from constructor",
                         node->getIdentifier(), gn);
    }
    env[gn] = classTypeArgument(env[gn]);
  }

  Value* templateSymbol = scope->lookupStruct(node->getIdentifier());
  Type* templateType = templateSymbol != nullptr ? templateSymbol->getType() : nullptr;
  std::string registryKey;
  if (templateType != nullptr && !genericNames.empty()) {
    registryKey = TypeUtils::makeSpecializedClassKey(templateType, genericNames, env);
    if (auto it = specializedClassTypesByKey.find(registryKey);
        it != specializedClassTypesByKey.end()) {
      if (llvm::all_of(env, [this](const auto& nameAndTy) -> bool {
            return isTypeFullyConcrete(nameAndTy.second);
          })) {
        return emitClassMonomorph(result, it->second, node);
      }
      if (auto symIt = specializedClassSymbolsByType.find(it->second);
          symIt != specializedClassSymbolsByType.end()) {
        return symIt->second;
      }
    }
  }

  std::string key = (alias.empty() ? "" : "&" + alias + "=>") + node->getIdentifier();
  for (const auto& gn : genericNames) {
    key += "|" + MangleUtils::getTypeMangledName(node->getSpan(), env[gn]);
  }
  if (auto it = specializedClasses.find(key); it != specializedClasses.end()) {
    return it->second;
  }

  SpecializationScope const specialization{*this, env};
  ScopeRestore const moduleScope{scope, rootScope.get()}; // see emitClassMonomorph
  lowerLlvmTypes(constructorArgTypes);
  lowerLlvmTypes(explicitTypeArgs);

  std::string concreteName = (alias.empty() ? "" : alias + "_") + node->getIdentifier();
  for (const auto& gn : genericNames) {
    concreteName += "_" + MangleUtils::getTypeMangledName(node->getSpan(), env[gn]);
  }

  std::string displayName = node->getIdentifier() + "<";
  for (size_t i = 0; i < genericNames.size(); ++i) {
    if (i > 0U) {
      displayName += ", ";
    }
    displayName += env[genericNames[i]]->toString();
  }
  displayName += ">";

  // Opaque shell first so recursive fields (e.g. Node<T> next) hit specializedClasses and a
  // concrete Type with LLVM type before we finish lowering field types / struct body.
  auto* structType = llvm::StructType::create(theModule->getContext(), concreteName);
  auto shellType =
      std::make_unique<Type>(BaseType::TY_CLASS, structType, std::vector<std::unique_ptr<Field>>{});
  shellType->setDisplayName(displayName);
  shellType->setImplTraitNames(std::vector<std::string>(node->getImplTraitNames()));
  if (templateType != nullptr) {
    shellType->setDeclarationFilePath(templateType->getDeclarationFilePath());
  }
  auto* typePtr = shellType.get();
  scope->insertType(concreteName, std::move(shellType));

  auto structSymbol = std::make_unique<Value>(concreteName, typePtr);
  structSymbol->setCategory(ValueCategory::TYPE_SYMBOL);
  structSymbol->setExported(node->isExported());
  auto* structSymbolPtr = structSymbol.get();
  scope->insertSymbol(std::move(structSymbol));
  specializedClasses.emplace(key, structSymbolPtr);
  specializedClassSymbolsByType[typePtr] = structSymbolPtr;
  specializedClassTypeEnvs[typePtr] = env;
  if (templateType != nullptr && !registryKey.empty()) {
    specializedClassTemplateOf[typePtr] = templateType;
    specializedClassTypesByKey[registryKey] = typePtr;
    TypeUtils::recordSpecialization(typePtr, templateType, genericNames, env);
  }
  codegenClassAstByType[typePtr] = node;
  codegenClassAstByDisplayName.insert({displayName, node});

  std::vector<llvm::Type*> elementLLVMTypes;
  elementLLVMTypes.push_back(builder->getPtrTy());
  // The template as the module itself sees it (the lookup above ran in the requesting scope).
  lesma::Value* moduleTemplateSymbol = scope->lookupStruct(node->getIdentifier());
  Type* moduleTemplateType =
      moduleTemplateSymbol != nullptr ? moduleTemplateSymbol->getType() : nullptr;
  if (!genericNames.empty() && moduleTemplateType != nullptr) {
    for (Field* f : moduleTemplateType->getFields()) {
      Type* ft = substituteTypeForSpecializationEnv(f->type, env);
      elementLLVMTypes.push_back(getStoredAggregateFieldLlvmType(ft));
      std::unique_ptr<Value> defaultVal;
      if (f->defaultValue != nullptr) {
        defaultVal = std::make_unique<Value>(*f->defaultValue);
      }
      typePtr->addField(std::make_unique<Field>(f->name, ft, std::move(defaultVal)));
    }
  } else {
    for (auto* field : node->getFields()) {
      if (field->getIsStatic()) {
        continue;
      }
      // A field's type is the one written, else its default's.
      result = field->getType() != nullptr ? field->getType()->accept(*this)
                                           : field->getValue()->accept(*this);
      Type* fieldType = result->getType();
      elementLLVMTypes.push_back(getStoredAggregateFieldLlvmType(fieldType));
      // The default itself is emitted from the AST where a constructor runs; the field only
      // records that it has one (see Field::defaultValue).
      auto hasDefault = field->getValue() != nullptr ? std::make_unique<Value>(fieldType) : nullptr;
      typePtr->addField(std::make_unique<Field>(field->getIdentifier()->getValue(), fieldType,
                                                std::move(hasDefault)));
    }
  }

  if (elementLLVMTypes.size() == 1U) {
    elementLLVMTypes.push_back(builder->getInt8Ty());
  }
  structType->setBody(elementLLVMTypes, /*isPacked=*/false);
  typePtr->setLlvmType(unifySharedStruct(concreteName, structType));
  if (moduleTemplateType != nullptr) {
    typePtr->setClassSuperclass(
        substituteTypeForSpecializationEnv(moduleTemplateType->getClassSuperclass(), env));
    typePtr->setClassVtableMethodOrder(moduleTemplateType->getClassVtableMethodOrder());
    typePtr->setClassHasDerivedClass(moduleTemplateType->getClassHasDerivedClass());
  }
  emitSpecializedClassMembers(result, node, typePtr, structSymbolPtr, concreteName);
  return structSymbolPtr;
}
