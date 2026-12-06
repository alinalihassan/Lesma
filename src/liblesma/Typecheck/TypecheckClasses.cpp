// Typechecker: classes, enums, traits, vtables, constructors and member privacy.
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
#include "liblesma/Common/TypeCheckError.h"
#include "liblesma/Common/Utils.h"
#include "liblesma/Driver/AnalysisDiagnostic.h"
#include "liblesma/Frontend/Lexer.h"
#include "liblesma/Frontend/Parser.h"
#include "liblesma/Symbol/TypeUtils.h"
#include "liblesma/Token/TokenType.h"

namespace lesma {

auto Typechecker::makeGenericDisplaySuffix(const std::vector<std::string>& genericParamNames)
    -> std::string {
  if (genericParamNames.empty()) {
    return {};
  }
  std::string suffix = "<";
  for (size_t i = 0; i < genericParamNames.size(); ++i) {
    if (i > 0U) {
      suffix += ", ";
    }
    suffix += genericParamNames[i];
  }
  suffix += ">";
  return suffix;
}

auto Typechecker::makeSpecializedDisplayName(Type* classTemplate,
                                             const std::vector<std::string>& genericParamNames,
                                             const std::unordered_map<std::string, Type*>& env)
    -> std::string {
  if (classTemplate == nullptr) {
    return {};
  }
  std::string baseName = classTemplate->getDisplayName();
  if (baseName.empty()) {
    baseName = classTemplate->toString();
  }
  size_t genericStart = baseName.find('<');
  if (genericStart != std::string::npos) {
    baseName = baseName.substr(0U, genericStart);
  }
  if (genericParamNames.empty()) {
    return baseName;
  }
  std::string result = baseName + "<";
  for (size_t i = 0; i < genericParamNames.size(); ++i) {
    if (i > 0U) {
      result += ", ";
    }
    auto it = env.find(genericParamNames[i]);
    result +=
        it != env.end() && it->second != nullptr ? it->second->toString() : genericParamNames[i];
  }
  result += ">";
  return result;
}

auto Typechecker::virtualOverrideSignaturesMatch(Type* derivedFn, Type* baseFn) -> bool {
  if (derivedFn == nullptr || baseFn == nullptr) {
    return false;
  }
  if (!derivedFn->is(BaseType::TY_FUNCTION) || !baseFn->is(BaseType::TY_FUNCTION)) {
    return false;
  }
  if (!derivedFn->functionGenericSignatureEqual(baseFn)) {
    return false;
  }
  auto df = derivedFn->getFields();
  auto bf = baseFn->getFields();
  if (df.size() != bf.size()) {
    return false;
  }
  for (size_t i = 1; i < df.size(); ++i) {
    Type* dt = df[i]->type;
    Type* bt = bf[i]->type;
    if (dt == nullptr || bt == nullptr) {
      if (dt != bt) {
        return false;
      }
      continue;
    }
    if (!dt->isEqual(bt)) {
      return false;
    }
  }
  Type* dr = derivedFn->getReturnType();
  Type* br = baseFn->getReturnType();
  if (dr == nullptr && br == nullptr) {
    return true;
  }
  if (dr == nullptr || br == nullptr) {
    return false;
  }
  return dr->isEqual(br);
}

auto Typechecker::traitExistentialBaseName(const std::string& displayName) -> std::string {
  if (const auto pos = displayName.find('<'); pos != std::string::npos) {
    return displayName.substr(0U, pos);
  }
  return displayName;
}

auto Typechecker::methodLookupSignatureKey(const std::string& name,
                                           const std::vector<Type*>& lookupArgs) -> std::string {
  std::string key;
  key.reserve(name.size() + (lookupArgs.size() * 24U));
  key.append(name);
  key.push_back('\0');
  for (Type* t : lookupArgs) {
    key.append(t != nullptr ? t->toString() : std::string("null"));
    key.push_back('\0');
  }
  return key;
}

auto Typechecker::vtableMethodKey(const Value* methodSymbol) -> std::string {
  if (methodSymbol == nullptr) {
    return {};
  }
  std::string key = methodSymbol->getName();
  Type* methodType = methodSymbol->getType();
  if (methodType == nullptr || !methodType->is(BaseType::TY_FUNCTION)) {
    return key;
  }
  auto fields = methodType->getFields();
  size_t start = fields.empty() ? 0U : 1U;
  for (size_t i = start; i < fields.size(); ++i) {
    Field* field = fields[i];
    key += "|" + (field != nullptr && field->type != nullptr ? field->type->toString() : "?");
  }
  return key;
}

auto Typechecker::findInheritedVirtualMethodSymbol(SymbolTable* moduleScope, Type* subclassTy,
                                                   std::string const& name, Value* derivedSym)
    -> Value* {
  if (moduleScope == nullptr || subclassTy == nullptr || derivedSym == nullptr) {
    return nullptr;
  }
  Type* derivedFnTy = derivedSym->getType();
  if (derivedFnTy == nullptr || !derivedFnTy->is(BaseType::TY_FUNCTION)) {
    return nullptr;
  }
  std::vector<Field*> const fields = derivedFnTy->getFields();
  if (fields.empty()) {
    return nullptr;
  }
  std::vector<Type*> tailParams;
  tailParams.reserve(fields.size() > 1U ? fields.size() - 1U : 0U);
  for (size_t i = 1; i < fields.size(); ++i) {
    tailParams.push_back(fields[i]->type);
  }
  for (Type* walk = subclassTy->getClassSuperclass(); walk != nullptr;
       walk = walk->getClassSuperclass()) {
    Type* selfPtr = types.pointerTo(walk);
    std::vector<Type*> lookupTypes;
    lookupTypes.reserve(1U + tailParams.size());
    lookupTypes.push_back(selfPtr);
    lookupTypes.insert(lookupTypes.end(), tailParams.begin(), tailParams.end());
    if (Value* hit =
            moduleScope->lookupFunction(name, lookupTypes, FunctionLookupKind::OVERLOAD_IDENTITY)) {
      return hit;
    }
  }
  return nullptr;
}

auto Typechecker::classLexicalScopeMatchesForPrivate(Type* contextClass, Type* declaredIn) -> bool {
  if (contextClass == nullptr || declaredIn == nullptr) {
    return false;
  }
  if (contextClass->isEqual(declaredIn)) {
    return true;
  }
  Type* ctxTpl = contextClass;
  if (auto it = specializedTypeToTemplate.find(contextClass);
      it != specializedTypeToTemplate.end()) {
    ctxTpl = it->second;
  }
  Type* declTpl = declaredIn;
  if (auto it = specializedTypeToTemplate.find(declaredIn); it != specializedTypeToTemplate.end()) {
    declTpl = it->second;
  }
  return ctxTpl->isEqual(declTpl);
}

auto Typechecker::enforcePrivateMemberReadable(llvm::SMRange span, Value* member) -> void {
  if (member == nullptr || !member->isPrivateMember()) {
    return;
  }
  Type* declaredIn = member->getMemberDeclaredInClass();
  if (declaredIn == nullptr) {
    return;
  }
  if (!classLexicalScopeMatchesForPrivate(currentClassType, declaredIn)) {
    throw TypeCheckError(span, "Cannot access private member '{}' from this context",
                         member->getName());
  }
}

void Typechecker::registerEnumSyntheticMembers(const Enum* node, Type* enumTypePtr,
                                               SymbolTable* outerScope) {
  if (node == nullptr || enumTypePtr == nullptr || outerScope == nullptr) {
    return;
  }
  for (EnumVariant* variant : enumTypePtr->getEnumVariants()) {
    if (variant == nullptr) {
      continue;
    }

    std::vector<std::unique_ptr<Field>> ctorFields;
    std::vector<Type*> ctorParamTypes;
    for (size_t i = 0; i < variant->payloadTypes.size(); ++i) {
      Type* payloadType = variant->payloadTypes[i];
      Type* paramType = typeAsPtrIfClassForOverload(payloadType);
      ctorParamTypes.push_back(paramType);
      ctorFields.push_back(std::make_unique<Field>("arg" + std::to_string(i), paramType));
    }
    auto ctorType = std::make_unique<Type>(BaseType::TY_FUNCTION, nullptr, std::move(ctorFields));
    ctorType->setReturnType(enumTypePtr);
    Type* ctorTypePtr = cacheType(std::move(ctorType));
    Value* existingCtor = outerScope->lookupFunction(variant->name, ctorParamTypes,
                                                     FunctionLookupKind::OVERLOAD_IDENTITY);
    if (existingCtor != nullptr) {
      throw TypeCheckError(variant->getDeclarationSpan(),
                           "Enum variant constructor '{}' conflicts with an existing symbol",
                           variant->name);
    }
    auto ctorSym = std::make_unique<Value>(variant->name, ctorTypePtr);
    ctorSym->setCategory(ValueCategory::CALLABLE_SYMBOL);
    ctorSym->setDeclarationKind(ValueDeclarationKind::METHOD);
    ctorSym->setExported(node->isExported());
    ctorSym->setDeclarationSpan(variant->getDeclarationSpan());
    ctorSym->setDeclarationFilePath(mainFilePath);
    ctorSym->setStaticMethod(true);
    ctorSym->setMemberDeclaredInClass(enumTypePtr);
    outerScope->insertSymbol(std::move(ctorSym));
  }
}

auto Typechecker::traitRequirementParamLookupTypes(std::unique_ptr<lesma::Value>& result,
                                                   Type* selfPtr, const FuncDecl* req)
    -> std::vector<Type*> {
  std::vector<Type*> lookupArgs;
  if (req == nullptr || !req->getIsStatic()) {
    lookupArgs.push_back(selfPtr);
  }
  if (req == nullptr) {
    return lookupArgs;
  }
  for (Parameter* p : req->getParameters()) {
    if (p->type != nullptr) {
      result = p->type->accept(*this);
      lookupArgs.push_back(typeAsPtrIfClassForOverload(result->getType()));
    }
  }
  return lookupArgs;
}

auto Typechecker::runPendingTraitImplChecks(std::unique_ptr<lesma::Value>& result) -> void {
  if (pendingTraitImplChecks.empty()) {
    return;
  }
  SymbolTable* const savedScope = scope;
  auto savedGenerics = currentGenericTypes;
  Type* const savedClassType = currentClassType;
  // Swap out first: a check may declare classes (generic instantiations) that queue more.
  std::vector<PendingTraitImplCheck> checks = std::move(pendingTraitImplChecks);
  pendingTraitImplChecks.clear();
  for (PendingTraitImplCheck& check : checks) {
    scope = check.classScope;
    currentGenericTypes = std::move(check.genericTypes);
    currentClassType = check.currentClass;
    try {
      checkTraitImplementation(result, check.classNode, check.classType, check.outerScope);
    } catch (const TypeCheckError& err) {
      recoverFromTypeError(err);
    }
  }
  scope = savedScope;
  currentGenericTypes = std::move(savedGenerics);
  currentClassType = savedClassType;
}

void Typechecker::markClassHasDerivedClass(Type* superType) {
  // Calls dispatch through the vtable only on classes with a subclass, and each module that
  // imports a class has its own copy of its type: mark every copy of the same declaration, so a
  // call through a parameter typed with any of them reaches the override.
  superType->setClassHasDerivedClass(true);
  auto sameClass = [superType](const Type* other) -> bool {
    return other != nullptr && other->is(BaseType::TY_CLASS) &&
           other->getDisplayName() == superType->getDisplayName() &&
           other->getDeclarationFilePath() == superType->getDeclarationFilePath();
  };
  for (auto& [original, copy] : importedTypeCopies) {
    if (sameClass(original)) {
      original->setClassHasDerivedClass(true);
    }
    if (sameClass(copy)) {
      copy->setClassHasDerivedClass(true);
    }
  }
}

void Typechecker::diagnoseUnusedNonExportedClassMembers(const Class* classNode) {
  if (warningDiagnostics == nullptr || declarationPass || classNode == nullptr) {
    return;
  }
  for (VarDecl* field : classNode->getFields()) {
    if (field->isExported()) {
      continue;
    }
    Value* vs = field->getResolvedSymbol();
    if (vs != nullptr && !vs->isUsed()) {
      emitWarning(vs->getDeclarationSpan(),
                  "Unused non-exported class field '" + vs->getName() + "'");
    }
  }
  for (FuncDecl* method : classNode->getMethods()) {
    if (method->isExported() || classNode->isExported()) {
      continue;
    }
    if (method->getName() == "new" && classNode->getBaseType() != nullptr) {
      // Calls may bind to specialized `new` overloads; the template symbol stays unmarked.
      continue;
    }
    if (methodIsCalledImplicitly(classNode, method)) {
      continue;
    }
    Value* vs = method->getResolvedSymbol();
    if (vs != nullptr && !vs->isUsed()) {
      emitWarning(method->getNameSpan(),
                  "Unused non-exported class method '" + method->getName() + "'");
    }
  }
}

auto Typechecker::methodIsCalledImplicitly(const Class* classNode, const FuncDecl* method) const
    -> bool {
  // Operators run from generic code too (`list<T>.sort` uses `<`), overrides through the
  // base class, and trait methods through the trait (`str()` of Display in `"${x}"`): none of
  // those calls mark the method itself.
  if (method->getName().starts_with("__operator_") || method->getDeclaresOverload() ||
      method->getName() == "deinit") {
    return true;
  }
  for (const std::string& traitName : classNode->getImplTraitNames()) {
    if (auto it = traitMethodSignatures.find(traitName);
        it != traitMethodSignatures.end() && it->second.contains(method->getName())) {
      return true;
    }
  }
  return false;
}

auto Typechecker::visit(const Enum* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  auto savedGenerics = currentGenericTypes;
  SymbolTable* outerScope = scope;
  SymbolTable* enumGenericScope = outerScope->createChildBlock("enum_generics");
  scope = enumGenericScope;
  node->setGenericScope(enumGenericScope);
  for (const auto& param : node->getGenericParamDecls()) {
    auto* genericType = cacheType(std::make_unique<Type>(param.name));
    currentGenericTypes[param.name] = genericType;
  }
  insertGenericParamSymbols(enumGenericScope, node->getGenericParamDecls(), currentGenericTypes,
                            mainFilePath);

  Type* enumTypePtr = outerScope->lookupType(node->getIdentifier());
  if (declarationPass) {
    if (enumTypePtr != nullptr) {
      throw TypeCheckError(node->getNameSpan(), "Duplicate enum definition: {}",
                           node->getIdentifier());
    }
    auto stub =
        std::make_unique<Type>(BaseType::TY_ENUM, nullptr, std::vector<std::unique_ptr<Field>>{});
    stub->setDisplayName(node->getIdentifier() +
                         makeGenericDisplaySuffix(node->getGenericParams()));
    stub->setDeclarationSpan(node->getNameSpan());
    stub->setDeclarationFilePath(mainFilePath);
    stub->setGenericParams(node->getGenericParams());
    enumTypePtr = stub.get();
    outerScope->insertType(node->getIdentifier(), std::move(stub));

    auto enumSymbol = std::make_unique<Value>(node->getIdentifier(), enumTypePtr);
    enumSymbol->setCategory(ValueCategory::TYPE_SYMBOL);
    enumSymbol->setDeclarationKind(ValueDeclarationKind::ENUM);
    enumSymbol->setExported(node->isExported());
    enumSymbol->setDeclarationSpan(node->getNameSpan());
    enumSymbol->setDeclarationFilePath(mainFilePath);
    outerScope->insertSymbol(std::move(enumSymbol));
    node->setResolvedSymbol(outerScope->lookupStruct(node->getIdentifier()));

    Type* savedTemplateBeingDeclared = classTemplateBeingDeclared;
    size_t savedFieldCountExpected = classFieldCountExpected;
    classTemplateBeingDeclared = enumTypePtr;
    classFieldCountExpected = node->getValueDecls().size();
    for (const EnumValueDecl& value : node->getValueDecls()) {
      if (TypeUtils::findIndexInEnumVariants(enumTypePtr, value.name) >= 0) {
        throw TypeCheckError(value.span, "Duplicate enum variant '{}'", value.name);
      }
      std::vector<Type*> payloadTypes;
      payloadTypes.reserve(value.payloadTypes.size());
      for (TypeExpr* payloadTypeExpr : value.getPayloadTypes()) {
        Type* payloadType = resolveType(result, payloadTypeExpr);
        payloadTypes.push_back(payloadType);
      }
      auto field = std::make_unique<Field>(value.name, enumTypePtr);
      field->setDeclarationSpan(value.span);
      field->setDeclarationFilePath(mainFilePath);
      auto memberSymbol = std::make_unique<Value>(value.name, enumTypePtr);
      memberSymbol->setCategory(ValueCategory::DIRECT_VALUE);
      memberSymbol->setDeclarationKind(ValueDeclarationKind::ENUM_MEMBER);
      memberSymbol->setDeclarationSpan(value.span);
      memberSymbol->setDeclarationFilePath(mainFilePath);
      field->setDeclarationSymbol(std::move(memberSymbol));
      enumTypePtr->addField(std::move(field));

      auto variant = std::make_unique<EnumVariant>(value.name, std::move(payloadTypes));
      variant->setDeclarationSpan(value.span);
      variant->setDeclarationFilePath(mainFilePath);
      enumTypePtr->addEnumVariant(std::move(variant));
    }
    finalizeSpecializedTypesForTemplate(enumTypePtr);
    registerEnumSyntheticMembers(node, enumTypePtr, outerScope);
    classTemplateBeingDeclared = savedTemplateBeingDeclared;
    classFieldCountExpected = savedFieldCountExpected;
  } else if (enumTypePtr == nullptr) {
    throw TypeCheckError(node->getNameSpan(), "Enum not found: {}", node->getIdentifier());
  }

  enumTypePtr->setGenericParams(node->getGenericParams());
  SymbolTable* savedMethodInsertScope = currentMethodInsertScope;
  Type* savedEnumType = currentEnumType;
  bool const savedNominalExported = currentClassExported;
  currentMethodInsertScope = outerScope;
  currentEnumType = enumTypePtr;
  currentClassExported = node->isExported();
  for (FuncDecl* func : node->getMethods()) {
    if (func->getName() == "deinit") {
      throw TypeCheckError(func->getNameSpan(),
                           "Only classes can declare `deinit`; enum values are not destroyed one "
                           "by one");
    }
    SymbolTable* methodScope = scope->createChildBlock("enum_method");
    scope = methodScope;
    if (!func->getIsStatic()) {
      auto selfSym = std::make_unique<Value>("self", enumTypePtr);
      selfSym->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
      selfSym->setDeclarationKind(ValueDeclarationKind::PARAMETER);
      selfSym->setDeclarationSpan(func->getNameSpan());
      selfSym->setDeclarationFilePath(mainFilePath);
      scope->insertSymbol(std::move(selfSym));
    }
    result = func->accept(*this);
    scope = scope->getParent();
  }
  currentClassExported = savedNominalExported;
  currentEnumType = savedEnumType;
  currentMethodInsertScope = savedMethodInsertScope;
  scope = outerScope;
  currentGenericTypes = std::move(savedGenerics);
  return result;
}

void Typechecker::registerSynthesizedClassConstructor(const Class* node, Type* classTypePtr,
                                                      SymbolTable* outerScope) {
  Type* selfPtrType = types.pointerTo(classTypePtr);
  std::vector<std::unique_ptr<Field>> paramFields;
  paramFields.push_back(std::make_unique<Field>("self", selfPtrType));
  std::vector<Type*> lookupTypes = {selfPtrType};
  for (Field* tf : classTypePtr->getFields()) {
    if (tf->defaultValue != nullptr) {
      continue;
    }
    if (VarDecl* vd = Typechecker::findVarDeclWithName(node->getFields(), tf->name);
        vd != nullptr && vd->getValue() != nullptr) {
      continue;
    }
    Type* storageTy = tf->type;
    Type* paramType = typeAsPtrIfClassForOverload(storageTy);
    if (paramType == nullptr) {
      throw TypeCheckError(node->getNameSpan(),
                           "Synthesized constructor cannot infer type for field '{}'", tf->name);
    }
    lookupTypes.push_back(paramType);
    paramFields.push_back(std::make_unique<Field>(tf->name, paramType));
  }
  Type* voidRet = types.primitive(BaseType::TY_VOID);
  auto funcType = std::make_unique<Type>(BaseType::TY_FUNCTION, nullptr, std::move(paramFields));
  funcType->setReturnType(voidRet);
  Type* funcTypePtr = cacheType(std::move(funcType));

  if (outerScope->lookupFunction("new", lookupTypes, FunctionLookupKind::OVERLOAD_IDENTITY) !=
      nullptr) {
    throw TypeCheckError(node->getNameSpan(), "Constructor 'new' already registered for class {}",
                         node->getIdentifier());
  }
  auto ctorSym = std::make_unique<Value>("new", funcTypePtr);
  ctorSym->setCategory(ValueCategory::CALLABLE_SYMBOL);
  ctorSym->setDeclarationKind(ValueDeclarationKind::METHOD);
  ctorSym->setExported(node->isExported());
  ctorSym->setMemberDeclaredInClass(classTypePtr);
  ctorSym->setDeclarationSpan(node->getNameSpan());
  ctorSym->setDeclarationFilePath(mainFilePath);
  outerScope->insertSymbol(std::move(ctorSym));
  Value* ctorFunc =
      outerScope->lookupFunction("new", lookupTypes, FunctionLookupKind::OVERLOAD_IDENTITY);
  if (ctorFunc == nullptr) {
    throw TypeCheckError(node->getNameSpan(), "Internal error registering synthesized constructor");
  }
  SymbolTable* body = outerScope->createChildBlock("function");
  ctorFunc->setBodyScope(body);
  auto selfParam = std::make_unique<Value>("self", selfPtrType);
  selfParam->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
  selfParam->setDeclarationKind(ValueDeclarationKind::PARAMETER);
  selfParam->setDeclarationSpan(node->getNameSpan());
  selfParam->setDeclarationFilePath(mainFilePath);
  body->insertSymbol(std::move(selfParam));
  for (size_t i = 1; i < lookupTypes.size(); ++i) {
    std::string const pname = funcTypePtr->getFields()[i]->name;
    auto ps = std::make_unique<Value>(pname, lookupTypes[i]);
    ps->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
    ps->setDeclarationKind(ValueDeclarationKind::PARAMETER);
    ps->setDeclarationSpan(node->getNameSpan());
    ps->setDeclarationFilePath(mainFilePath);
    body->insertSymbol(std::move(ps));
  }
}

void Typechecker::checkDeinitDeclaration(const FuncDecl* method) {
  if (method->getIsStatic()) {
    throw TypeCheckError(method->getNameSpan(), "`deinit` cannot be static: it runs on an object");
  }
  const TypeExpr* ret = method->getReturnType();
  if (!method->getParameters().empty() || !method->getGenericParams().empty() ||
      (ret != nullptr && ret->getType() != TokenType::VOID_TYPE)) {
    throw TypeCheckError(method->getNameSpan(),
                         "`deinit` takes no parameters and returns nothing: `func deinit()`");
  }
  if (method->getDeclaresOverload()) {
    throw TypeCheckError(method->getNameSpan(),
                         "`deinit` does not override: every class in a hierarchy runs its own, "
                         "the subclass's first; remove `overload`");
  }
}

void Typechecker::mergeClassVtableOrder(const Class* node, Type* classTy,
                                        SymbolTable* methodLookupScope) {
  std::vector<std::string> order;
  std::unordered_map<std::string, size_t> slotIndex;
  if (Type* sup = classTy->getClassSuperclass()) {
    Type* supForVtable = sup;
    if (auto it = specializedTypeToTemplate.find(sup); it != specializedTypeToTemplate.end()) {
      supForVtable = it->second;
    }
    order = supForVtable->getClassVtableMethodOrder();
    for (size_t i = 0; i < order.size(); ++i) {
      slotIndex[order[i]] = i;
    }
  }
  for (FuncDecl* m : node->getMethods()) {
    if (m->getName() == "deinit") {
      // The class's destroy function calls it when the last reference goes away (see
      // Codegen::emitClassDeinitCalls). Every class in a chain runs its own, so it is not
      // virtual and never overrides the base's.
      checkDeinitDeclaration(m);
      continue;
    }
    if (m->getName() == "new" || m->getIsStatic()) {
      continue;
    }
    std::string methodKey = vtableMethodKey(m->getResolvedSymbol());
    if (methodKey.empty()) {
      methodKey = m->getName();
    }
    if (slotIndex.contains(methodKey)) {
      if (!m->getDeclaresOverload()) {
        throw TypeCheckError(m->getNameSpan(),
                             "Method overrides an inherited method; add the `overload` keyword "
                             "before `func`");
      }
      Value* derivedSym = m->getResolvedSymbol();
      if (derivedSym != nullptr && methodLookupScope != nullptr) {
        Value* baseSym =
            findInheritedVirtualMethodSymbol(methodLookupScope, classTy, m->getName(), derivedSym);
        if (baseSym != nullptr) {
          Type* derivedTy = derivedSym->getType();
          Type* baseTy = baseSym->getType();
          if (!virtualOverrideSignaturesMatch(derivedTy, baseTy)) {
            throw TypeCheckError(m->getNameSpan(),
                                 "Method override must match inherited signature (parameters after "
                                 "`self` and return type); inherited {}, overriding {}",
                                 baseTy != nullptr ? baseTy->toString() : std::string("?"),
                                 derivedTy != nullptr ? derivedTy->toString() : std::string("?"));
          }
        }
      }
      continue;
    }
    slotIndex[methodKey] = order.size();
    order.push_back(std::move(methodKey));
  }
  classTy->setClassVtableMethodOrder(std::move(order));
}

auto Typechecker::declareClassStub(const Class* node, SymbolTable* outerScope) -> Type* {
  if (outerScope->lookupType(node->getIdentifier()) != nullptr) {
    throw TypeCheckError(node->getNameSpan(), "Duplicate class definition: {}",
                         node->getIdentifier());
  }
  auto stub =
      std::make_unique<Type>(BaseType::TY_CLASS, nullptr, std::vector<std::unique_ptr<Field>>{});
  stub->setDisplayName(node->getIdentifier() + makeGenericDisplaySuffix(node->getGenericParams()));
  stub->setDeclarationSpan(node->getNameSpan());
  stub->setDeclarationFilePath(mainFilePath);
  stub->setBuiltinStringClass(node->getIdentifier() == "str" && mainFileIsPrelude());
  stub->setGenericParams(node->getGenericParams());
  stub->setImplTraitNames(node->getImplTraitNames());
  Type* classTypePtr = stub.get();
  outerScope->insertType(node->getIdentifier(), std::move(stub));
  classAstByType[classTypePtr] = node;
  auto classSymbol = std::make_unique<Value>(node->getIdentifier(), classTypePtr);
  classSymbol->setCategory(ValueCategory::TYPE_SYMBOL);
  classSymbol->setDeclarationKind(ValueDeclarationKind::CLASS);
  classSymbol->setExported(node->isExported());
  classSymbol->setDeclarationSpan(node->getNameSpan());
  classSymbol->setDeclarationFilePath(mainFilePath);
  outerScope->insertSymbol(std::move(classSymbol));
  node->setResolvedSymbol(outerScope->lookupStruct(node->getIdentifier()));
  return classTypePtr;
}

auto Typechecker::hoistClassDeclarations(const Compound* node) -> void {
  // Top-level classes may refer to each other in any order (a field, parameter or return type
  // naming a class declared further down), as in Python or TypeScript: declare every class's
  // name before any class body is checked.
  for (Statement* elem : node->getChildren()) {
    auto* classNode = llvm::dyn_cast_if_present<Class>(elem);
    if (classNode == nullptr) {
      continue;
    }
    try {
      declareClassStub(classNode, scope);
      hoistedClassDecls.insert(classNode);
    } catch (const TypeCheckError& err) {
      recoverFromTypeError(err);
    }
  }
}

auto Typechecker::visit(const Class* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  auto savedGenerics = currentGenericTypes;
  SymbolTable* outerScope = scope;
  SymbolTable* classGenericScope = outerScope->createChildBlock("class_generics");
  scope = classGenericScope;
  node->setGenericScope(classGenericScope);
  for (const auto& param : node->getGenericParamDecls()) {
    auto* genericType = cacheType(std::make_unique<Type>(param.name));
    currentGenericTypes[param.name] = genericType;
  }
  insertGenericParamSymbols(classGenericScope, node->getGenericParamDecls(), currentGenericTypes,
                            mainFilePath);

  Type* classTypePtr = outerScope->lookupType(node->getIdentifier());
  if (declarationPass) {
    if (hoistedClassDecls.erase(node) == 0U) {
      classTypePtr = declareClassStub(node, outerScope);
    }

    if (node->getBaseType() != nullptr) {
      Type* superType = (result = node->getBaseType()->accept(*this))->getType();
      if (superType == nullptr || !superType->is(BaseType::TY_CLASS)) {
        throw TypeCheckError(node->getBaseTypeSpan(), "Superclass must be a class type");
      }
      std::unordered_set<Type*> seen;
      for (Type* t = superType; t != nullptr; t = t->getClassSuperclass()) {
        if (!seen.insert(t).second) {
          throw TypeCheckError(node->getBaseTypeSpan(), "Cyclic inheritance in superclass chain");
        }
        if (t->isEqual(classTypePtr)) {
          throw TypeCheckError(node->getBaseTypeSpan(), "Cyclic inheritance");
        }
        if (auto it = specializedTypeToTemplate.find(t);
            it != specializedTypeToTemplate.end() && it->second->isEqual(classTypePtr)) {
          throw TypeCheckError(node->getBaseTypeSpan(), "Cyclic inheritance");
        }
      }
      classTypePtr->setClassSuperclass(superType);
      markClassHasDerivedClass(superType);
      for (Field* bf : superType->getFields()) {
        classTypePtr->addField(Typechecker::cloneFieldForInheritance(bf));
      }
    }

    classTemplateBeingDeclared = classTypePtr;
    classFieldCountExpected = classTypePtr->getFields().size();
    for (VarDecl* f : node->getFields()) {
      if (!f->getIsStatic()) {
        classFieldCountExpected++;
      }
    }

    for (VarDecl* field : node->getFields()) {
      std::string const fname = field->getIdentifier()->getValue();
      for (Field* existing : classTypePtr->getFields()) {
        if (existing->name == fname) {
          throw TypeCheckError(
              field->getSpan(),
              "Field '{}' conflicts with a superclass field or duplicate declaration", fname);
        }
      }
      for (Field* existing : classTypePtr->getStaticFields()) {
        if (existing->name == fname) {
          throw TypeCheckError(field->getSpan(), "Duplicate static field '{}'", fname);
        }
      }
      Type* fieldType = nullptr;
      Type* initType = nullptr;
      if (field->getType() != nullptr) {
        fieldType = (result = field->getType()->accept(*this))->getType();
      }
      if (field->getValue() != nullptr) {
        // The declared type is the initializer's context (`var items: list<T> = []`).
        visitExprWithExpectedType(result, field->getValue(), fieldType);
        initType = result->getType();
        if (fieldType != nullptr) {
          if (!isLosslesslyAssignableTo(initType, fieldType)) {
            throw TypeCheckError(
                field->getSpan(),
                "Class field initializer type {} is not assignable to declared type {}",
                initType->toString(), fieldType->toString());
          }
        } else {
          fieldType = initType;
        }
      }
      if (fieldType == nullptr) {
        throw TypeCheckError(field->getSpan(), "Class field has no type");
      }
      if (!node->getGenericParamDecls().empty() && field->getIsStatic()) {
        std::unordered_set<std::string> classParamNames;
        classParamNames.reserve(node->getGenericParamDecls().size());
        for (const auto& p : node->getGenericParamDecls()) {
          classParamNames.insert(p.name);
        }
        if (typeUsesClassTypeParameter(fieldType, classParamNames)) {
          throw TypeCheckError(field->getSpan(),
                               "Static field type cannot use the class's generic parameters");
        }
        if (initType != nullptr && typeUsesClassTypeParameter(initType, classParamNames)) {
          throw TypeCheckError(
              field->getSpan(),
              "Static field initializer type cannot use the class's generic parameters");
        }
      }
      auto fieldEntry = std::make_unique<Field>(field->getIdentifier()->getValue(), fieldType);
      fieldEntry->setDeclarationSpan(field->getIdentifier()->getSpan());
      fieldEntry->setDeclarationFilePath(mainFilePath);
      auto fieldSymbol = std::make_unique<Value>(field->getIdentifier()->getValue(), fieldType,
                                                 SymbolState::INITIALIZED);
      fieldSymbol->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
      fieldSymbol->setDeclarationKind(ValueDeclarationKind::PROPERTY);
      fieldSymbol->setMutable(field->getMutability());
      fieldSymbol->setPrivateMember(field->getIsPrivate());
      fieldSymbol->setMemberDeclaredInClass(classTypePtr);
      fieldSymbol->setDeclarationSpan(field->getIdentifier()->getSpan());
      fieldSymbol->setDeclarationFilePath(mainFilePath);
      if (fieldType != nullptr && fieldType->is(BaseType::TY_FUNCTION)) {
        fieldSymbol->setStoresFuncValuePair(true);
      }
      field->setResolvedSymbol(fieldSymbol.get());
      fieldEntry->setDeclarationSymbol(std::move(fieldSymbol));
      if (field->getIsStatic()) {
        classTypePtr->addStaticField(std::move(fieldEntry));
      } else {
        classTypePtr->addField(std::move(fieldEntry));
      }
    }

    finalizeSpecializedTypesForTemplate(classTypePtr);
    classTemplateBeingDeclared = nullptr;
    classFieldCountExpected = 0;
  } else {
    if (classTypePtr == nullptr) {
      throw TypeCheckError(node->getNameSpan(), "Class not found: {}", node->getIdentifier());
    }
  }

  classTypePtr->setGenericParams(node->getGenericParams());
  classTypePtr->setImplTraitNames(node->getImplTraitNames());
  auto* selfPtrType = types.pointerTo(classTypePtr);
  SymbolTable* savedMethodInsertScope = currentMethodInsertScope;
  bool const savedClassExportedFlag = currentClassExported;
  currentClassExported = node->isExported();
  for (FuncDecl* func : node->getMethods()) {
    currentClassType = classTypePtr;
    currentMethodInsertScope = outerScope;
    SymbolTable* methodScope = scope->createChildBlock("method");
    scope = methodScope;
    if (!func->getIsStatic()) {
      auto selfSym = std::make_unique<Value>("self", selfPtrType);
      selfSym->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
      // A parameter like the others: a lambda in the method captures it.
      selfSym->setDeclarationKind(ValueDeclarationKind::PARAMETER);
      scope->insertSymbol(std::move(selfSym));
    }
    result = func->accept(*this);
    scope = scope->getParent();
    currentClassType = nullptr;
  }
  currentClassExported = savedClassExportedFlag;
  currentMethodInsertScope = savedMethodInsertScope;

  if (declarationPass) {
    mergeClassVtableOrder(node, classTypePtr, outerScope);
    bool hasExplicitNew = false;
    for (FuncDecl* m : node->getMethods()) {
      if (m->getName() == "new") {
        hasExplicitNew = true;
        break;
      }
    }
    if (classTypePtr->getClassSuperclass() != nullptr && !hasExplicitNew) {
      throw TypeCheckError(node->getNameSpan(),
                           "Class with a superclass must define `func new` (call super.new to "
                           "initialize the base)");
    }
    if (!hasExplicitNew) {
      registerSynthesizedClassConstructor(node, classTypePtr, outerScope);
    }
  }

  if (!declarationPass) {
    classesPendingUnusedMemberDiagnosis.push_back(node);
  }

  if (declarationPass) {
    // Impl check runs in the declaration pass so default trait methods are registered before user
    // code in the second pass. Trait requirement *signatures* may reference classes declared later
    // in the file (resolved when checking each class after that class's type exists).
    // Top-level classes are checked once every class is declared: an impl's method may return a
    // class declared further down (`str.iter() -> str_iter`).
    if (deferTraitImplChecks) {
      pendingTraitImplChecks.push_back(
          {node, classTypePtr, outerScope, scope, currentGenericTypes, currentClassType});
    } else {
      checkTraitImplementation(result, node, classTypePtr, outerScope);
    }
  } else {
    typecheckTraitDefaultBodies(result, node, classTypePtr, outerScope);
  }

  scope = outerScope;
  currentGenericTypes = std::move(savedGenerics);
  return result;
}

auto Typechecker::visit(const TraitDecl* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  if (declarationPass) {
    const std::string& traitName = node->getIdentifier();
    if (traitRegistry.contains(traitName)) {
      // registerTraitsFromImportedModule may have pre-registered stdlib traits from a cached parse;
      // compiling that module as main uses a fresh parse — same name, not a user duplicate.
      if (scope->lookupType(traitName) != nullptr) {
        throw TypeCheckError(node->getNameSpan(), "Duplicate trait '{}'", traitName);
      }
    }
    traitRegistry[traitName] = node;

    if (scope->lookupType(traitName) != nullptr) {
      return result;
    }
    {
      auto traitType = std::make_unique<Type>(BaseType::TY_TRAIT_EXISTENTIAL, nullptr);
      traitType->setDisplayName(traitName);
      scope->insertType(traitName, std::move(traitType));
    }
    Type* traitTypePtr = scope->lookupType(traitName);
    auto traitSym = std::make_unique<Value>(traitName, traitTypePtr);
    traitSym->setCategory(ValueCategory::TYPE_SYMBOL);
    traitSym->setDeclarationKind(ValueDeclarationKind::TRAIT);
    traitSym->setExported(node->isExported());
    traitSym->setDeclarationSpan(node->getNameSpan());
    traitSym->setDeclarationFilePath(mainFilePath);
    scope->insertSymbol(std::move(traitSym));
    return result;
  }

  // Second pass: resolve requirement signatures (may reference classes declared later in the file).
  auto savedTraitGenerics = currentGenericTypes;
  for (const auto& p : node->getGenericParamDecls()) {
    currentGenericTypes[p.name] = cacheType(std::make_unique<Type>(p.name));
  }

  traitMethodSignatures[node->getIdentifier()].clear();
  Type* traitTy = scope->lookupType(node->getIdentifier());
  for (FuncDecl* req : node->getRequirements()) {
    if (req->getName() == "new") {
      throw TypeCheckError(req->getNameSpan(), "Traits cannot declare constructor 'new'");
    }
    if (traitTy != nullptr) {
      traitMethodSignatures[node->getIdentifier()][req->getName()].push_back(
          buildMethodFunctionType(result, req, traitTy));
    }
  }
  currentGenericTypes = std::move(savedTraitGenerics);
  return result;
}

auto Typechecker::buildMethodFunctionType(std::unique_ptr<lesma::Value>& result, FuncDecl* decl,
                                          Type* classType) -> Type* {
  std::vector<std::unique_ptr<Field>> paramFields;
  if (!decl->getIsStatic()) {
    Type* selfPtr = types.pointerTo(classType);
    paramFields.push_back(std::make_unique<Field>("self", selfPtr));
  }
  for (Parameter* param : decl->getParameters()) {
    if (param->type != nullptr) {
      result = param->type->accept(*this);
    } else {
      throw TypeCheckError(decl->getSpan(), "Parameter {} has no type", param->name);
    }
    Type* paramType = typeAsPtrIfClassForOverload(result->getType());
    paramFields.push_back(std::make_unique<Field>(param->name, paramType));
  }
  result = decl->getReturnType()->accept(*this);
  Type* returnType = wrapReturnTypeIfNominal(result->getType());
  auto funcType = std::make_unique<Type>(BaseType::TY_FUNCTION, nullptr, std::move(paramFields));
  funcType->setReturnType(returnType);
  return cacheType(std::move(funcType));
}

auto Typechecker::registerTraitDefaultMethodSymbol(std::unique_ptr<lesma::Value>& result,
                                                   SymbolTable* insertScope, Type* classType,
                                                   FuncDecl* req) -> void {
  Type* selfPtr = typeAsPtrIfClassForOverload(classType);
  std::vector<Type*> lookupArgs = traitRequirementParamLookupTypes(result, selfPtr, req);
  if (insertScope->lookupFunction(req->getName(), lookupArgs,
                                  FunctionLookupKind::OVERLOAD_IDENTITY) != nullptr) {
    return;
  }
  Type* funcTypePtr = buildMethodFunctionType(result, req, classType);
  auto declaredFunc = std::make_unique<Value>(req->getName(), funcTypePtr);
  declaredFunc->setCategory(ValueCategory::CALLABLE_SYMBOL);
  declaredFunc->setDeclarationKind(ValueDeclarationKind::METHOD);
  declaredFunc->setExported(false);
  declaredFunc->setDeclarationSpan(req->getNameSpan());
  declaredFunc->setDeclarationFilePath(mainFilePath);
  insertScope->insertSymbol(std::move(declaredFunc));
  Value* funcSymbol = insertScope->lookupFunction(req->getName(), lookupArgs,
                                                  FunctionLookupKind::OVERLOAD_IDENTITY);
  if (funcSymbol == nullptr) {
    return;
  }
  req->setResolvedSymbol(funcSymbol);
  SymbolTable* child = insertScope->createChildBlock("trait_default");
  funcSymbol->setBodyScope(child);
  SymbolTable* savedScope = scope;
  scope = child;
  size_t paramOffset = 0U;
  if (!req->getIsStatic()) {
    auto selfSymbol = std::make_unique<Value>("self", selfPtr);
    selfSymbol->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
    scope->insertSymbol(std::move(selfSymbol));
    paramOffset = 1U;
  }
  for (size_t i = 0; i < req->getParameters().size(); ++i) {
    Parameter* param = req->getParameters()[i];
    auto paramSymbol = std::make_unique<Value>(param->name, lookupArgs[paramOffset + i]);
    paramSymbol->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
    paramSymbol->setDeclarationKind(ValueDeclarationKind::PARAMETER);
    paramSymbol->setDeclarationSpan(param->nameSpan);
    paramSymbol->setDeclarationFilePath(mainFilePath);
    param->setResolvedSymbol(paramSymbol.get());
    scope->insertSymbol(std::move(paramSymbol));
  }
  scope = savedScope;
}

auto Typechecker::mergeTraitImplTypeArgsIntoCurrentGenericEnv(std::unique_ptr<lesma::Value>& result,
                                                              const Class* classNode,
                                                              size_t traitClauseIndex,
                                                              const TraitDecl* trait) -> void {
  const auto& argLists = classNode->getImplTraitTypeArgs();
  if (traitClauseIndex >= argLists.size()) {
    throw TypeCheckError(classNode->getNameSpan(), "Internal: impl trait clause index");
  }
  const auto& typeArgExprs = argLists[traitClauseIndex];
  llvm::SMRange errSpan = classNode->getImplTraitSpans()[traitClauseIndex];
  const auto& traitGenParams = trait->getGenericParamDecls();
  if (traitGenParams.size() != typeArgExprs.size()) {
    if (!traitGenParams.empty() && typeArgExprs.empty()) {
      throw TypeCheckError(errSpan, "Trait {} requires {} type argument(s), e.g. `impl {}<...>`",
                           trait->getIdentifier(), traitGenParams.size(), trait->getIdentifier());
    }
    if (traitGenParams.empty() && !typeArgExprs.empty()) {
      throw TypeCheckError(errSpan, "Trait {} is not generic; remove type arguments in `impl`",
                           trait->getIdentifier());
    }
    throw TypeCheckError(errSpan, "Trait {} requires {} type argument(s), got {}",
                         trait->getIdentifier(), traitGenParams.size(), typeArgExprs.size());
  }
  std::unordered_map<std::string, Type*> merged = currentGenericTypes;
  for (size_t j = 0; j < traitGenParams.size(); ++j) {
    result = typeArgExprs[j]->accept(*this);
    merged[traitGenParams[j].name] = result->getType();
  }
  currentGenericTypes = std::move(merged);
}

auto Typechecker::typecheckTraitDefaultBodies(std::unique_ptr<lesma::Value>& result,
                                              const Class* classNode, Type* classType,
                                              SymbolTable* methodInsertScope) -> void {
  std::unordered_set<std::string> explicitSignatureKeys;
  for (FuncDecl* f : classNode->getMethods()) {
    Value* sym = f->getResolvedSymbol();
    if (sym == nullptr || sym->getType() == nullptr || !sym->getType()->is(BaseType::TY_FUNCTION)) {
      continue;
    }
    std::vector<Type*> lookupArgs;
    for (Field* fld : sym->getType()->getFields()) {
      lookupArgs.push_back(fld->type);
    }
    explicitSignatureKeys.insert(methodLookupSignatureKey(f->getName(), lookupArgs));
  }
  SymbolTable* savedListScope = scope;
  Type* savedClass = currentClassType;
  currentClassType = classType;
  const auto& implNames = classNode->getImplTraitNames();
  if (implNames.size() != classNode->getImplTraitTypeArgs().size()) {
    throw TypeCheckError(classNode->getNameSpan(), "Internal: impl trait metadata mismatch");
  }
  for (size_t ti = 0; ti < implNames.size(); ++ti) {
    const std::string& traitName = implNames[ti];
    if (Value* importStub = scope->lookupImportModuleSymbol(traitName); importStub != nullptr) {
      markValueRead(importStub);
    }
    auto trIt = traitRegistry.find(traitName);
    if (trIt == traitRegistry.end()) {
      continue;
    }
    const TraitDecl* trait = trIt->second;
    auto savedTraitGenerics = currentGenericTypes;
    mergeTraitImplTypeArgsIntoCurrentGenericEnv(result, classNode, ti, trait);
    for (FuncDecl* req : trait->getRequirements()) {
      if (req->getBody() == nullptr) {
        continue;
      }
      Type* selfPtr = typeAsPtrIfClassForOverload(classType);
      std::vector<Type*> lookupArgs = traitRequirementParamLookupTypes(result, selfPtr, req);
      if (explicitSignatureKeys.contains(methodLookupSignatureKey(req->getName(), lookupArgs))) {
        continue;
      }
      Value* funcSym = methodInsertScope->lookupFunction(req->getName(), lookupArgs,
                                                         FunctionLookupKind::OVERLOAD_IDENTITY);
      if (funcSym == nullptr || funcSym->getBodyScope() == nullptr) {
        continue;
      }
      currentFunction = funcSym;
      scope = funcSym->getBodyScope();
      functionScopeStack.push_back(scope);
      inTopLevel = false;
      auto savedTraitBounds = currentGenericParamTraitBounds;
      currentGenericParamTraitBounds.clear();
      result = req->getBody()->accept(*this);
      currentGenericParamTraitBounds = std::move(savedTraitBounds);
      Type* funcReturnType = funcSym->getType()->getReturnType();
      if (funcReturnType != nullptr && !funcReturnType->is(BaseType::TY_VOID) &&
          !blockAlwaysReturns(req->getBody())) {
        throw TypeCheckError(req->getSpan(),
                             "Non-void trait default may reach end without returning");
      }
      scope = savedListScope;
      currentFunction = nullptr;
      functionScopeStack.pop_back();
      inTopLevel = true;
    }
    currentGenericTypes = std::move(savedTraitGenerics);
  }
  currentClassType = savedClass;
}

auto Typechecker::checkTraitImplementation(std::unique_ptr<lesma::Value>& result,
                                           const Class* classNode, Type* classType,
                                           SymbolTable* methodInsertScope) -> void {
  const auto& implNames = classNode->getImplTraitNames();
  if (implNames.size() != classNode->getImplTraitTypeArgs().size()) {
    throw TypeCheckError(classNode->getNameSpan(), "Internal: impl trait metadata mismatch");
  }
  for (size_t ti = 0; ti < implNames.size(); ++ti) {
    const std::string& traitName = implNames[ti];
    if (Value* importStub = scope->lookupImportModuleSymbol(traitName); importStub != nullptr) {
      markValueRead(importStub);
    }
    auto trIt = traitRegistry.find(traitName);
    if (trIt == traitRegistry.end()) {
      throw TypeCheckError(classNode->getNameSpan(), "Unknown trait '{}'", traitName);
    }
    const TraitDecl* trait = trIt->second;
    auto savedTraitGenerics = currentGenericTypes;
    mergeTraitImplTypeArgsIntoCurrentGenericEnv(result, classNode, ti, trait);
    for (FuncDecl* req : trait->getRequirements()) {
      Type* expected = buildMethodFunctionType(result, req, classType);
      Type* selfPtr = typeAsPtrIfClassForOverload(classType);
      std::vector<Type*> lookupArgs = traitRequirementParamLookupTypes(result, selfPtr, req);
      Value* methodSym = methodInsertScope->lookupFunction(req->getName(), lookupArgs,
                                                           FunctionLookupKind::OVERLOAD_IDENTITY);
      if (methodSym == nullptr && req->getBody() != nullptr) {
        registerTraitDefaultMethodSymbol(result, methodInsertScope, classType, req);
        methodSym = methodInsertScope->lookupFunction(req->getName(), lookupArgs,
                                                      FunctionLookupKind::OVERLOAD_IDENTITY);
      }
      if (methodSym == nullptr) {
        throw TypeCheckError(classNode->getNameSpan(),
                             "Class {} does not implement trait method '{}' required by {}",
                             classNode->getIdentifier(), req->getName(), traitName);
      }
      if (traitName == "Iterable" && req->getName() == "iter") {
        const auto& traitGenParams = trait->getGenericParamDecls();
        if (!traitGenParams.empty()) {
          Type* elemTy = nullptr;
          if (auto it = currentGenericTypes.find(traitGenParams[0].name);
              it != currentGenericTypes.end()) {
            elemTy = it->second;
          }
          Type* retTy = methodSym->getType()->getReturnType();
          Type* iterClass = retTy;
          if (iterClass != nullptr && iterClass->is(BaseType::TY_PTR)) {
            iterClass = iterClass->getElementType();
          }
          if (elemTy != nullptr && iterClass != nullptr && iterClass->is(BaseType::TY_CLASS)) {
            if (isNullableType(elemTy)) {
              throw TypeCheckError(classNode->getNameSpan(),
                                   "Iterable type parameter {} cannot be nullable because "
                                   "Iterator.next() uses nil as the end-of-iteration sentinel",
                                   elemTy->toString());
            }
            Type* iterPtr = types.pointerTo(iterClass);
            Type* nextT = resolveMethodReturnType(iterPtr, "next", {}, classNode->getNameSpan());
            Type* yielded = getOptionalPayloadType(nextT);
            if (yielded == nullptr) {
              throw TypeCheckError(classNode->getNameSpan(),
                                   "Iterable: iter() must return an iterator whose next() returns "
                                   "an optional value, got {}",
                                   nextT != nullptr ? nextT->toString() : "void");
            }
            if (!yielded->isEqual(elemTy)) {
              throw TypeCheckError(classNode->getNameSpan(),
                                   "Iterable: iter() must return a type whose next() matches the "
                                   "Iterable type parameter (expected {}, got {})",
                                   elemTy->toString(), nextT->toString());
            }
          }
        }
      }
      if (!functionTypesMatchForTraitImpl(methodSym->getType(), expected)) {
        throw TypeCheckError(
            req->getNameSpan(),
            "Method '{}' has incompatible type for trait {}: expected {}, found {}", req->getName(),
            traitName, expected->toString(), methodSym->getType()->toString());
      }
    }
    currentGenericTypes = std::move(savedTraitGenerics);
  }
}

auto Typechecker::verifyGenericTraitBounds(Value* callee,
                                           const std::unordered_map<std::string, Type*>& subs,
                                           llvm::SMRange span) -> void {
  if (callee == nullptr || callee->getType() == nullptr ||
      !callee->getType()->is(BaseType::TY_FUNCTION)) {
    return;
  }
  Type* ft = callee->getType();
  const auto& names = ft->getGenericParams();
  const auto& boundsList = ft->getGenericParamTraitBounds();
  if (boundsList.empty()) {
    return;
  }
  for (size_t i = 0; i < names.size() && i < boundsList.size(); ++i) {
    for (const std::string& traitName : boundsList[i]) {
      auto it = subs.find(names[i]);
      if (it == subs.end() || it->second == nullptr) {
        continue;
      }
      Type* concrete = it->second;
      if (concrete->is(BaseType::TY_PTR) && concrete->getElementType() != nullptr &&
          concrete->getElementType()->is(BaseType::TY_CLASS)) {
        concrete = concrete->getElementType();
      }
      if (concrete->is(BaseType::TY_TRAIT_EXISTENTIAL) &&
          traitExistentialBaseName(concrete->toString()) == traitName) {
        continue; // a `Display` value satisfies `T: Display` (calls dispatch dynamically)
      }
      if (!concrete->is(BaseType::TY_CLASS)) {
        throw TypeCheckError(span, "Generic parameter {} must be a class type to satisfy trait {}",
                             names[i], traitName);
      }
      if (!classDeclaresTrait(concrete, traitName)) {
        throw TypeCheckError(span, "Type {} does not declare impl {}", concrete->toString(),
                             traitName);
      }
    }
  }
}

auto Typechecker::classDeclaresTrait(Type* classTy, const std::string& traitName) -> bool {
  if (classTy == nullptr) {
    return false;
  }
  if (traitName == "Display" && isStdListClassType(classTy)) {
    // A list is Display when its elements can be written (`list.str()`: `[1, 2]`), as Swift's
    // Array is CustomStringConvertible.
    return isAllowedStringInterpolationExprType(getStdListElementType(classTy));
  }
  if (auto sp = specializedTypeToTemplate.find(classTy); sp != specializedTypeToTemplate.end()) {
    classTy = sp->second;
  }
  return std::ranges::any_of(classTy->getImplTraitNames(),
                             [traitName](const std::string& n) -> bool { return n == traitName; });
}

} // namespace lesma
