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
  if (sym == nullptr) {
    return false;
  }
  return sym->getCategory() == ValueCategory::TYPE_SYMBOL;
}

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
  Type* baseType = type;
  if (auto it = specializedTypeToTemplate.find(type); it != specializedTypeToTemplate.end()) {
    baseType = it->second;
  }
  const std::string& displayName = baseType->getDisplayName();
  return displayName == "list<T>" || displayName == "list";
}

auto Typechecker::getStdListElementType(Type* type) const -> Type* {
  if (type == nullptr) {
    return nullptr;
  }
  Type* cls = type;
  if (cls->is(BaseType::TY_PTR) && cls->getElementType() != nullptr) {
    cls = cls->getElementType();
  }
  if (!isStdListClassType(type)) {
    return nullptr;
  }
  if (auto it = specializedTypeEnv.find(cls); it != specializedTypeEnv.end()) {
    auto envIt = it->second.find("T");
    if (envIt != it->second.end()) {
      return envIt->second;
    }
  }
  return nullptr;
}

auto Typechecker::materializeImportedType(Type* type) -> Type* {
  if (type == nullptr) {
    return nullptr;
  }
  auto existing = importedTypeCopies.find(type);
  if (existing != importedTypeCopies.end()) {
    return existing->second;
  }
  if (type->is(BaseType::TY_CLASS) || type->is(BaseType::TY_ENUM)) {
    const bool canAttemptCanonicalReuse = importedTypeMaterializationInProgress.insert(type).second;
    auto sameDeclarationPath = [](const std::string& lhs, const std::string& rhs) -> bool {
      if (lhs.empty() || rhs.empty()) {
        return false;
      }
      return normalizeResolvedFilesystemPath(lhs) == normalizeResolvedFilesystemPath(rhs);
    };
    auto reuseExistingNominal = [&](Type* candidate) -> Type* {
      if (candidate == nullptr || !candidate->is(type->getBaseType())) {
        return nullptr;
      }
      if (!type->getDisplayName().empty() &&
          candidate->getDisplayName() == type->getDisplayName() &&
          sameDeclarationPath(candidate->getDeclarationFilePath(),
                              type->getDeclarationFilePath())) {
        return candidate;
      }
      return nullptr;
    };
    if (canAttemptCanonicalReuse) {
      if (rootScope != nullptr && !type->getDisplayName().empty()) {
        if (Value* existingNominal = rootScope->lookupStruct(type->getDisplayName());
            existingNominal != nullptr) {
          if (Type* reused = reuseExistingNominal(existingNominal->getType()); reused != nullptr) {
            importedTypeCopies[type] = reused;
            importedTypeMaterializationInProgress.erase(type);
            return reused;
          }
        }
      }
      if (!type->getDisplayName().empty()) {
        for (const auto& [specializationKey, existingSpecialized] : specializedClassTypes) {
          (void) specializationKey;
          if (Type* reused = reuseExistingNominal(existingSpecialized); reused != nullptr) {
            importedTypeCopies[type] = reused;
            importedTypeMaterializationInProgress.erase(type);
            return reused;
          }
        }
      }
    }
    auto placeholder =
        std::make_unique<Type>(type->getBaseType(), nullptr, std::vector<std::unique_ptr<Field>>{});
    Type* copy = cacheType(std::move(placeholder));
    importedTypeCopies[type] = copy;
    if (canAttemptCanonicalReuse) {
      importedTypeMaterializationInProgress.erase(type);
    }
    copy->setDisplayName(type->getDisplayName());
    copy->setBuiltinStringClass(type->isBuiltinStringClass());
    copy->setGenericParams(type->getGenericParams());
    copy->setImplTraitNames(std::vector<std::string>(type->getImplTraitNames()));
    copy->setDeclarationSpan(type->getDeclarationSpan());
    copy->setDeclarationFilePath(type->getDeclarationFilePath());
    for (Field* field : type->getFields()) {
      copy->addField(cloneImportedField(field));
    }
    for (EnumVariant* variant : type->getEnumVariants()) {
      if (variant == nullptr) {
        continue;
      }
      std::vector<Type*> payloadTypes;
      payloadTypes.reserve(variant->payloadTypes.size());
      for (Type* payload : variant->payloadTypes) {
        payloadTypes.push_back(materializeImportedType(payload));
      }
      auto clonedVariant = std::make_unique<EnumVariant>(variant->name, std::move(payloadTypes));
      clonedVariant->setDeclarationSpan(variant->getDeclarationSpan());
      clonedVariant->setDeclarationFilePath(variant->getDeclarationFilePath());
      copy->addEnumVariant(std::move(clonedVariant));
    }
    if (type->is(BaseType::TY_CLASS)) {
      for (Field* field : type->getStaticFields()) {
        copy->addStaticField(cloneImportedField(field));
      }
      copy->setClassSuperclass(materializeImportedType(type->getClassSuperclass()));
      copy->setClassVtableMethodOrder(std::vector<std::string>(type->getClassVtableMethodOrder()));
      copy->setClassHasDerivedClass(type->getClassHasDerivedClass());
    }
    if (auto tmplIt = specializedTypeToTemplate.find(type);
        tmplIt != specializedTypeToTemplate.end()) {
      std::unordered_map<std::string, Type*> envCopy;
      if (auto envIt = specializedTypeEnv.find(type); envIt != specializedTypeEnv.end()) {
        for (const auto& [name, envType] : envIt->second) {
          envCopy[name] = materializeImportedType(envType);
        }
      }
      registerSpecializedClassType(copy, materializeImportedType(tmplIt->second),
                                   std::move(envCopy));
    }
    return copy;
  }
  if (type->is(BaseType::TY_PTR)) {
    Type* copy = types.pointerTo(materializeImportedType(type->getElementType()));
    importedTypeCopies[type] = copy;
    return copy;
  }
  if (type->is(BaseType::TY_ARRAY)) {
    auto* copy = cacheType(std::make_unique<Type>(BaseType::TY_ARRAY, nullptr,
                                                  materializeImportedType(type->getElementType())));
    copy->setDisplayName(type->getDisplayName());
    importedTypeCopies[type] = copy;
    return copy;
  }
  if (type->is(BaseType::TY_FUNCTION)) {
    std::vector<std::unique_ptr<Field>> fields;
    for (Field* field : type->getFields()) {
      fields.push_back(cloneImportedField(field));
    }
    auto funcType = std::make_unique<Type>(BaseType::TY_FUNCTION, nullptr, std::move(fields));
    funcType->setReturnType(materializeImportedType(type->getReturnType()));
    funcType->setGenericParams(type->getGenericParams());
    funcType->setGenericParamTraitBounds(
        std::vector<std::vector<std::string>>(type->getGenericParamTraitBounds()));
    funcType->setVarArgs(type->isVarArgs());
    Type* copy = cacheType(std::move(funcType));
    importedTypeCopies[type] = copy;
    return copy;
  }
  if (type->is(BaseType::TY_UNION)) {
    std::vector<Type*> members;
    members.reserve(type->getUnionMembers().size());
    for (Type* m : type->getUnionMembers()) {
      members.push_back(materializeImportedType(m));
    }
    auto [canonical, displayName] = TypeUtils::canonicalizeUnionMembers(std::move(members));
    if (canonical.size() == 1U) {
      Type* single = canonical.front();
      importedTypeCopies[type] = single;
      return single;
    }
    auto u = std::make_unique<Type>(BaseType::TY_UNION);
    u->setUnionMembers(std::move(canonical));
    u->setDisplayName(type->getDisplayName().empty() ? displayName : type->getDisplayName());
    u->setDeclarationSpan(type->getDeclarationSpan());
    u->setDeclarationFilePath(type->getDeclarationFilePath());
    Type* copy = cacheType(std::move(u));
    importedTypeCopies[type] = copy;
    return copy;
  }
  if (type->is(BaseType::TY_TUPLE)) {
    std::vector<std::unique_ptr<Field>> fields;
    for (Field* field : type->getFields()) {
      fields.push_back(cloneImportedField(field));
    }
    auto tupleType = std::make_unique<Type>(BaseType::TY_TUPLE, nullptr, std::move(fields));
    tupleType->setDisplayName(type->getDisplayName());
    Type* copy = cacheType(std::move(tupleType));
    importedTypeCopies[type] = copy;
    return copy;
  }
  if (type->is(BaseType::TY_GENERIC)) {
    Type* copy = cacheType(std::make_unique<Type>(type->getGenericName()));
    importedTypeCopies[type] = copy;
    return copy;
  }
  if (type->is(BaseType::TY_INT)) {
    Type* u = types.integer(static_cast<std::uint16_t>(type->getIntWidth()), type->isSigned());
    Type* copy = u;
    importedTypeCopies[type] = copy;
    return copy;
  }
  if (type->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
    auto u = std::make_unique<Type>(BaseType::TY_TRAIT_EXISTENTIAL, nullptr);
    u->setDisplayName(type->getDisplayName());
    Type* copy = cacheType(std::move(u));
    importedTypeCopies[type] = copy;
    if (auto envIt = specializedTraitExistentialEnv.find(type);
        envIt != specializedTraitExistentialEnv.end()) {
      std::unordered_map<std::string, Type*> envCopy;
      for (const auto& [name, envType] : envIt->second) {
        envCopy[name] = materializeImportedType(envType);
      }
      specializedTraitExistentialEnv[copy] = std::move(envCopy);
    }
    return copy;
  }
  if (type->is(BaseType::TY_FLOAT)) {
    Type* copy = types.primitive(BaseType::TY_FLOAT);
    importedTypeCopies[type] = copy;
    return copy;
  }
  if (type->is(BaseType::TY_FLOAT32)) {
    Type* copy = types.primitive(BaseType::TY_FLOAT32);
    importedTypeCopies[type] = copy;
    return copy;
  }
  Type* copy = cacheType(std::make_unique<Type>(type->getBaseType()));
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

auto Typechecker::tryResolveNonCustomTypeExpr(std::unique_ptr<lesma::Value>& result,
                                              const TypeExpr* node) -> Type* {
  const TokenType tt = node->getType();
  switch (tt) {
  case TokenType::INT_TYPE:
  case TokenType::INT8_TYPE:
  case TokenType::INT16_TYPE:
  case TokenType::INT32_TYPE:
  case TokenType::UINT_TYPE:
  case TokenType::UINT8_TYPE:
  case TokenType::UINT16_TYPE:
  case TokenType::UINT32_TYPE: {
    unsigned width = 64;
    bool isSignedInt = true;
    switch (tt) {
    case TokenType::INT_TYPE:
      width = 64;
      isSignedInt = true;
      break;
    case TokenType::INT8_TYPE:
      width = 8;
      isSignedInt = true;
      break;
    case TokenType::INT16_TYPE:
      width = 16;
      isSignedInt = true;
      break;
    case TokenType::INT32_TYPE:
      width = 32;
      isSignedInt = true;
      break;
    case TokenType::UINT_TYPE:
      width = 64;
      isSignedInt = false;
      break;
    case TokenType::UINT8_TYPE:
      width = 8;
      isSignedInt = false;
      break;
    case TokenType::UINT16_TYPE:
      width = 16;
      isSignedInt = false;
      break;
    case TokenType::UINT32_TYPE:
      width = 32;
      isSignedInt = false;
      break;
    default:
      break;
    }
    Type* u = types.integer(static_cast<std::uint16_t>(width), isSignedInt);
    return u;
  }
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
    Type* elem = (result = node->getElementType()->accept(*this))->getType();
    if (elem->is(BaseType::TY_FUNCTION)) {
      return elem;
    }
    return types.pointerTo(elem);
  }
  case TokenType::FUNC_TYPE: {
    result = node->getReturnType()->accept(*this);
    Type* retType = wrapReturnTypeIfNominal(result->getType());
    std::vector<std::unique_ptr<Field>> fields;
    for (TypeExpr* param : node->getParams()) {
      result = param->accept(*this);
      // Class parameters are passed by pointer, as in a declared function or lambda, so
      // `func(P) -> int` accepts `func(p: P) -> int`.
      fields.push_back(
          std::make_unique<Field>(result->getName(), wrapReturnTypeIfNominal(result->getType())));
    }
    auto funcType = std::make_unique<Type>(BaseType::TY_FUNCTION, nullptr, std::move(fields));
    funcType->setReturnType(retType);
    return cacheType(std::move(funcType));
  }
  case TokenType::TUPLE_TYPE: {
    std::vector<std::unique_ptr<Field>> fields;
    std::string displayName = "tuple<";
    for (size_t i = 0; i < node->getParams().size(); ++i) {
      TypeExpr* param = node->getParams()[i];
      Type* elemTy = (result = param->accept(*this))->getType();
      if (i > 0) {
        displayName += ", ";
      }
      displayName += elemTy->toString();
      fields.push_back(std::make_unique<Field>("_" + std::to_string(i), elemTy));
    }
    displayName += ">";
    auto tup = std::make_unique<Type>(BaseType::TY_TUPLE, nullptr, std::move(fields));
    tup->setDisplayName(displayName);
    return cacheType(std::move(tup));
  }
  case TokenType::UNION_TYPE: {
    std::vector<Type*> flat;
    for (TypeExpr* arm : node->getParams()) {
      Type* t = resolveType(result, arm);
      if (t->is(BaseType::TY_UNION)) {
        for (Type* inner : t->getUnionMembers()) {
          flat.push_back(inner);
        }
      } else {
        flat.push_back(t);
      }
    }
    std::vector<Type*> unique;
    for (Type* t : flat) {
      bool dup = false;
      for (Type* u : unique) {
        if (t->isEqual(u)) {
          dup = true;
          break;
        }
      }
      if (!dup) {
        unique.push_back(t);
      }
    }
    for (Type* t : unique) {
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
      } else if (!isSupportedUnionMemberType(t)) {
        throw TypeCheckError(
            node->getSpan(),
            "Union member type `{}` is not supported (allowed: int, float, float32, bool, enum, "
            "and class types — e.g. str, list<U>, your own classes, or enums)",
            t->toString());
      }
    }
    auto [canonicalMembers, displayName] = TypeUtils::canonicalizeUnionMembers(std::move(unique));
    auto u = std::make_unique<Type>(BaseType::TY_UNION);
    u->setUnionMembers(std::move(canonicalMembers));
    u->setDisplayName(displayName);
    u->setDeclarationSpan(node->getSpan());
    return cacheType(std::move(u));
  }
  case TokenType::CUSTOM_TYPE:
    return nullptr;
  default:
    throw TypeCheckError(node->getSpan(), "Unimplemented type {}", NAMEOF_ENUM(node->getType()));
  }
}

auto Typechecker::resolveCustomTypeExpr(std::unique_ptr<lesma::Value>& result, const TypeExpr* node)
    -> Type* {
  const std::string lookupName = node->getLookupName();
  auto genericIt = currentGenericTypes.find(lookupName);
  if (genericIt != currentGenericTypes.end()) {
    if (Value* genericSymbol = scope->lookup(lookupName)) {
      node->setResolvedSymbol(genericSymbol);
    }
    return genericIt->second;
  }
  std::vector<Type*> explicitTypeArgs;
  for (TypeExpr* typeArg : node->getTypeArgs()) {
    result = typeArg->accept(*this);
    explicitTypeArgs.push_back(result->getType());
  }
  if (lookupName == "__buffer") {
    if (explicitTypeArgs.size() != 1U) {
      throw TypeCheckError(node->getSpan(), "__buffer<T> expects exactly one type argument");
    }
    auto* bufferType =
        cacheType(std::make_unique<Type>(BaseType::TY_ARRAY, nullptr, explicitTypeArgs.front()));
    bufferType->setDisplayName(node->getName());
    return bufferType;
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
    throw TypeCheckError(node->getSpan(),
                         "Type '{}' not found. If you meant a generic type parameter, add it "
                         "to the generic parameter list (e.g. func foo<T>(x: T) -> T).",
                         node->getName());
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
  if (sym != nullptr && sym->getDeclarationKind() == ValueDeclarationKind::TYPE &&
      !explicitTypeArgs.empty()) {
    throw TypeCheckError(node->getSpan(), "Type alias {} is not generic", lookupName);
  }
  if (sym != nullptr && sym->getDeclarationKind() == ValueDeclarationKind::TYPE &&
      sym->getType() != nullptr && !sym->getType()->is(BaseType::TY_INVALID) &&
      explicitTypeArgs.empty()) {
    node->setResolvedSymbol(sym);
    Type* aliasType = sym->getType();
    if (resolvedFromImport) {
      aliasType = materializeImportedType(aliasType);
    }
    return aliasType;
  }
  if (sym != nullptr && sym->getDeclarationKind() == ValueDeclarationKind::TYPE &&
      explicitTypeArgs.empty()) {
    if (Type* aliasType = resolveTypeAlias(result, lookupName, node->getSpan());
        aliasType != nullptr) {
      node->setResolvedSymbol(sym);
      return aliasType;
    }
  }
  if (typ == nullptr && sym == nullptr) {
    throw TypeCheckError(node->getSpan(),
                         "Type '{}' not found. If you meant a generic type parameter, add it "
                         "to the generic parameter list (e.g. func foo<T>(x: T) -> T).",
                         node->getName());
  }
  node->setResolvedSymbol(sym);
  Type* resolvedType = nullptr;
  if (typ != nullptr) {
    resolvedType = typ;
  } else if (sym != nullptr) {
    resolvedType = sym->getType();
  }
  if (resolvedFromImport) {
    resolvedType = materializeImportedType(resolvedType);
  }
  if (explicitTypeArgs.empty()) {
    return resolvedType;
  }
  if (resolvedType != nullptr && resolvedType->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
    auto trIt = traitRegistry.find(memberName);
    if (trIt == traitRegistry.end()) {
      throw TypeCheckError(node->getSpan(), "Unknown trait '{}'", lookupName);
    }
    const auto& traitGen = trIt->second->getGenericParamDecls();
    if (traitGen.size() != explicitTypeArgs.size()) {
      throw TypeCheckError(node->getSpan(), "Trait {} expects {} type argument(s), got {}",
                           lookupName, traitGen.size(), explicitTypeArgs.size());
    }
    std::vector<std::string> genericParamNames;
    genericParamNames.reserve(traitGen.size());
    for (const auto& p : traitGen) {
      genericParamNames.push_back(p.name);
    }
    return getOrCreateSpecializedTraitExistentialType(resolvedType, lookupName, genericParamNames,
                                                      explicitTypeArgs);
  }
  if (resolvedType == nullptr || !resolvedType->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM})) {
    throw TypeCheckError(node->getSpan(), "Type {} is not a generic nominal type", node->getName());
  }
  Type* classTemplate = resolvedType;
  auto templateIt = specializedTypeToTemplate.find(classTemplate);
  if (templateIt != specializedTypeToTemplate.end()) {
    classTemplate = templateIt->second;
  }
  const auto& genericParamNames = classTemplate->getGenericParams();
  if (genericParamNames.size() != explicitTypeArgs.size()) {
    throw TypeCheckError(node->getSpan(), "Generic type {} expects {} type arguments, got {}",
                         node->getName(), genericParamNames.size(), explicitTypeArgs.size());
  }
  // `Task<void>`, the task of an async function without a result, is the `thread` module's
  // `VoidTask` class: a type parameter cannot be bound to `void`.
  if (explicitTypeArgs.size() == 1U && explicitTypeArgs.front() != nullptr &&
      explicitTypeArgs.front()->is(BaseType::TY_VOID) &&
      classTemplate->getDisplayName() == "Task<T>" &&
      Stdlib::contains(classTemplate->getDeclarationFilePath()) &&
      classTemplate->getDeclarationFilePath() != mainFilePath) {
    if (SymbolTable* threadScope = getOrTypecheckImport(Stdlib::modulePath("thread.les"))) {
      if (Type* voidTask = threadScope->lookupType("VoidTask")) {
        return materializeImportedType(voidTask);
      }
    }
  }
  std::unordered_map<std::string, Type*> env;
  for (size_t i = 0; i < genericParamNames.size(); ++i) {
    env[genericParamNames[i]] = explicitTypeArgs[i];
  }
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

auto Typechecker::resolveTypeAlias(std::unique_ptr<lesma::Value>& result,
                                   const std::string& aliasName, llvm::SMRange span) -> Type* {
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
  Type* resolvedType = resolveType(result, aliasIt->second->getAliasedType());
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

  auto cloneFields = [](const std::vector<Field*>& source) {
    std::vector<std::unique_ptr<Field>> copies;
    copies.reserve(source.size());
    for (Field* field : source) {
      if (field == nullptr) {
        continue;
      }
      auto fieldCopy = std::make_unique<Field>(field->name, field->type);
      fieldCopy->setDeclarationSpan(field->getDeclarationSpan());
      fieldCopy->setDeclarationFilePath(field->getDeclarationFilePath());
      if (Value* declarationSymbol = field->getDeclarationSymbol()) {
        auto symbolCopy = std::make_unique<Value>(*declarationSymbol);
        symbolCopy->setType(field->type);
        symbolCopy->setUsageOrigin(declarationSymbol);
        fieldCopy->setDeclarationSymbol(std::move(symbolCopy));
      }
      copies.push_back(std::move(fieldCopy));
    }
    return copies;
  };

  auto cloneVariants = [](const std::vector<EnumVariant*>& source) {
    std::vector<std::unique_ptr<EnumVariant>> copies;
    copies.reserve(source.size());
    for (EnumVariant* variant : source) {
      if (variant == nullptr) {
        continue;
      }
      auto variantCopy = std::make_unique<EnumVariant>(variant->name, variant->payloadTypes);
      variantCopy->setDeclarationSpan(variant->getDeclarationSpan());
      variantCopy->setDeclarationFilePath(variant->getDeclarationFilePath());
      copies.push_back(std::move(variantCopy));
    }
    return copies;
  };

  aliasStub->setBaseType(resolvedType->getBaseType());
  aliasStub->setElementType(resolvedType->getElementType());
  aliasStub->setReturnType(resolvedType->getReturnType());
  aliasStub->setGenericName(resolvedType->getGenericName());
  aliasStub->setGenericParams(std::vector<std::string>(resolvedType->getGenericParams()));
  aliasStub->setGenericParamTraitBounds(
      std::vector<std::vector<std::string>>(resolvedType->getGenericParamTraitBounds()));
  aliasStub->setImplTraitNames(std::vector<std::string>(resolvedType->getImplTraitNames()));
  aliasStub->setClassSuperclass(resolvedType->getClassSuperclass());
  aliasStub->setClassHasDerivedClass(resolvedType->getClassHasDerivedClass());
  aliasStub->setBuiltinStringClass(resolvedType->isBuiltinStringClass());
  aliasStub->setClassVtableMethodOrder(
      std::vector<std::string>(resolvedType->getClassVtableMethodOrder()));
  aliasStub->replaceFields(cloneFields(resolvedType->getFields()));
  aliasStub->replaceStaticFields(cloneFields(resolvedType->getStaticFields()));
  aliasStub->replaceEnumVariants(cloneVariants(resolvedType->getEnumVariants()));
  aliasStub->setVarArgs(resolvedType->isVarArgs());
  aliasStub->setSigned(resolvedType->isSigned());
  aliasStub->setIntWidth(static_cast<std::uint16_t>(resolvedType->getIntWidth()));
  aliasStub->setUnionMembers(std::vector<Type*>(resolvedType->getUnionMembers().begin(),
                                                resolvedType->getUnionMembers().end()));
  aliasStub->setDeclarationSpan(resolvedType->getDeclarationSpan());
  aliasStub->setDeclarationFilePath(resolvedType->getDeclarationFilePath());
  aliasStub->setDisplayName(aliasName);
  return aliasStub;
}

auto Typechecker::substituteInType(Type* t, const std::unordered_map<std::string, Type*>& env)
    -> Type* {
  std::set<Type const*> active;
  return substituteInType(t, env, active);
}

auto Typechecker::tryReuseActiveSpecializedNominalType(
    Type* t, const std::unordered_map<std::string, Type*>& env, std::set<Type const*>& active)
    -> Type* {
  if (t == nullptr || !active.contains(t) || !t->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM})) {
    return nullptr;
  }
  Type* nominalTemplate = t;
  if (auto tmplIt = specializedTypeToTemplate.find(t); tmplIt != specializedTypeToTemplate.end()) {
    nominalTemplate = tmplIt->second;
  }
  const auto& genericParamNames = nominalTemplate->getGenericParams();
  if (genericParamNames.empty()) {
    return nullptr;
  }
  std::unordered_map<std::string, Type*> nominalEnv;
  if (auto specTmpl = specializedTypeToTemplate.find(t);
      specTmpl != specializedTypeToTemplate.end()) {
    if (auto envIt = specializedTypeEnv.find(t); envIt != specializedTypeEnv.end()) {
      for (const auto& name : genericParamNames) {
        auto boundIt = envIt->second.find(name);
        if (boundIt != envIt->second.end()) {
          nominalEnv[name] = substituteInType(boundIt->second, env, active);
        }
      }
    }
  }
  // A specialization's own arguments are already substituted above; only the template
  // itself (`self` inside `class C<T>`) takes the env by parameter name. Otherwise
  // `dict<K, int>` in `class L<K, V>` would pick up L's V.
  for (const auto& name : genericParamNames) {
    if (auto it = env.find(name); it != env.end() && !nominalEnv.contains(name)) {
      nominalEnv[name] = it->second;
    }
  }
  for (const auto& name : genericParamNames) {
    if (!nominalEnv.contains(name)) {
      return nullptr;
    }
  }
  auto key = TypeUtils::makeSpecializedClassKey(nominalTemplate, genericParamNames, nominalEnv);
  if (auto it = specializedClassTypes.find(key); it != specializedClassTypes.end()) {
    return it->second;
  }
  return nullptr;
}

auto Typechecker::substituteInType(Type* t, const std::unordered_map<std::string, Type*>& env,
                                   std::set<Type const*>& active) -> Type* {
  if (t == nullptr) {
    return nullptr;
  }
  if (Type* reused = tryReuseActiveSpecializedNominalType(t, env, active); reused != nullptr) {
    return reused;
  }
  if (!active.insert(t).second) {
    return t;
  }
  struct ActiveGuard {
    std::set<Type const*>* const setPtr;
    Type const* key;
    ~ActiveGuard() { setPtr->erase(key); }
  } guard{&active, t};
  if (t->is(BaseType::TY_GENERIC)) {
    auto it = env.find(t->getGenericName());
    if (it != env.end()) {
      return it->second;
    }
    return t;
  }
  if (t->is(BaseType::TY_PTR) && t->getElementType() != nullptr) {
    Type* elem = substituteInType(t->getElementType(), env, active);
    return types.pointerTo(elem);
  }
  if (t->is(BaseType::TY_ARRAY) && t->getElementType() != nullptr) {
    Type* elem = substituteInType(t->getElementType(), env, active);
    return cacheType(std::make_unique<Type>(BaseType::TY_ARRAY, nullptr, elem));
  }
  if (t->is(BaseType::TY_FUNCTION)) {
    std::vector<std::unique_ptr<Field>> fields;
    for (Field* field : t->getFields()) {
      // Class parameters and results are passed by pointer: `func(T) -> T` with T a class must
      // say so too, as a function declared with that class does.
      fields.push_back(std::make_unique<Field>(
          field->name, wrapReturnTypeIfNominal(substituteInType(field->type, env, active))));
    }
    auto funcType = std::make_unique<Type>(BaseType::TY_FUNCTION, nullptr, std::move(fields));
    funcType->setReturnType(
        wrapReturnTypeIfNominal(substituteInType(t->getReturnType(), env, active)));
    funcType->setGenericParams(t->getGenericParams());
    funcType->setGenericParamTraitBounds(
        std::vector<std::vector<std::string>>(t->getGenericParamTraitBounds()));
    funcType->setVarArgs(t->isVarArgs());
    return cacheType(std::move(funcType));
  }
  if (t->is(BaseType::TY_ENUM)) {
    Type* enumTemplate = t;
    if (auto tmplIt = specializedTypeToTemplate.find(t);
        tmplIt != specializedTypeToTemplate.end()) {
      enumTemplate = tmplIt->second;
    }
    const auto& genericParamNames = enumTemplate->getGenericParams();
    if (genericParamNames.empty()) {
      return t;
    }
    std::unordered_map<std::string, Type*> enumEnv;
    if (auto specTmpl = specializedTypeToTemplate.find(t);
        specTmpl != specializedTypeToTemplate.end()) {
      if (auto envIt = specializedTypeEnv.find(t); envIt != specializedTypeEnv.end()) {
        for (const auto& name : genericParamNames) {
          auto boundIt = envIt->second.find(name);
          if (boundIt != envIt->second.end()) {
            enumEnv[name] = substituteInType(boundIt->second, env, active);
          }
        }
      }
    }
    // Only the template itself takes env by name (see tryReuseActiveSpecializedNominalType).
    for (const auto& name : genericParamNames) {
      if (auto it = env.find(name); it != env.end() && !enumEnv.contains(name)) {
        enumEnv[name] = it->second;
      }
    }
    bool allBound = true;
    for (const auto& name : genericParamNames) {
      if (!enumEnv.contains(name)) {
        allBound = false;
        break;
      }
    }
    if (allBound) {
      return getOrCreateSpecializedClassType(enumTemplate, genericParamNames, enumEnv);
    }
  }
  if (t->is(BaseType::TY_TUPLE)) {
    std::vector<std::unique_ptr<Field>> fields;
    for (Field* field : t->getFields()) {
      fields.push_back(
          std::make_unique<Field>(field->name, substituteInType(field->type, env, active)));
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
      arms.push_back(substituteInType(m, env, active));
    }
    auto [unique, dn] = TypeUtils::canonicalizeUnionMembers(std::move(arms));
    // Match Codegen::substituteTypeForSpecializationEnv: a single arm is the arm type itself, not a
    // tagged singleton union (avoids reintroducing union layout after specialization).
    if (unique.size() == 1U) {
      return unique.front();
    }
    auto u = std::make_unique<Type>(BaseType::TY_UNION);
    u->setDisplayName(t->getDisplayName().empty() ? dn : t->getDisplayName());
    u->setUnionMembers(std::move(unique));
    u->setDeclarationSpan(t->getDeclarationSpan());
    u->setDeclarationFilePath(t->getDeclarationFilePath());
    return cacheType(std::move(u));
  }
  if (t->is(BaseType::TY_CLASS)) {
    Type* classTemplate = t;
    if (auto tmplIt = specializedTypeToTemplate.find(t);
        tmplIt != specializedTypeToTemplate.end()) {
      classTemplate = tmplIt->second;
    }
    const auto& genericParamNames = classTemplate->getGenericParams();
    if (genericParamNames.empty()) {
      return t;
    }
    std::unordered_map<std::string, Type*> classEnv;
    if (auto specTmpl = specializedTypeToTemplate.find(t);
        specTmpl != specializedTypeToTemplate.end()) {
      if (auto envIt = specializedTypeEnv.find(t); envIt != specializedTypeEnv.end()) {
        for (const auto& name : genericParamNames) {
          auto b = envIt->second.find(name);
          if (b != envIt->second.end()) {
            classEnv[name] = substituteInType(b->second, env, active);
          }
        }
      }
    }
    // Only the template itself takes env by name (see tryReuseActiveSpecializedNominalType).
    for (const auto& name : genericParamNames) {
      if (auto it = env.find(name); it != env.end() && !classEnv.contains(name)) {
        classEnv[name] = it->second;
      }
    }
    bool allBound = true;
    for (const auto& name : genericParamNames) {
      if (!classEnv.contains(name)) {
        allBound = false;
        break;
      }
    }
    if (allBound) {
      return getOrCreateSpecializedClassType(classTemplate, genericParamNames, classEnv);
    }
  }
  return t;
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
  if (t->is(BaseType::TY_GENERIC)) {
    return classParamNames.contains(t->getGenericName());
  }
  if (t->is(BaseType::TY_PTR) || t->is(BaseType::TY_ARRAY)) {
    return typeUsesClassTypeParameter(t->getElementType(), classParamNames, visitedNominalClasses);
  }
  if (t->is(BaseType::TY_FUNCTION)) {
    for (Field* field : t->getFields()) {
      if (typeUsesClassTypeParameter(field->type, classParamNames, visitedNominalClasses)) {
        return true;
      }
    }
    return typeUsesClassTypeParameter(t->getReturnType(), classParamNames, visitedNominalClasses);
  }
  if (t->is(BaseType::TY_TUPLE)) {
    for (Field* field : t->getFields()) {
      if (typeUsesClassTypeParameter(field->type, classParamNames, visitedNominalClasses)) {
        return true;
      }
    }
    return false;
  }
  if (t->is(BaseType::TY_UNION)) {
    for (Type* m : t->getUnionMembers()) {
      if (typeUsesClassTypeParameter(m, classParamNames, visitedNominalClasses)) {
        return true;
      }
    }
    return false;
  }
  if (t->is(BaseType::TY_CLASS)) {
    auto envIt = specializedTypeEnv.find(t);
    if (envIt == specializedTypeEnv.end()) {
      // Unspecialized generic class template (declaration type) is not in specializedTypeEnv;
      // treat it as using type parameters for static-field / similar restrictions.
      Type* classTemplate = t;
      if (auto tmplIt = specializedTypeToTemplate.find(t);
          tmplIt != specializedTypeToTemplate.end()) {
        classTemplate = tmplIt->second;
      }
      return !classTemplate->getGenericParams().empty();
    }
    if (visitedNominalClasses.contains(t)) {
      return false;
    }
    visitedNominalClasses.insert(t);
    for (const auto& kv : envIt->second) {
      if (typeUsesClassTypeParameter(kv.second, classParamNames, visitedNominalClasses)) {
        visitedNominalClasses.erase(t);
        return true;
      }
    }
    visitedNominalClasses.erase(t);
    return false;
  }
  if (t->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
    if (auto it = specializedTraitExistentialEnv.find(t);
        it != specializedTraitExistentialEnv.end()) {
      for (const auto& kv : it->second) {
        if (typeUsesClassTypeParameter(kv.second, classParamNames, visitedNominalClasses)) {
          return true;
        }
      }
    }
    return false;
  }
  return false;
}

auto Typechecker::inferGenericBindings(Type* pattern, Type* actual,
                                       std::unordered_map<std::string, Type*>& bindings,
                                       llvm::SMRange span) -> void {
  std::set<std::pair<Type*, Type*>> activePairs;
  inferGenericBindings(pattern, actual, bindings, span, activePairs);
}

auto Typechecker::inferGenericBindings(Type* pattern, Type* actual,
                                       std::unordered_map<std::string, Type*>& bindings,
                                       llvm::SMRange span,
                                       std::set<std::pair<Type*, Type*>>& activePairs) -> void {
  if (pattern == nullptr || actual == nullptr) {
    return;
  }
  const auto pairKey = std::pair<Type*, Type*>(pattern, actual);
  if (!activePairs.insert(pairKey).second) {
    return;
  }
  struct ActivePairGuard {
    std::set<std::pair<Type*, Type*>>* setPtr;
    std::pair<Type*, Type*> key;
    ~ActivePairGuard() { setPtr->erase(key); }
  } activePairGuard{&activePairs, pairKey};
  if (pattern->is(BaseType::TY_GENERIC)) {
    const std::string genericName = pattern->getGenericName();
    // Class-typed arguments use pointer types at the call/overload boundary (`*U`) while generic
    // bindings and class specializations use the nominal class type `U`. Bind the parameter to
    // the pointee so inference matches `specializedTypeEnv` and method signatures written as `K`.
    Type* bindingActual = actual;
    Type* const pointee =
        actual != nullptr && actual->is(BaseType::TY_PTR) ? actual->getElementType() : nullptr;
    if (pointee != nullptr && pointee->isNominal()) {
      bindingActual = pointee;
    }
    auto it = bindings.find(genericName);
    if (it == bindings.end()) {
      bindings[genericName] = bindingActual;
      return;
    }
    if (!bindingActual->isEqual(it->second)) {
      if (isAssignableTo(bindingActual, it->second) &&
          !isLossyImplicitConversion(bindingActual, it->second)) {
        return;
      }
      if (isAssignableTo(it->second, bindingActual) &&
          !isLossyImplicitConversion(it->second, bindingActual)) {
        bindings[genericName] = bindingActual;
        return;
      }
      throw TypeCheckError(span, "Conflicting inferred types for generic parameter {}: {} and {}",
                           genericName, it->second->toString(), bindingActual->toString());
    }
    return;
  }
  if (pattern->is(BaseType::TY_UNION) && actual->is(BaseType::TY_UNION)) {
    const auto& pmem = pattern->getUnionMembers();
    const auto& amem = actual->getUnionMembers();
    if (pmem.size() != amem.size()) {
      return;
    }
    std::vector<bool> used(amem.size(), false);
    std::unordered_map<std::string, Type*> const emptyAcc;
    auto tryInfer = [&](auto&& self, size_t fi,
                        const std::unordered_map<std::string, Type*>& acc) -> bool {
      if (fi == pmem.size()) {
        for (const auto& kv : acc) {
          auto it = bindings.find(kv.first);
          if (it == bindings.end()) {
            bindings[kv.first] = kv.second;
          } else if (!it->second->isEqual(kv.second)) {
            if (isAssignableTo(kv.second, it->second) &&
                !isLossyImplicitConversion(kv.second, it->second)) {
              continue;
            }
            if (isAssignableTo(it->second, kv.second) &&
                !isLossyImplicitConversion(it->second, kv.second)) {
              bindings[kv.first] = kv.second;
              continue;
            }
            throw TypeCheckError(span,
                                 "Conflicting inferred types for generic parameter {}: {} and {}",
                                 kv.first, it->second->toString(), kv.second->toString());
          }
        }
        return true;
      }
      for (size_t aj = 0; aj < amem.size(); ++aj) {
        if (used[aj]) {
          continue;
        }
        if (!pmem[fi]->isEqual(amem[aj])) {
          continue;
        }
        auto probe = acc;
        try {
          inferGenericBindings(pmem[fi], amem[aj], probe, span, activePairs);
        } catch (const TypeCheckError&) {
          continue;
        }
        used[aj] = true;
        if (self(self, fi + 1, probe)) {
          return true;
        }
        used[aj] = false;
      }
      return false;
    };
    if (!tryInfer(tryInfer, 0, emptyAcc)) {
      return;
    }
    return;
  }
  if (pattern->getBaseType() != actual->getBaseType()) {
    return;
  }
  if (pattern->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM})) {
    Type* patternTemplate = pattern;
    if (auto it = specializedTypeToTemplate.find(pattern); it != specializedTypeToTemplate.end()) {
      patternTemplate = it->second;
    }
    Type* actualTemplate = actual;
    if (auto it = specializedTypeToTemplate.find(actual); it != specializedTypeToTemplate.end()) {
      actualTemplate = it->second;
    }
    if (!patternTemplate->isEqual(actualTemplate)) {
      return;
    }
    auto patternEnvIt = specializedTypeEnv.find(pattern);
    auto actualEnvIt = specializedTypeEnv.find(actual);
    if (patternEnvIt == specializedTypeEnv.end() && actualEnvIt != specializedTypeEnv.end()) {
      for (const auto& genericName : getDeclaredGenericParams(patternTemplate)) {
        auto ait = actualEnvIt->second.find(genericName);
        if (ait != actualEnvIt->second.end()) {
          inferGenericBindings(cacheType(std::make_unique<Type>(genericName)), ait->second,
                               bindings, span, activePairs);
        }
      }
      return;
    }
    if (patternEnvIt != specializedTypeEnv.end() && actualEnvIt != specializedTypeEnv.end()) {
      for (const auto& genericName : getDeclaredGenericParams(patternTemplate)) {
        auto pit = patternEnvIt->second.find(genericName);
        auto ait = actualEnvIt->second.find(genericName);
        if (pit != patternEnvIt->second.end() && ait != actualEnvIt->second.end()) {
          inferGenericBindings(pit->second, ait->second, bindings, span, activePairs);
        }
      }
    }
    return;
  }
  if (pattern->isOneOf({BaseType::TY_PTR, BaseType::TY_ARRAY})) {
    inferGenericBindings(pattern->getElementType(), actual->getElementType(), bindings, span,
                         activePairs);
    return;
  }
  if (pattern->is(BaseType::TY_FUNCTION)) {
    if (!pattern->functionGenericSignatureEqual(actual)) {
      return;
    }
    auto patternFields = pattern->getFields();
    auto actualFields = actual->getFields();
    for (size_t i = 0; i < patternFields.size() && i < actualFields.size(); ++i) {
      inferGenericBindings(patternFields[i]->type, actualFields[i]->type, bindings, span,
                           activePairs);
    }
    inferGenericBindings(pattern->getReturnType(), actual->getReturnType(), bindings, span,
                         activePairs);
    return;
  }
  if (pattern->is(BaseType::TY_TUPLE)) {
    auto patternFields = pattern->getFields();
    auto actualFields = actual->getFields();
    for (size_t i = 0; i < patternFields.size() && i < actualFields.size(); ++i) {
      inferGenericBindings(patternFields[i]->type, actualFields[i]->type, bindings, span,
                           activePairs);
    }
  }
}

auto Typechecker::getDeclaredGenericParams(Type* type) const -> const std::vector<std::string>& {
  static const std::vector<std::string> emptyParams;
  if (type == nullptr) {
    return emptyParams;
  }
  Type* key = type;
  auto it = specializedTypeToTemplate.find(type);
  if (it != specializedTypeToTemplate.end()) {
    key = it->second;
  }
  return key->getGenericParams();
}

void Typechecker::registerSpecializedClassType(Type* specialized, Type* classTemplate,
                                               std::unordered_map<std::string, Type*> env) {
  if (specialized == nullptr || classTemplate == nullptr) {
    return;
  }
  const auto& genericParamNames = classTemplate->getGenericParams();
  specializedTypeEnv[specialized] = std::move(env);
  specializedTypeToTemplate[specialized] = classTemplate;
  specialized->setGenericParams(genericParamNames);
  specialized->setImplTraitNames(classTemplate->getImplTraitNames());
  specialized->setDeclarationSpan(classTemplate->getDeclarationSpan());
  specialized->setDeclarationFilePath(classTemplate->getDeclarationFilePath());
  if (classTemplate->is(BaseType::TY_CLASS)) {
    specialized->setClassVtableMethodOrder(
        std::vector<std::string>(classTemplate->getClassVtableMethodOrder()));
    specialized->setClassHasDerivedClass(classTemplate->getClassHasDerivedClass());
  }
  specialized->setDisplayName(makeSpecializedDisplayName(classTemplate, genericParamNames,
                                                         specializedTypeEnv[specialized]));
  specializedClassTypes[TypeUtils::makeSpecializedClassKey(
      classTemplate, genericParamNames, specializedTypeEnv[specialized])] = specialized;
  TypeUtils::recordSpecialization(specialized, classTemplate, genericParamNames,
                                  specializedTypeEnv[specialized]);
}

auto Typechecker::getOrCreateSpecializedClassType(Type* classTemplate,
                                                  const std::vector<std::string>& genericParamNames,
                                                  const std::unordered_map<std::string, Type*>& env)
    -> Type* {
  if (genericParamNames.empty()) {
    return classTemplate;
  }

  std::string keyStr = TypeUtils::makeSpecializedClassKey(classTemplate, genericParamNames, env);
  auto it = specializedClassTypes.find(keyStr);
  if (it != specializedClassTypes.end()) {
    return it->second;
  }
  const bool templateIncomplete = classTemplateBeingDeclared != nullptr &&
                                  classTemplate == classTemplateBeingDeclared &&
                                  classTemplate->getFields().size() < classFieldCountExpected;
  if (templateIncomplete) {
    auto specialized = std::make_unique<Type>(classTemplate->getBaseType(), nullptr,
                                              std::vector<std::unique_ptr<Field>>{});
    Type* ptr = cacheType(std::move(specialized));
    registerSpecializedClassType(ptr, classTemplate, std::unordered_map<std::string, Type*>(env));
    if (classTemplate->getClassSuperclass() != nullptr) {
      ptr->setClassSuperclass(substituteInType(classTemplate->getClassSuperclass(), env));
    }
    return ptr;
  }
  // Cache an empty specialization before substituting fields so recursive references (e.g. *Node<T>
  // to Node<T>) hit specializedClassTypes and do not recurse infinitely in substituteInType.
  auto specializedShell = std::make_unique<Type>(classTemplate->getBaseType(), nullptr,
                                                 std::vector<std::unique_ptr<Field>>{});
  Type* ptr = cacheType(std::move(specializedShell));
  registerSpecializedClassType(ptr, classTemplate, std::unordered_map<std::string, Type*>(env));
  if (classTemplate->getClassSuperclass() != nullptr) {
    ptr->setClassSuperclass(substituteInType(classTemplate->getClassSuperclass(), env));
  }

  std::vector<std::unique_ptr<Field>> newFields;
  for (Field* f : classTemplate->getFields()) {
    Type* subst = substituteInType(f->type, env);
    auto nf = std::make_unique<Field>(f->name, subst);
    nf->setDeclarationSpan(f->getDeclarationSpan());
    nf->setDeclarationFilePath(f->getDeclarationFilePath());
    if (Value* ds = f->getDeclarationSymbol()) {
      auto symCopy = std::make_unique<Value>(*ds);
      symCopy->setType(subst);
      symCopy->setUsageOrigin(ds);
      nf->setDeclarationSymbol(std::move(symCopy));
    }
    newFields.push_back(std::move(nf));
  }
  ptr->replaceFields(std::move(newFields));
  if (classTemplate->is(BaseType::TY_ENUM)) {
    std::vector<std::unique_ptr<EnumVariant>> newVariants;
    for (EnumVariant* variant : classTemplate->getEnumVariants()) {
      if (variant == nullptr) {
        continue;
      }
      std::vector<Type*> payloadTypes;
      payloadTypes.reserve(variant->payloadTypes.size());
      for (Type* payload : variant->payloadTypes) {
        payloadTypes.push_back(substituteInType(payload, env));
      }
      auto nv = std::make_unique<EnumVariant>(variant->name, std::move(payloadTypes));
      nv->setDeclarationSpan(variant->getDeclarationSpan());
      nv->setDeclarationFilePath(variant->getDeclarationFilePath());
      newVariants.push_back(std::move(nv));
    }
    ptr->replaceEnumVariants(std::move(newVariants));
  }
  {
    std::vector<std::unique_ptr<Field>> newStaticFields;
    for (Field* f : classTemplate->getStaticFields()) {
      Type* subst = substituteInType(f->type, env);
      auto nf = std::make_unique<Field>(f->name, subst);
      nf->setDeclarationSpan(f->getDeclarationSpan());
      nf->setDeclarationFilePath(f->getDeclarationFilePath());
      if (Value* ds = f->getDeclarationSymbol()) {
        auto symCopy = std::make_unique<Value>(*ds);
        symCopy->setType(subst);
        symCopy->setUsageOrigin(ds);
        nf->setDeclarationSymbol(std::move(symCopy));
      }
      newStaticFields.push_back(std::move(nf));
    }
    ptr->replaceStaticFields(std::move(newStaticFields));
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
    std::vector<std::unique_ptr<Field>> newFields;
    for (Field* f : classTemplate->getFields()) {
      Type* subst = substituteInType(f->type, env);
      auto nf = std::make_unique<Field>(f->name, subst);
      nf->setDeclarationSpan(f->getDeclarationSpan());
      nf->setDeclarationFilePath(f->getDeclarationFilePath());
      if (Value* ds = f->getDeclarationSymbol()) {
        auto symCopy = std::make_unique<Value>(*ds);
        symCopy->setType(subst);
        symCopy->setUsageOrigin(ds);
        nf->setDeclarationSymbol(std::move(symCopy));
      }
      newFields.push_back(std::move(nf));
    }
    specPtr->replaceFields(std::move(newFields));
    if (classTemplate->is(BaseType::TY_ENUM)) {
      std::vector<std::unique_ptr<EnumVariant>> newVariants;
      for (EnumVariant* variant : classTemplate->getEnumVariants()) {
        if (variant == nullptr) {
          continue;
        }
        std::vector<Type*> payloadTypes;
        payloadTypes.reserve(variant->payloadTypes.size());
        for (Type* payload : variant->payloadTypes) {
          payloadTypes.push_back(substituteInType(payload, env));
        }
        auto nv = std::make_unique<EnumVariant>(variant->name, std::move(payloadTypes));
        nv->setDeclarationSpan(variant->getDeclarationSpan());
        nv->setDeclarationFilePath(variant->getDeclarationFilePath());
        newVariants.push_back(std::move(nv));
      }
      specPtr->replaceEnumVariants(std::move(newVariants));
    }
    {
      std::vector<std::unique_ptr<Field>> newStaticFields;
      for (Field* f : classTemplate->getStaticFields()) {
        Type* subst = substituteInType(f->type, env);
        auto nf = std::make_unique<Field>(f->name, subst);
        nf->setDeclarationSpan(f->getDeclarationSpan());
        nf->setDeclarationFilePath(f->getDeclarationFilePath());
        if (Value* ds = f->getDeclarationSymbol()) {
          auto symCopy = std::make_unique<Value>(*ds);
          symCopy->setType(subst);
          symCopy->setUsageOrigin(ds);
          nf->setDeclarationSymbol(std::move(symCopy));
        }
        newStaticFields.push_back(std::move(nf));
      }
      specPtr->replaceStaticFields(std::move(newStaticFields));
    }
    specPtr->setDisplayName(makeSpecializedDisplayName(classTemplate, genericParamNames, env));
    if (classTemplate->is(BaseType::TY_CLASS) && classTemplate->getClassSuperclass() != nullptr) {
      specPtr->setClassSuperclass(substituteInType(classTemplate->getClassSuperclass(), env));
    } else if (classTemplate->is(BaseType::TY_CLASS)) {
      specPtr->setClassSuperclass(nullptr);
    }
    if (classTemplate->is(BaseType::TY_CLASS)) {
      specPtr->setClassVtableMethodOrder(
          std::vector<std::string>(classTemplate->getClassVtableMethodOrder()));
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
  std::ostringstream key;
  key << lookupName;
  for (Type* t : explicitTypeArgs) {
    key << "|" << (t != nullptr ? t->toString() : "?");
  }
  const std::string keyStr = key.str();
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
  Type* ptr = cacheType(std::move(u));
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
    if (left->getIntWidth() > right->getIntWidth()) {
      return left;
    }
    if (right->getIntWidth() > left->getIntWidth()) {
      return right;
    }
    if (!left->isSigned()) {
      return left;
    }
    if (!right->isSigned()) {
      return right;
    }
    return left;
  }
  if (left->is(BaseType::TY_INT) && right->is(BaseType::TY_FLOAT)) {
    return right;
  }
  if (left->is(BaseType::TY_FLOAT) && right->is(BaseType::TY_INT)) {
    return left;
  }
  if (left->is(BaseType::TY_INT) && right->is(BaseType::TY_FLOAT32)) {
    return right;
  }
  if (left->is(BaseType::TY_FLOAT32) && right->is(BaseType::TY_INT)) {
    return left;
  }
  if (left->is(BaseType::TY_FLOAT) && right->is(BaseType::TY_FLOAT32)) {
    return left;
  }
  if (left->is(BaseType::TY_FLOAT32) && right->is(BaseType::TY_FLOAT)) {
    return right;
  }
  if (left->is(BaseType::TY_FLOAT) && right->is(BaseType::TY_FLOAT)) {
    return left;
  }
  if (left->is(BaseType::TY_FLOAT32) && right->is(BaseType::TY_FLOAT32)) {
    return left;
  }
  if (Type* nominal = unifyTypesForExtendedType(left, right, false); nominal != nullptr) {
    return nominal;
  }
  return nullptr;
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
    std::vector<Type*> combined;
    combined.reserve(a->getUnionMembers().size() + b->getUnionMembers().size());
    combined.insert(combined.end(), a->getUnionMembers().begin(), a->getUnionMembers().end());
    combined.insert(combined.end(), b->getUnionMembers().begin(), b->getUnionMembers().end());
    auto [canonical, displayName] = TypeUtils::canonicalizeUnionMembers(std::move(combined));
    if (canonical.empty()) {
      return nullptr;
    }
    if (canonical.size() == 1U) {
      return canonical.front();
    }
    auto u = std::make_unique<Type>(BaseType::TY_UNION);
    u->setUnionMembers(std::move(canonical));
    u->setDisplayName(displayName);
    return cacheType(std::move(u));
  }
  if (a->is(BaseType::TY_CLASS) && b->is(BaseType::TY_CLASS)) {
    Type* aTemplate = a;
    if (auto it = specializedTypeToTemplate.find(a); it != specializedTypeToTemplate.end()) {
      aTemplate = it->second;
    }
    Type* bTemplate = b;
    if (auto it = specializedTypeToTemplate.find(b); it != specializedTypeToTemplate.end()) {
      bTemplate = it->second;
    }
    if (!aTemplate->isEqual(bTemplate)) {
      return nullptr;
    }
    const auto& genericNames = getDeclaredGenericParams(aTemplate);
    if (genericNames.empty()) {
      return nullptr;
    }
    auto aEnvIt = specializedTypeEnv.find(a);
    auto bEnvIt = specializedTypeEnv.find(b);
    if (aEnvIt == specializedTypeEnv.end() || bEnvIt == specializedTypeEnv.end()) {
      return nullptr;
    }
    std::unordered_map<std::string, Type*> unifiedEnv;
    for (const auto& name : genericNames) {
      auto ai = aEnvIt->second.find(name);
      auto bi = bEnvIt->second.find(name);
      if (ai == aEnvIt->second.end() || bi == bEnvIt->second.end()) {
        return nullptr;
      }
      Type* part = unifyTypesForExtendedType(ai->second, bi->second, true);
      if (part == nullptr) {
        return nullptr;
      }
      unifiedEnv[name] = part;
    }
    return getOrCreateSpecializedClassType(aTemplate, genericNames, unifiedEnv);
  }
  if (allowIncompatibleUnionLub) {
    std::vector<Type*> lubMembers = {a, b};
    auto [canonical, displayName] = TypeUtils::canonicalizeUnionMembers(std::move(lubMembers));
    if (canonical.empty()) {
      return nullptr;
    }
    if (canonical.size() == 1U) {
      return canonical.front();
    }
    auto lub = std::make_unique<Type>(BaseType::TY_UNION);
    lub->setUnionMembers(std::move(canonical));
    lub->setDisplayName(displayName);
    return cacheType(std::move(lub));
  }
  return nullptr;
}

auto Typechecker::mergeLiteralInferredType(Type* current, Type* next) -> Type* {
  if (current == nullptr) {
    return next;
  }
  if (next == nullptr) {
    return current;
  }
  if (current->isEqual(next)) {
    return current;
  }
  if (isAssignableTo(next, current)) {
    return current;
  }
  if (isAssignableTo(current, next)) {
    return next;
  }
  if (Type* widened = getExtendedType(current, next); widened != nullptr) {
    return widened;
  }
  std::vector<Type*> members = {current, next};
  auto [canonical, displayName] = TypeUtils::canonicalizeUnionMembers(std::move(members));
  if (canonical.size() == 1U) {
    return canonical.front();
  }
  auto unionType = std::make_unique<Type>(BaseType::TY_UNION);
  unionType->setDisplayName(displayName);
  unionType->setUnionMembers(std::move(canonical));
  return cacheType(std::move(unionType));
}

auto Typechecker::getOptionalPayloadType(Type* type) -> Type* {
  auto payloadMembers = TypeUtils::computeOptionalPayloadMembers(type);
  if (!payloadMembers.has_value()) {
    return nullptr;
  }
  auto& canonical = payloadMembers->members;
  auto& displayName = payloadMembers->displayName;
  if (canonical.size() == 1U) {
    return canonical.front();
  }
  auto payload = std::make_unique<Type>(BaseType::TY_UNION);
  payload->setDisplayName(displayName);
  payload->setUnionMembers(std::move(canonical));
  return cacheType(std::move(payload));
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
    if (to->is(BaseType::TY_NULL)) {
      return true;
    }
    if (to->is(BaseType::TY_UNION)) {
      return std::ranges::any_of(to->getUnionMembers(), [](Type* m) -> bool {
        return m != nullptr && m->is(BaseType::TY_NULL);
      });
    }
    return false;
  }
  if (from->is(BaseType::TY_GENERIC) || to->is(BaseType::TY_GENERIC)) {
    return true;
  }
  if (to->is(BaseType::TY_ANY)) {
    return !from->is(BaseType::TY_VOID) && !isNullableType(from);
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
  if (from->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM}) &&
      to->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM})) {
    Type* fromTemplate = from;
    if (auto it = specializedTypeToTemplate.find(from); it != specializedTypeToTemplate.end()) {
      fromTemplate = it->second;
    }
    Type* toTemplate = to;
    if (auto it = specializedTypeToTemplate.find(to); it != specializedTypeToTemplate.end()) {
      toTemplate = it->second;
    }
    if (fromTemplate->isEqual(toTemplate)) {
      const auto& genericNames = getDeclaredGenericParams(fromTemplate);
      if (genericNames.empty()) {
        return false;
      }
      auto fromEnvIt = specializedTypeEnv.find(from);
      auto toEnvIt = specializedTypeEnv.find(to);
      if (fromEnvIt == specializedTypeEnv.end() || toEnvIt == specializedTypeEnv.end()) {
        return false;
      }
      for (const auto& genericName : genericNames) {
        auto fromArgIt = fromEnvIt->second.find(genericName);
        auto toArgIt = toEnvIt->second.find(genericName);
        if (fromArgIt == fromEnvIt->second.end() || toArgIt == toEnvIt->second.end()) {
          return false;
        }
        if (!isAssignableTo(fromArgIt->second, toArgIt->second)) {
          return false;
        }
      }
      return true;
    }
  }
  if (from->is(BaseType::TY_PTR) && from->getElementType() != nullptr && to->is(BaseType::TY_PTR) &&
      to->getElementType() != nullptr && from->getElementType()->is(BaseType::TY_CLASS) &&
      to->getElementType()->is(BaseType::TY_CLASS)) {
    Type* fromCls = from->getElementType();
    Type* toCls = to->getElementType();
    if (fromCls->isEqual(toCls)) {
      return true;
    }
    for (Type* t = fromCls; t != nullptr; t = t->getClassSuperclass()) {
      if (t->isEqual(toCls)) {
        return true;
      }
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
  if (to->is(BaseType::TY_PTR) && to->getElementType() != nullptr &&
      to->getElementType()->is(BaseType::TY_TRAIT_EXISTENTIAL) && from->is(BaseType::TY_PTR) &&
      from->getElementType() != nullptr && from->getElementType()->is(BaseType::TY_CLASS)) {
    return classDeclaresTrait(from->getElementType(),
                              traitExistentialBaseName(to->getElementType()->getDisplayName()));
  }
  // Void is only assignable to Void
  if (from->is(BaseType::TY_VOID)) {
    return to->is(BaseType::TY_VOID);
  }
  if (to->is(BaseType::TY_INT)) {
    return from->is(BaseType::TY_INT) || from->isFloatingPoint();
  }
  if (to->is(BaseType::TY_FLOAT)) {
    return from->is(BaseType::TY_INT) || from->isFloatingPoint();
  }
  if (to->is(BaseType::TY_FLOAT32)) {
    return from->is(BaseType::TY_INT) || from->is(BaseType::TY_FLOAT32);
  }
  if (to->is(BaseType::TY_STRING)) {
    return from->is(BaseType::TY_STRING) ||
           (from->is(BaseType::TY_PTR) && from->getElementType() != nullptr &&
            (from->getElementType()->is(BaseType::TY_INT) ||
             from->getElementType()->is(BaseType::TY_VOID)));
  }
  if (to->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
    const std::string& want = to->getDisplayName();
    Type* cls = from;
    if (from->is(BaseType::TY_PTR) && from->getElementType() != nullptr &&
        from->getElementType()->is(BaseType::TY_CLASS)) {
      cls = from->getElementType();
    }
    if (cls->is(BaseType::TY_CLASS)) {
      return classDeclaresTrait(cls, traitExistentialBaseName(want));
    }
    if (from->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
      return from->getDisplayName() == want;
    }
    return false;
  }
  if (from->is(BaseType::TY_TUPLE) && to->is(BaseType::TY_TUPLE)) {
    std::vector<Field*> const fromFields = from->getFields();
    std::vector<Field*> const toFields = to->getFields();
    if (fromFields.size() != toFields.size()) {
      return false;
    }
    for (size_t i = 0; i < fromFields.size(); ++i) {
      if (toFields[i]->type == nullptr) {
        continue;
      }
      if (fromFields[i]->type == nullptr ||
          !isAssignableTo(fromFields[i]->type, toFields[i]->type)) {
        return false;
      }
    }
    return true;
  }
  if (to->is(BaseType::TY_UNION)) {
    if (from->is(BaseType::TY_UNION)) {
      for (Type* fm : from->getUnionMembers()) {
        bool memberOk = false;
        for (Type* tm : to->getUnionMembers()) {
          if (isAssignableTo(fm, tm)) {
            memberOk = true;
            break;
          }
        }
        if (!memberOk) {
          return false;
        }
      }
      return true;
    }
    return std::ranges::any_of(to->getUnionMembers(),
                               [this, from](Type* m) -> bool { return isAssignableTo(from, m); });
  }
  if (from->is(BaseType::TY_ANY)) {
    return to->is(BaseType::TY_ANY);
  }
  return false;
}

auto Typechecker::isLosslesslyAssignableTo(Type* from, Type* to) -> bool {
  return isAssignableTo(from, to) && !isLossyImplicitConversion(from, to);
}

auto Typechecker::functionTypesMatchForTraitImpl(Type* actualFn, Type* expectedFn) -> bool {
  if (actualFn == nullptr || expectedFn == nullptr || !actualFn->is(BaseType::TY_FUNCTION) ||
      !expectedFn->is(BaseType::TY_FUNCTION)) {
    return false;
  }
  if (!actualFn->functionGenericSignatureEqual(expectedFn)) {
    return false;
  }
  auto af = actualFn->getFields();
  auto ef = expectedFn->getFields();
  if (af.size() != ef.size()) {
    return false;
  }
  for (size_t i = 0; i < af.size(); ++i) {
    if (af[i]->type == nullptr || ef[i]->type == nullptr || !af[i]->type->isEqual(ef[i]->type)) {
      return false;
    }
  }
  Type* ar = actualFn->getReturnType();
  Type* er = expectedFn->getReturnType();
  if (ar == nullptr && er == nullptr) {
    return true;
  }
  if (ar == nullptr || er == nullptr) {
    return false;
  }
  if (ar->isEqual(er)) {
    return true;
  }
  if (isLosslesslyAssignableTo(ar, er)) {
    return true;
  }
  if (ar->is(BaseType::TY_ENUM) && er->is(BaseType::TY_ENUM)) {
    Type* actualTemplate = ar;
    if (auto it = specializedTypeToTemplate.find(ar); it != specializedTypeToTemplate.end()) {
      actualTemplate = it->second;
    }
    Type* expectedTemplate = er;
    if (auto it = specializedTypeToTemplate.find(er); it != specializedTypeToTemplate.end()) {
      expectedTemplate = it->second;
    }
    if (!actualTemplate->isEqual(expectedTemplate)) {
      return false;
    }
    const auto& genericNames = getDeclaredGenericParams(actualTemplate);
    if (genericNames.empty()) {
      return ar->isEqual(er);
    }
    auto actualEnvIt = specializedTypeEnv.find(ar);
    auto expectedEnvIt = specializedTypeEnv.find(er);
    if (actualEnvIt == specializedTypeEnv.end() || expectedEnvIt == specializedTypeEnv.end()) {
      return false;
    }
    for (const auto& genericName : genericNames) {
      auto actualArgIt = actualEnvIt->second.find(genericName);
      auto expectedArgIt = expectedEnvIt->second.find(genericName);
      if (actualArgIt == actualEnvIt->second.end() ||
          expectedArgIt == expectedEnvIt->second.end()) {
        return false;
      }
      if (!isAssignableTo(actualArgIt->second, expectedArgIt->second)) {
        return false;
      }
    }
    return true;
  }
  return false;
}

auto Typechecker::wrapReturnTypeIfNominal(Type* returnType) -> Type* {
  if (returnType == nullptr) {
    return nullptr;
  }
  if (returnType->is(BaseType::TY_PTR)) {
    return returnType;
  }
  if (TypeUtils::passesByPointerInAbi(returnType)) {
    return types.pointerTo(returnType);
  }
  return returnType;
}

auto Typechecker::resolveType(std::unique_ptr<lesma::Value>& result, const TypeExpr* node)
    -> Type* {
  if (Type* nonCustom = tryResolveNonCustomTypeExpr(result, node)) {
    return nonCustom;
  }
  return resolveCustomTypeExpr(result, node);
}

auto Typechecker::visit(const TypeAlias* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  const std::string& aliasName = node->getIdentifier();
  if (declarationPass) {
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
    std::ignore = resolveTypeAlias(result, aliasName, node->getSpan());
    return result;
  }

  std::ignore = resolveTypeAlias(result, aliasName, node->getSpan());
  return result;
}

auto Typechecker::isStdStrClassType(Type* type) const -> bool {
  if (type == nullptr) {
    return false;
  }
  Type* baseType = type;
  if (type->is(BaseType::TY_PTR) && type->getElementType() != nullptr) {
    baseType = type->getElementType();
  }
  if (auto it = specializedTypeToTemplate.find(baseType); it != specializedTypeToTemplate.end()) {
    baseType = it->second;
  }
  return baseType->isBuiltinStringClass();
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

auto Typechecker::visit(const TypeExpr* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  Type* type = resolveType(result, node);
  if (Value* resolvedSym = node->getResolvedSymbol();
      resolvedSym != nullptr && resolvedSym->getCategory() == ValueCategory::TYPE_SYMBOL) {
    auto out = std::make_unique<Value>(*resolvedSym);
    out->setType(type);
    result = std::move(out);
    return result;
  }
  result = std::make_unique<Value>(type);
  if (type != nullptr && node->getType() == TokenType::CUSTOM_TYPE) {
    result->setCategory(ValueCategory::TYPE_SYMBOL);
  }
  return result;
}

} // namespace lesma
