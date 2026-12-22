#include "SymbolTable.h"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <llvm/ADT/STLExtras.h>
#include <llvm/ADT/ScopeExit.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/Support/SaveAndRestore.h>

#include "liblesma/Symbol/Type.h"
#include "liblesma/Symbol/TypeUtils.h"
#include "liblesma/Symbol/Value.h"

using namespace lesma;

auto SymbolTable::sameResolvedModulePath(const std::string& a, const std::string& b) -> bool {
  if (a.empty() || b.empty()) {
    return false;
  }
  std::error_code ec;
  const std::filesystem::path pa = std::filesystem::absolute(a, ec);
  if (ec) {
    return false;
  }
  const std::filesystem::path pb = std::filesystem::absolute(b, ec);
  if (ec) {
    return false;
  }
  if (pa.lexically_normal() == pb.lexically_normal()) {
    return true;
  }
  return std::filesystem::equivalent(pa, pb, ec) && !ec;
}

Field::Field(std::string n, Type* t) : name(std::move(n)), type(t) {}

Field::Field(std::string n, Type* t, std::unique_ptr<Value> defVal)
    : name(std::move(n)), type(t), defaultValue(std::move(defVal)) {}

Field::~Field() = default;

Field::Field(Field&&) noexcept = default;
auto Field::operator=(Field&&) noexcept -> Field& = default;
auto Field::setDeclarationSymbol(std::unique_ptr<Value> value) -> void {
  declarationSymbol = std::move(value);
}

auto SymbolTable::insertSymbol(std::unique_ptr<Value> symbol) -> void {
  Value* raw = symbol.get();
  symbolsByName[raw->getName()].push_back(raw);
  allSymbolsByName[raw->getName()].push_back(raw);
  rawSymbols.push_back(raw);
  symbols.push_back(std::move(symbol));
}

auto SymbolTable::visibleSymbolsNamed(const std::string& name) const -> std::vector<Value*> {
  return symbolsNamed(name);
}

auto SymbolTable::hideSymbol(Value* symbol) -> void {
  if (auto it = symbolsByName.find(symbol->getName()); it != symbolsByName.end()) {
    llvm::erase(it->second, symbol);
  }
}

auto SymbolTable::unhideSymbol(Value* symbol) -> void {
  auto& named = symbolsByName[symbol->getName()];
  if (!llvm::is_contained(named, symbol)) {
    named.push_back(symbol);
  }
}

auto SymbolTable::insertType(const std::string& name, std::unique_ptr<Type> type) -> void {
  types.insert_or_assign(name, std::move(type));
}

auto SymbolTable::matchGenericParameter(Type* formalTy, Type* argTy,
                                        std::unordered_map<std::string, Type*>& genericBindings,
                                        FunctionLookupKind lookupKind) -> bool {
  ActivePairs activePairs;
  return SymbolTable::matchGenericParameter(formalTy, argTy, genericBindings, lookupKind,
                                            activePairs);
}

auto SymbolTable::matchGenericUnionAgainstUnion(
    const std::vector<Type*>& formalMembers, size_t formalIndex,
    const std::vector<Type*>& argMembers, std::vector<bool>& usedArg,
    std::unordered_map<std::string, Type*> trialBindings,
    std::unordered_map<std::string, Type*>& genericBindings, FunctionLookupKind lookupKind,
    ActivePairs& activePairs) -> bool {
  if (formalIndex == formalMembers.size()) {
    genericBindings = std::move(trialBindings);
    return true;
  }
  Type* fm = formalMembers[formalIndex];
  if (fm == nullptr) {
    return false;
  }
  for (size_t aj = 0; aj < argMembers.size(); ++aj) {
    if (usedArg[aj] || argMembers[aj] == nullptr) {
      continue;
    }
    auto probeBindings = trialBindings;
    if (!SymbolTable::matchGenericParameter(fm, argMembers[aj], probeBindings, lookupKind,
                                            activePairs)) {
      continue;
    }
    usedArg[aj] = true;
    if (SymbolTable::matchGenericUnionAgainstUnion(formalMembers, formalIndex + 1, argMembers,
                                                   usedArg, std::move(probeBindings),
                                                   genericBindings, lookupKind, activePairs)) {
      return true;
    }
    usedArg[aj] = false;
  }
  return false;
}

auto SymbolTable::matchGenericParameter(Type* formalTy, Type* argTy,
                                        std::unordered_map<std::string, Type*>& genericBindings,
                                        FunctionLookupKind lookupKind, ActivePairs& activePairs)
    -> bool {
  if (formalTy == nullptr || argTy == nullptr) {
    return formalTy == argTy;
  }
  const auto pairKey = std::pair<Type*, Type*>(formalTy, argTy);
  if (llvm::is_contained(activePairs, pairKey)) {
    return true;
  }
  activePairs.push_back(pairKey);
  auto const popPair = llvm::scope_exit([&activePairs]() -> void { activePairs.pop_back(); });
  if (lookupKind == FunctionLookupKind::OVERLOAD_IDENTITY) {
    return formalTy->isEqual(argTy);
  }
  auto match = [&](Type* formal, Type* arg) -> bool {
    return SymbolTable::matchGenericParameter(formal, arg, genericBindings, lookupKind,
                                              activePairs);
  };
  // `&place` (`inout T`) is taken by an `inout T` parameter, with exactly `T` (the function may
  // store any `T` into the place: a subclass's or a wider number's place could not hold it), or
  // by a raw pointer to `T` (a C function's out-parameter), and by nothing else; an `inout`
  // parameter takes nothing but `&place`.
  if (formalTy->is(BaseType::TY_INOUT) || argTy->is(BaseType::TY_INOUT)) {
    Type* const formalElement = formalTy->getElementType();
    Type* const argElement = argTy->getElementType();
    bool const formalTakesPlace =
        formalTy->is(BaseType::TY_INOUT) || (formalTy->isRawPointer() && formalElement != nullptr);
    if (!argTy->is(BaseType::TY_INOUT) || !formalTakesPlace || argElement == nullptr) {
      return false;
    }
    return SymbolTable::typeContainsGeneric(formalElement) ? match(formalElement, argElement)
                                                           : formalElement->isEqual(argElement);
  }
  auto matchFields = [&]() -> bool {
    return std::ranges::equal(
        formalTy->getFields(), argTy->getFields(),
        [&](Field* formal, Field* arg) -> bool { return match(formal->type, arg->type); });
  };
  Type* argPointee = argTy->is(BaseType::TY_PTR) ? argTy->getElementType() : nullptr;
  if (formalTy->is(BaseType::TY_UNION)) {
    // Bindings made while probing a member that does not match are dropped.
    auto matchMember = [&](Type* member, Type* arg) -> bool {
      auto probeBindings = genericBindings;
      if (!SymbolTable::matchGenericParameter(member, arg, probeBindings, lookupKind,
                                              activePairs)) {
        return false;
      }
      genericBindings = std::move(probeBindings);
      return true;
    };
    auto matchSomeMember = [&](Type* arg) -> bool {
      // `null` is the union's own `null` member: it binds no type parameter (`T?` with `null`
      // leaves `T` to the other arguments).
      if (arg->is(BaseType::TY_NULL) &&
          llvm::any_of(formalTy->getUnionMembers(), [](Type* member) -> bool {
            return member != nullptr && member->is(BaseType::TY_NULL);
          })) {
        return true;
      }
      Type* pointee = arg->is(BaseType::TY_PTR) ? arg->getElementType() : nullptr;
      return llvm::any_of(formalTy->getUnionMembers(), [&](Type* member) -> bool {
        return (member != nullptr && member->is(BaseType::TY_CLASS) && pointee != nullptr &&
                matchMember(member, pointee)) ||
               matchMember(member, arg);
      });
    };
    if (argTy->is(BaseType::TY_UNION)) {
      const std::vector<Type*>& formalMembers = formalTy->getUnionMembers();
      const std::vector<Type*>& argMembers = argTy->getUnionMembers();
      if (formalMembers.size() == argMembers.size()) {
        std::vector<bool> usedArg(argMembers.size(), false);
        return SymbolTable::matchGenericUnionAgainstUnion(formalMembers, 0, argMembers, usedArg,
                                                          genericBindings, genericBindings,
                                                          lookupKind, activePairs);
      }
      // A narrower union (`int | str`, e.g. a narrowed `int | str | bool`) is widened at the
      // call: each of its members is one of the parameter's.
      return formalMembers.size() > argMembers.size() &&
             llvm::all_of(argMembers, [&](Type* member) -> bool {
               return member != nullptr && matchSomeMember(member);
             });
    }
    return matchSomeMember(argTy);
  }
  if (formalTy->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
    Type* cls = argPointee != nullptr && argPointee->is(BaseType::TY_CLASS) ? argPointee : argTy;
    if (cls->is(BaseType::TY_CLASS)) {
      // A subclass implements what its base class does.
      std::string const key = SymbolTable::traitKeyOf(formalTy);
      return cls->declaresImplOf(formalTy->getDisplayName(), key) ||
             SymbolTable::classOrSuperclassDeclaresTrait(cls, key);
    }
    return argTy->is(BaseType::TY_TRAIT_EXISTENTIAL) && formalTy->isEqual(argTy);
  }
  if (formalTy->is(BaseType::TY_PTR) && formalTy->getElementType() != nullptr &&
      formalTy->getElementType()->is(BaseType::TY_CLASS) && argPointee != nullptr &&
      argPointee->is(BaseType::TY_CLASS)) {
    Type* toCls = formalTy->getElementType();
    if (argPointee->isEqual(toCls)) {
      return true;
    }
    if (auto specialized = SymbolTable::matchGenericSpecialization(
            toCls, argPointee, genericBindings, lookupKind, activePairs)) {
      return *specialized;
    }
    return SymbolTable::isSubclassOf(argPointee, toCls);
  }
  if (formalTy->is(BaseType::TY_GENERIC)) {
    std::string const& genericName = formalTy->getGenericName();
    auto bindingIt = genericBindings.find(genericName);
    if (bindingIt != genericBindings.end()) {
      // A class argument is `*C` at the call boundary but `C` inside a specialization's arguments
      // (`f<T>(x: T, xs: list<T>)`): compare the classes.
      auto classOf = [](Type* t) -> Type* {
        return t->is(BaseType::TY_PTR) && t->getElementType() != nullptr &&
                       t->getElementType()->isNominal()
                   ? t->getElementType()
                   : t;
      };
      return argTy->isEqual(bindingIt->second) ||
             classOf(argTy)->isEqual(classOf(bindingIt->second));
    }
    genericBindings[genericName] = argTy;
    return true;
  }
  if (formalTy->getBaseType() != argTy->getBaseType()) {
    return false;
  }
  if (formalTy->isNominal()) {
    if (auto specialized = SymbolTable::matchGenericSpecialization(formalTy, argTy, genericBindings,
                                                                   lookupKind, activePairs)) {
      return *specialized;
    }
  }
  if (formalTy->isOneOf({BaseType::TY_PTR, BaseType::TY_ARRAY})) {
    return match(formalTy->getElementType(), argTy->getElementType());
  }
  if (formalTy->is(BaseType::TY_TUPLE) && SymbolTable::typeContainsGeneric(formalTy)) {
    return matchFields();
  }
  if (formalTy->is(BaseType::TY_FUNCTION)) {
    // A function that can throw is no value for a parameter whose calls are not checked.
    if (SymbolTable::checksThrows && argTy->canThrow() && !formalTy->canThrow()) {
      return false;
    }
    if (!formalTy->functionGenericSignatureEqual(argTy) ||
        !match(formalTy->getReturnType(), argTy->getReturnType())) {
      return false;
    }
    if (formalTy->endsInPackSpread() && !argTy->endsInPackSpread()) {
      return SymbolTable::matchPackFunctionParameters(formalTy, argTy, genericBindings, lookupKind,
                                                      activePairs);
    }
    return matchFields();
  }
  return formalTy->isEqual(argTy);
}

auto SymbolTable::matchPackFunctionParameters(
    Type* formalTy, Type* argTy, std::unordered_map<std::string, Type*>& genericBindings,
    FunctionLookupKind lookupKind, ActivePairs& activePairs) -> bool {
  std::vector<Field*> const formals = formalTy->getFields();
  std::vector<Field*> const actuals = argTy->getFields();
  size_t const fixed = formals.size() - 1U;
  if (actuals.size() < fixed) {
    return false;
  }
  for (size_t i = 0; i < fixed; ++i) {
    if (!SymbolTable::matchGenericParameter(formals[i]->type, actuals[i]->type, genericBindings,
                                            lookupKind, activePairs)) {
      return false;
    }
  }
  std::vector<Type*> rest;
  for (size_t i = fixed; i < actuals.size(); ++i) {
    rest.push_back(actuals[i]->type);
  }
  Type* tuple = SymbolTable::scratchPackTuple(rest);
  std::string const& pack = formals.back()->type->getGenericName();
  auto [bound, inserted] = genericBindings.try_emplace(pack, tuple);
  return inserted || bound->second->isEqual(tuple);
}

auto SymbolTable::scratchPackTuple(const std::vector<Type*>& parameterTypes) -> Type* {
  thread_local std::vector<std::pair<std::vector<Type*>, std::unique_ptr<Type>>> tuples;
  for (const auto& [elements, tuple] : tuples) {
    if (elements == parameterTypes) {
      return tuple.get();
    }
  }
  tuples.emplace_back(parameterTypes, TypeUtils::makePackTuple(parameterTypes));
  return tuples.back().second.get();
}

auto SymbolTable::matchGenericSpecialization(
    Type* formalCls, Type* argCls, std::unordered_map<std::string, Type*>& genericBindings,
    FunctionLookupKind lookupKind, ActivePairs& activePairs) -> std::optional<bool> {
  Type* formalTemplate = formalCls->getSpecializationTemplate();
  if (formalTemplate == nullptr || !SymbolTable::typeContainsGeneric(formalCls)) {
    return std::nullopt;
  }
  Type* argTemplate = argCls->getSpecializationTemplate();
  const auto& formalArgs = formalCls->getSpecializationArgs();
  const auto& actualArgs = argCls->getSpecializationArgs();
  if (argTemplate == nullptr || !argTemplate->isEqual(formalTemplate) ||
      actualArgs.size() != formalArgs.size()) {
    return std::nullopt;
  }
  return std::ranges::equal(formalArgs, actualArgs, [&](Type* formal, Type* actual) -> bool {
    return SymbolTable::matchGenericParameter(formal, actual, genericBindings, lookupKind,
                                              activePairs);
  });
}

// Returns true if ranksA is strictly better than ranksB (lexicographic; then
// shorter wins when prefix equal).
auto SymbolTable::rankVectorBetter(llvm::ArrayRef<int> ranksA, llvm::ArrayRef<int> ranksB) -> bool {
  size_t n = std::min(ranksA.size(), ranksB.size());
  for (size_t i = 0; i < n; ++i) {
    if (ranksA[i] != ranksB[i]) {
      return ranksA[i] > ranksB[i];
    }
  }
  return ranksA.size() < ranksB.size();
}

auto SymbolTable::isSubclassOf(Type* cls, Type* base) -> bool {
  return TypeUtils::isSubclassOf(cls, base);
}

auto SymbolTable::superCallSelfPointerMatches(Type* formalTy, Type* argTy, Type* staticSuperType)
    -> bool {
  if (formalTy == nullptr || argTy == nullptr || staticSuperType == nullptr ||
      !formalTy->is(BaseType::TY_PTR) || !argTy->is(BaseType::TY_PTR)) {
    return false;
  }
  Type* argCls = argTy->getElementType();
  return argCls != nullptr && argCls->is(BaseType::TY_CLASS) &&
         SymbolTable::isSubclassOf(argCls, staticSuperType);
}

auto SymbolTable::receiverClassTypeForMethodFn(Type* fnTy) -> Type* {
  if (fnTy == nullptr || !fnTy->is(BaseType::TY_FUNCTION) || fnTy->getFields().empty()) {
    return nullptr;
  }
  Type* first = fnTy->getFields()[0]->type;
  if (first != nullptr && first->is(BaseType::TY_PTR) && first->getElementType() != nullptr &&
      first->getElementType()->is(BaseType::TY_CLASS)) {
    return first->getElementType();
  }
  return nullptr;
}

auto SymbolTable::typeContainsGeneric(Type* type) -> bool {
  return TypeUtils::typeContainsGeneric(type, TypeUtils::GenericCheckMode::SpecializationArgsOnly);
}

auto SymbolTable::rankForMatchedOverloadParam(Type* formalTy, Type* argTy) -> int {
  // A function that cannot throw goes rather where nothing is thrown: `spawn(f)` makes a `Task`,
  // not a `ThrowingTask`, when `f` cannot throw.
  if (formalTy != nullptr && argTy != nullptr && formalTy->is(BaseType::TY_FUNCTION) &&
      argTy->is(BaseType::TY_FUNCTION) && formalTy->canThrow() && !argTy->canThrow()) {
    return SymbolTable::RANK_NUMERIC_WIDENING;
  }
  if (formalTy != nullptr && argTy != nullptr && formalTy->is(BaseType::TY_PTR) &&
      argTy->is(BaseType::TY_PTR) && formalTy->getElementType() != nullptr &&
      argTy->getElementType() != nullptr && formalTy->getElementType()->is(BaseType::TY_CLASS) &&
      argTy->getElementType()->is(BaseType::TY_CLASS)) {
    if (argTy->getElementType()->isEqual(formalTy->getElementType())) {
      return SymbolTable::RANK_EXACT;
    }
    return SymbolTable::typeContainsGeneric(formalTy) ? SymbolTable::RANK_GENERIC_PATTERN
                                                      : SymbolTable::RANK_PTR_SUBCLASS;
  }
  if (!SymbolTable::typeContainsGeneric(formalTy)) {
    return SymbolTable::RANK_EXACT;
  }
  // `f<E>(xs: list<E>)` is a better match for a list than `f<T>(x: T)`, as in C++ and Swift.
  return formalTy->isNominal() && !formalTy->getSpecializationArgs().empty()
             ? SymbolTable::RANK_GENERIC_PATTERN
             : SymbolTable::RANK_GENERIC;
}

thread_local SymbolTable::VariadicCall* SymbolTable::VariadicCall::active = nullptr;
thread_local bool SymbolTable::checksThrows = false;
thread_local const SymbolTable::TraitBoundJudge* SymbolTable::traitBoundJudge = nullptr;

SymbolTable::VariadicCall::VariadicCall(std::string name, bool passesList)
    : name(std::move(name)), passesList(passesList), outer(active) {
  active = this;
}

SymbolTable::VariadicCall::~VariadicCall() { active = outer; }

auto SymbolTable::VariadicCall::rejectedSplits(size_t argumentCount) const -> std::vector<size_t> {
  std::vector<size_t> splits;
  for (auto [variadicIndex, lookupArguments] : rejected) {
    // A method's or constructor's lookup is given the receiver before the call's arguments.
    size_t const receivers = lookupArguments - argumentCount;
    if (lookupArguments >= argumentCount && variadicIndex >= receivers &&
        variadicIndex - receivers <= argumentCount &&
        !llvm::is_contained(splits, variadicIndex - receivers)) {
      splits.push_back(variadicIndex - receivers);
    }
  }
  // More fixed parameters first: `f(a: str, xs: any...)` is a better fit for `f("a", 1)` than
  // `f(xs: any...)`.
  llvm::sort(splits, std::greater<>());
  return splits;
}

auto SymbolTable::VariadicCall::alsoNamed(const std::string& otherName) -> void {
  if (active != nullptr) {
    active->alias = otherName;
  }
}

auto SymbolTable::VariadicCall::turnedVariadicAway() -> bool {
  return active != nullptr && !active->rejected.empty();
}

auto SymbolTable::noteVariadicCallMatch(const std::string* name, Type* functionType) -> void {
  VariadicCall* call = VariadicCall::active;
  if (call != nullptr && call->passesList && functionType != nullptr &&
      functionType->isVariadic() &&
      (name == nullptr || *name == call->name || *name == call->alias || *name == "new")) {
    call->matched = true;
  }
}

auto SymbolTable::variadicCallAdmits(const std::string* name, Type* functionType,
                                     size_t firstFormal, size_t argumentCount,
                                     FunctionLookupKind lookupKind) -> bool {
  VariadicCall* call = VariadicCall::active;
  if (call == nullptr || lookupKind == FunctionLookupKind::OVERLOAD_IDENTITY ||
      (name != nullptr && *name != call->name && *name != call->alias && *name != "new")) {
    return true;
  }
  if (!call->passesList) {
    if (!functionType->isVariadic()) {
      return true;
    }
    if (functionType->getFieldCount() > firstFormal) {
      call->rejected.emplace_back(functionType->getFieldCount() - 1U - firstFormal, argumentCount);
    }
    return false;
  }
  // Only from the call's own candidates: unnamed lookups may be other ones (an operator).
  return name == nullptr || functionType->isVariadic() || functionType->endsInPackSpread();
}

auto SymbolTable::rankOverload(Type* functionType, size_t firstFormal,
                               const std::vector<Type*>& argTypes,
                               std::unordered_map<std::string, Type*>& genericBindings,
                               FunctionLookupKind lookupKind, Type* staticSuperclassType,
                               OverloadRanks& ranks) -> bool {
  // By index, not through getFields(): that copies the list, for every candidate of every call.
  size_t const allFormals = functionType->getFieldCount();
  if (allFormals < firstFormal) {
    return false;
  }
  size_t const formalCount = allFormals - firstFormal;
  for (size_t i = 0; i < std::max(formalCount, argTypes.size()); ++i) {
    if (i >= formalCount) {
      if (!functionType->isVarArgs()) {
        return false;
      }
      ranks.push_back(SymbolTable::RANK_VARARG);
      break;
    }
    Field const* formal = functionType->getField(i + firstFormal);
    if (i >= argTypes.size()) {
      if (formal->defaultValue == nullptr) {
        return false;
      }
      ranks.push_back(SymbolTable::RANK_DEFAULTED);
      continue;
    }
    Type* argTy = argTypes[i];
    // A generic argument only fits a generic parameter.
    if (argTy->is(BaseType::TY_GENERIC) && !SymbolTable::typeContainsGeneric(formal->type)) {
      return false;
    }
    const bool isSuperSelf =
        i == 0 && staticSuperclassType != nullptr &&
        SymbolTable::superCallSelfPointerMatches(formal->type, argTy, staticSuperclassType);
    if (!isSuperSelf &&
        !SymbolTable::matchGenericParameter(formal->type, argTy, genericBindings, lookupKind)) {
      // `f(b)` with `b: uint8` for `f(n: int)` or `f(n: int?)`: the call converts the argument,
      // as `let n: int? = b` does.
      auto widensTo = [argTy](Type* target) -> bool {
        return TypeUtils::isLosslessNumericWidening(argTy, target);
      };
      if (lookupKind == FunctionLookupKind::OVERLOAD_IDENTITY ||
          !(formal->type->is(BaseType::TY_UNION)
                ? llvm::any_of(formal->type->getUnionMembers(), widensTo)
                : widensTo(formal->type))) {
        return false;
      }
      ranks.push_back(SymbolTable::RANK_NUMERIC_WIDENING);
      continue;
    }
    ranks.push_back(SymbolTable::rankForMatchedOverloadParam(formal->type, argTy));
  }
  return true;
}

auto SymbolTable::selectBestFunctionType(const std::vector<Type*>& candidateFunctionTypes,
                                         const std::vector<Type*>& argTypes, size_t firstFormal)
    -> Type* {
  Type* bestCandidate = nullptr;
  OverloadRanks bestRanks;
  for (Type* funcTy : candidateFunctionTypes) {
    if (funcTy == nullptr || !funcTy->is(BaseType::TY_FUNCTION)) {
      continue;
    }
    OverloadRanks candidateRanks;
    std::unordered_map<std::string, Type*> genericBindings;
    if (!SymbolTable::variadicCallAdmits(nullptr, funcTy, firstFormal, argTypes.size(),
                                         FunctionLookupKind::VALUE) ||
        !SymbolTable::rankOverload(funcTy, firstFormal, argTypes, genericBindings,
                                   FunctionLookupKind::VALUE, nullptr, candidateRanks) ||
        (firstFormal == 0 && !SymbolTable::traitBoundsCanHold(funcTy, genericBindings))) {
      continue;
    }
    if (bestCandidate == nullptr || SymbolTable::rankVectorBetter(candidateRanks, bestRanks)) {
      bestRanks = std::move(candidateRanks);
      bestCandidate = funcTy;
    }
  }
  SymbolTable::noteVariadicCallMatch(nullptr, bestCandidate);
  return bestCandidate;
}

auto SymbolTable::functionsNamedInChain(const std::string& name) -> std::vector<Value*> {
  std::vector<Value*> out;
  for (SymbolTable* table = this; table != nullptr; table = table->parent) {
    for (Value* sym : table->symbolsNamed(name)) {
      if (sym->getType() != nullptr && sym->getType()->is(BaseType::TY_FUNCTION)) {
        out.push_back(sym);
      }
    }
  }
  return out;
}

auto SymbolTable::isReachableByBareName(const Value* symbol) -> bool {
  return symbol->getDeclarationKind() != ValueDeclarationKind::METHOD ||
         symbol->isEnumVariantConstructor();
}

auto SymbolTable::freeFunctionsNamedInChain(const std::string& name) -> std::vector<Value*> {
  std::vector<Value*> out = functionsNamedInChain(name);
  std::erase_if(out, [](const Value* sym) { return !SymbolTable::isReachableByBareName(sym); });
  return out;
}

auto SymbolTable::lookupFunction(const std::string& name, std::vector<lesma::Type*> paramTypes,
                                 FunctionLookupKind lookupKind, Type* excludeFormalReceiverClass,
                                 Type* requiredDeclaredInClass,
                                 std::optional<size_t> requiredGenericArity) -> Value* {
  return lookupFunctionMatching(name, std::move(paramTypes), lookupKind, excludeFormalReceiverClass,
                                requiredDeclaredInClass, requiredGenericArity, false);
}

auto SymbolTable::lookupFreeFunction(const std::string& name, std::vector<lesma::Type*> paramTypes,
                                     std::optional<size_t> requiredGenericArity) -> Value* {
  return lookupFunctionMatching(name, std::move(paramTypes), FunctionLookupKind::VALUE, nullptr,
                                nullptr, requiredGenericArity, true);
}

auto SymbolTable::lookupFunctionMatching(
    const std::string& name, std::vector<lesma::Type*> paramTypes, FunctionLookupKind lookupKind,
    Type* excludeFormalReceiverClass, Type* requiredDeclaredInClass,
    std::optional<size_t> requiredGenericArity, bool bareNameOnly) -> Value* {
  Value* bestCandidate = nullptr;
  OverloadRanks bestRanks;

  for (Value* const sym : symbolsNamed(name)) {
    Type* funcTy = sym->getType();
    if (!funcTy->is(BaseType::TY_FUNCTION)) {
      continue;
    }
    if (bareNameOnly && !SymbolTable::isReachableByBareName(sym)) {
      continue;
    }
    if (excludeFormalReceiverClass != nullptr) {
      Type* recvCls = SymbolTable::receiverClassTypeForMethodFn(funcTy);
      if (recvCls != nullptr && recvCls->isEqual(excludeFormalReceiverClass)) {
        continue;
      }
    }
    if (requiredDeclaredInClass != nullptr) {
      Type* declaredIn = sym->getMemberDeclaredInClass();
      if (declaredIn == nullptr || !declaredIn->isEqual(requiredDeclaredInClass)) {
        continue;
      }
    }
    if (requiredGenericArity.has_value() &&
        funcTy->getGenericParams().size() != requiredGenericArity.value()) {
      continue;
    }

    OverloadRanks candidateRanks;
    std::unordered_map<std::string, Type*> genericBindings;
    if (!SymbolTable::variadicCallAdmits(&name, funcTy, 0, paramTypes.size(), lookupKind) ||
        !SymbolTable::rankOverload(funcTy, 0, paramTypes, genericBindings, lookupKind, nullptr,
                                   candidateRanks) ||
        !SymbolTable::traitBoundsCanHold(funcTy, genericBindings)) {
      continue;
    }

    bool candidateWins =
        bestCandidate == nullptr || SymbolTable::rankVectorBetter(candidateRanks, bestRanks);
    if (!candidateWins && candidateRanks == bestRanks) {
      if (requiredDeclaredInClass == nullptr &&
          bestCandidate->isStaticMethod() != sym->isStaticMethod()) {
        // A call without a type name (`make(1)`) means the free function, not a static method
        // with the same parameters (`R.make(v: int)`), wherever either was declared.
        candidateWins = bestCandidate->isStaticMethod();
      } else if (!requiredGenericArity.has_value()) {
        candidateWins =
            funcTy->getGenericParams().size() < bestCandidate->getType()->getGenericParams().size();
      }
    }
    if (candidateWins) {
      bestRanks = std::move(candidateRanks);
      bestCandidate = sym;
    }
  }

  if (bestCandidate != nullptr || parent == nullptr) {
    if (bestCandidate != nullptr && lookupKind == FunctionLookupKind::VALUE) {
      SymbolTable::noteVariadicCallMatch(&name, bestCandidate->getType());
    }
    return bestCandidate;
  }
  return parent->lookupFunctionMatching(name, std::move(paramTypes), lookupKind,
                                        excludeFormalReceiverClass, requiredDeclaredInClass,
                                        requiredGenericArity, bareNameOnly);
}

auto SymbolTable::traitBoundsCanHold(Type* functionType,
                                     const std::unordered_map<std::string, Type*>& bindings)
    -> bool {
  // `print<T: Display>(value: T)` for a `P?` argument would bind T to an optional, which no trait
  // bound accepts: leave the call to an overload that fits (`print<T: Display>(value: T?)`).
  const auto& names = functionType->getGenericParams();
  // Keys tell traits of one name apart; a type made without them has the names.
  const auto& bounds = functionType->getGenericParamTraitBoundKeys().size() ==
                               functionType->getGenericParamTraitBounds().size()
                           ? functionType->getGenericParamTraitBoundKeys()
                           : functionType->getGenericParamTraitBounds();
  for (size_t i = 0; i < names.size() && i < bounds.size(); ++i) {
    if (bounds[i].empty()) {
      continue;
    }
    auto it = bindings.find(names[i]);
    if (it == bindings.end() || it->second == nullptr) {
      continue;
    }
    Type* bound = it->second;
    if (bound->is(BaseType::TY_PTR) && bound->getElementType() != nullptr) {
      bound = bound->getElementType();
    }
    // A tuple or union satisfies `Display` when what it holds has text (the typechecker checks
    // the bound). An optional of one type is left to `T?` overloads.
    if (bound->is(BaseType::TY_UNION)) {
      auto const values = llvm::count_if(bound->getUnionMembers(), [](Type* member) -> bool {
        return member != nullptr && !member->is(BaseType::TY_NULL);
      });
      if (values < 2 || values + 1 < static_cast<std::ptrdiff_t>(bound->getUnionMembers().size())) {
        return false;
      }
      continue;
    }
    if (!bound->isOneOf({BaseType::TY_CLASS, BaseType::TY_TRAIT_EXISTENTIAL, BaseType::TY_GENERIC,
                         BaseType::TY_ENUM, BaseType::TY_TUPLE})) {
      return false;
    }
    // A type without the trait cannot hold it either: `encode({"a": 1})` would pick
    // `encode<T: JsonConvertible>(value: T)` with `T = dict<str, int>` over
    // `encode(value: JsonValue)`, which takes the literal. The typechecker's answer is the one
    // its bound check gives (a `list<Foo>` has `Display` only if `Foo` has text), so a candidate
    // chosen here is never rejected there.
    if (traitBoundJudge != nullptr) {
      // Asking may look up other functions (`str()`), which are not the call being resolved.
      llvm::SaveAndRestore<VariadicCall*> const notTheCall(VariadicCall::active, nullptr);
      if (!llvm::all_of(bounds[i], [bound](const std::string& trait) {
            return (*traitBoundJudge)(bound, trait);
          })) {
        return false;
      }
      continue;
    }
    if (bound->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM}) &&
        !llvm::all_of(bounds[i], [bound](const std::string& trait) {
          return Type::traitKeyName(trait) == "Display" ||
                 classOrSuperclassDeclaresTrait(bound, trait);
        })) {
      return false;
    }
  }
  return true;
}

auto SymbolTable::classOrSuperclassDeclaresTrait(Type* classType, const std::string& traitKey)
    -> bool {
  auto implements = [&traitKey](const Type* cls) -> bool {
    for (size_t i = 0; i < cls->getImplTraitNames().size(); ++i) {
      if (Type::traitKeysMatch(cls->implTraitKey(i), traitKey)) {
        return true;
      }
    }
    return false;
  };
  for (Type* cls = classType; cls != nullptr; cls = cls->getClassSuperclass()) {
    Type* declared =
        cls->getSpecializationTemplate() != nullptr ? cls->getSpecializationTemplate() : cls;
    if (implements(declared) || implements(cls)) {
      return true;
    }
  }
  return false;
}

auto SymbolTable::traitKeyOf(Type* traitType) -> std::string {
  Type* const declared = traitType->getSpecializationTemplate() != nullptr
                             ? traitType->getSpecializationTemplate()
                             : traitType;
  return !declared->getTraitKey().empty()    ? declared->getTraitKey()
         : !traitType->getTraitKey().empty() ? traitType->getTraitKey()
                                             : traitType->getDisplayName();
}

auto SymbolTable::lookupSuperClassMethod(
    const std::string& name, std::vector<lesma::Type*> paramTypes,
    const std::function<bool(Type* formalReceiverClass)>& receiverMatches,
    Type* staticSuperclassType, const std::unordered_map<std::string, Type*>* seedGenericBindings)
    -> Value* {
  Value* bestCandidate = nullptr;
  OverloadRanks bestRanks;

  for (Value* const sym : symbolsNamed(name)) {
    if (!sym->getType()->is(BaseType::TY_FUNCTION)) {
      continue;
    }
    Type* recvCls = SymbolTable::receiverClassTypeForMethodFn(sym->getType());
    if (recvCls == nullptr || !receiverMatches(recvCls)) {
      continue;
    }

    OverloadRanks candidateRanks;
    std::unordered_map<std::string, Type*> genericBindings;
    if (seedGenericBindings != nullptr) {
      genericBindings = *seedGenericBindings;
    }
    if (!SymbolTable::variadicCallAdmits(&name, sym->getType(), 0, paramTypes.size(),
                                         FunctionLookupKind::VALUE) ||
        !SymbolTable::rankOverload(sym->getType(), 0, paramTypes, genericBindings,
                                   FunctionLookupKind::VALUE, staticSuperclassType,
                                   candidateRanks)) {
      continue;
    }
    if (bestCandidate == nullptr || SymbolTable::rankVectorBetter(candidateRanks, bestRanks)) {
      bestRanks = std::move(candidateRanks);
      bestCandidate = sym;
    }
  }

  if (bestCandidate != nullptr || parent == nullptr) {
    if (bestCandidate != nullptr) {
      SymbolTable::noteVariadicCallMatch(&name, bestCandidate->getType());
    }
    return bestCandidate;
  }
  return parent->lookupSuperClassMethod(name, std::move(paramTypes), receiverMatches,
                                        staticSuperclassType, seedGenericBindings);
}

/**
 * Check if a symbol exists in the current or any parent scope and return it if
 * possible. When multiple symbols share the same name (e.g. overloaded
 * functions), one match is returned; use lookupFunction for overload
 * resolution.
 */
auto SymbolTable::lookup(const std::string& name) -> Value* {
  Value* typeNominal = nullptr;
  Value* importStub = nullptr;
  Value* fallback = nullptr;
  for (Value* const v : symbolsNamed(name)) {
    // A method is reached through its type or a value of it, never by its bare name: `area` is
    // not `Shape.area`, and a lowered `Doc.str` (a `Display` class's) must not hide the type
    // `str`.
    if (!SymbolTable::isReachableByBareName(v)) {
      continue;
    }
    if (v->getCategory() == ValueCategory::TYPE_SYMBOL && v->getType() != nullptr &&
        v->getType()->isOneOf(
            {BaseType::TY_CLASS, BaseType::TY_ENUM, BaseType::TY_TRAIT_EXISTENTIAL})) {
      typeNominal = v;
    } else if (SymbolTable::isImportModuleSymbol(v)) {
      importStub = v;
    } else if (fallback == nullptr) {
      fallback = v;
    }
  }
  if (typeNominal != nullptr) {
    return typeNominal;
  }
  // `from m import g` for a global `g`: the stub names the import, the variable is the value.
  if (importStub != nullptr && fallback != nullptr &&
      fallback->getDeclarationKind() == ValueDeclarationKind::VARIABLE) {
    return fallback;
  }
  if (importStub != nullptr && fallback != nullptr && fallback->getType() != nullptr &&
      !fallback->getType()->is(BaseType::TY_IMPORT) &&
      !sameResolvedModulePath(importStub->getType()->getDeclarationFilePath(),
                              fallback->getDeclarationFilePath())) {
    return fallback;
  }
  if (importStub != nullptr) {
    return importStub;
  }
  if (fallback != nullptr || parent == nullptr) {
    return fallback;
  }
  return parent->lookup(name);
}

auto SymbolTable::lookupValue(const std::string& name) -> Value* {
  // The innermost table naming it decides, as in lookup; there a variable or parameter named
  // like a type (`let list = ...`, the prelude's `list` in the same module scope) is the value.
  for (SymbolTable* table = this; table != nullptr; table = table->parent) {
    bool named = false;
    for (Value* const v : table->symbolsNamed(name)) {
      if (!SymbolTable::isReachableByBareName(v)) {
        continue;
      }
      named = true;
      if (v->getDeclarationKind() == ValueDeclarationKind::VARIABLE ||
          v->getDeclarationKind() == ValueDeclarationKind::PARAMETER) {
        return v;
      }
    }
    if (named) {
      return table->lookup(name);
    }
  }
  return nullptr;
}

auto SymbolTable::isImportModuleSymbol(const Value* symbol) -> bool {
  return symbol->getCategory() == ValueCategory::MODULE_SYMBOL && symbol->getType() != nullptr &&
         symbol->getType()->is(BaseType::TY_IMPORT);
}

auto SymbolTable::lookupImportModuleSymbol(const std::string& name) -> Value* {
  for (Value* const v : symbolsNamed(name)) {
    if (SymbolTable::isImportModuleSymbol(v)) {
      return v;
    }
  }
  return parent == nullptr ? nullptr : parent->lookupImportModuleSymbol(name);
}

auto SymbolTable::lookupShallow(const std::string& name) -> Value* {
  auto const named = symbolsNamed(name);
  return named.empty() ? nullptr : named.front();
}

auto SymbolTable::lookupStruct(const std::string& name) -> Value* {
  Value* nameFallback = nullptr;
  for (const auto& sym : symbols) {
    Type* stTy = sym->getType();
    if (!stTy->isNominal()) {
      continue;
    }
    if (!stTy->getDisplayName().empty() && stTy->getDisplayName() == name) {
      return sym.get();
    }
    // By name, only a type: a variable `list` holding an object is not the class `list`.
    if (sym->getName() == name && sym->getDeclarationKind() != ValueDeclarationKind::VARIABLE &&
        sym->getDeclarationKind() != ValueDeclarationKind::PARAMETER) {
      nameFallback = sym.get();
    }
  }
  if (nameFallback != nullptr || parent == nullptr) {
    return nameFallback;
  }
  return parent->lookupStruct(name);
}

auto SymbolTable::lookupType(const std::string& name) -> Type* {
  if (auto it = types.find(name); it != types.end()) {
    return it->second.get();
  }
  // Imported types, owned by another scope.
  if (auto refIt = typeRefs.find(name); refIt != typeRefs.end()) {
    return refIt->second;
  }
  return parent == nullptr ? nullptr : parent->lookupType(name);
}

auto SymbolTable::insertTypeRef(const std::string& name, Type* type) -> void {
  typeRefs.insert_or_assign(name, type);
}

auto SymbolTable::releaseOwnedTypesInto(std::vector<std::unique_ptr<Type>>& dest) -> void {
  for (auto& [name, owned] : types) {
    typeRefs.insert_or_assign(name, owned.get());
    dest.push_back(std::move(owned));
  }
  types.clear();
  for (auto& child : children) {
    child->releaseOwnedTypesInto(dest);
  }
}

auto SymbolTable::createChildBlock() -> SymbolTable* {
  return children.emplace_back(std::make_unique<SymbolTable>(this)).get();
}

auto SymbolTable::getParent() -> SymbolTable* { return parent; }
