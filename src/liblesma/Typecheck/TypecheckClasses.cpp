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

#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/SMLoc.h"
#include "llvm/Support/SaveAndRestore.h"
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

auto Typechecker::makeSymbol(std::string name, Type* type, ValueCategory category,
                             ValueDeclarationKind kind, llvm::SMRange span) const
    -> std::unique_ptr<Value> {
  auto symbol = std::make_unique<Value>(std::move(name), type);
  symbol->setCategory(category);
  symbol->setDeclarationKind(kind);
  symbol->setDeclarationSpan(span);
  symbol->setDeclarationFilePath(mainFilePath);
  return symbol;
}

auto Typechecker::makeGenericDisplaySuffix(const std::vector<std::string>& genericParamNames)
    -> std::string {
  return genericParamNames.empty() ? std::string()
                                   : "<" + llvm::join(genericParamNames, ", ") + ">";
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
  auto argNames = llvm::map_range(genericParamNames, [&](const std::string& name) -> std::string {
    auto it = env.find(name);
    return it != env.end() && it->second != nullptr ? it->second->toString() : name;
  });
  return baseName + "<" + llvm::join(argNames, ", ") + ">";
}

auto Typechecker::virtualOverrideSignaturesMatch(Type* derivedFn, Type* baseFn) -> bool {
  if (derivedFn == nullptr || !derivedFn->functionGenericSignatureEqual(baseFn)) {
    return false;
  }
  auto sameType = [](Type* derived, Type* base) -> bool {
    return derived == nullptr || base == nullptr ? derived == base : derived->isEqual(base);
  };
  auto df = derivedFn->getFields();
  auto bf = baseFn->getFields();
  if (df.size() != bf.size()) {
    return false;
  }
  for (size_t i = 1; i < df.size(); ++i) {
    if (!sameType(df[i]->type, bf[i]->type)) {
      return false;
    }
  }
  return sameType(derivedFn->getReturnType(), baseFn->getReturnType());
}

auto Typechecker::traitExistentialBaseName(const std::string& displayName) -> std::string {
  if (const auto pos = displayName.find('<'); pos != std::string::npos) {
    return displayName.substr(0U, pos);
  }
  return displayName;
}

auto Typechecker::traitKeyOf(Type* trait) const -> std::string {
  Type* const base = pointeeOrSelf(trait);
  if (base == nullptr) {
    return {};
  }
  Type* const declared =
      base->getSpecializationTemplate() != nullptr ? base->getSpecializationTemplate() : base;
  if (!declared->getTraitKey().empty()) {
    return declared->getTraitKey();
  }
  if (!base->getTraitKey().empty()) {
    return base->getTraitKey();
  }
  return Type::traitKeyName(base->getDisplayName());
}

auto Typechecker::traitKeyOfName(const std::string& name) -> std::string {
  // As a type written in this scope resolves (resolveCustomTypeExpr): a trait declared or
  // re-exported here, one a `from ... import` named, or one only that import's module knows.
  if (scope == nullptr) {
    return name;
  }
  Type* found = scope->lookupType(name);
  if (found == nullptr) {
    if (Value* sym = scope->lookupStruct(name);
        sym != nullptr && isTypeSymbolForCustomTypeName(sym)) {
      found = sym->getType();
    }
  }
  if (found == nullptr) {
    if (auto imported = importedNameToSource.find(name); imported != importedNameToSource.end()) {
      if (SymbolTable* importScope = getOrTypecheckImport(imported->second.first)) {
        found = importScope->lookupType(imported->second.second);
      }
    }
  }
  return found != nullptr && found->is(BaseType::TY_TRAIT_EXISTENTIAL) ? traitKeyOf(found) : name;
}

auto Typechecker::implTraitKeysOf(const Class* node) -> std::vector<std::string> {
  std::vector<std::string> keys;
  keys.reserve(node->getImplTraitNames().size());
  for (const std::string& name : node->getImplTraitNames()) {
    keys.push_back(traitKeyOfName(name));
  }
  return keys;
}

auto Typechecker::registeredTraitKey(const std::string& key) const -> std::string {
  if (traitRegistry.contains(key)) {
    return key;
  }
  // A bare name (Type::traitKeysMatch): the registered trait of that name, when only one has it
  // (no guess between two modules' traits).
  std::string found;
  for (const auto& [registered, decl] : traitRegistry) {
    if (Type::traitKeysMatch(registered, key)) {
      if (!found.empty()) {
        return {};
      }
      found = registered;
    }
  }
  return found;
}

auto Typechecker::registeredTrait(const std::string& key) const -> const TraitDecl* {
  auto it = traitRegistry.find(registeredTraitKey(key));
  return it != traitRegistry.end() ? it->second : nullptr;
}

auto Typechecker::traitKeyOfDecl(const TraitDecl* trait) const -> std::string {
  auto it = traitDeclKeys.find(trait);
  return it != traitDeclKeys.end() ? it->second : trait->getIdentifier();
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
  for (size_t i = 1; i < fields.size(); ++i) {
    key += "|" + (fields[i]->type != nullptr ? fields[i]->type->toString() : "?");
  }
  return key;
}

auto Typechecker::traitWitnessesForLowering(Type* cls, Type* trait) -> std::vector<Value*> {
  std::string const traitKey = registeredTraitKey(traitKeyOf(trait));
  for (Type* walk = pointeeOrSelf(cls); walk != nullptr; walk = walk->getClassSuperclass()) {
    auto it = traitWitnesses.find(templateOf(walk)->getDisplayName() + "\n" + traitKey);
    if (it != traitWitnesses.end()) {
      return it->second;
    }
  }
  return {};
}

auto Typechecker::traitRequirementsForLowering(Type* trait) -> std::vector<Type*> {
  Type* const base = pointeeOrSelf(trait);
  std::string const traitKey = traitKeyOf(base);
  std::vector<Type*> signatures;
  const TraitDecl* const decl = registeredTrait(traitKey);
  if (decl == nullptr) {
    return signatures;
  }
  const auto* env = specializationEnvOf(base);
  if (auto envIt = specializedTraitExistentialEnv.find(base);
      envIt != specializedTraitExistentialEnv.end()) {
    env = &envIt->second;
  }
  // The overloads of a name are recorded in the order its requirements are declared.
  std::unordered_map<std::string, size_t> seen;
  for (FuncDecl* requirement : decl->getRequirements()) {
    const std::vector<Type*>* overloads = traitMethodOverloads(traitKey, requirement->getName());
    size_t const nth = seen[requirement->getName()]++;
    if (overloads == nullptr || nth >= overloads->size()) {
      return {};
    }
    Type* const declared = (*overloads)[nth];
    signatures.push_back(env != nullptr ? substituteInType(declared, *env) : declared);
  }
  return signatures;
}

auto Typechecker::traitCallForLowering(Type* trait, const std::string& name,
                                       const std::vector<Type*>& argTypes)
    -> std::optional<TraitCall> {
  Type* const base = pointeeOrSelf(trait);
  std::string const traitKey = traitKeyOf(base);
  const TraitDecl* const decl = registeredTrait(traitKey);
  const std::vector<Type*>* overloads = traitMethodOverloads(traitKey, name);
  if (decl == nullptr || overloads == nullptr) {
    return std::nullopt;
  }
  // The requirements named `name`, each as this trait type declares it, against the arguments.
  const auto* env = specializationEnvOf(base);
  if (auto envIt = specializedTraitExistentialEnv.find(base);
      envIt != specializedTraitExistentialEnv.end()) {
    env = &envIt->second;
  }
  std::vector<Type*> candidates;
  for (Type* overload : *overloads) {
    candidates.push_back(env != nullptr ? substituteInType(overload, *env) : overload);
  }
  std::vector<Type*> args;
  for (Type* argType : argTypes) {
    args.push_back(typeAsPtrIfClassForOverload(argType));
  }
  Type* const matched = selectBestFunctionTypeMatchTail(candidates, args);
  if (matched == nullptr) {
    return std::nullopt;
  }
  size_t const nth = static_cast<size_t>(std::ranges::find(candidates, matched) - candidates.begin());
  size_t seen = 0;
  size_t slot = 0;
  for (FuncDecl* requirement : decl->getRequirements()) {
    if (requirement->getName() == name && seen++ == nth) {
      return TraitCall{.slot = slot, .signature = matched};
    }
    ++slot;
  }
  return std::nullopt;
}

auto Typechecker::vtableMethods(Type* cls) -> std::vector<Value*> {
  cls = pointeeOrSelf(cls);
  std::vector<Value*> methods;
  if (cls == nullptr || !cls->is(BaseType::TY_CLASS)) {
    return methods;
  }
  for (const std::string& key : templateOf(cls)->getClassVtableMethodOrder()) {
    std::string const name = key.substr(0, key.find('|'));
    Value* implementation = nullptr;
    for (Type* walk = cls; walk != nullptr && implementation == nullptr;
         walk = walk->getClassSuperclass()) {
      for (Value* candidate : methodsNamed(name, templateOf(walk))) {
        if (!candidate->isStaticMethod() && vtableMethodKey(candidate) == key) {
          implementation = candidate;
          break;
        }
      }
    }
    methods.push_back(implementation);
  }
  return methods;
}

auto Typechecker::vtableSlotOf(Type* cls, const Value* method) -> std::optional<size_t> {
  cls = pointeeOrSelf(cls);
  if (cls == nullptr || method == nullptr || method->isStaticMethod() ||
      method->getName() == "new" || method->getName() == "deinit") {
    return std::nullopt;
  }
  const auto& order = templateOf(cls)->getClassVtableMethodOrder();
  auto it = std::ranges::find(order, vtableMethodKey(method));
  return it == order.end() ? std::nullopt
                           : std::optional<size_t>(static_cast<size_t>(it - order.begin()));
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
  // The derived method's parameter types, with each superclass in turn as the receiver.
  std::vector<Type*> lookupTypes;
  for (Field* field : derivedFnTy->getFields()) {
    lookupTypes.push_back(field->type);
  }
  if (lookupTypes.empty()) {
    return nullptr;
  }
  for (Type* walk = subclassTy->getClassSuperclass(); walk != nullptr;
       walk = walk->getClassSuperclass()) {
    lookupTypes[0] = types.pointerTo(walk);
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
  return contextClass->isEqual(declaredIn) ||
         templateOf(contextClass)->isEqual(templateOf(declaredIn));
}

auto Typechecker::enforcePrivateMemberReadable(llvm::SMRange span, Value* member) -> void {
  if (member == nullptr || !member->isPrivateMember() || resolvingForLowering) {
    return;
  }
  Type* declaredIn = member->getMemberDeclaredInClass();
  if (declaredIn != nullptr && !classLexicalScopeMatchesForPrivate(currentClassType, declaredIn)) {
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
    if (outerScope->lookupFunction(variant->name, ctorParamTypes,
                                   FunctionLookupKind::OVERLOAD_IDENTITY) != nullptr) {
      throw TypeCheckError(variant->getDeclarationSpan(),
                           "Enum variant constructor '{}' conflicts with an existing symbol",
                           variant->name);
    }
    auto ctorSym = makeSymbol(variant->name, ctorTypePtr, ValueCategory::CALLABLE_SYMBOL,
                              ValueDeclarationKind::METHOD, variant->getDeclarationSpan());
    ctorSym->setExported(node->isExported());
    ctorSym->setStaticMethod(true);
    ctorSym->setEnumVariantConstructor(true);
    ctorSym->setMemberDeclaredInClass(enumTypePtr);
    outerScope->insertSymbol(std::move(ctorSym));
  }
}

auto Typechecker::traitRequirementParamLookupTypes(Type* selfPtr, const FuncDecl* req)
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
      lookupArgs.push_back(typeAsPtrIfClassForOverload(resolveType(p->type.get())));
    }
  }
  return lookupArgs;
}

auto Typechecker::runPendingTraitImplChecks() -> void {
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
      checkTraitImplementation(check.classNode, check.classType, check.outerScope);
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

void Typechecker::markClassesWithoutVtableSlot(const Compound* ast) {
  // Only top-level declarations: a class is exported or not there. Generic classes keep the slot
  // (their specializations are laid out in whichever module instantiates them).
  for (const Statement* statement : ast->getChildren()) {
    const auto* classNode = llvm::dyn_cast_if_present<Class>(statement);
    if (classNode == nullptr || classNode->isExported() || !classNode->getGenericParams().empty() ||
        classNode->getBaseType() != nullptr || classNode->getResolvedSymbol() == nullptr) {
      continue;
    }
    Type* classType = classNode->getResolvedSymbol()->getType();
    if (classType != nullptr && classType->is(BaseType::TY_CLASS) &&
        classType->getClassSuperclass() == nullptr && !classType->getClassHasDerivedClass() &&
        classType->getGenericParams().empty()) {
      classType->setClassWithoutVtableSlot(true);
    }
  }
}

void Typechecker::diagnoseUnusedNonExportedClassMembers(const Class* classNode) {
  if (warningDiagnostics == nullptr || declarationPass || classNode == nullptr) {
    return;
  }
  for (VarDecl* field : classNode->getFields()) {
    // A field of an exported class is part of the module's interface, as its methods are.
    if (field->isExported() || classNode->isExported()) {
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

auto Typechecker::methodIsCalledImplicitly(const Class* classNode, const FuncDecl* method) -> bool {
  // Operators run from generic code too (`list<T>.sort` uses `<`), overrides through the
  // base class, and trait methods through the trait (`str()` of Display in `"${x}"`): none of
  // those calls mark the method itself.
  if (method->getName().starts_with("__operator_") || method->getDeclaresOverload() ||
      method->getName() == "deinit") {
    return true;
  }
  // A decorated method's body is called by what its decorators returned.
  if (method->getName().starts_with(Parser::UNDECORATED_PREFIX) || method->isWrittenByDerive()) {
    return true;
  }
  for (const std::string& traitName : classNode->getImplTraitNames()) {
    if (auto it = traitMethodSignatures.find(registeredTraitKey(traitKeyOfName(traitName)));
        it != traitMethodSignatures.end() && it->second.contains(method->getName())) {
      return true;
    }
  }
  return false;
}

auto Typechecker::enterGenericScope(const std::vector<GenericParamDecl>& genericParams)
    -> SymbolTable* {
  scope = scope->createChildBlock();
  for (const auto& param : genericParams) {
    currentGenericTypes[param.name] = cacheType(std::make_unique<Type>(param.name));
  }
  insertGenericParamSymbols(scope, genericParams, currentGenericTypes, mainFilePath);
  return scope;
}

auto Typechecker::typeStoresInline(Type* type, Type* inner) -> bool {
  if (type == nullptr) {
    return false;
  }
  if (type == inner) {
    return true;
  }
  if (type->is(BaseType::TY_UNION)) {
    return llvm::any_of(type->getUnionMembers(),
                        [inner](Type* member) -> bool { return typeStoresInline(member, inner); });
  }
  if (type->is(BaseType::TY_TUPLE)) {
    return llvm::any_of(type->getFields(), [inner](const Field* field) -> bool {
      return typeStoresInline(field->type, inner);
    });
  }
  return false;
}

auto Typechecker::declareEnumStub(const Enum* node, SymbolTable* outerScope) -> Type* {
  if (outerScope->lookupType(node->getIdentifier()) != nullptr) {
    throw TypeCheckError(node->getNameSpan(), "Duplicate enum definition: {}",
                         node->getIdentifier());
  }
  auto stub =
      std::make_unique<Type>(BaseType::TY_ENUM, nullptr, std::vector<std::unique_ptr<Field>>{});
  stub->setDisplayName(node->getIdentifier() + makeGenericDisplaySuffix(node->getGenericParams()));
  stub->setDeclarationSpan(node->getNameSpan());
  stub->setDeclarationFilePath(mainFilePath);
  setGenericSignature(stub.get(), node->getGenericParamDecls());
  Type* enumTypePtr = stub.get();
  outerScope->insertType(node->getIdentifier(), std::move(stub));

  auto enumSymbol = makeSymbol(node->getIdentifier(), enumTypePtr, ValueCategory::TYPE_SYMBOL,
                               ValueDeclarationKind::ENUM, node->getNameSpan());
  enumSymbol->setExported(node->isExported());
  enumSymbol->setAttributes(node->getAttributes());
  outerScope->insertSymbol(std::move(enumSymbol));
  node->setResolvedSymbol(outerScope->lookupStruct(node->getIdentifier()));
  return enumTypePtr;
}

auto Typechecker::visit(const Enum* node) -> void {
  auto savedGenerics = currentGenericTypes;
  // Its type parameters' bounds hold in its whole body (`Node<T>?` fields, methods).
  llvm::SaveAndRestore<decltype(currentGenericParamTraitBounds)> const savedBounds(
      currentGenericParamTraitBounds, traitBoundsOf(node->getGenericParamDecls()));
  SymbolTable* outerScope = scope;
  node->setGenericScope(enterGenericScope(node->getGenericParamDecls()));

  Type* enumTypePtr = outerScope->lookupType(node->getIdentifier());
  if (declarationPass) {
    if (hoistedTypeDecls.erase(node) == 0U) {
      enumTypePtr = declareEnumStub(node, outerScope);
    }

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
        payloadTypes.push_back(resolveType(payloadTypeExpr));
        // An enum is stored inline, so one that held itself would have no size (codegen
        // recursed until the stack ran out).
        if (typeStoresInline(payloadTypes.back(), enumTypePtr)) {
          throw TypeCheckError(
              value.span,
              "Enum '{0}' cannot hold itself directly in variant '{1}': put the nested value "
              "behind a reference, such as list<{0}> or a class that holds one",
              node->getIdentifier(), value.name);
        }
      }
      auto field = std::make_unique<Field>(value.name, enumTypePtr);
      field->setDeclarationSpan(value.span);
      field->setDeclarationFilePath(mainFilePath);
      field->setDeclarationSymbol(makeSymbol(value.name, enumTypePtr, ValueCategory::DIRECT_VALUE,
                                             ValueDeclarationKind::ENUM_MEMBER, value.span));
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

  setGenericSignature(enumTypePtr, node->getGenericParamDecls());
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
    scope = scope->createChildBlock();
    if (!func->getIsStatic()) {
      scope->insertSymbol(makeSymbol("self", enumTypePtr, ValueCategory::ADDRESSABLE_STORAGE,
                                     ValueDeclarationKind::PARAMETER, func->getNameSpan()));
    }
    visit(func);
    scope = scope->getParent();
  }
  currentClassExported = savedNominalExported;
  currentEnumType = savedEnumType;
  currentMethodInsertScope = savedMethodInsertScope;
  scope = outerScope;
  currentGenericTypes = std::move(savedGenerics);
}

auto Typechecker::isExtensibleBuiltinType(const Type* type) -> bool {
  return type != nullptr && type->isOneOf({BaseType::TY_INT, BaseType::TY_FLOAT,
                                           BaseType::TY_FLOAT32, BaseType::TY_BOOL});
}

auto Typechecker::visit(const Extension* node) -> void {
  Type* target = resolveType(node->getTarget());
  if (!isExtensibleBuiltinType(target)) {
    throw TypeCheckError(node->getTarget()->getSpan(),
                         "`extension` adds methods to a built-in type (a number or `bool`), not to "
                         "{}{}",
                         target != nullptr ? target->toString() : "this type",
                         target != nullptr &&
                                 target->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM})
                             ? ": declare its methods in its declaration"
                             : "");
  }
  SymbolTable* outerScope = scope;
  llvm::SaveAndRestore<SymbolTable*> const insertScope(currentMethodInsertScope, outerScope);
  llvm::SaveAndRestore<Type*> const owner(currentEnumType, target);
  llvm::SaveAndRestore<bool> const exported(currentClassExported, node->isExported());
  for (FuncDecl* func : node->getMethods()) {
    if (func->getName() == "new" || func->getName() == "deinit") {
      throw TypeCheckError(func->getNameSpan(),
                           "An extension declares methods; {} values are not constructed or "
                           "destroyed by `{}`",
                           target->toString(), func->getName());
    }
    scope = scope->createChildBlock();
    if (!func->getIsStatic()) {
      scope->insertSymbol(makeSymbol("self", target, ValueCategory::ADDRESSABLE_STORAGE,
                                     ValueDeclarationKind::PARAMETER, func->getNameSpan()));
    }
    llvm::scope_exit const leave([this, outerScope] { scope = outerScope; });
    visit(func);
  }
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
    Type* paramType = typeAsPtrIfClassForOverload(tf->type);
    if (paramType == nullptr) {
      throw TypeCheckError(node->getNameSpan(),
                           "Synthesized constructor cannot infer type for field '{}'", tf->name);
    }
    lookupTypes.push_back(paramType);
    paramFields.push_back(std::make_unique<Field>(tf->name, paramType));
  }
  auto funcType = std::make_unique<Type>(BaseType::TY_FUNCTION, nullptr, std::move(paramFields));
  funcType->setReturnType(types.primitive(BaseType::TY_VOID));
  Type* funcTypePtr = cacheType(std::move(funcType));

  if (outerScope->lookupFunction("new", lookupTypes, FunctionLookupKind::OVERLOAD_IDENTITY) !=
      nullptr) {
    throw TypeCheckError(node->getNameSpan(), "Constructor 'new' already registered for class {}",
                         node->getIdentifier());
  }
  auto ctorSym = makeSymbol("new", funcTypePtr, ValueCategory::CALLABLE_SYMBOL,
                            ValueDeclarationKind::METHOD, node->getNameSpan());
  ctorSym->setExported(node->isExported());
  ctorSym->setMemberDeclaredInClass(classTypePtr);
  SymbolTable* body = outerScope->createChildBlock();
  ctorSym->setBodyScope(body);
  outerScope->insertSymbol(std::move(ctorSym));
  // `self`, then one parameter per field.
  for (Field* param : funcTypePtr->getFields()) {
    body->insertSymbol(makeSymbol(param->name, param->type, ValueCategory::ADDRESSABLE_STORAGE,
                                  ValueDeclarationKind::PARAMETER, node->getNameSpan()));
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
    order = templateOf(sup)->getClassVtableMethodOrder();
    for (size_t i = 0; i < order.size(); ++i) {
      slotIndex[order[i]] = i;
    }
  }
  for (FuncDecl* m : node->getMethods()) {
    if (m->getName() == "deinit") {
      // The class's destroy function calls it when the last reference goes away (see
      // LlvmTypeLayout::getOrCreateDestroyFn). Every class in a chain runs its own, so it is not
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
          noteThrowsOfImplementation(derivedTy, baseTy, m->getNameSpan(),
                                     fmt::format("the inherited `{}`", m->getName()), true);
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
  setGenericSignature(stub.get(), node->getGenericParamDecls());
  stub->setImplTraitNames(node->getImplTraitNames());
  stub->setImplTraitKeys(implTraitKeysOf(node));
  Type* classTypePtr = stub.get();
  outerScope->insertType(node->getIdentifier(), std::move(stub));
  classAstByType[classTypePtr] = node;
  auto classSymbol = makeSymbol(node->getIdentifier(), classTypePtr, ValueCategory::TYPE_SYMBOL,
                                ValueDeclarationKind::CLASS, node->getNameSpan());
  classSymbol->setExported(node->isExported());
  classSymbol->setAttributes(node->getAttributes());
  outerScope->insertSymbol(std::move(classSymbol));
  node->setResolvedSymbol(outerScope->lookupStruct(node->getIdentifier()));
  return classTypePtr;
}

auto Typechecker::hoistTypeDeclarations(const Compound* node) -> void {
  // Top-level classes, traits, enums and type aliases may be named anywhere in their module (a
  // field, parameter, variable or return type naming one declared further down), as in Python or
  // TypeScript: declare every name before anything is checked.
  for (Statement* elem : node->getChildren()) {
    try {
      if (auto* classNode = llvm::dyn_cast_if_present<Class>(elem)) {
        declareClassStub(classNode, scope);
      } else if (auto* traitNode = llvm::dyn_cast_if_present<TraitDecl>(elem)) {
        declareTraitType(traitNode);
      } else if (auto* enumNode = llvm::dyn_cast_if_present<Enum>(elem)) {
        declareEnumStub(enumNode, scope);
      } else if (auto* aliasNode = llvm::dyn_cast_if_present<TypeAlias>(elem)) {
        declareTypeAliasStub(aliasNode);
      } else {
        continue;
      }
      hoistedTypeDecls.insert(elem);
    } catch (const TypeCheckError& err) {
      recoverFromTypeError(err);
    }
  }
}

auto Typechecker::visit(const Class* node) -> void {
  auto savedGenerics = currentGenericTypes;
  // Its type parameters' bounds hold in its whole body (`Node<T>?` fields, methods).
  llvm::SaveAndRestore<decltype(currentGenericParamTraitBounds)> const savedBounds(
      currentGenericParamTraitBounds, traitBoundsOf(node->getGenericParamDecls()));
  SymbolTable* outerScope = scope;
  node->setGenericScope(enterGenericScope(node->getGenericParamDecls()));

  Type* classTypePtr = outerScope->lookupType(node->getIdentifier());
  if (declarationPass) {
    if (hoistedTypeDecls.erase(node) == 0U) {
      classTypePtr = declareClassStub(node, outerScope);
    }

    if (node->getBaseType() != nullptr) {
      Type* superType = resolveType(node->getBaseType());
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
    classFieldCountExpected =
        classTypePtr->getFields().size() +
        llvm::count_if(node->getFields(), [](VarDecl* f) -> bool { return !f->getIsStatic(); });

    for (VarDecl* field : node->getFields()) {
      const std::string& fname = field->getIdentifier()->getValue();
      if (TypeUtils::findFieldInFields(classTypePtr, fname) != nullptr) {
        throw TypeCheckError(
            field->getSpan(),
            "Field '{}' conflicts with a superclass field or duplicate declaration", fname);
      }
      if (TypeUtils::findStaticFieldInClass(classTypePtr, fname) != nullptr) {
        throw TypeCheckError(field->getSpan(), "Duplicate static field '{}'", fname);
      }
      Type* fieldType = nullptr;
      Type* initType = nullptr;
      if (field->getType() != nullptr) {
        fieldType = resolveType(field->getType());
      }
      if (field->getValue() != nullptr) {
        // The declared type is the initializer's context (`var items: list<T> = []`).
        initType = visitExprWithExpectedType(field->getValue(), fieldType).type;
        if (fieldType != nullptr) {
          if (!isLosslesslyAssignableTo(initType, fieldType)) {
            throw TypeCheckError(
                field->getSpan(),
                "Class field initializer type {} is not assignable to declared type {}{}",
                initType->toString(), fieldType->toString(),
                notAssignableHint(initType, fieldType));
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
      auto fieldEntry = std::make_unique<Field>(fname, fieldType);
      fieldEntry->setDeclarationSpan(field->getIdentifier()->getSpan());
      fieldEntry->setDeclarationFilePath(mainFilePath);
      auto fieldSymbol =
          makeSymbol(fname, fieldType, ValueCategory::ADDRESSABLE_STORAGE,
                     ValueDeclarationKind::PROPERTY, field->getIdentifier()->getSpan());
      fieldSymbol->setMutable(field->getMutability());
      fieldSymbol->setPrivateMember(field->getIsPrivate());
      fieldSymbol->setMemberDeclaredInClass(classTypePtr);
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
  } else if (classTypePtr == nullptr) {
    throw TypeCheckError(node->getNameSpan(), "Class not found: {}", node->getIdentifier());
  }

  setGenericSignature(classTypePtr, node->getGenericParamDecls());
  classTypePtr->setImplTraitNames(node->getImplTraitNames());
  classTypePtr->setImplTraitKeys(implTraitKeysOf(node));
  std::vector<std::vector<Type*>> implTypeArgs;
  for (const auto& typeArgExprs : node->getImplTraitTypeArgs()) {
    std::vector<Type*>& args = implTypeArgs.emplace_back();
    for (const auto& typeArgExpr : typeArgExprs) {
      args.push_back(resolveType(typeArgExpr.get()));
    }
  }
  classTypePtr->setImplTraitTypeArgs(std::move(implTypeArgs));
  auto* selfPtrType = types.pointerTo(classTypePtr);
  SymbolTable* savedMethodInsertScope = currentMethodInsertScope;
  bool const savedClassExportedFlag = currentClassExported;
  currentClassExported = node->isExported();
  for (FuncDecl* func : node->getMethods()) {
    currentClassType = classTypePtr;
    currentMethodInsertScope = outerScope;
    scope = scope->createChildBlock();
    if (!func->getIsStatic()) {
      auto selfSym = std::make_unique<Value>("self", selfPtrType);
      selfSym->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
      // A parameter like the others: a lambda in the method captures it.
      selfSym->setDeclarationKind(ValueDeclarationKind::PARAMETER);
      scope->insertSymbol(std::move(selfSym));
    }
    visit(func);
    scope = scope->getParent();
    currentClassType = nullptr;
  }
  currentClassExported = savedClassExportedFlag;
  currentMethodInsertScope = savedMethodInsertScope;

  if (declarationPass) {
    mergeClassVtableOrder(node, classTypePtr, outerScope);
    const bool hasExplicitNew =
        llvm::any_of(node->getMethods(), [](FuncDecl* m) -> bool { return m->getName() == "new"; });
    if (classTypePtr->getClassSuperclass() != nullptr && !hasExplicitNew) {
      throw TypeCheckError(node->getNameSpan(),
                           "Class with a superclass must define `func new` (call super.new to "
                           "initialize the base)");
    }
    if (!hasExplicitNew) {
      registerSynthesizedClassConstructor(node, classTypePtr, outerScope);
    }
    // Impl check runs in the declaration pass so default trait methods are registered before user
    // code in the second pass. Trait requirement *signatures* may reference classes declared later
    // in the file (resolved when checking each class after that class's type exists).
    // Top-level classes are checked once every class is declared: an impl's method may return a
    // class declared further down (`str.iter() -> str_iter`).
    if (deferTraitImplChecks) {
      pendingTraitImplChecks.push_back(
          {node, classTypePtr, outerScope, scope, currentGenericTypes, currentClassType});
    } else {
      checkTraitImplementation(node, classTypePtr, outerScope);
    }
  } else {
    classesPendingUnusedMemberDiagnosis.push_back(node);
    typecheckTraitDefaultBodies(node, classTypePtr, outerScope);
  }

  scope = outerScope;
  currentGenericTypes = std::move(savedGenerics);
}

auto Typechecker::declareTraitType(const TraitDecl* node) -> void {
  const std::string& traitName = node->getIdentifier();
  std::string const key =
      Type::makeTraitKey(normalizeResolvedFilesystemPath(mainFilePath), traitName);
  Type* const existing = scope->lookupType(traitName);
  const bool typeExists = existing != nullptr;
  // registerTraitsFromImportedModule may have pre-registered stdlib traits from a cached parse;
  // compiling that module as main uses a fresh parse — same name, not a user duplicate. A trait
  // of this name this module sees (the prelude's `Display`, one it imports) is a duplicate.
  if (typeExists && (traitRegistry.contains(key) || (existing->is(BaseType::TY_TRAIT_EXISTENTIAL) &&
                                                     traitKeyOf(existing) != key))) {
    throw TypeCheckError(node->getNameSpan(), "Duplicate trait '{}'", traitName);
  }
  traitRegistry[key] = node;
  traitDeclKeys[node] = key;
  if (typeExists) {
    return;
  }
  auto traitType = std::make_unique<Type>(BaseType::TY_TRAIT_EXISTENTIAL, nullptr);
  traitType->setDisplayName(traitName);
  traitType->setTraitKey(key);
  traitType->setDeclarationSpan(node->getNameSpan());
  traitType->setDeclarationFilePath(mainFilePath);
  auto traitSym = makeSymbol(traitName, traitType.get(), ValueCategory::TYPE_SYMBOL,
                             ValueDeclarationKind::TRAIT, node->getNameSpan());
  traitSym->setExported(node->isExported());
  scope->insertType(traitName, std::move(traitType));
  scope->insertSymbol(std::move(traitSym));
}

auto Typechecker::visit(const TraitDecl* node) -> void {
  if (declarationPass) {
    if (hoistedTypeDecls.erase(node) == 0U) {
      declareTraitType(node);
    }
    return;
  }

  // Second pass: resolve requirement signatures (may reference classes declared later in the file).
  declareTraitMethodSignatures(node);
}

auto Typechecker::declareTraitMethodSignatures(const TraitDecl* node) -> void {
  if (!traitsWithMethodSignatures.insert(node).second) {
    return;
  }
  // Resolved as at the trait's declaration, whatever code needs them first.
  auto savedTraitGenerics = std::exchange(currentGenericTypes, {});
  llvm::scope_exit restoreGenerics(
      [this, &savedTraitGenerics] { currentGenericTypes = std::move(savedTraitGenerics); });
  for (const auto& p : node->getGenericParamDecls()) {
    currentGenericTypes[p.name] = cacheType(std::make_unique<Type>(p.name));
  }

  std::string const key = traitKeyOfDecl(node);
  traitMethodSignatures[key].clear();
  Type* traitTy = scope->lookupType(node->getIdentifier());
  for (FuncDecl* req : node->getRequirements()) {
    if (req->getName() == "new") {
      throw TypeCheckError(req->getNameSpan(), "Traits cannot declare constructor 'new'");
    }
    if (traitTy != nullptr) {
      traitMethodSignatures[key][req->getName()].push_back(buildMethodFunctionType(req, traitTy));
    }
  }
}

auto Typechecker::declareTraitMethodSignaturesEarly(const TraitDecl* node) -> bool {
  // Traits are declared at the top level: resolve the signatures there, not in the caller's scope.
  llvm::SaveAndRestore<SymbolTable*> const atTopLevel(scope, rootScope.get());
  try {
    declareTraitMethodSignatures(node);
    return true;
  } catch (const TypeCheckError& /*err*/) {
    traitsWithMethodSignatures.erase(node);
    traitMethodSignatures.erase(traitKeyOfDecl(node));
    return false;
  }
}

auto Typechecker::buildMethodFunctionType(FuncDecl* decl, Type* classType) -> Type* {
  std::vector<std::unique_ptr<Field>> paramFields;
  if (!decl->getIsStatic()) {
    paramFields.push_back(std::make_unique<Field>("self", types.pointerTo(classType)));
  }
  for (Parameter* param : decl->getParameters()) {
    if (param->type == nullptr) {
      throw TypeCheckError(decl->getSpan(), "Parameter {} has no type", param->name);
    }
    paramFields.push_back(
        std::make_unique<Field>(param->name, typeAsPtrIfClassForOverload(resolveType(param->type.get()))));
  }
  auto funcType = std::make_unique<Type>(BaseType::TY_FUNCTION, nullptr, std::move(paramFields));
  funcType->setReturnType(wrapReturnTypeIfNominal(resolveType(decl->getReturnType())));
  funcType->setVariadic(decl->takesVariadic());
  // A requirement's bare `throws` is any error: what an implementation throws is its own.
  funcType->setThrowsSpec(declaredThrowsSpec(decl->canThrow(), decl->getThrowsType(), false));
  return cacheType(std::move(funcType));
}

auto Typechecker::registerTraitDefaultMethodSymbol(SymbolTable* insertScope, Type* classType,
                                                   const TraitDecl* trait, FuncDecl* req) -> void {
  Type* selfPtr = typeAsPtrIfClassForOverload(classType);
  std::vector<Type*> lookupArgs = traitRequirementParamLookupTypes(selfPtr, req);
  if (insertScope->lookupFunction(req->getName(), lookupArgs,
                                  FunctionLookupKind::OVERLOAD_IDENTITY) != nullptr) {
    return;
  }
  auto declaredFunc =
      makeSymbol(req->getName(), buildMethodFunctionType(req, classType),
                 ValueCategory::CALLABLE_SYMBOL, ValueDeclarationKind::METHOD, req->getNameSpan());
  SymbolTable* child = insertScope->createChildBlock();
  declaredFunc->setBodyScope(child);
  // The class's method, written by the trait: lowering checks its body for this class
  // (checkInstantiation, with the trait's type arguments).
  declaredFunc->setFunctionDeclaration(req);
  declaredFunc->setMemberDeclaredInClass(classType);
  declaredFunc->setStaticMethod(req->getIsStatic());
  std::unordered_map<std::string, Type*>& traitArguments = traitDefaultBindings[declaredFunc.get()];
  for (const GenericParamDecl& param : trait->getGenericParamDecls()) {
    if (auto bound = currentGenericTypes.find(param.name); bound != currentGenericTypes.end()) {
      traitArguments[param.name] = bound->second;
    }
  }
  req->setResolvedSymbol(declaredFunc.get());
  insertScope->insertSymbol(std::move(declaredFunc));
  size_t paramOffset = 0U;
  if (!req->getIsStatic()) {
    auto selfSymbol = std::make_unique<Value>("self", selfPtr);
    selfSymbol->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
    child->insertSymbol(std::move(selfSymbol));
    paramOffset = 1U;
  }
  for (size_t i = 0; i < req->getParameters().size(); ++i) {
    Parameter* param = req->getParameters()[i];
    auto paramSymbol =
        makeSymbol(param->name, lookupArgs[paramOffset + i], ValueCategory::ADDRESSABLE_STORAGE,
                   ValueDeclarationKind::PARAMETER, param->nameSpan);
    param->setResolvedSymbol(paramSymbol.get());
    child->insertSymbol(std::move(paramSymbol));
  }
}

auto Typechecker::mergeTraitImplTypeArgsIntoCurrentGenericEnv(const Class* classNode,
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
    merged[traitGenParams[j].name] = resolveType(typeArgExprs[j].get());
  }
  currentGenericTypes = std::move(merged);
}

auto Typechecker::forEachImplementedTrait(const Class* classNode, bool requireKnownTraits,
                                          llvm::function_ref<void(const TraitDecl*)> visitTrait)
    -> void {
  const auto& implNames = classNode->getImplTraitNames();
  if (implNames.size() != classNode->getImplTraitTypeArgs().size()) {
    throw TypeCheckError(classNode->getNameSpan(), "Internal: impl trait metadata mismatch");
  }
  for (size_t ti = 0; ti < implNames.size(); ++ti) {
    const std::string& traitName = implNames[ti];
    if (Value* importStub = scope->lookupImportModuleSymbol(traitName); importStub != nullptr) {
      markValueRead(importStub);
    }
    // The trait the name means here: another module's trait of that name is another trait.
    const TraitDecl* const trait = registeredTrait(traitKeyOfName(traitName));
    if (trait == nullptr) {
      if (requireKnownTraits) {
        throw TypeCheckError(classNode->getNameSpan(), "Unknown trait '{}'", traitName);
      }
      continue;
    }
    auto savedTraitGenerics = currentGenericTypes;
    mergeTraitImplTypeArgsIntoCurrentGenericEnv(classNode, ti, trait);
    visitTrait(trait);
    currentGenericTypes = std::move(savedTraitGenerics);
  }
}

auto Typechecker::typecheckTraitDefaultBodies(const Class* classNode, Type* classType,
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
  forEachImplementedTrait(classNode, false, [&](const TraitDecl* trait) -> void {
    for (FuncDecl* req : trait->getRequirements()) {
      if (req->getBody() == nullptr) {
        continue;
      }
      std::vector<Type*> lookupArgs =
          traitRequirementParamLookupTypes(typeAsPtrIfClassForOverload(classType), req);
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
      visit(req->getBody());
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
  });
  currentClassType = savedClass;
}

auto Typechecker::checkTraitImplementation(const Class* classNode, Type* classType,
                                           SymbolTable* methodInsertScope) -> void {
  forEachImplementedTrait(classNode, true, [&](const TraitDecl* trait) -> void {
    const std::string& traitName = trait->getIdentifier();
    // `from json import JsonConvertible`: its requirements say `Json`, which this module may
    // not import.
    auto ownScope = importedTraitScopes.find(trait);
    SymbolTable* requirementScope =
        ownScope != importedTraitScopes.end() ? ownScope->second : scope;
    std::vector<Value*>& witnesses =
        traitWitnesses[classType->getDisplayName() + "\n" + traitKeyOfDecl(trait)];
    witnesses.clear();
    for (FuncDecl* req : trait->getRequirements()) {
      Type* expected = nullptr;
      Type* selfPtr = typeAsPtrIfClassForOverload(classType);
      std::vector<Type*> lookupArgs;
      {
        llvm::SaveAndRestore<SymbolTable*> const inTraitModule(scope, requirementScope);
        expected = buildMethodFunctionType(req, classType);
        lookupArgs = traitRequirementParamLookupTypes(selfPtr, req);
      }
      // This class's own: a static requirement (`fromJson(value: Json)`) has no `self` that
      // would tell two classes' methods apart.
      Value* methodSym = methodInsertScope->lookupFunction(
          req->getName(), lookupArgs, FunctionLookupKind::OVERLOAD_IDENTITY, nullptr, classType);
      if (methodSym == nullptr && req->getBody() != nullptr) {
        registerTraitDefaultMethodSymbol(methodInsertScope, classType, trait, req);
        methodSym = methodInsertScope->lookupFunction(req->getName(), lookupArgs,
                                                      FunctionLookupKind::OVERLOAD_IDENTITY);
      }
      if (methodSym == nullptr) {
        throw TypeCheckError(classNode->getNameSpan(),
                             "Class {} does not implement trait method '{}' required by {}",
                             classNode->getIdentifier(), req->getName(), traitName);
      }
      witnesses.push_back(methodSym);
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
      noteThrowsOfImplementation(methodSym->getType(), expected, classNode->getNameSpan(),
                                 fmt::format("`{}` of trait {}", req->getName(), traitName), false);
    }
  });
}

auto Typechecker::verifyGenericTraitBounds(Value* callee,
                                           const std::unordered_map<std::string, Type*>& subs,
                                           llvm::SMRange span) -> void {
  if (callee == nullptr || callee->getType() == nullptr ||
      !callee->getType()->is(BaseType::TY_FUNCTION)) {
    return;
  }
  verifyTypeArgumentBounds(callee->getType(), subs, span);
}

auto Typechecker::verifyTypeArgumentBounds(Type* genericType,
                                           const std::unordered_map<std::string, Type*>& subs,
                                           llvm::SMRange span) -> void {
  const auto& names = genericType->getGenericParams();
  auto const bounds = traitBoundsOf(genericType);
  for (const std::string& name : names) {
    auto it = subs.find(name);
    auto bound = bounds.find(name);
    if (it == subs.end() || it->second == nullptr || bound == bounds.end()) {
      continue;
    }
    for (const std::string& traitKey : bound->second) {
      verifyTypeArgumentHasTrait(name, it->second, traitKey, span);
    }
  }
}

auto Typechecker::verifyTypeArgumentHasTrait(const std::string& paramName, Type* concrete,
                                             const std::string& traitKey, llvm::SMRange span)
    -> void {
  if (std::optional<std::string> problem = traitBoundProblem(paramName, concrete, traitKey)) {
    throw TypeCheckError(span, "{}", *problem);
  }
}

auto Typechecker::satisfiesTraitBound(Type* type, const std::string& traitKey) -> bool {
  return !traitBoundProblem("T", type, traitKey).has_value();
}

auto Typechecker::traitBoundProblem(const std::string& paramName, Type* concrete,
                                    const std::string& traitKey) -> std::optional<std::string> {
  std::string const traitName = Type::traitKeyName(traitKey);
  if (concrete->is(BaseType::TY_PTR) && concrete->getElementType() != nullptr &&
      concrete->getElementType()->is(BaseType::TY_CLASS)) {
    concrete = concrete->getElementType();
  }
  if (concrete->is(BaseType::TY_TRAIT_EXISTENTIAL) &&
      Type::traitKeysMatch(traitKeyOf(concrete), traitKey)) {
    return std::nullopt; // a `Display` value satisfies `T: Display` (calls dispatch dynamically)
  }
  if (concrete->is(BaseType::TY_GENERIC)) {
    // A type parameter of the code being checked (`inner(x)` inside `outer<T: Named>`): its
    // bounds say what every instantiation has, and each instantiation is checked again with its
    // type.
    if (genericParamHasTraitBound(concrete, traitKey)) {
      return std::nullopt;
    }
    return fmt::format("Type parameter {} needs the bound `{}: {}` to be used here",
                       concrete->getGenericName(), concrete->getGenericName(), traitName);
  }
  if (traitName == "Display" && isExtensibleBuiltinType(concrete)) {
    return std::nullopt; // every number and `bool` has text, and `str()` (see visitDotOp)
  }
  if (traitName == "Display" &&
      concrete->isOneOf({BaseType::TY_TUPLE, BaseType::TY_ENUM, BaseType::TY_UNION})) {
    // Tuples, enums and unions have text (`(1, "a")`, `Circle(1.5)`, the member a union
    // holds) when what they hold has.
    if (isAllowedStringInterpolationExprType(concrete)) {
      return std::nullopt;
    }
    const char* part = concrete->is(BaseType::TY_TUPLE)  ? "element"
                       : concrete->is(BaseType::TY_ENUM) ? "payload"
                                                         : "member";
    return fmt::format("Type {} has no text: every {} must have one (a str, number, bool, or a "
                       "type that implements Display)",
                       concrete->toString(), part);
  }
  if (concrete->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM}) &&
      classDeclaresTrait(concrete, traitKey)) {
    return std::nullopt;
  }
  return fmt::format("Type {} does not implement {}, which {} requires{}", concrete->toString(),
                     traitName, paramName, otherTraitOfNameHint(concrete, traitKey));
}

auto Typechecker::classDeclaresTrait(Type* classTy, const std::string& traitKey) -> bool {
  if (classTy == nullptr) {
    return false;
  }
  std::string const traitName = Type::traitKeyName(traitKey);
  if (traitName == "Display" && isStdListClassType(classTy)) {
    // A list is Display when its elements can be written (`list.str()`: `[1, 2]`), as Swift's
    // Array is CustomStringConvertible.
    return isAllowedStringInterpolationExprType(getStdListElementType(classTy));
  }
  if (traitName == "Display" && isStdDictClassType(classTy)) {
    // A dict likewise when its keys and values can (`{"a": 1}`).
    Type* cls = pointeeOrSelf(classTy);
    auto it = specializedTypeEnv.find(cls);
    if (it == specializedTypeEnv.end()) {
      return false;
    }
    auto key = it->second.find("K");
    auto value = it->second.find("V");
    return key != it->second.end() && value != it->second.end() &&
           isAllowedStringInterpolationExprType(key->second) &&
           isAllowedStringInterpolationExprType(value->second);
  }
  if (traitName == "Display" && classTy->is(BaseType::TY_ENUM)) {
    return enumHasText(classTy);
  }
  // A subclass implements the traits its base classes do. A trait of this name from another
  // module is another trait.
  for (Type* cls = pointeeOrSelf(classTy); cls != nullptr; cls = cls->getClassSuperclass()) {
    Type* const declared = templateOf(cls);
    for (size_t i = 0; i < declared->getImplTraitNames().size(); ++i) {
      if (Type::traitKeysMatch(declared->implTraitKey(i), traitKey)) {
        return true;
      }
    }
  }
  return false;
}

auto Typechecker::otherTraitOfNameHint(Type* type, const std::string& traitKey) -> std::string {
  // `B impl Codec` of module b, where module a's `Codec` is wanted: the same name is no help.
  std::string const name = Type::traitKeyName(traitKey);
  auto fileOf = [](const std::string& key) -> std::string {
    std::string::size_type const nl = key.rfind('\n');
    return nl == std::string::npos ? std::string{}
                                   : std::filesystem::path(key.substr(0U, nl)).filename().string();
  };
  for (Type* cls = pointeeOrSelf(type);
       cls != nullptr && cls->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM});
       cls = cls->getClassSuperclass()) {
    Type* const declared = templateOf(cls);
    for (size_t i = 0; i < declared->getImplTraitNames().size(); ++i) {
      std::string const implemented = declared->implTraitKey(i);
      if (Type::traitKeyName(implemented) == name && implemented != traitKey &&
          !fileOf(implemented).empty() && !fileOf(traitKey).empty()) {
        return fmt::format(" ({} implements the {} of {}, a different trait from the {} of {})",
                           pointeeOrSelf(type)->toString(), name, fileOf(implemented), name,
                           fileOf(traitKey));
      }
    }
  }
  return "";
}

auto Typechecker::genericParamHasTraitBound(Type* genericTy, const std::string& traitKey) const
    -> bool {
  auto it = currentGenericParamTraitBounds.find(genericTy->getGenericName());
  return it != currentGenericParamTraitBounds.end() &&
         llvm::any_of(it->second, [&traitKey](const std::string& bound) {
           return Type::traitKeysMatch(bound, traitKey);
         });
}

auto Typechecker::classImplementsTraitType(Type* classTy, Type* traitType) -> bool {
  std::string const& displayName = pointeeOrSelf(traitType)->getDisplayName();
  std::string const traitKey = traitKeyOf(traitType);
  // A specialization's own type records its `impl` type arguments; the template's are in terms
  // of its type parameters.
  return displayName.find('<') == std::string::npos
             ? classDeclaresTrait(classTy, traitKey)
             : classTy->declaresImplOf(displayName, traitKey);
}

auto Typechecker::enumHasText(Type* enumTy) -> bool {
  if (llvm::is_contained(enumTextInProgress, enumTy)) {
    return true; // a recursive enum (through `list<Self>`): decided by its other payloads
  }
  try {
    Type* own = resolveMethodReturnType(enumTy, "str", {}, enumTy->getDeclarationSpan());
    if (own != nullptr) {
      return isStdStrClassType(own);
    }
  } catch (const TypeCheckError&) {
    return false;
  }
  enumTextInProgress.push_back(enumTy);
  bool const payloadsHaveText = llvm::all_of(enumTy->getEnumVariants(), [&](EnumVariant* variant) {
    return variant == nullptr || llvm::all_of(variant->payloadTypes, [&](Type* payload) -> bool {
             return isAllowedStringInterpolationExprType(payload);
           });
  });
  enumTextInProgress.pop_back();
  return payloadsHaveText;
}

} // namespace lesma
