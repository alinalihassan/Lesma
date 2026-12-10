// Typechecker: type expressions, aliases, generics and specialization, assignability and type
// unification.
#include <algorithm>
#include <filesystem>
#include <memory>
#include <optional>
#include <sstream>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/SMLoc.h"
#include "llvm/Support/SourceMgr.h"

#include "Typechecker.h"
#include "fmt/format.h"
#include "nameof.hpp"

#include <llvm/Support/SaveAndRestore.h>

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

void Typechecker::insertGenericParamSymbols(
    SymbolTable* genericsScope, const std::vector<lesma::GenericParamDecl>& genericParams,
    const std::unordered_map<std::string, Type*>& genericTypes, const std::string& mainFilePath) {
  if (genericsScope == nullptr) {
    return;
  }
  for (const auto& param : genericParams) {
    auto it = genericTypes.find(param.name);
    if (it == genericTypes.end() || it->second == nullptr) {
      continue;
    }
    auto genericSymbol = std::make_unique<Value>(param.name, it->second);
    genericSymbol->setCategory(ValueCategory::TYPE_SYMBOL);
    genericSymbol->setDeclarationKind(ValueDeclarationKind::TYPE_PARAMETER);
    genericSymbol->setDeclarationSpan(param.span);
    genericSymbol->setDeclarationFilePath(mainFilePath);
    genericsScope->insertSymbol(std::move(genericSymbol));
  }
}

auto Typechecker::isTypeSymbolForCustomTypeName(Value const* sym) -> bool {
  return sym != nullptr && sym->getCategory() == ValueCategory::TYPE_SYMBOL;
}

auto Typechecker::templateOf(Type* type) const -> Type* { return templateOrSelf(type); }

auto Typechecker::isStdListClassType(Type* type) const -> bool {
  if (type == nullptr) {
    return false;
  }
  if (type->is(BaseType::TY_PTR) && type->getElementType() != nullptr) {
    type = type->getElementType();
  }
  if (!type->is(BaseType::TY_CLASS)) {
    return false;
  }
  const std::string& displayName = templateOf(type)->getDisplayName();
  return displayName == "list<T>" || displayName == "list";
}

auto Typechecker::isStdDictClassType(Type* type) const -> bool {
  type = pointeeOrSelf(type);
  if (type == nullptr || !type->is(BaseType::TY_CLASS)) {
    return false;
  }
  const std::string& displayName = templateOf(type)->getDisplayName();
  return displayName == "dict<K, V>" || displayName == "dict";
}

auto Typechecker::getStdListElementType(Type* type) const -> Type* {
  if (!isStdListClassType(type)) {
    return nullptr;
  }
  Type* cls = type->is(BaseType::TY_PTR) ? type->getElementType() : type;
  if (auto it = specializedTypeEnv.find(cls); it != specializedTypeEnv.end()) {
    if (auto envIt = it->second.find("T"); envIt != it->second.end()) {
      return envIt->second;
    }
  }
  return nullptr;
}

auto Typechecker::makeUnionType(std::vector<Type*> arms, const Type* like) -> Type* {
  return TypeUtils::makeUnionType(std::move(arms), like,
                                  [this](std::unique_ptr<Type> u) { return cacheType(std::move(u)); });
}

auto Typechecker::cloneFieldAs(Field* field, Type* type) -> std::unique_ptr<Field> {
  auto copy = std::make_unique<Field>(field->name, type);
  copy->setDeclarationSpan(field->getDeclarationSpan());
  copy->setDeclarationFilePath(field->getDeclarationFilePath());
  if (Value* declarationSymbol = field->getDeclarationSymbol()) {
    auto symbolCopy = std::make_unique<Value>(*declarationSymbol);
    symbolCopy->setType(type);
    symbolCopy->setUsageOrigin(declarationSymbol);
    copy->setDeclarationSymbol(std::move(symbolCopy));
  }
  return copy;
}

auto Typechecker::cloneEnumVariants(const Type* source, llvm::function_ref<Type*(Type*)> mapType)
    -> std::vector<std::unique_ptr<EnumVariant>> {
  std::vector<std::unique_ptr<EnumVariant>> copies;
  for (EnumVariant* variant : source->getEnumVariants()) {
    std::vector<Type*> payloadTypes;
    payloadTypes.reserve(variant->payloadTypes.size());
    for (Type* payload : variant->payloadTypes) {
      payloadTypes.push_back(mapType(payload));
    }
    auto copy = std::make_unique<EnumVariant>(variant->name, std::move(payloadTypes));
    copy->setDeclarationSpan(variant->getDeclarationSpan());
    copy->setDeclarationFilePath(variant->getDeclarationFilePath());
    copies.push_back(std::move(copy));
  }
  return copies;
}

auto Typechecker::copyMembersInto(Type* dest, const Type* source,
                                  llvm::function_ref<Type*(Type*)> mapType) -> void {
  auto cloneFields = [&](const auto& fields) {
    std::vector<std::unique_ptr<Field>> copies;
    for (Field* field : fields) {
      copies.push_back(cloneFieldAs(field, mapType(field->type)));
    }
    return copies;
  };
  dest->replaceFields(cloneFields(source->getFields()));
  dest->replaceStaticFields(cloneFields(source->getStaticFields()));
  dest->replaceEnumVariants(cloneEnumVariants(source, mapType));
}

auto Typechecker::materializeImportedNominalType(Type* type) -> Type* {
  const std::string& name = type->getDisplayName();
  // This module may already hold the type: the same declaration under the same name.
  auto reusable = [&](Type* candidate) -> bool {
    return candidate != nullptr && candidate->is(type->getBaseType()) &&
           candidate->getDisplayName() == name && !candidate->getDeclarationFilePath().empty() &&
           !type->getDeclarationFilePath().empty() &&
           normalizeResolvedFilesystemPath(candidate->getDeclarationFilePath()) ==
               normalizeResolvedFilesystemPath(type->getDeclarationFilePath());
  };
  if (!name.empty()) {
    Value* existing = rootScope != nullptr ? rootScope->lookupStruct(name) : nullptr;
    Type* reused =
        existing != nullptr && reusable(existing->getType()) ? existing->getType() : nullptr;
    if (reused == nullptr) {
      auto it = llvm::find_if(specializedClassTypes,
                              [&](const auto& entry) -> bool { return reusable(entry.second); });
      reused = it != specializedClassTypes.end() ? it->second : nullptr;
    }
    if (reused != nullptr) {
      importedTypeCopies[type] = reused;
      return reused;
    }
  }
  // Registered before its members are copied: they may refer back to the type.
  Type* copy = cacheType(
      std::make_unique<Type>(type->getBaseType(), nullptr, std::vector<std::unique_ptr<Field>>{}));
  importedTypeCopies[type] = copy;
  copy->setDisplayName(name);
  copy->setBuiltinStringClass(type->isBuiltinStringClass());
  copy->setGenericParams(type->getGenericParams());
  copy->setGenericParamTraitBounds(type->getGenericParamTraitBounds());
  copy->setGenericParamTraitBoundKeys(type->getGenericParamTraitBoundKeys());
  copy->setImplTraitNames(type->getImplTraitNames());
  copy->setImplTraitKeys(type->getImplTraitKeys());
  std::vector<std::vector<Type*>> implTypeArgs;
  for (const auto& args : type->getImplTraitTypeArgs()) {
    std::vector<Type*>& copied = implTypeArgs.emplace_back();
    for (Type* arg : args) {
      copied.push_back(materializeImportedType(arg));
    }
  }
  copy->setImplTraitTypeArgs(std::move(implTypeArgs));
  copy->setDeclarationSpan(type->getDeclarationSpan());
  copy->setDeclarationFilePath(type->getDeclarationFilePath());
  for (Field* field : type->getFields()) {
    copy->addField(cloneImportedField(field));
  }
  copy->replaceEnumVariants(cloneEnumVariants(
      type, [this](Type* payload) -> Type* { return materializeImportedType(payload); }));
  if (type->is(BaseType::TY_CLASS)) {
    for (Field* field : type->getStaticFields()) {
      copy->addStaticField(cloneImportedField(field));
    }
    copy->setClassSuperclass(materializeImportedType(type->getClassSuperclass()));
    copy->setClassVtableMethodOrder(type->getClassVtableMethodOrder());
    copy->setClassHasDerivedClass(type->getClassHasDerivedClass());
    copy->setClassWithoutVtableSlot(type->isClassWithoutVtableSlot());
  }
  if (auto tmplIt = specializedTypeToTemplate.find(type);
      tmplIt != specializedTypeToTemplate.end()) {
    Type* importedTemplate = tmplIt->second;
    std::unordered_map<std::string, Type*> envCopy;
    if (auto envIt = specializedTypeEnv.find(type); envIt != specializedTypeEnv.end()) {
      envCopy = materializeImportedEnv(envIt->second);
    }
    registerSpecializedClassType(copy, materializeImportedType(importedTemplate),
                                 std::move(envCopy));
  }
  return copy;
}

auto Typechecker::materializeImportedEnv(const std::unordered_map<std::string, Type*>& env)
    -> std::unordered_map<std::string, Type*> {
  std::unordered_map<std::string, Type*> copy;
  for (const auto& [name, type] : env) {
    copy[name] = materializeImportedType(type);
  }
  return copy;
}

auto Typechecker::materializeImportedType(Type* type) -> Type* {
  if (type == nullptr) {
    return nullptr;
  }
  if (auto existing = importedTypeCopies.find(type); existing != importedTypeCopies.end()) {
    return existing->second;
  }
  if (type->isNominal()) {
    return materializeImportedNominalType(type);
  }
  auto cloneFields = [&]() {
    std::vector<std::unique_ptr<Field>> fields;
    for (Field* field : type->getFields()) {
      fields.push_back(cloneImportedField(field));
    }
    return fields;
  };
  Type* copy = nullptr;
  switch (type->getBaseType()) {
  case BaseType::TY_PTR:
    copy = types.pointerTo(materializeImportedType(type->getElementType()));
    break;
  case BaseType::TY_INOUT:
    copy = types.inoutOf(materializeImportedType(type->getElementType()));
    break;
  case BaseType::TY_ARRAY:
    copy = cacheType(std::make_unique<Type>(BaseType::TY_ARRAY, nullptr,
                                            materializeImportedType(type->getElementType())));
    copy->setDisplayName(type->getDisplayName());
    break;
  case BaseType::TY_FUNCTION:
    copy = cacheType(std::make_unique<Type>(BaseType::TY_FUNCTION, nullptr, cloneFields()));
    copy->setReturnType(materializeImportedType(type->getReturnType()));
    copy->setGenericParams(type->getGenericParams());
    copy->setGenericParamTraitBounds(type->getGenericParamTraitBounds());
    copy->setGenericParamTraitBoundKeys(type->getGenericParamTraitBoundKeys());
    copy->setVarArgs(type->isVarArgs());
    copy->setVariadic(type->isVariadic());
    copy->setThrowsSpec(type->getThrowsSpec());
    break;
  case BaseType::TY_UNION: {
    std::vector<Type*> members;
    members.reserve(type->getUnionMembers().size());
    for (Type* m : type->getUnionMembers()) {
      members.push_back(materializeImportedType(m));
    }
    copy = makeUnionType(std::move(members), type);
    break;
  }
  case BaseType::TY_TUPLE:
    copy = cacheType(std::make_unique<Type>(BaseType::TY_TUPLE, nullptr, cloneFields()));
    copy->setDisplayName(type->getDisplayName());
    break;
  case BaseType::TY_GENERIC:
    copy = cacheType(std::make_unique<Type>(type->getGenericName()));
    copy->setPack(type->isPack());
    copy->setPackSpread(type->isPackSpread());
    break;
  case BaseType::TY_INT:
    copy = types.integer(static_cast<std::uint16_t>(type->getIntWidth()), type->isSigned());
    break;
  case BaseType::TY_FLOAT:
  case BaseType::TY_FLOAT32:
    copy = types.primitive(type->getBaseType());
    break;
  case BaseType::TY_TRAIT_EXISTENTIAL:
    copy = cacheType(std::make_unique<Type>(BaseType::TY_TRAIT_EXISTENTIAL, nullptr));
    copy->setDisplayName(type->getDisplayName());
    copy->setTraitKey(traitKeyOf(type));
    copy->setDeclarationSpan(type->getDeclarationSpan());
    copy->setDeclarationFilePath(type->getDeclarationFilePath());
    importedTypeCopies[type] = copy;
    registerTraitOfType(copy);
    if (auto envIt = specializedTraitExistentialEnv.find(type);
        envIt != specializedTraitExistentialEnv.end()) {
      auto envCopy = materializeImportedEnv(envIt->second);
      specializedTraitExistentialEnv[copy] = std::move(envCopy);
    }
    break;
  default:
    copy = cacheType(std::make_unique<Type>(type->getBaseType()));
    break;
  }
  importedTypeCopies[type] = copy;
  return copy;
}

auto Typechecker::cloneImportedField(Field* field) -> std::unique_ptr<Field> {
  auto fieldCopy = std::make_unique<Field>(field->name, materializeImportedType(field->type));
  fieldCopy->setDeclarationSpan(field->getDeclarationSpan());
  fieldCopy->setDeclarationFilePath(field->getDeclarationFilePath());
  if (Value* declarationSymbol = field->getDeclarationSymbol()) {
    auto symbolCopy =
        std::make_unique<Value>(declarationSymbol->getName(), materializeImportedType(field->type));
    symbolCopy->setCategory(declarationSymbol->getCategory());
    symbolCopy->setDeclarationKind(declarationSymbol->getDeclarationKind());
    symbolCopy->setDeclarationSpan(declarationSymbol->getDeclarationSpan());
    symbolCopy->setDeclarationFilePath(declarationSymbol->getDeclarationFilePath());
    symbolCopy->setMutable(declarationSymbol->getMutability());
    symbolCopy->setPrivateMember(declarationSymbol->isPrivateMember());
    if (Type* declCls = declarationSymbol->getMemberDeclaredInClass(); declCls != nullptr) {
      symbolCopy->setMemberDeclaredInClass(materializeImportedType(declCls));
    }
    symbolCopy->setUsageOrigin(declarationSymbol);
    fieldCopy->setDeclarationSymbol(std::move(symbolCopy));
  }
  return fieldCopy;
}

auto Typechecker::tryResolveNonCustomTypeExpr(const TypeExpr* node) -> Type* {
  switch (node->getType()) {
  case TokenType::INT_TYPE:
    return types.integer(64, true);
  case TokenType::INT8_TYPE:
    return types.integer(8, true);
  case TokenType::INT16_TYPE:
    return types.integer(16, true);
  case TokenType::INT32_TYPE:
    return types.integer(32, true);
  case TokenType::UINT_TYPE:
    return types.integer(64, false);
  case TokenType::UINT8_TYPE:
    return types.integer(8, false);
  case TokenType::UINT16_TYPE:
    return types.integer(16, false);
  case TokenType::UINT32_TYPE:
    return types.integer(32, false);
  case TokenType::FLOAT_TYPE:
    return types.primitive(BaseType::TY_FLOAT);
  case TokenType::FLOAT32_TYPE:
    return types.primitive(BaseType::TY_FLOAT32);
  case TokenType::BOOL_TYPE:
    return types.primitive(BaseType::TY_BOOL);
  case TokenType::STRING_TYPE:
    return types.primitive(BaseType::TY_STRING);
  case TokenType::ANY_TYPE:
    return types.primitive(BaseType::TY_ANY);
  case TokenType::VOID_TYPE:
    return types.primitive(BaseType::TY_VOID);
  case TokenType::NIL:
    return types.primitive(BaseType::TY_NULL);
  case TokenType::PTR_TYPE: {
    Type* elem = resolveType(node->getElementType());
    return elem->is(BaseType::TY_FUNCTION) ? elem : types.pointerTo(elem);
  }
  case TokenType::FUNC_TYPE: {
    Type* retType = wrapReturnTypeIfNominal(resolveType(node->getReturnType()));
    std::vector<std::unique_ptr<Field>> fields;
    for (TypeExpr* param : node->getParams()) {
      Type* paramType = resolveType(param);
      if (param->isSpread() && paramType->is(BaseType::TY_TUPLE)) {
        appendPackParameters(fields, paramType, "");
        continue;
      }
      // Class parameters are passed by pointer, as in a declared function or lambda, so
      // `func(P) -> int` accepts `func(p: P) -> int`.
      fields.push_back(std::make_unique<Field>("", wrapReturnTypeIfNominal(paramType)));
    }
    auto funcType = std::make_unique<Type>(BaseType::TY_FUNCTION, nullptr, std::move(fields));
    funcType->setReturnType(retType);
    // A bare `throws` in a type is any error: there is no body to tell more.
    funcType->setThrowsSpec(declaredThrowsSpec(node->isThrowing(), node->getThrowsType(), false));
    return cacheType(std::move(funcType));
  }
  case TokenType::TUPLE_TYPE: {
    std::vector<std::unique_ptr<Field>> fields;
    for (TypeExpr* param : node->getParams()) {
      Type* elemTy = resolveType(param);
      fields.push_back(std::make_unique<Field>("_" + std::to_string(fields.size()), elemTy));
    }
    auto tup = std::make_unique<Type>(BaseType::TY_TUPLE, nullptr, std::move(fields));
    // Without a display name, toString() spells the tuple out: `tuple<int, str>`.
    tup->setDisplayName(tup->toString());
    return cacheType(std::move(tup));
  }
  case TokenType::UNION_TYPE: {
    std::vector<Type*> flat;
    for (TypeExpr* arm : node->getParams()) {
      Type* t = resolveType(arm);
      if (t->is(BaseType::TY_UNION)) {
        llvm::append_range(flat, t->getUnionMembers());
      } else {
        flat.push_back(t);
      }
    }
    for (Type* t : flat) {
      if (t->is(BaseType::TY_ARRAY)) {
        if (!mainFileIsStdlib()) {
          throw TypeCheckError(node->getSpan(),
                               "`__buffer<…>` is not allowed as a union member outside the "
                               "standard library (use `list<…>` or another class type instead)",
                               t->toString());
        }
      } else if (t->is(BaseType::TY_GENERIC)) {
        if (!currentGenericTypes.contains(t->getGenericName())) {
          throw TypeCheckError(
              node->getSpan(),
              "Union member `{}` is not a class or primitive; only type parameters of the "
              "enclosing generic declaration may appear here",
              t->toString());
        }
      } else if (t->is(BaseType::TY_VOID) && checkingInstantiation) {
        // `T?` of `list<void>.pop()`: a program cannot write `void?`, but a type argument makes
        // it of a declaration that is already checked.
      } else if (!isSupportedUnionMemberType(t)) {
        throw TypeCheckError(
            node->getSpan(),
            "Union member type `{}` is not supported (allowed: int, float, float32, bool, enum, "
            "and class types — e.g. str, list<U>, your own classes, or enums)",
            t->toString());
      }
    }
    Type* u = makeUnionType(std::move(flat));
    if (u != nullptr && u->is(BaseType::TY_UNION)) {
      u->setDeclarationSpan(node->getSpan());
    }
    return u;
  }
  case TokenType::CUSTOM_TYPE:
    return nullptr;
  default:
    throw TypeCheckError(node->getSpan(), "Unimplemented type {}", NAMEOF_ENUM(node->getType()));
  }
}

auto Typechecker::isPlainPointee(Type* type) -> bool {
  return type != nullptr &&
         !type->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM, BaseType::TY_TRAIT_EXISTENTIAL,
                         BaseType::TY_UNION, BaseType::TY_FUNCTION, BaseType::TY_TUPLE,
                         BaseType::TY_ARRAY, BaseType::TY_VOID}) &&
         (!type->is(BaseType::TY_PTR) || type->isRawPointer());
}

auto Typechecker::resolveCustomTypeExpr(const TypeExpr* node) -> Type* {
  const std::string lookupName = node->getLookupName();
  auto notFound = [&]() -> TypeCheckError {
    return TypeCheckError(node->getSpan(),
                          "Type '{}' not found. If you meant a generic type parameter, add it "
                          "to the generic parameter list (e.g. func foo<T>(x: T) -> T).",
                          node->getName());
  };
  if (lookupName == "Pointer" && node->getTypeArgs().size() == 1U &&
      currentGenericTypes.find(lookupName) == currentGenericTypes.end()) {
    // `Pointer<T>`: a raw pointer to a `T` of plain data (C's `T *`).
    Type* element = resolveType(node->getTypeArgs()[0]);
    if (!isPlainPointee(element)) {
      throw TypeCheckError(node->getSpan(),
                           "`Pointer<T>` points at plain data (a number, a `bool`, a `cstr` or "
                           "another pointer), got {}",
                           element != nullptr ? element->toString() : "nothing");
    }
    return types.pointerTo(element);
  }
  auto genericIt = currentGenericTypes.find(lookupName);
  if (genericIt != currentGenericTypes.end()) {
    if (Value* genericSymbol = scope->lookup(lookupName)) {
      node->setResolvedSymbol(genericSymbol);
    }
    return genericIt->second;
  }
  if (auto boundIt = boundTypeParameters.find(lookupName); boundIt != boundTypeParameters.end()) {
    return boundIt->second;
  }
  std::vector<Type*> explicitTypeArgs;
  for (TypeExpr* typeArg : node->getTypeArgs()) {
    explicitTypeArgs.push_back(resolveType(typeArg));
  }
  if (lookupName == "__buffer") {
    if (explicitTypeArgs.size() != 1U) {
      throw TypeCheckError(node->getSpan(), "__buffer<T> expects exactly one type argument");
    }
    return types.arrayOf(explicitTypeArgs.front());
  }
  // `module.Type` names a type exported by the module imported as `module`.
  std::string moduleAlias;
  std::string memberName = lookupName;
  if (auto const dot = lookupName.find('.'); dot != std::string::npos) {
    moduleAlias = lookupName.substr(0, dot);
    memberName = lookupName.substr(dot + 1U);
  }
  Type* typ = nullptr;
  Value* sym = nullptr;
  bool resolvedFromImport = false;
  if (!moduleAlias.empty()) {
    resolveQualifiedTypeName(node, moduleAlias, memberName, typ, sym);
    resolvedFromImport = true;
  } else {
    typ = scope->lookupType(lookupName);
    sym = scope->lookupStruct(lookupName);
  }
  if (sym != nullptr && !isTypeSymbolForCustomTypeName(sym)) {
    // lookupStruct also matches a value whose type is spelled `lookupName` (`let r = Box(1)`),
    // which would hide an imported `Box`.
    sym = nullptr;
  }
  if (moduleAlias.empty() && ((typ == nullptr && sym == nullptr) ||
                              (sym != nullptr && sym->getType()->is(BaseType::TY_IMPORT)))) {
    auto importedIt = importedNameToSource.find(lookupName);
    if (importedIt != importedNameToSource.end()) {
      SymbolTable* importScope = getOrTypecheckImport(importedIt->second.first);
      if (importScope != nullptr) {
        sym = importScope->lookupStruct(importedIt->second.second);
        if (sym == nullptr) {
          sym = importScope->lookup(importedIt->second.second);
        }
        typ = importScope->lookupType(importedIt->second.second);
        resolvedFromImport = true;
      }
    }
  }
  if (typ == nullptr && sym == nullptr) {
    throw notFound();
  }
  if (resolvedFromImport) {
    if (Value* localImportSym =
            scope->lookupImportModuleSymbol(moduleAlias.empty() ? lookupName : moduleAlias);
        localImportSym != nullptr) {
      markValueRead(localImportSym);
    }
  }
  if (sym == nullptr && moduleAlias.empty()) {
    sym = scope->lookup(lookupName);
  }
  if (sym != nullptr && !isTypeSymbolForCustomTypeName(sym)) {
    sym = nullptr;
  }
  if (sym != nullptr && sym->getDeclarationKind() == ValueDeclarationKind::TYPE) {
    if (!explicitTypeArgs.empty()) {
      throw TypeCheckError(node->getSpan(), "Type alias {} is not generic", lookupName);
    }
    // An alias that is already resolved, or one declared further down.
    Type* aliasType = sym->getType();
    if (aliasType == nullptr || aliasType->is(BaseType::TY_INVALID)) {
      aliasType = resolveTypeAlias(lookupName, node->getSpan());
    } else if (resolvedFromImport) {
      aliasType = materializeImportedType(aliasType);
    }
    if (aliasType != nullptr) {
      node->setResolvedSymbol(sym);
      return aliasType;
    }
  }
  if (typ == nullptr && sym == nullptr) {
    throw notFound();
  }
  node->setResolvedSymbol(sym);
  Type* resolvedType = typ != nullptr ? typ : sym->getType();
  if (resolvedFromImport) {
    resolvedType = materializeImportedType(resolvedType);
  }
  if (explicitTypeArgs.empty()) {
    return resolvedType;
  }
  if (resolvedType != nullptr && resolvedType->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
    const TraitDecl* const trait = registeredTrait(traitKeyOf(resolvedType));
    if (trait == nullptr) {
      throw TypeCheckError(node->getSpan(), "Unknown trait '{}'", lookupName);
    }
    const auto& traitGen = trait->getGenericParamDecls();
    if (traitGen.size() != explicitTypeArgs.size()) {
      throw TypeCheckError(node->getSpan(), "Trait {} expects {} type argument(s), got {}",
                           lookupName, traitGen.size(), explicitTypeArgs.size());
    }
    return getOrCreateSpecializedTraitExistentialType(resolvedType, lookupName,
                                                      trait->getGenericParams(), explicitTypeArgs);
  }
  if (resolvedType == nullptr || !resolvedType->isNominal()) {
    throw TypeCheckError(node->getSpan(), "Type {} is not a generic nominal type", node->getName());
  }
  Type* classTemplate = templateOf(resolvedType);
  const auto& genericParamNames = classTemplate->getGenericParams();
  if (genericParamNames.size() != explicitTypeArgs.size()) {
    throw TypeCheckError(node->getSpan(), "Generic type {} expects {} type arguments, got {}",
                         node->getName(), genericParamNames.size(), explicitTypeArgs.size());
  }
  std::unordered_map<std::string, Type*> env;
  for (size_t i = 0; i < genericParamNames.size(); ++i) {
    env[genericParamNames[i]] = explicitTypeArgs[i];
  }
  verifyTypeArgumentBounds(classTemplate, env, node->getSpan());
  return getOrCreateSpecializedClassType(classTemplate, genericParamNames, env);
}

auto Typechecker::resolveQualifiedTypeName(const TypeExpr* node, const std::string& moduleAlias,
                                           const std::string& memberName, Type*& typ, Value*& sym)
    -> void {
  auto pathIt = importAliasToPath.find(moduleAlias);
  if (pathIt == importAliasToPath.end()) {
    throw TypeCheckError(node->getSpan(), "Type '{}': `{}` is not an imported module",
                         node->getName(), moduleAlias);
  }
  SymbolTable* importScope = getOrTypecheckImport(pathIt->second);
  if (importScope == nullptr) {
    throw TypeCheckError(node->getSpan(), "Type '{}': module `{}` could not be loaded",
                         node->getName(), moduleAlias);
  }
  sym = importScope->lookupStruct(memberName);
  if (sym == nullptr || !isTypeSymbolForCustomTypeName(sym)) {
    sym = importScope->lookup(memberName);
  }
  if (sym != nullptr && !isTypeSymbolForCustomTypeName(sym)) {
    sym = nullptr;
  }
  typ = importScope->lookupType(memberName);
  if (sym == nullptr && typ == nullptr) {
    throw TypeCheckError(node->getSpan(), "Type '{}' not found: module `{}` has no type `{}`",
                         node->getName(), moduleAlias, memberName);
  }
  if (sym != nullptr && !sym->isExported()) {
    throw TypeCheckError(node->getSpan(), "Type '{}' is not exported by module `{}`", memberName,
                         moduleAlias);
  }
  markImportNameStubUsedForQualifiedAccess(pathIt->second, memberName);
}

auto Typechecker::resolveTypeAlias(const std::string& aliasName, llvm::SMRange span) -> Type* {
  auto aliasIt = typeAliasRegistry.find(aliasName);
  if (aliasIt == typeAliasRegistry.end()) {
    return nullptr;
  }
  Value* aliasSymbol = scope->lookup(aliasName);
  if (typeAliasesResolving.contains(aliasName)) {
    recursiveTypeAliases.insert(aliasName);
    if (aliasSymbol != nullptr && aliasSymbol->getType() != nullptr) {
      return aliasSymbol->getType();
    }
    throw TypeCheckError(span, "Recursive type alias '{}' could not be initialized", aliasName);
  }
  if (aliasSymbol != nullptr && aliasSymbol->getType() != nullptr &&
      !aliasSymbol->getType()->is(BaseType::TY_INVALID)) {
    return aliasSymbol->getType();
  }
  typeAliasesResolving.insert(aliasName);
  Type* resolvedType = resolveType(aliasIt->second->getAliasedType());
  typeAliasesResolving.erase(aliasName);
  if (recursiveTypeAliases.contains(aliasName)) {
    resolvedType = finalizeRecursiveTypeAlias(
        aliasSymbol != nullptr ? aliasSymbol->getType() : nullptr, resolvedType, aliasName);
  }
  if (aliasSymbol != nullptr) {
    aliasSymbol->setType(resolvedType);
    aliasIt->second->setResolvedSymbol(aliasSymbol);
  }
  return resolvedType;
}

auto Typechecker::finalizeRecursiveTypeAlias(Type* aliasStub, Type* resolvedType,
                                             const std::string& aliasName) -> Type* {
  if (aliasStub == nullptr || resolvedType == nullptr || aliasStub == resolvedType) {
    return aliasStub != nullptr ? aliasStub : resolvedType;
  }
  aliasStub->setBaseType(resolvedType->getBaseType());
  aliasStub->setElementType(resolvedType->getElementType());
  aliasStub->setReturnType(resolvedType->getReturnType());
  aliasStub->setGenericName(resolvedType->getGenericName());
  aliasStub->setPack(resolvedType->isPack());
  aliasStub->setPackSpread(resolvedType->isPackSpread());
  aliasStub->setGenericParams(resolvedType->getGenericParams());
  aliasStub->setGenericParamTraitBounds(resolvedType->getGenericParamTraitBounds());
  aliasStub->setGenericParamTraitBoundKeys(resolvedType->getGenericParamTraitBoundKeys());
  aliasStub->setImplTraitNames(resolvedType->getImplTraitNames());
  aliasStub->setImplTraitKeys(resolvedType->getImplTraitKeys());
  aliasStub->setTraitKey(resolvedType->getTraitKey());
  aliasStub->setImplTraitTypeArgs(resolvedType->getImplTraitTypeArgs());
  aliasStub->setClassSuperclass(resolvedType->getClassSuperclass());
  aliasStub->setClassHasDerivedClass(resolvedType->getClassHasDerivedClass());
  aliasStub->setClassWithoutVtableSlot(resolvedType->isClassWithoutVtableSlot());
  aliasStub->setBuiltinStringClass(resolvedType->isBuiltinStringClass());
  aliasStub->setClassVtableMethodOrder(resolvedType->getClassVtableMethodOrder());
  copyMembersInto(aliasStub, resolvedType, [](Type* type) -> Type* { return type; });
  aliasStub->setVarArgs(resolvedType->isVarArgs());
  aliasStub->setSigned(resolvedType->isSigned());
  aliasStub->setIntWidth(static_cast<std::uint16_t>(resolvedType->getIntWidth()));
  aliasStub->setUnionMembers(resolvedType->getUnionMembers());
  aliasStub->setDeclarationSpan(resolvedType->getDeclarationSpan());
  aliasStub->setDeclarationFilePath(resolvedType->getDeclarationFilePath());
  aliasStub->setDisplayName(aliasName);
  return aliasStub;
}

auto Typechecker::adoptSpecializations(Type* type, llvm::SmallPtrSetImpl<const Type*>& seen)
    -> void {
  if (type == nullptr || !seen.insert(type).second) {
    return;
  }
  if (Type* tmpl = type->getSpecializationTemplate();
      tmpl != nullptr && !specializedTypeToTemplate.contains(type)) {
    specializedTypeToTemplate[type] = tmpl;
    (void) specializationEnvOf(type); // records its type arguments by name
  }
  if (type->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM}) && moduleScopeOf) {
    const std::string& home = templateOrSelf(type)->getDeclarationFilePath();
    SymbolTable* const homeScope =
        home.empty() || home == mainFilePath ? nullptr : moduleScopeOf(home);
    if (homeScope != nullptr && !llvm::is_contained(typeArgumentScopes, homeScope)) {
      typeArgumentScopes.push_back(homeScope);
    }
  }
  adoptSpecializations(type->getElementType(), seen);
  adoptSpecializations(type->getReturnType(), seen);
  for (Type* argument : type->getSpecializationArgs()) {
    adoptSpecializations(argument, seen);
  }
  if (type->is(BaseType::TY_UNION)) {
    for (Type* member : type->getUnionMembers()) {
      adoptSpecializations(member, seen);
    }
  }
  if (type->is(BaseType::TY_ENUM)) {
    for (const EnumVariant* variant : type->getEnumVariants()) {
      for (Type* payload : variant->payloadTypes) {
        adoptSpecializations(payload, seen);
      }
    }
  }
  if (type->isOneOf({BaseType::TY_CLASS, BaseType::TY_TUPLE, BaseType::TY_FUNCTION})) {
    for (Field* field : type->getFields()) {
      adoptSpecializations(field->type, seen);
    }
  }
  if (type->is(BaseType::TY_CLASS)) {
    adoptSpecializations(type->getClassSuperclass(), seen);
  }
}

template <typename Body>
auto Typechecker::checkWithBoundTypeParameters(
    Type* owner, bool declaresSelf, llvm::SMRange span,
    const std::unordered_map<std::string, Type*>& bindings, std::string& error, Body&& body)
    -> bool {
  SymbolTable* const outer = moduleScope != nullptr ? moduleScope : rootScope.get();
  llvm::SaveAndRestore<SymbolTable*> const savedScope(scope, outer->createChildBlock());
  llvm::SaveAndRestore<decltype(currentGenericTypes)> const savedGenerics(currentGenericTypes, {});
  llvm::SaveAndRestore<decltype(currentGenericParamTraitBounds)> const savedBounds(
      currentGenericParamTraitBounds, {});
  llvm::SaveAndRestore<Type*> const savedClass(currentClassType, nullptr);
  llvm::SaveAndRestore<Type*> const savedEnum(currentEnumType, nullptr);
  llvm::SaveAndRestore<SymbolTable*> const savedInsertScope(currentMethodInsertScope, outer);
  llvm::SaveAndRestore<Value*> const savedFunction(currentFunction, nullptr);
  llvm::SaveAndRestore<decltype(functionScopeStack)> const savedFunctionScopes(functionScopeStack,
                                                                               {});
  llvm::SaveAndRestore<bool> const savedTopLevel(inTopLevel, true);
  llvm::SaveAndRestore<unsigned> const savedUnsafe(unsafeDepth, 0U);
  llvm::SaveAndRestore<bool> const savedPass(declarationPass, false);
  llvm::SaveAndRestore<bool> const savedChecking(checkingInstantiation, true);
  llvm::SaveAndRestore<const SymbolTable::TraitBoundJudge*> const judging(
      SymbolTable::traitBoundJudge, &traitBoundJudge);
  llvm::SaveAndRestore<decltype(boundTypeParameters)> const savedBound(boundTypeParameters,
                                                                       bindings);
  llvm::SaveAndRestore<std::vector<SymbolTable*>> const savedScopes(typeArgumentScopes, {});
  // The template's check decided what its errors are and whether its `catch`es take them all.
  llvm::SaveAndRestore<decltype(inferredThrows)> const savedInferred(inferredThrows, {});
  llvm::SaveAndRestore<decltype(declaredThrowsChecks)> const savedDeclared(declaredThrowsChecks,
                                                                           {});
  llvm::SaveAndRestore<decltype(catchChecks)> const savedCatches(catchChecks, {});
  llvm::SaveAndRestore<decltype(implementationThrowsChecks)> const savedImplementations(
      implementationThrowsChecks, {});
  // Errors of the body are collected here: they say these types do not fit the template, which
  // only matters if the program calls the instantiation. Its warnings were the template's.
  std::vector<AnalysisDiagnostic> diagnostics;
  llvm::SaveAndRestore<std::vector<AnalysisDiagnostic>*> const savedDiagnostics(warningDiagnostics,
                                                                                &diagnostics);
  // The types come from the module that uses the instantiation: what they specialize is
  // recorded for this module's lookups too.
  llvm::SmallPtrSet<const Type*, 16> adopted;
  adoptSpecializations(owner, adopted);
  for (const auto& [name, type] : bindings) {
    adoptSpecializations(type, adopted);
  }
  for (const auto& [name, type] : bindings) {
    auto bound = std::make_unique<Value>(name, type);
    bound->setCategory(ValueCategory::TYPE_SYMBOL);
    bound->setDeclarationKind(ValueDeclarationKind::TYPE);
    scope->insertSymbol(std::move(bound));
  }
  Type* const ownerNominal = pointeeOrSelf(owner);
  if (ownerNominal != nullptr && ownerNominal->is(BaseType::TY_ENUM)) {
    currentEnumType = ownerNominal;
  } else if (ownerNominal != nullptr) {
    currentClassType = ownerNominal;
  }
  if (ownerNominal != nullptr && declaresSelf) {
    scope->insertSymbol(makeSymbol(
        "self", currentClassType != nullptr ? types.pointerTo(ownerNominal) : ownerNominal,
        ValueCategory::ADDRESSABLE_STORAGE, ValueDeclarationKind::PARAMETER, span));
  }
  try {
    body();
  } catch (const TypeCheckError& err) {
    instantiating = nullptr;
    error = err.what();
    return false;
  }
  for (const AnalysisDiagnostic& diagnostic : diagnostics) {
    if (diagnostic.severity == AnalysisDiagnosticSeverity::Error) {
      error = diagnostic.message;
      return false;
    }
  }
  return true;
}

auto Typechecker::checkInstantiation(const FuncDecl* node, Type* owner,
                                     const std::unordered_map<std::string, Type*>& bindings,
                                     std::string& error) -> Value* {
  FunctionInstantiation instantiation;
  bool const checked = checkWithBoundTypeParameters(
      owner, !node->getIsStatic(), node->getNameSpan(), bindings, error, [&] {
        instantiating = &instantiation;
        visit(node);
      });
  return checked ? instantiation.symbol : nullptr;
}

auto Typechecker::checkLambdaInstantiation(const LambdaExpr* node,
                                           const std::unordered_map<std::string, Type*>& bindings,
                                           std::string& error) -> Value* {
  auto found = genericLambdaContexts.find(node);
  if (found == genericLambdaContexts.end()) {
    error = "the lambda was not checked as a generic one";
    return nullptr;
  }
  GenericLambdaContext const context = found->second; // copied: the check may record others
  std::unordered_map<std::string, Type*> bound = context.boundTypeParameters;
  for (const auto& [name, type] : bindings) {
    bound[name] = type;
  }
  llvm::SaveAndRestore<SymbolTable*> const savedScope(scope, context.scope);
  llvm::SaveAndRestore<Value*> const savedFunction(currentFunction, context.function);
  llvm::SaveAndRestore<decltype(functionScopeStack)> const savedFunctionScopes(
      functionScopeStack, context.functionScopes);
  llvm::SaveAndRestore<decltype(lambdaStack)> const savedLambdas(lambdaStack, context.lambdas);
  llvm::SaveAndRestore<bool> const savedTopLevel(inTopLevel, context.inTopLevel);
  llvm::SaveAndRestore<unsigned> const savedUnsafe(unsafeDepth, context.unsafeDepth);
  llvm::SaveAndRestore<Type*> const savedClass(currentClassType, context.classType);
  llvm::SaveAndRestore<Type*> const savedEnum(currentEnumType, context.enumType);
  llvm::SaveAndRestore<decltype(currentGenericTypes)> const savedGenerics(currentGenericTypes,
                                                                          context.genericTypes);
  llvm::SaveAndRestore<decltype(currentGenericParamTraitBounds)> const savedBounds(
      currentGenericParamTraitBounds, context.traitBounds);
  llvm::SaveAndRestore<decltype(boundTypeParameters)> const savedBound(boundTypeParameters, bound);
  llvm::SaveAndRestore<bool> const savedPass(declarationPass, false);
  llvm::SaveAndRestore<bool> const savedChecking(checkingInstantiation, true);
  llvm::SaveAndRestore<const SymbolTable::TraitBoundJudge*> const judging(
      SymbolTable::traitBoundJudge, &traitBoundJudge);
  llvm::SaveAndRestore<const LambdaExpr*> const savedLambda(instantiatingLambda, node);
  llvm::SaveAndRestore<std::vector<SymbolTable*>> const savedScopes(typeArgumentScopes, {});
  llvm::SaveAndRestore<decltype(inferredThrows)> const savedInferred(inferredThrows, {});
  llvm::SaveAndRestore<decltype(declaredThrowsChecks)> const savedDeclared(declaredThrowsChecks,
                                                                           {});
  llvm::SaveAndRestore<decltype(catchChecks)> const savedCatches(catchChecks, {});
  std::vector<AnalysisDiagnostic> diagnostics;
  llvm::SaveAndRestore<std::vector<AnalysisDiagnostic>*> const savedDiagnostics(warningDiagnostics,
                                                                                &diagnostics);
  llvm::SmallPtrSet<const Type*, 16> adopted;
  for (const auto& [name, type] : bound) {
    adoptSpecializations(type, adopted);
  }
  try {
    (void) evalExpr(node);
  } catch (const TypeCheckError& err) {
    error = err.what();
    return nullptr;
  }
  for (const AnalysisDiagnostic& diagnostic : diagnostics) {
    if (diagnostic.severity == AnalysisDiagnosticSeverity::Error) {
      error = diagnostic.message;
      return nullptr;
    }
  }
  return node->getResolvedSymbol();
}

auto Typechecker::checkFieldDefaults(const Class* node, Type* owner,
                                     const std::unordered_map<std::string, Type*>& bindings,
                                     std::string& error) -> bool {
  Type* const cls = pointeeOrSelf(owner);
  return checkWithBoundTypeParameters(owner, true, node->getNameSpan(), bindings, error, [&] {
    for (VarDecl* field : node->getFields()) {
      if (field->getIsStatic() || field->getValue() == nullptr ||
          field->getIdentifier() == nullptr) {
        continue;
      }
      Field* const declared = TypeUtils::findFieldInFields(cls, field->getIdentifier()->getValue());
      (void) visitExprWithExpectedType(field->getValue(),
                                       declared != nullptr ? declared->type : nullptr);
    }
  });
}

auto Typechecker::substituteInType(Type* t, const std::unordered_map<std::string, Type*>& env)
    -> Type* {
  ActiveTypes active;
  return substituteInType(t, env, active);
}

auto Typechecker::substitutedSpecializationEnv(Type* t,
                                               const std::vector<std::string>& genericParamNames,
                                               const std::unordered_map<std::string, Type*>& env,
                                               llvm::SmallPtrSetImpl<Type const*>& active)
    -> std::optional<std::unordered_map<std::string, Type*>> {
  const std::unordered_map<std::string, Type*>* ownArgs = nullptr;
  if (specializedTypeToTemplate.contains(t)) {
    if (auto envIt = specializedTypeEnv.find(t); envIt != specializedTypeEnv.end()) {
      ownArgs = &envIt->second;
    }
  }
  std::unordered_map<std::string, Type*> nominalEnv;
  for (const auto& name : genericParamNames) {
    // A specialization's own arguments are substituted; only the template itself (`self` inside
    // `class C<T>`) takes the env by parameter name. Otherwise `dict<K, int>` in `class L<K, V>`
    // would pick up L's V.
    if (ownArgs != nullptr && ownArgs->contains(name)) {
      nominalEnv[name] = substituteInType(ownArgs->at(name), env, active);
    } else if (auto it = env.find(name); it != env.end()) {
      nominalEnv[name] = it->second;
    } else {
      return std::nullopt;
    }
  }
  return nominalEnv;
}

auto Typechecker::tryReuseActiveSpecializedNominalType(
    Type* t, const std::unordered_map<std::string, Type*>& env,
    llvm::SmallPtrSetImpl<Type const*>& active) -> Type* {
  if (t == nullptr || !active.contains(t) || !t->isNominal()) {
    return nullptr;
  }
  Type* nominalTemplate = templateOf(t);
  const auto& genericParamNames = nominalTemplate->getGenericParams();
  if (genericParamNames.empty()) {
    return nullptr;
  }
  auto nominalEnv = substitutedSpecializationEnv(t, genericParamNames, env, active);
  if (!nominalEnv.has_value()) {
    return nullptr;
  }
  auto it = specializedClassTypes.find(
      TypeUtils::makeSpecializedClassKey(nominalTemplate, genericParamNames, *nominalEnv));
  return it != specializedClassTypes.end() ? it->second : nullptr;
}

auto Typechecker::substituteInType(Type* t, const std::unordered_map<std::string, Type*>& env,
                                   llvm::SmallPtrSetImpl<Type const*>& active) -> Type* {
  return TypeUtils::substituteType(
      t, env,
      TypeUtils::TypeSubstituteHooks{
          .cacheType = [this](std::unique_ptr<Type> ty) { return cacheType(std::move(ty)); },
          .pointerTo = [this](Type* elem) { return types.pointerTo(elem); },
          .wrapNominalReturn = [this](Type* ty) { return wrapReturnTypeIfNominal(ty); },
          .onActiveNominalReuse =
              [this](Type* ty, const std::unordered_map<std::string, Type*>& subEnv,
                     llvm::SmallPtrSetImpl<Type const*>& act) {
                return tryReuseActiveSpecializedNominalType(ty, subEnv, act);
              },
          .onTraitExistential = [this](Type* ty,
                                       const std::unordered_map<std::string, Type*>& subEnv,
                                       llvm::SmallPtrSetImpl<Type const*>& act) -> Type* {
            if (ty->getSpecializationTemplate() == nullptr) {
              return ty;
            }
            std::string const baseName = traitExistentialBaseName(ty->getDisplayName());
            const TraitDecl* const trait = registeredTrait(traitKeyOf(ty));
            if (trait == nullptr) {
              return ty;
            }
            std::vector<Type*> args;
            bool changed = false;
            for (Type* arg : ty->getSpecializationArgs()) {
              args.push_back(substituteInType(arg, subEnv, act));
              changed = changed || args.back() != arg;
            }
            return changed
                       ? getOrCreateSpecializedTraitExistentialType(ty->getSpecializationTemplate(),
                                                                    baseName,
                                                                    trait->getGenericParams(), args)
                       : ty;
          },
          .onNominal = [this](Type* ty, const std::unordered_map<std::string, Type*>& subEnv,
                              llvm::SmallPtrSetImpl<Type const*>& act) -> Type* {
            Type* nominalTemplate = templateOf(ty);
            const auto& genericParamNames = nominalTemplate->getGenericParams();
            if (!genericParamNames.empty()) {
              if (auto nominalEnv =
                      substitutedSpecializationEnv(ty, genericParamNames, subEnv, act)) {
                return getOrCreateSpecializedClassType(nominalTemplate, genericParamNames,
                                                       *nominalEnv);
              }
            }
            return ty;
          },
          .appendPackFields =
              [this](std::vector<std::unique_ptr<Field>>& fields, Type* tuple,
                     const std::string& packName) {
                appendPackParameters(fields, tuple, packName);
              },
          .substituteThrows =
              [](const std::shared_ptr<ThrowsSpec>& spec,
                 const std::unordered_map<std::string, Type*>& subEnv) {
                return substituteThrowsSpec(spec, subEnv);
              },
      },
      active);
}

auto Typechecker::typeUsesClassTypeParameter(
    Type* t, const std::unordered_set<std::string>& classParamNames) const -> bool {
  std::unordered_set<Type*> visitedNominalClasses;
  return typeUsesClassTypeParameter(t, classParamNames, visitedNominalClasses);
}

auto Typechecker::typeUsesClassTypeParameter(Type* t,
                                             const std::unordered_set<std::string>& classParamNames,
                                             std::unordered_set<Type*>& visitedNominalClasses) const
    -> bool {
  if (t == nullptr) {
    return false;
  }
  auto uses = [&](Type* inner) -> bool {
    return typeUsesClassTypeParameter(inner, classParamNames, visitedNominalClasses);
  };
  auto anyArgUses = [&](const std::unordered_map<std::string, Type*>& typeArgs) -> bool {
    return llvm::any_of(typeArgs, [&](const auto& arg) -> bool { return uses(arg.second); });
  };
  switch (t->getBaseType()) {
  case BaseType::TY_GENERIC:
    return classParamNames.contains(t->getGenericName());
  case BaseType::TY_PTR:
  case BaseType::TY_ARRAY:
  case BaseType::TY_INOUT:
    return uses(t->getElementType());
  case BaseType::TY_FUNCTION:
  case BaseType::TY_TUPLE:
    return llvm::any_of(t->getFields(), [&](Field* field) -> bool { return uses(field->type); }) ||
           uses(t->getReturnType());
  case BaseType::TY_UNION:
    return llvm::any_of(t->getUnionMembers(), uses);
  case BaseType::TY_CLASS: {
    auto envIt = specializedTypeEnv.find(t);
    if (envIt == specializedTypeEnv.end()) {
      // Unspecialized generic class template (declaration type) is not in specializedTypeEnv;
      // treat it as using type parameters for static-field / similar restrictions.
      return !templateOf(t)->getGenericParams().empty();
    }
    if (!visitedNominalClasses.insert(t).second) {
      return false;
    }
    const bool found = anyArgUses(envIt->second);
    visitedNominalClasses.erase(t);
    return found;
  }
  case BaseType::TY_TRAIT_EXISTENTIAL: {
    auto it = specializedTraitExistentialEnv.find(t);
    return it != specializedTraitExistentialEnv.end() && anyArgUses(it->second);
  }
  default:
    return false;
  }
}

auto Typechecker::inferGenericBindings(Type* pattern, Type* actual,
                                       std::unordered_map<std::string, Type*>& bindings,
                                       llvm::SMRange span) -> void {
  ActiveTypePairs activePairs;
  inferGenericBindings(pattern, actual, bindings, span, activePairs);
}

auto Typechecker::inferGenericBindingsFromExpected(Type* pattern, Type* expected,
                                                   std::unordered_map<std::string, Type*>& bindings,
                                                   llvm::SMRange span) -> void {
  if (pattern == nullptr || expected == nullptr) {
    return;
  }
  std::unordered_map<std::string, Type*> hinted;
  try {
    inferGenericBindings(pattern, expected, hinted, span);
  } catch (const TypeCheckError&) {
    return;
  }
  for (const auto& [name, hint] : hinted) {
    auto [it, inserted] = bindings.try_emplace(name, hint);
    if (!inserted && hint != nullptr && it->second != nullptr && !it->second->isEqual(hint) &&
        isLosslesslyAssignableTo(it->second, hint)) {
      it->second = hint;
    }
  }
}

auto Typechecker::bindInferredGeneric(std::unordered_map<std::string, Type*>& bindings,
                                      const std::string& genericName, Type* actual,
                                      llvm::SMRange span) -> void {
  auto [it, inserted] = bindings.try_emplace(genericName, actual);
  if (inserted || actual->isEqual(it->second) || isLosslesslyAssignableTo(actual, it->second)) {
    return;
  }
  if (!isLosslesslyAssignableTo(it->second, actual)) {
    throw TypeCheckError(span, "Conflicting inferred types for generic parameter {}: {} and {}",
                         genericName, it->second->toString(), actual->toString());
  }
  it->second = actual;
}

auto Typechecker::inferGenericBindings(Type* pattern, Type* actual,
                                       std::unordered_map<std::string, Type*>& bindings,
                                       llvm::SMRange span, ActiveTypePairs& activePairs) -> void {
  if (pattern == nullptr || actual == nullptr) {
    return;
  }
  const auto pairKey = std::pair<Type*, Type*>(pattern, actual);
  if (llvm::is_contained(activePairs, pairKey)) {
    return;
  }
  activePairs.push_back(pairKey);
  auto const popPair = llvm::scope_exit([&activePairs]() -> void { activePairs.pop_back(); });
  auto infer = [&](Type* innerPattern, Type* innerActual) -> void {
    inferGenericBindings(innerPattern, innerActual, bindings, span, activePairs);
  };
  if (pattern->is(BaseType::TY_GENERIC)) {
    // Class-typed arguments use pointer types at the call/overload boundary (`*U`) while generic
    // bindings and class specializations use the nominal class type `U`. Bind the parameter to
    // the pointee so inference matches `specializedTypeEnv` and method signatures written as `K`.
    Type* const pointee = actual->is(BaseType::TY_PTR) ? actual->getElementType() : nullptr;
    bindInferredGeneric(bindings, pattern->getGenericName(),
                        pointee != nullptr && pointee->isNominal() ? pointee : actual, span);
    return;
  }
  if (pattern->is(BaseType::TY_UNION) && actual->is(BaseType::TY_UNION)) {
    const auto& pmem = pattern->getUnionMembers();
    const auto& amem = actual->getUnionMembers();
    if (pmem.size() != amem.size()) {
      return;
    }
    // The members written without a type parameter pair with their equals first; one written
    // with a type parameter (`T` of `T | null`) binds to a member that is left.
    auto mentionsParameter = [](Type* member) {
      return TypeUtils::typeContainsGeneric(member,
                                            TypeUtils::GenericCheckMode::SpecializationArgsOnly);
    };
    std::vector<size_t> order;
    for (size_t i = 0; i < pmem.size(); ++i) {
      if (!mentionsParameter(pmem[i])) {
        order.push_back(i);
      }
    }
    for (size_t i = 0; i < pmem.size(); ++i) {
      if (mentionsParameter(pmem[i])) {
        order.push_back(i);
      }
    }
    std::vector<bool> used(amem.size(), false);
    auto tryInfer = [&](auto&& self, size_t at,
                        const std::unordered_map<std::string, Type*>& acc) -> bool {
      if (at == order.size()) {
        for (const auto& [name, type] : acc) {
          bindInferredGeneric(bindings, name, type, span);
        }
        return true;
      }
      size_t const fi = order[at];
      for (size_t aj = 0; aj < amem.size(); ++aj) {
        if (used[aj] || !(pmem[fi]->isEqual(amem[aj]) || mentionsParameter(pmem[fi]))) {
          continue;
        }
        auto probe = acc;
        try {
          inferGenericBindings(pmem[fi], amem[aj], probe, span, activePairs);
        } catch (const TypeCheckError&) {
          continue;
        }
        used[aj] = true;
        if (self(self, at + 1, probe)) {
          return true;
        }
        used[aj] = false;
      }
      return false;
    };
    tryInfer(tryInfer, 0, {});
    return;
  }
  if (pattern->getBaseType() != actual->getBaseType()) {
    return;
  }
  if (pattern->isNominal()) {
    Type* patternTemplate = templateOf(pattern);
    auto actualEnvIt = specializedTypeEnv.find(actual);
    if (!patternTemplate->isEqual(templateOf(actual)) || actualEnvIt == specializedTypeEnv.end()) {
      return;
    }
    auto patternEnvIt = specializedTypeEnv.find(pattern);
    const auto* patternEnv =
        patternEnvIt != specializedTypeEnv.end() ? &patternEnvIt->second : nullptr;
    const auto& actualEnv = actualEnvIt->second;
    for (const auto& genericName : getDeclaredGenericParams(patternTemplate)) {
      auto ait = actualEnv.find(genericName);
      if (ait == actualEnv.end()) {
        continue;
      }
      // The template itself stands for its own parameters.
      if (patternEnv == nullptr) {
        infer(cacheType(std::make_unique<Type>(genericName)), ait->second);
      } else if (auto pit = patternEnv->find(genericName); pit != patternEnv->end()) {
        infer(pit->second, ait->second);
      }
    }
    return;
  }
  if (pattern->isOneOf({BaseType::TY_PTR, BaseType::TY_ARRAY, BaseType::TY_INOUT})) {
    infer(pattern->getElementType(), actual->getElementType());
    return;
  }
  if (pattern->isOneOf({BaseType::TY_FUNCTION, BaseType::TY_TUPLE})) {
    if (pattern->is(BaseType::TY_FUNCTION) && !pattern->functionGenericSignatureEqual(actual)) {
      return;
    }
    auto patternFields = pattern->getFields();
    auto actualFields = actual->getFields();
    if (pattern->endsInPackSpread() && !actual->endsInPackSpread()) {
      // `func(S, A...) -> R` for `func(*Account, int, str) -> bool`: S, then A = (int, str).
      size_t const fixed = patternFields.size() - 1U;
      if (actualFields.size() < fixed) {
        return;
      }
      std::vector<Type*> rest;
      for (size_t i = 0; i < actualFields.size(); ++i) {
        if (i < fixed) {
          infer(patternFields[i]->type, actualFields[i]->type);
        } else {
          rest.push_back(actualFields[i]->type);
        }
      }
      bindInferredGeneric(bindings, patternFields.back()->type->getGenericName(),
                          cacheType(TypeUtils::makePackTuple(rest)), span);
      infer(pattern->getReturnType(), actual->getReturnType());
      bindErrorParameters(pattern, actual, bindings);
      return;
    }
    for (size_t i = 0; i < patternFields.size() && i < actualFields.size(); ++i) {
      infer(patternFields[i]->type, actualFields[i]->type);
    }
    infer(pattern->getReturnType(), actual->getReturnType());
    bindErrorParameters(pattern, actual, bindings);
  }
}

auto Typechecker::getDeclaredGenericParams(Type* type) const -> const std::vector<std::string>& {
  static const std::vector<std::string> emptyParams;
  return type == nullptr ? emptyParams : templateOf(type)->getGenericParams();
}

void Typechecker::registerSpecializedClassType(Type* specialized, Type* classTemplate,
                                               std::unordered_map<std::string, Type*> env) {
  if (specialized == nullptr || classTemplate == nullptr) {
    return;
  }
  const auto& genericParamNames = classTemplate->getGenericParams();
  const auto& storedEnv = specializedTypeEnv[specialized] = std::move(env);
  specializedTypeToTemplate[specialized] = classTemplate;
  specialized->setGenericParams(genericParamNames);
  specialized->setImplTraitNames(classTemplate->getImplTraitNames());
  specialized->setImplTraitKeys(classTemplate->getImplTraitKeys());
  // `class Box<T> impl Store<T>`: `Box<int>` implements `Store<int>`.
  std::vector<std::vector<Type*>> implTypeArgs;
  for (const auto& args : classTemplate->getImplTraitTypeArgs()) {
    std::vector<Type*>& substituted = implTypeArgs.emplace_back();
    for (Type* arg : args) {
      substituted.push_back(substituteInType(arg, storedEnv));
    }
  }
  specialized->setImplTraitTypeArgs(std::move(implTypeArgs));
  specialized->setDeclarationSpan(classTemplate->getDeclarationSpan());
  specialized->setDeclarationFilePath(classTemplate->getDeclarationFilePath());
  if (classTemplate->is(BaseType::TY_CLASS)) {
    specialized->setClassVtableMethodOrder(classTemplate->getClassVtableMethodOrder());
    specialized->setClassHasDerivedClass(classTemplate->getClassHasDerivedClass());
  }
  specialized->setDisplayName(
      makeSpecializedDisplayName(classTemplate, genericParamNames, storedEnv));
  specializedClassTypes[TypeUtils::makeSpecializedClassKey(classTemplate, genericParamNames,
                                                           storedEnv)] = specialized;
  TypeUtils::recordSpecialization(specialized, classTemplate, genericParamNames, storedEnv);
}

auto Typechecker::getOrCreateSpecializedClassType(Type* classTemplate,
                                                  const std::vector<std::string>& genericParamNames,
                                                  const std::unordered_map<std::string, Type*>& env)
    -> Type* {
  if (genericParamNames.empty()) {
    return classTemplate;
  }
  auto it = specializedClassTypes.find(
      TypeUtils::makeSpecializedClassKey(classTemplate, genericParamNames, env));
  if (it != specializedClassTypes.end()) {
    return it->second;
  }
  // Cache an empty specialization before substituting fields so recursive references (e.g. *Node<T>
  // to Node<T>) hit specializedClassTypes and do not recurse infinitely in substituteInType.
  Type* ptr = cacheType(std::make_unique<Type>(classTemplate->getBaseType(), nullptr,
                                               std::vector<std::unique_ptr<Field>>{}));
  // Its template's module declares it (mangled names say so, MangleUtils::getTypeMangledName).
  ptr->setDeclarationFilePath(classTemplate->getDeclarationFilePath());
  registerSpecializedClassType(ptr, classTemplate, std::unordered_map<std::string, Type*>(env));
  if (classTemplate->getClassSuperclass() != nullptr) {
    ptr->setClassSuperclass(substituteInType(classTemplate->getClassSuperclass(), env));
  }
  // A template whose fields are still being declared is filled in by
  // finalizeSpecializedTypesForTemplate.
  const bool templateIncomplete = classTemplateBeingDeclared != nullptr &&
                                  classTemplate == classTemplateBeingDeclared &&
                                  classTemplate->getFields().size() < classFieldCountExpected;
  if (!templateIncomplete) {
    copyMembersInto(ptr, classTemplate,
                    [&](Type* type) -> Type* { return substituteInType(type, env); });
  }
  return ptr;
}

void Typechecker::finalizeSpecializedTypesForTemplate(Type* classTemplate) {
  if (classTemplate == nullptr || classTemplate->getGenericParams().empty()) {
    return;
  }
  const auto& genericParamNames = classTemplate->getGenericParams();
  for (const auto& [specPtr, tmplPtr] : specializedTypeToTemplate) {
    if (tmplPtr != classTemplate) {
      continue;
    }
    auto envIt = specializedTypeEnv.find(specPtr);
    if (envIt == specializedTypeEnv.end()) {
      continue;
    }
    const auto& env = envIt->second;
    copyMembersInto(specPtr, classTemplate,
                    [&](Type* type) -> Type* { return substituteInType(type, env); });
    specPtr->setDisplayName(makeSpecializedDisplayName(classTemplate, genericParamNames, env));
    if (classTemplate->is(BaseType::TY_CLASS)) {
      specPtr->setClassSuperclass(substituteInType(classTemplate->getClassSuperclass(), env));
      specPtr->setClassVtableMethodOrder(classTemplate->getClassVtableMethodOrder());
      specPtr->setClassHasDerivedClass(classTemplate->getClassHasDerivedClass());
    }
  }
}

auto Typechecker::getOrCreateSpecializedTraitExistentialType(
    Type* traitTemplate, const std::string& lookupName,
    const std::vector<std::string>& genericParamNames, const std::vector<Type*>& explicitTypeArgs)
    -> Type* {
  if (traitTemplate == nullptr || genericParamNames.size() != explicitTypeArgs.size()) {
    return traitTemplate;
  }
  std::string keyStr = lookupName;
  for (Type* t : explicitTypeArgs) {
    keyStr += "|" + (t != nullptr ? t->toString() : "?");
  }
  if (auto it = specializedTraitExistentialTypes.find(keyStr);
      it != specializedTraitExistentialTypes.end()) {
    return it->second;
  }
  std::unordered_map<std::string, Type*> env;
  for (size_t i = 0; i < genericParamNames.size(); ++i) {
    env[genericParamNames[i]] = explicitTypeArgs[i];
  }
  auto u = std::make_unique<Type>(BaseType::TY_TRAIT_EXISTENTIAL, nullptr);
  u->setDisplayName(makeSpecializedDisplayName(traitTemplate, genericParamNames, env));
  u->setTraitKey(traitKeyOf(traitTemplate));
  Type* ptr = cacheType(std::move(u));
  // Codegen reads the trait's arguments from the type (calls through it, see
  // what lowering asks through traitWitnessesForLowering).
  TypeUtils::recordSpecialization(ptr, traitTemplate, genericParamNames, env);
  specializedTraitExistentialTypes[keyStr] = ptr;
  specializedTraitExistentialEnv[ptr] = std::move(env);
  return ptr;
}

auto Typechecker::getExtendedType(Type* left, Type* right) -> Type* {
  if (left->isEqual(right)) {
    return left;
  }
  if (left->is(BaseType::TY_NULL) || right->is(BaseType::TY_NULL)) {
    return nullptr;
  }
  if (left->is(BaseType::TY_VOID)) {
    return right;
  }
  if (right->is(BaseType::TY_VOID)) {
    return left;
  }
  if (left->is(BaseType::TY_INT) && right->is(BaseType::TY_INT)) {
    if (left->getIntWidth() != right->getIntWidth()) {
      return left->getIntWidth() > right->getIntWidth() ? left : right;
    }
    return !left->isSigned() || right->isSigned() ? left : right;
  }
  // float over float32 over int.
  auto numericRank = [](const Type* type) -> int {
    return type->is(BaseType::TY_FLOAT)     ? 3
           : type->is(BaseType::TY_FLOAT32) ? 2
           : type->is(BaseType::TY_INT)     ? 1
                                            : 0;
  };
  if (numericRank(left) != 0 && numericRank(right) != 0) {
    return numericRank(right) > numericRank(left) ? right : left;
  }
  return unifyTypesForExtendedType(left, right, false);
}

auto Typechecker::allSpecializationArgs(
    Type* a, Type* b, const std::vector<std::string>& genericNames,
    llvm::function_ref<bool(const std::string&, Type*, Type*)> holds) const -> bool {
  auto aEnvIt = specializedTypeEnv.find(a);
  auto bEnvIt = specializedTypeEnv.find(b);
  if (aEnvIt == specializedTypeEnv.end() || bEnvIt == specializedTypeEnv.end()) {
    return false;
  }
  const auto& aEnv = aEnvIt->second;
  const auto& bEnv = bEnvIt->second;
  return llvm::all_of(genericNames, [&](const std::string& name) -> bool {
    auto ai = aEnv.find(name);
    auto bi = bEnv.find(name);
    return ai != aEnv.end() && bi != bEnv.end() && holds(name, ai->second, bi->second);
  });
}

auto Typechecker::unifyTypesForExtendedType(Type* a, Type* b, bool allowIncompatibleUnionLub)
    -> Type* {
  if (a == nullptr || b == nullptr) {
    return nullptr;
  }
  if (a->isEqual(b)) {
    return a;
  }
  if (isAssignableTo(a, b)) {
    return b;
  }
  if (isAssignableTo(b, a)) {
    return a;
  }
  if (a->is(BaseType::TY_UNION) && b->is(BaseType::TY_UNION)) {
    std::vector<Type*> combined = a->getUnionMembers();
    llvm::append_range(combined, b->getUnionMembers());
    return makeUnionType(std::move(combined));
  }
  if (a->is(BaseType::TY_CLASS) && b->is(BaseType::TY_CLASS)) {
    Type* aTemplate = templateOf(a);
    if (!aTemplate->isEqual(templateOf(b))) {
      return nullptr;
    }
    const auto& genericNames = getDeclaredGenericParams(aTemplate);
    std::unordered_map<std::string, Type*> unifiedEnv;
    const bool unified =
        !genericNames.empty() &&
        allSpecializationArgs(a, b, genericNames,
                              [&](const std::string& name, Type* aArg, Type* bArg) -> bool {
                                Type* part = unifyTypesForExtendedType(aArg, bArg, true);
                                unifiedEnv[name] = part;
                                return part != nullptr;
                              });
    return unified ? getOrCreateSpecializedClassType(aTemplate, genericNames, unifiedEnv) : nullptr;
  }
  return allowIncompatibleUnionLub ? makeUnionType({a, b}) : nullptr;
}

auto Typechecker::mergeLiteralInferredType(Type* current, Type* next) -> Type* {
  if (current == nullptr) {
    return next;
  }
  if (next == nullptr || current->isEqual(next) || isAssignableTo(next, current)) {
    return current;
  }
  if (isAssignableTo(current, next)) {
    return next;
  }
  if (Type* widened = getExtendedType(current, next); widened != nullptr) {
    return widened;
  }
  return makeUnionType({current, next});
}

auto Typechecker::getOptionalPayloadType(Type* type) -> Type* {
  auto payloadMembers = TypeUtils::computeOptionalPayloadMembers(type);
  if (!payloadMembers.has_value()) {
    return nullptr;
  }
  return makeUnionType(std::move(payloadMembers->members));
}

auto Typechecker::isNullableType(Type* type) -> bool {
  return (type != nullptr && type->is(BaseType::TY_NULL)) ||
         getOptionalPayloadType(type) != nullptr;
}

auto Typechecker::isAssignableTo(Type* from, Type* to) -> bool {
  if (to == nullptr) {
    return true;
  }
  if (from == nullptr) {
    return false;
  }
  if (from->is(BaseType::TY_NULL)) {
    return to->is(BaseType::TY_NULL) ||
           (to->is(BaseType::TY_UNION) && llvm::any_of(to->getUnionMembers(), [](Type* m) -> bool {
              return m != nullptr && m->is(BaseType::TY_NULL);
            }));
  }
  // `&place` (`inout T`) goes to an `inout T` parameter, or to a raw pointer to `T` (its address).
  if (from->is(BaseType::TY_INOUT) || to->is(BaseType::TY_INOUT)) {
    if (!from->is(BaseType::TY_INOUT)) {
      return false;
    }
    Type* const pointee = to->is(BaseType::TY_INOUT) || to->isRawPointer() ? to->getElementType()
                                                                             : nullptr;
    return pointee != nullptr && (pointee->is(BaseType::TY_GENERIC) ||
                                  pointee->isEqual(from->getElementType()));
  }
  if (from->is(BaseType::TY_GENERIC) || to->is(BaseType::TY_GENERIC)) {
    return true;
  }
  if (to->is(BaseType::TY_ANY)) {
    return !from->is(BaseType::TY_VOID) && !isNullableType(from);
  }
  if (from->is(BaseType::TY_FUNCTION) && to->is(BaseType::TY_FUNCTION) &&
      !throwsFitsFunctionType(from, to)) {
    return false;
  }
  if (from->isEqual(to)) {
    return true;
  }
  // Class values are object references: an instance of a subclass is a value of its base class.
  auto classOf = [](Type* t) -> Type* {
    if (t->is(BaseType::TY_CLASS)) {
      return t;
    }
    if (t->is(BaseType::TY_PTR) && t->getElementType() != nullptr &&
        t->getElementType()->is(BaseType::TY_CLASS)) {
      return t->getElementType();
    }
    return nullptr;
  };
  if (Type* fromCls = classOf(from); fromCls != nullptr) {
    if (Type* toCls = classOf(to); toCls != nullptr) {
      for (Type* t = fromCls->getClassSuperclass(); t != nullptr; t = t->getClassSuperclass()) {
        if (t->isEqual(toCls)) {
          return true;
        }
      }
    }
  }
  // Two specializations of one template: every type argument must be assignable.
  if (from->isNominal() && to->isNominal()) {
    Type* fromTemplate = templateOf(from);
    if (fromTemplate->isEqual(templateOf(to))) {
      const auto& genericNames = getDeclaredGenericParams(fromTemplate);
      return !genericNames.empty() &&
             allSpecializationArgs(
                 from, to, genericNames,
                 [this](const std::string& /*name*/, Type* fromArg, Type* toArg) -> bool {
                   return isAssignableTo(fromArg, toArg);
                 });
    }
  }
  if (from->is(BaseType::TY_PTR) && from->getElementType() != nullptr &&
      from->getElementType()->is(BaseType::TY_CLASS) && to->is(BaseType::TY_CLASS)) {
    return from->getElementType()->isEqual(to);
  }
  if (to->is(BaseType::TY_PTR) && to->getElementType() != nullptr &&
      to->getElementType()->is(BaseType::TY_CLASS) && from->is(BaseType::TY_CLASS)) {
    return from->isEqual(to->getElementType());
  }
  // A trait value (`HasArea`; `*HasArea` as a function's result) holds an instance of any class
  // that implements the trait.
  auto traitOf = [](Type* t) -> Type* {
    if (t->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
      return t;
    }
    if (t->is(BaseType::TY_PTR) && t->getElementType() != nullptr &&
        t->getElementType()->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
      return t->getElementType();
    }
    return nullptr;
  };
  if (Type* toTrait = traitOf(to); toTrait != nullptr) {
    if (Type* cls = classOf(from); cls != nullptr) {
      // A subclass implements what its base class does.
      for (Type* c = cls; c != nullptr; c = c->getClassSuperclass()) {
        if (classImplementsTraitType(c, toTrait)) {
          return true;
        }
      }
      return false;
    }
    Type* fromTrait = traitOf(from);
    return fromTrait != nullptr && fromTrait->isEqual(toTrait);
  }
  // Void is only assignable to Void, and to the `void?` a type argument makes of a `T?`.
  if (from->is(BaseType::TY_VOID)) {
    return to->is(BaseType::TY_VOID) ||
           (to->is(BaseType::TY_UNION) && llvm::any_of(to->getUnionMembers(), [](Type* member) {
              return member != nullptr && member->is(BaseType::TY_VOID);
            }));
  }
  if (to->isOneOf({BaseType::TY_INT, BaseType::TY_FLOAT, BaseType::TY_FLOAT32})) {
    return from->is(BaseType::TY_INT) || from->isFloatingPoint();
  }
  if (to->is(BaseType::TY_STRING)) {
    return from->is(BaseType::TY_STRING) ||
           (from->is(BaseType::TY_PTR) && from->getElementType() != nullptr &&
            (from->getElementType()->is(BaseType::TY_INT) ||
             from->getElementType()->is(BaseType::TY_VOID)));
  }
  if (from->is(BaseType::TY_TUPLE) && to->is(BaseType::TY_TUPLE)) {
    // isAssignableTo accepts anything for a missing target type and nothing for a missing source.
    return std::ranges::equal(from->getFields(), to->getFields(),
                              [this](Field* fromField, Field* toField) -> bool {
                                return isAssignableTo(fromField->type, toField->type);
                              });
  }
  if (to->is(BaseType::TY_UNION)) {
    // A number becomes a member only as it would be stored in a variable of that member's type
    // (`let level: uint8? = n` with an `int` is as lossy as `let level: uint8 = n`).
    auto fitsSomeMember = [this, to](Type* source) -> bool {
      return llvm::any_of(to->getUnionMembers(), [&](Type* member) -> bool {
        return isAssignableTo(source, member) && !isLossyImplicitConversion(source, member);
      });
    };
    return from->is(BaseType::TY_UNION) ? llvm::all_of(from->getUnionMembers(), fitsSomeMember)
                                        : fitsSomeMember(from);
  }
  return false;
}

auto Typechecker::isLosslesslyAssignableTo(Type* from, Type* to) -> bool {
  return isAssignableTo(from, to) && !isLossyImplicitConversion(from, to);
}

auto Typechecker::functionTypesMatchForTraitImpl(Type* actualFn, Type* expectedFn) -> bool {
  if (actualFn == nullptr || expectedFn == nullptr ||
      !actualFn->functionGenericSignatureEqual(expectedFn) ||
      !std::ranges::equal(actualFn->getFields(), expectedFn->getFields(),
                          [](Field* actual, Field* expected) -> bool {
                            return actual->type != nullptr && expected->type != nullptr &&
                                   actual->type->isEqual(expected->type);
                          })) {
    return false;
  }
  if (!throwsFitsFunctionType(actualFn, expectedFn)) {
    return false;
  }
  Type* ar = actualFn->getReturnType();
  Type* er = expectedFn->getReturnType();
  if (ar == nullptr || er == nullptr) {
    return ar == er;
  }
  // Covers a generic enum result whose type arguments are assignable (`Option<int>`).
  return ar->isEqual(er) || isLosslesslyAssignableTo(ar, er);
}

auto Typechecker::appendPackParameters(std::vector<std::unique_ptr<Field>>& fields, Type* tuple,
                                       const std::string& packName) -> void {
  size_t index = 0;
  for (Type* parameterType :
       TypeUtils::packParameterTypes(tuple, [this](Type* cls) { return types.pointerTo(cls); })) {
    fields.push_back(
        std::make_unique<Field>(TypeUtils::packParameterName(packName, index++), parameterType));
  }
}

auto Typechecker::wrapReturnTypeIfNominal(Type* returnType) -> Type* {
  // An object travels as its reference. A trait value (`-> Iterator<int>`) is itself the pair
  // of a reference and the implementation's table, held by value.
  if (returnType != nullptr && returnType->is(BaseType::TY_CLASS)) {
    return types.pointerTo(returnType);
  }
  return returnType;
}

auto Typechecker::resolveType(const TypeExpr* node) -> Type* {
  Type* resolved = nullptr;
  if (node->isSpread()) {
    resolved = resolvePackSpread(node);
  } else if (Type* nonCustom = tryResolveNonCustomTypeExpr(node)) {
    resolved = nonCustom;
  } else {
    resolved = resolveCustomTypeExpr(node);
    noteDeprecatedUse(node->getSpan(), node->getResolvedSymbol());
  }
  if (resolved != nullptr) {
    node->setCheckedType(resolved);
  }
  return resolved;
}

auto Typechecker::resolvePackSpread(const TypeExpr* node) -> Type* {
  Type* pack = node->getType() == TokenType::CUSTOM_TYPE && node->getTypeArgs().empty()
                   ? resolveCustomTypeExpr(node)
                   : nullptr;
  // A pack bound to its tuple: the function type takes the elements (see FUNC_TYPE).
  if (pack != nullptr && pack->is(BaseType::TY_TUPLE)) {
    return pack;
  }
  if (node->getType() != TokenType::CUSTOM_TYPE || !node->getTypeArgs().empty() ||
      (pack != nullptr && !pack->is(BaseType::TY_GENERIC))) {
    // `func(xs: int...)` as a lambda, `func(int...)` as a type: only a named function has a
    // variadic parameter.
    throw TypeCheckError(node->getSpan(),
                         "`{0}...` spreads a pack, and `{0}` is a type: a variadic parameter "
                         "(`xs: {0}...`) belongs to a named function (`func f(xs: {0}...)`)",
                         node->getName());
  }
  if (pack == nullptr || !pack->is(BaseType::TY_GENERIC) || !pack->isPack()) {
    throw TypeCheckError(node->getSpan(),
                         "`{0}...` needs a pack: declare `{0}...` in the function's type "
                         "parameters (`func f<{0}...>`)",
                         node->getName());
  }
  return cacheType(TypeUtils::makePackSpread(pack->getGenericName()));
}

auto Typechecker::declareTypeAliasStub(const TypeAlias* node) -> void {
  const std::string& aliasName = node->getIdentifier();
  typeAliasRegistry[aliasName] = node;
  if (scope->lookupType(aliasName) != nullptr) {
    throw TypeCheckError(node->getNameSpan(), "Duplicate type '{}'", aliasName);
  }
  auto stub = std::make_unique<Type>(BaseType::TY_INVALID);
  stub->setDisplayName(aliasName);
  stub->setDeclarationSpan(node->getNameSpan());
  stub->setDeclarationFilePath(mainFilePath);
  Type* aliasTypePtr = stub.get();
  scope->insertType(aliasName, std::move(stub));

  auto aliasSymbol = std::make_unique<Value>(aliasName, aliasTypePtr);
  aliasSymbol->setCategory(ValueCategory::TYPE_SYMBOL);
  aliasSymbol->setDeclarationKind(ValueDeclarationKind::TYPE);
  aliasSymbol->setExported(node->isExported());
  aliasSymbol->setDeclarationSpan(node->getNameSpan());
  aliasSymbol->setDeclarationFilePath(mainFilePath);
  scope->insertSymbol(std::move(aliasSymbol));
  node->setResolvedSymbol(scope->lookup(aliasName));
}

auto Typechecker::visit(const TypeAlias* node) -> void {
  const std::string& aliasName = node->getIdentifier();
  if (declarationPass && hoistedTypeDecls.erase(node) == 0U) {
    declareTypeAliasStub(node);
  }
  std::ignore = resolveTypeAlias(aliasName, node->getSpan());
}

auto Typechecker::isStdStrClassType(Type* type) const -> bool {
  if (type == nullptr) {
    return false;
  }
  if (type->is(BaseType::TY_PTR) && type->getElementType() != nullptr) {
    type = type->getElementType();
  }
  return templateOf(type)->isBuiltinStringClass();
}

auto Typechecker::getStdStrType(llvm::SMRange span) -> Type* {
  if (mainFileIsPrelude()) {
    Value* strSym = scope->lookupStruct("str");
    if (strSym != nullptr && strSym->getType()->is(BaseType::TY_CLASS)) {
      return strSym->getType();
    }
    throw TypeCheckError(span, "Stdlib str class not found");
  }
  SymbolTable* baseScope = getOrTypecheckImport(Stdlib::preludePath());
  if (baseScope == nullptr) {
    throw TypeCheckError(span, "Unable to load stdlib str class");
  }
  Value* strSymbol = baseScope->lookupStruct("str");
  Type* strTemplate = strSymbol != nullptr ? materializeImportedType(strSymbol->getType())
                                           : materializeImportedType(baseScope->lookupType("str"));
  if (strTemplate == nullptr || !strTemplate->is(BaseType::TY_CLASS)) {
    throw TypeCheckError(span, "Stdlib str class not found");
  }
  return strTemplate;
}

} // namespace lesma
