#include "SymbolTable.h"

#include <algorithm>
#include <cstddef>
#include <filesystem>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Type.h>

#include "liblesma/Symbol/Type.h"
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

/**
 * Insert a new symbol into the current symbol table. If it is a parameter,
 * append its name to the paramNames vector
 *
 * @param symbol Symbol Table Entry (takes ownership)
 */
auto SymbolTable::insertSymbol(std::unique_ptr<Value> symbol) -> void {
  symbolsByName[symbol->getName()].push_back(symbol.get());
  symbols.push_back(std::move(symbol));
}

auto SymbolTable::visibleSymbolsNamed(const std::string& name) const -> std::vector<Value*> {
  llvm::ArrayRef<Value*> const named = symbolsNamed(name);
  return {named.begin(), named.end()};
}

auto SymbolTable::hideSymbol(Value* symbol) -> void {
  auto it = symbolsByName.find(symbol->getName());
  if (it == symbolsByName.end()) {
    return;
  }
  llvm::erase(it->second, symbol);
}

auto SymbolTable::unhideSymbol(Value* symbol) -> void {
  auto& named = symbolsByName[symbol->getName()];
  if (!llvm::is_contained(named, symbol)) {
    named.push_back(symbol);
  }
}

/**
 * Insert a new type into the current symbol table.
 *
 * @param name Name of the type
 * @param type Type to insert (takes ownership)
 */
auto SymbolTable::insertType(const std::string& name, std::unique_ptr<Type> type) -> void {
  types.insert_or_assign(name, std::move(type));
}

auto SymbolTable::matchGenericParameter(Type* formalTy, Type* argTy,
                                        std::unordered_map<std::string, Type*>& genericBindings,
                                        FunctionLookupKind lookupKind) -> bool {
  std::set<std::pair<Type*, Type*>> activePairs;
  return SymbolTable::matchGenericParameter(formalTy, argTy, genericBindings, lookupKind,
                                            activePairs);
}

auto SymbolTable::matchGenericUnionAgainstUnion(
    const std::vector<Type*>& formalMembers, size_t formalIndex,
    const std::vector<Type*>& argMembers, std::vector<bool>& usedArg,
    std::unordered_map<std::string, Type*> trialBindings,
    std::unordered_map<std::string, Type*>& genericBindings, FunctionLookupKind lookupKind,
    std::set<std::pair<Type*, Type*>>& activePairs) -> bool {
  if (formalIndex == formalMembers.size()) {
    genericBindings = std::move(trialBindings);
    return true;
  }
  Type* fm = formalMembers[formalIndex];
  if (fm == nullptr) {
    return false;
  }
  for (size_t aj = 0; aj < argMembers.size(); ++aj) {
    if (usedArg[aj]) {
      continue;
    }
    Type* am = argMembers[aj];
    if (am == nullptr) {
      continue;
    }
    auto probeBindings = trialBindings;
    if (!SymbolTable::matchGenericParameter(fm, am, probeBindings, lookupKind, activePairs)) {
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
                                        FunctionLookupKind lookupKind,
                                        std::set<std::pair<Type*, Type*>>& activePairs) -> bool {
  if (formalTy == nullptr || argTy == nullptr) {
    return formalTy == argTy;
  }
  const auto pairKey = std::pair<Type*, Type*>(formalTy, argTy);
  if (!activePairs.insert(pairKey).second) {
    return true;
  }
  struct ActivePairGuard {
    std::set<std::pair<Type*, Type*>>* setPtr;
    std::pair<Type*, Type*> key;
    ~ActivePairGuard() { setPtr->erase(key); }
  } activePairGuard{&activePairs, pairKey};
  if (lookupKind == FunctionLookupKind::OVERLOAD_IDENTITY) {
    return formalTy->isEqual(argTy);
  }
  if (formalTy->is(BaseType::TY_UNION)) {
    if (argTy->is(BaseType::TY_UNION)) {
      const std::vector<Type*>& formalMembers = formalTy->getUnionMembers();
      const std::vector<Type*>& argMembers = argTy->getUnionMembers();
      if (formalMembers.size() != argMembers.size()) {
        return false;
      }
      std::vector<bool> usedArg(argMembers.size(), false);
      std::unordered_map<std::string, Type*> trialBindings = genericBindings;
      return SymbolTable::matchGenericUnionAgainstUnion(formalMembers, 0, argMembers, usedArg,
                                                        std::move(trialBindings), genericBindings,
                                                        lookupKind, activePairs);
    }
    for (Type* m : formalTy->getUnionMembers()) {
      if (m != nullptr && m->is(BaseType::TY_CLASS) && argTy != nullptr &&
          argTy->is(BaseType::TY_PTR) && argTy->getElementType() != nullptr) {
        auto probeBindings = genericBindings;
        if (SymbolTable::matchGenericParameter(m, argTy->getElementType(), probeBindings,
                                               lookupKind, activePairs)) {
          genericBindings = std::move(probeBindings);
          return true;
        }
      }
      auto probeBindings = genericBindings;
      if (SymbolTable::matchGenericParameter(m, argTy, probeBindings, lookupKind, activePairs)) {
        genericBindings = std::move(probeBindings);
        return true;
      }
    }
    return false;
  }
  if (formalTy->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
    const std::string& want = formalTy->getDisplayName();
    Type* cls = argTy;
    if (argTy->is(BaseType::TY_PTR) && argTy->getElementType() != nullptr &&
        argTy->getElementType()->is(BaseType::TY_CLASS)) {
      cls = argTy->getElementType();
    }
    if (cls->is(BaseType::TY_CLASS)) {
      for (const auto& n : cls->getImplTraitNames()) {
        if (n == want) {
          return true;
        }
      }
      return false;
    }
    if (argTy->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
      return formalTy->getDisplayName() == argTy->getDisplayName();
    }
    return false;
  }
  if (formalTy->is(BaseType::TY_PTR) && argTy->is(BaseType::TY_PTR) &&
      formalTy->getElementType() != nullptr && argTy->getElementType() != nullptr &&
      formalTy->getElementType()->is(BaseType::TY_CLASS) &&
      argTy->getElementType()->is(BaseType::TY_CLASS)) {
    Type* fromCls = argTy->getElementType();
    Type* toCls = formalTy->getElementType();
    if (lookupKind == FunctionLookupKind::OVERLOAD_IDENTITY) {
      return fromCls->isEqual(toCls);
    }
    if (fromCls->isEqual(toCls)) {
      return true;
    }
    if (auto specialized = SymbolTable::matchGenericSpecialization(toCls, fromCls, genericBindings,
                                                                   lookupKind, activePairs)) {
      return *specialized;
    }
    for (Type* t = fromCls; t != nullptr; t = t->getClassSuperclass()) {
      if (t->isEqual(toCls)) {
        return true;
      }
    }
    return false;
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
    if (argTy->is(BaseType::TY_GENERIC) && formalTy->getGenericName() != argTy->getGenericName()) {
      return false;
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
    return SymbolTable::matchGenericParameter(formalTy->getElementType(), argTy->getElementType(),
                                              genericBindings, lookupKind, activePairs);
  }
  if (formalTy->is(BaseType::TY_TUPLE) && SymbolTable::typeContainsGeneric(formalTy)) {
    auto formalFields = formalTy->getFields();
    auto argFields = argTy->getFields();
    if (formalFields.size() != argFields.size()) {
      return false;
    }
    for (size_t i = 0; i < formalFields.size(); ++i) {
      if (!SymbolTable::matchGenericParameter(formalFields[i]->type, argFields[i]->type,
                                              genericBindings, lookupKind, activePairs)) {
        return false;
      }
    }
    return true;
  }
  if (formalTy->is(BaseType::TY_FUNCTION)) {
    if (!formalTy->functionGenericSignatureEqual(argTy)) {
      return false;
    }
    auto formalFields = formalTy->getFields();
    auto argFields = argTy->getFields();
    if (formalFields.size() != argFields.size()) {
      return false;
    }
    for (size_t i = 0; i < formalFields.size(); ++i) {
      if (!SymbolTable::matchGenericParameter(formalFields[i]->type, argFields[i]->type,
                                              genericBindings, lookupKind, activePairs)) {
        return false;
      }
    }
    return SymbolTable::matchGenericParameter(formalTy->getReturnType(), argTy->getReturnType(),
                                              genericBindings, lookupKind, activePairs);
  }
  return formalTy->isEqual(argTy);
}

auto SymbolTable::matchGenericSpecialization(
    Type* formalCls, Type* argCls, std::unordered_map<std::string, Type*>& genericBindings,
    FunctionLookupKind lookupKind, std::set<std::pair<Type*, Type*>>& activePairs)
    -> std::optional<bool> {
  Type* formalTemplate = formalCls->getSpecializationTemplate();
  if (formalTemplate == nullptr || !SymbolTable::typeContainsGeneric(formalCls)) {
    return std::nullopt;
  }
  Type* argTemplate = argCls->getSpecializationTemplate();
  const auto& formalArgs = formalCls->getSpecializationArgs();
  if (argTemplate == nullptr || !argTemplate->isEqual(formalTemplate) ||
      argCls->getSpecializationArgs().size() != formalArgs.size()) {
    return std::nullopt;
  }
  const auto& actualArgs = argCls->getSpecializationArgs();
  for (size_t i = 0; i < formalArgs.size(); ++i) {
    if (!SymbolTable::matchGenericParameter(formalArgs[i], actualArgs[i], genericBindings,
                                            lookupKind, activePairs)) {
      return false;
    }
  }
  return true;
}

// Returns true if ranksA is strictly better than ranksB (lexicographic; then
// shorter wins when prefix equal).
auto SymbolTable::rankVectorBetter(const std::vector<int>& ranksA, const std::vector<int>& ranksB)
    -> bool {
  size_t n = std::min(ranksA.size(), ranksB.size());
  for (size_t i = 0; i < n; ++i) {
    if (ranksA[i] != ranksB[i]) {
      return ranksA[i] > ranksB[i];
    }
  }
  return ranksA.size() < ranksB.size();
}

auto SymbolTable::superCallSelfPointerMatches(Type* formalTy, Type* argTy, Type* staticSuperType)
    -> bool {
  if (formalTy == nullptr || argTy == nullptr || staticSuperType == nullptr) {
    return false;
  }
  if (!formalTy->is(BaseType::TY_PTR) || !argTy->is(BaseType::TY_PTR)) {
    return false;
  }
  Type* argCls = argTy->getElementType();
  if (argCls == nullptr || !argCls->is(BaseType::TY_CLASS)) {
    return false;
  }
  for (Type* t = argCls; t != nullptr; t = t->getClassSuperclass()) {
    if (t->isEqual(staticSuperType)) {
      return true;
    }
  }
  return false;
}

auto SymbolTable::receiverClassTypeForMethodFn(Type* fnTy) -> Type* {
  if (fnTy == nullptr || !fnTy->is(BaseType::TY_FUNCTION)) {
    return nullptr;
  }
  std::vector<Field*> const fields = fnTy->getFields();
  if (fields.empty()) {
    return nullptr;
  }
  Type* first = fields[0]->type;
  if (first != nullptr && first->is(BaseType::TY_PTR) && first->getElementType() != nullptr &&
      first->getElementType()->is(BaseType::TY_CLASS)) {
    return first->getElementType();
  }
  return nullptr;
}

auto SymbolTable::typeContainsGeneric(Type* type) -> bool {
  // Unions, tuples and specialization arguments can be recursive (a JSON value union holding
  // `list<JSON>`), so track the types being visited.
  llvm::SmallPtrSet<Type*, 8> active;
  auto containsGeneric = [&active](auto&& self, Type* cur) -> bool {
    if (cur == nullptr) {
      return false;
    }
    if (cur->is(BaseType::TY_GENERIC)) {
      return true;
    }
    if (!active.insert(cur).second) {
      return false;
    }
    bool found = false;
    if (cur->isOneOf({BaseType::TY_PTR, BaseType::TY_ARRAY})) {
      found = self(self, cur->getElementType());
    } else if (cur->is(BaseType::TY_FUNCTION)) {
      found = std::ranges::any_of(cur->getFields(),
                                  [&](Field* field) -> bool { return self(self, field->type); }) ||
              self(self, cur->getReturnType());
    } else if (cur->is(BaseType::TY_TUPLE)) {
      found = std::ranges::any_of(cur->getFields(),
                                  [&](Field* field) -> bool { return self(self, field->type); });
    } else if (cur->is(BaseType::TY_UNION)) {
      found = std::ranges::any_of(cur->getUnionMembers(),
                                  [&](Type* member) -> bool { return self(self, member); });
    } else if (cur->isNominal()) {
      found = std::ranges::any_of(cur->getSpecializationArgs(),
                                  [&](Type* arg) -> bool { return self(self, arg); });
    }
    active.erase(cur);
    return found;
  };
  return containsGeneric(containsGeneric, type);
}

auto SymbolTable::rankForMatchedOverloadParam(Type* formalTy, Type* argTy) -> int {
  if (formalTy != nullptr && argTy != nullptr && formalTy->is(BaseType::TY_PTR) &&
      argTy->is(BaseType::TY_PTR) && formalTy->getElementType() != nullptr &&
      argTy->getElementType() != nullptr && formalTy->getElementType()->is(BaseType::TY_CLASS) &&
      argTy->getElementType()->is(BaseType::TY_CLASS)) {
    Type* formalCls = formalTy->getElementType();
    Type* argCls = argTy->getElementType();
    if (!argCls->isEqual(formalCls)) {
      return SymbolTable::RANK_PTR_SUBCLASS;
    }
    return SymbolTable::RANK_EXACT;
  }
  return SymbolTable::typeContainsGeneric(formalTy) ? SymbolTable::RANK_GENERIC
                                                    : SymbolTable::RANK_EXACT;
}

namespace lesma {

auto selectBestFunctionTypeMatch(const std::vector<Type*>& candidateFunctionTypes,
                                 const std::vector<Type*>& paramTypes) -> Type* {
  Type* bestCandidate = nullptr;
  std::vector<int> bestRanks;

  for (Type* funcTy : candidateFunctionTypes) {
    if (funcTy == nullptr || !funcTy->is(BaseType::TY_FUNCTION)) {
      continue;
    }

    bool paramsMatch = true;
    std::vector<int> candidateRanks;
    std::unordered_map<std::string, Type*> genericBindings;
    std::vector<Field*> funcParamFields = funcTy->getFields();
    size_t const numParams = std::max(funcParamFields.size(), paramTypes.size());

    for (size_t i = 0; i < numParams; ++i) {
      if (i < funcParamFields.size() && i < paramTypes.size()) {
        Type* formalTy = funcParamFields[i]->type;
        Type* argTy = paramTypes[i];
        if (argTy->is(BaseType::TY_GENERIC) && !SymbolTable::typeContainsGeneric(formalTy)) {
          paramsMatch = false;
          break;
        }
        if (!SymbolTable::matchGenericParameter(formalTy, argTy, genericBindings,
                                                FunctionLookupKind::VALUE)) {
          paramsMatch = false;
          break;
        }
        candidateRanks.push_back(SymbolTable::rankForMatchedOverloadParam(formalTy, argTy));
      } else if (i < funcParamFields.size() && funcParamFields[i]->defaultValue != nullptr) {
        candidateRanks.push_back(SymbolTable::RANK_DEFAULTED);
      } else if (i >= funcParamFields.size()) {
        if (funcTy->isVarArgs()) {
          candidateRanks.push_back(SymbolTable::RANK_VARARG);
          break;
        }
        paramsMatch = false;
        break;
      } else {
        paramsMatch = false;
        break;
      }
    }

    if (!paramsMatch) {
      continue;
    }
    if (!SymbolTable::traitBoundsCanHold(funcTy, genericBindings)) {
      continue;
    }

    bool candidateWins =
        bestCandidate == nullptr || SymbolTable::rankVectorBetter(candidateRanks, bestRanks);
    if (candidateWins) {
      bestRanks = std::move(candidateRanks);
      bestCandidate = funcTy;
    }
  }

  return bestCandidate;
}

auto selectBestFunctionTypeMatchTail(const std::vector<Type*>& candidateFunctionTypes,
                                     const std::vector<Type*>& paramTypesAfterSelf) -> Type* {
  Type* bestCandidate = nullptr;
  std::vector<int> bestRanks;

  for (Type* funcTy : candidateFunctionTypes) {
    if (funcTy == nullptr || !funcTy->is(BaseType::TY_FUNCTION)) {
      continue;
    }

    std::vector<Field*> funcParamFields = funcTy->getFields();
    if (funcParamFields.empty()) {
      continue;
    }

    bool paramsMatch = true;
    std::vector<int> candidateRanks;
    std::unordered_map<std::string, Type*> genericBindings;
    size_t const formalCount = funcParamFields.size() > 0 ? funcParamFields.size() - 1U : 0U;
    size_t const numParams = std::max(formalCount, paramTypesAfterSelf.size());

    for (size_t j = 0; j < numParams; ++j) {
      size_t const i = j + 1U;
      if (i < funcParamFields.size() && j < paramTypesAfterSelf.size()) {
        Type* formalTy = funcParamFields[i]->type;
        Type* argTy = paramTypesAfterSelf[j];
        if (argTy->is(BaseType::TY_GENERIC) && !SymbolTable::typeContainsGeneric(formalTy)) {
          paramsMatch = false;
          break;
        }
        if (!SymbolTable::matchGenericParameter(formalTy, argTy, genericBindings,
                                                FunctionLookupKind::VALUE)) {
          paramsMatch = false;
          break;
        }
        candidateRanks.push_back(SymbolTable::rankForMatchedOverloadParam(formalTy, argTy));
      } else if (i < funcParamFields.size() && funcParamFields[i]->defaultValue != nullptr) {
        candidateRanks.push_back(SymbolTable::RANK_DEFAULTED);
      } else if (i >= funcParamFields.size()) {
        if (funcTy->isVarArgs()) {
          candidateRanks.push_back(SymbolTable::RANK_VARARG);
          break;
        }
        paramsMatch = false;
        break;
      } else {
        paramsMatch = false;
        break;
      }
    }

    if (!paramsMatch) {
      continue;
    }

    bool candidateWins =
        bestCandidate == nullptr || SymbolTable::rankVectorBetter(candidateRanks, bestRanks);
    if (candidateWins) {
      bestRanks = std::move(candidateRanks);
      bestCandidate = funcTy;
    }
  }

  return bestCandidate;
}

} // namespace lesma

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

auto SymbolTable::lookupFunction(const std::string& name, std::vector<lesma::Type*> paramTypes,
                                 FunctionLookupKind lookupKind, Type* excludeFormalReceiverClass,
                                 Type* requiredDeclaredInClass,
                                 std::optional<size_t> requiredGenericArity) -> Value* {
  auto const range = symbolsNamed(name);
  Value* bestCandidate = nullptr;
  std::vector<int> bestRanks;

  for (Value* const sym : range) {
    if (!sym->getType()->is(BaseType::TY_FUNCTION)) {
      continue;
    }
    if (excludeFormalReceiverClass != nullptr) {
      Type* recvCls = SymbolTable::receiverClassTypeForMethodFn(sym->getType());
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
        sym->getType()->getGenericParams().size() != requiredGenericArity.value()) {
      continue;
    }

    bool paramsMatch = true;
    std::vector<int> candidateRanks;
    std::unordered_map<std::string, Type*> genericBindings;
    std::vector<Field*> funcParamTypes = sym->getType()->getFields();
    size_t const numParams = std::max(funcParamTypes.size(), paramTypes.size());

    for (size_t i = 0; i < numParams; ++i) {
      if (i < funcParamTypes.size() && i < paramTypes.size()) {
        Type* formalTy = funcParamTypes[i]->type;
        Type* argTy = paramTypes[i];
        if (argTy->is(BaseType::TY_GENERIC) && !SymbolTable::typeContainsGeneric(formalTy)) {
          paramsMatch = false;
          break; // argument must be concrete
        }
        if (!SymbolTable::matchGenericParameter(formalTy, argTy, genericBindings, lookupKind)) {
          paramsMatch = false;
          break;
        }
        candidateRanks.push_back(SymbolTable::rankForMatchedOverloadParam(formalTy, argTy));
      } else if (i < funcParamTypes.size() && funcParamTypes[i]->defaultValue != nullptr) {
        candidateRanks.push_back(SymbolTable::RANK_DEFAULTED);
      } else if (i >= funcParamTypes.size()) {
        if (sym->getType()->isVarArgs()) {
          candidateRanks.push_back(SymbolTable::RANK_VARARG);
          break;
        }
        paramsMatch = false;
        break;
      } else {
        paramsMatch = false;
        break;
      }
    }

    if (!paramsMatch) {
      continue;
    }
    if (!SymbolTable::traitBoundsCanHold(sym->getType(), genericBindings)) {
      continue;
    }

    bool candidateWins =
        bestCandidate == nullptr || SymbolTable::rankVectorBetter(candidateRanks, bestRanks);
    if (!candidateWins && bestCandidate != nullptr && candidateRanks.size() == bestRanks.size()) {
      bool const ranksEqual =
          std::equal(candidateRanks.begin(), candidateRanks.end(), bestRanks.begin());
      if (ranksEqual) {
        Value* candSym = sym;
        if (requiredDeclaredInClass == nullptr && bestCandidate->isStaticMethod() &&
            !candSym->isStaticMethod()) {
          // A call without a type name (`make(1)`) means the free function, not a static method
          // with the same parameters (`R.make(v: int)`), wherever either was declared.
          candidateWins = true;
        } else if (requiredDeclaredInClass == nullptr && candSym->isStaticMethod() &&
                   !bestCandidate->isStaticMethod()) {
          candidateWins = false;
        } else if (candSym->getLlvmValue() != nullptr && bestCandidate->getLlvmValue() == nullptr) {
          candidateWins = true;
        } else if (!requiredGenericArity.has_value()) {
          size_t const candidateGenericArity = candSym->getType()->getGenericParams().size();
          size_t const bestGenericArity = bestCandidate->getType()->getGenericParams().size();
          if (candidateGenericArity < bestGenericArity) {
            candidateWins = true;
          }
        }
      }
    }
    if (candidateWins) {
      bestRanks = std::move(candidateRanks);
      bestCandidate = sym;
    }
  }

  if (bestCandidate != nullptr) {
    return bestCandidate;
  }

  if (parent == nullptr) {
    return nullptr;
  }

  return parent->lookupFunction(name, paramTypes, lookupKind, excludeFormalReceiverClass,
                                requiredDeclaredInClass, requiredGenericArity);
}

auto SymbolTable::traitBoundsCanHold(Type* functionType,
                                     const std::unordered_map<std::string, Type*>& bindings)
    -> bool {
  // `print<T: Display>(value: T)` for a `P?` argument would bind T to an optional, which no trait
  // bound accepts: leave the call to an overload that fits (`print<T: Display>(value: T?)`).
  const auto& names = functionType->getGenericParams();
  const auto& bounds = functionType->getGenericParamTraitBounds();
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
    if (!bound->isOneOf({BaseType::TY_CLASS, BaseType::TY_TRAIT_EXISTENTIAL, BaseType::TY_GENERIC,
                         BaseType::TY_ENUM})) {
      return false;
    }
  }
  return true;
}

auto SymbolTable::lookupSuperClassMethod(
    const std::string& name, std::vector<lesma::Type*> paramTypes,
    const std::function<bool(Type* formalReceiverClass)>& receiverMatches,
    Type* staticSuperclassType, const std::unordered_map<std::string, Type*>* seedGenericBindings)
    -> Value* {
  auto const range = symbolsNamed(name);
  Value* bestCandidate = nullptr;
  std::vector<int> bestRanks;

  for (Value* const sym : range) {
    if (!sym->getType()->is(BaseType::TY_FUNCTION)) {
      continue;
    }
    Type* recvCls = SymbolTable::receiverClassTypeForMethodFn(sym->getType());
    if (recvCls == nullptr || !receiverMatches(recvCls)) {
      continue;
    }

    bool paramsMatch = true;
    std::vector<int> candidateRanks;
    std::unordered_map<std::string, Type*> genericBindings;
    if (seedGenericBindings != nullptr) {
      genericBindings = *seedGenericBindings;
    }
    std::vector<Field*> funcParamTypes = sym->getType()->getFields();
    size_t const numParams = std::max(funcParamTypes.size(), paramTypes.size());

    for (size_t i = 0; i < numParams; ++i) {
      if (i < funcParamTypes.size() && i < paramTypes.size()) {
        Type* formalTy = funcParamTypes[i]->type;
        Type* argTy = paramTypes[i];
        if (argTy->is(BaseType::TY_GENERIC) && !SymbolTable::typeContainsGeneric(formalTy)) {
          paramsMatch = false;
          break;
        }
        if (i == 0 && staticSuperclassType != nullptr &&
            SymbolTable::superCallSelfPointerMatches(formalTy, argTy, staticSuperclassType)) {
          candidateRanks.push_back(SymbolTable::rankForMatchedOverloadParam(formalTy, argTy));
          continue;
        }
        if (!SymbolTable::matchGenericParameter(formalTy, argTy, genericBindings,
                                                FunctionLookupKind::VALUE)) {
          paramsMatch = false;
          break;
        }
        candidateRanks.push_back(SymbolTable::rankForMatchedOverloadParam(formalTy, argTy));
      } else if (i < funcParamTypes.size() && funcParamTypes[i]->defaultValue != nullptr) {
        candidateRanks.push_back(SymbolTable::RANK_DEFAULTED);
      } else if (i >= funcParamTypes.size()) {
        if (sym->getType()->isVarArgs()) {
          candidateRanks.push_back(SymbolTable::RANK_VARARG);
          break;
        }
        paramsMatch = false;
        break;
      } else {
        paramsMatch = false;
        break;
      }
    }

    if (!paramsMatch) {
      continue;
    }

    bool candidateWins =
        bestCandidate == nullptr || SymbolTable::rankVectorBetter(candidateRanks, bestRanks);
    if (!candidateWins && bestCandidate != nullptr && candidateRanks.size() == bestRanks.size()) {
      bool const ranksEqual =
          std::equal(candidateRanks.begin(), candidateRanks.end(), bestRanks.begin());
      if (ranksEqual) {
        Value* candSym = sym;
        if (candSym->getLlvmValue() != nullptr && bestCandidate->getLlvmValue() == nullptr) {
          candidateWins = true;
        }
      }
    }
    if (candidateWins) {
      bestRanks = std::move(candidateRanks);
      bestCandidate = sym;
    }
  }

  if (bestCandidate != nullptr && bestCandidate->getLlvmValue() == nullptr) {
    Value* withLlvm = nullptr;
    std::vector<int> withLlvmRanks;
    for (Value* const sym : range) {
      Value* cand = sym;
      if (cand->getLlvmValue() == nullptr) {
        continue;
      }
      if (!cand->getType()->is(BaseType::TY_FUNCTION)) {
        continue;
      }
      Type* recvCls2 = SymbolTable::receiverClassTypeForMethodFn(cand->getType());
      if (recvCls2 == nullptr || !receiverMatches(recvCls2)) {
        continue;
      }
      bool paramsMatch2 = true;
      std::vector<int> candidateRanks2;
      std::unordered_map<std::string, Type*> genericBindings2;
      if (seedGenericBindings != nullptr) {
        genericBindings2 = *seedGenericBindings;
      }
      std::vector<Field*> funcParamTypes2 = cand->getType()->getFields();
      size_t const numParams2 = std::max(funcParamTypes2.size(), paramTypes.size());
      for (size_t i = 0; i < numParams2; ++i) {
        if (i < funcParamTypes2.size() && i < paramTypes.size()) {
          Type* formalTy = funcParamTypes2[i]->type;
          Type* argTy = paramTypes[i];
          if (argTy->is(BaseType::TY_GENERIC) && !SymbolTable::typeContainsGeneric(formalTy)) {
            paramsMatch2 = false;
            break;
          }
          if (i == 0 && staticSuperclassType != nullptr &&
              SymbolTable::superCallSelfPointerMatches(formalTy, argTy, staticSuperclassType)) {
            candidateRanks2.push_back(SymbolTable::rankForMatchedOverloadParam(formalTy, argTy));
            continue;
          }
          if (!SymbolTable::matchGenericParameter(formalTy, argTy, genericBindings2,
                                                  FunctionLookupKind::VALUE)) {
            paramsMatch2 = false;
            break;
          }
          candidateRanks2.push_back(SymbolTable::rankForMatchedOverloadParam(formalTy, argTy));
        } else if (i < funcParamTypes2.size() && funcParamTypes2[i]->defaultValue != nullptr) {
          candidateRanks2.push_back(SymbolTable::RANK_DEFAULTED);
        } else if (i >= funcParamTypes2.size()) {
          if (cand->getType()->isVarArgs()) {
            candidateRanks2.push_back(SymbolTable::RANK_VARARG);
            break;
          }
          paramsMatch2 = false;
          break;
        } else {
          paramsMatch2 = false;
          break;
        }
      }
      if (!paramsMatch2) {
        continue;
      }
      bool wins2 =
          withLlvm == nullptr || SymbolTable::rankVectorBetter(candidateRanks2, withLlvmRanks);
      if (wins2) {
        withLlvmRanks = std::move(candidateRanks2);
        withLlvm = cand;
      }
    }
    if (withLlvm != nullptr && !SymbolTable::rankVectorBetter(bestRanks, withLlvmRanks) &&
        !SymbolTable::rankVectorBetter(withLlvmRanks, bestRanks)) {
      bestCandidate = withLlvm;
    }
  }

  if (bestCandidate != nullptr) {
    return bestCandidate;
  }

  if (parent == nullptr) {
    return nullptr;
  }

  return parent->lookupSuperClassMethod(name, paramTypes, receiverMatches, staticSuperclassType,
                                        seedGenericBindings);
}

/**
 * Check if a symbol exists in the current or any parent scope and return it if
 * possible. When multiple symbols share the same name (e.g. overloaded
 * functions), one match is returned; use lookupFunction for overload
 * resolution. When typecheck stubs and codegen definitions coexist (same name),
 * prefer the definition (getLlvmValue() != nullptr).
 *
 * @param name Name of the desired symbol
 * @return Desired symbol / nullptr if the symbol was not found
 */
auto SymbolTable::lookup(const std::string& name) -> Value* {
  auto const named = symbolsNamed(name);
  Value* typeNominal = nullptr;
  Value* importStub = nullptr;
  Value* fallback = nullptr;
  Value* loweredMethod = nullptr;
  for (Value* const v : named) {
    if (v->getLlvmValue() != nullptr) {
      // A method is not reachable by its bare name: a lowered `StringBuilder.str` must not hide
      // the type `str` (`str.fromByte(65)`).
      if (v->getDeclarationKind() == ValueDeclarationKind::METHOD) {
        if (loweredMethod == nullptr) {
          loweredMethod = v;
        }
        continue;
      }
      return v; // Prefer symbol that has LLVM value (from codegen)
    }
    if (v->getCategory() == ValueCategory::TYPE_SYMBOL && v->getType() != nullptr &&
        v->getType()->isOneOf(
            {BaseType::TY_CLASS, BaseType::TY_ENUM, BaseType::TY_TRAIT_EXISTENTIAL})) {
      typeNominal = v;
      continue;
    }
    if (v->getCategory() == ValueCategory::MODULE_SYMBOL && v->getType() != nullptr &&
        v->getType()->is(BaseType::TY_IMPORT)) {
      importStub = v;
      continue;
    }
    if (fallback == nullptr) {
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
  if (loweredMethod != nullptr) {
    return loweredMethod;
  }
  if (importStub != nullptr && fallback != nullptr && fallback->getType() != nullptr &&
      !fallback->getType()->is(BaseType::TY_IMPORT)) {
    Type* stubTy = importStub->getType();
    if (stubTy == nullptr || !stubTy->is(BaseType::TY_IMPORT) ||
        !sameResolvedModulePath(stubTy->getDeclarationFilePath(),
                                fallback->getDeclarationFilePath())) {
      return fallback;
    }
  }
  if (importStub != nullptr) {
    return importStub;
  }
  if (fallback != nullptr) {
    return fallback;
  }

  if (parent == nullptr) {
    return nullptr;
  }

  return parent->lookup(name);
}

auto SymbolTable::lookupImportModuleSymbol(const std::string& name) -> Value* {
  auto const named = symbolsNamed(name);
  for (Value* const v : named) {
    if (v->getCategory() == ValueCategory::MODULE_SYMBOL && v->getType() != nullptr &&
        v->getType()->is(BaseType::TY_IMPORT)) {
      return v;
    }
  }
  if (parent == nullptr) {
    return nullptr;
  }
  return parent->lookupImportModuleSymbol(name);
}

auto SymbolTable::lookupShallow(const std::string& name) -> Value* {
  auto const named = symbolsNamed(name);
  Value* fallback = nullptr;
  for (Value* const v : named) {
    if (v->getLlvmValue() != nullptr) {
      return v;
    }
    if (fallback == nullptr) {
      fallback = v;
    }
  }
  return fallback;
}

/**
 * Check if a symbol exists in the current or any parent scope and return it if
 * possible
 *
 * @param name Name of the desired symbol
 * @return Desired symbol / nullptr if the symbol was not found
 */
auto SymbolTable::lookupStruct(const std::string& name) -> Value* {
  Value* nameFallback = nullptr;
  for (const auto& sym : symbols) {
    if (!sym->getType()->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM})) {
      continue;
    }
    auto* llvmTy = sym->getType()->getLlvmType();
    if (llvmTy != nullptr) {
      if (auto* st = llvm::dyn_cast<llvm::StructType>(llvmTy);
          st != nullptr && st->hasName() && st->getName() == name) {
        return sym.get();
      }
    }
    // Specialized generics and imports: LLVM struct name may not match Lesma display spelling;
    // symbols may also have no LLVM StructType yet (imported / not yet codegen'd).
    Type* stTy = sym->getType();
    if (!stTy->getDisplayName().empty() && stTy->getDisplayName() == name) {
      return sym.get();
    }
    if (sym->getName() == name) {
      if (llvmTy != nullptr) {
        return sym.get();
      }
      // Typechecker inserts class/enum symbols by name with no LLVM type yet
      nameFallback = sym.get();
    }
  }
  if (nameFallback != nullptr) {
    return nameFallback;
  }

  if (parent == nullptr) {
    return nullptr;
  }

  return parent->lookupStruct(name);
}

/**
 * Check if a symbol exists in the current or any parent scope and return it if
 * possible
 *
 * @param name Name of the desired symbol
 * @return Desired symbol / nullptr if the symbol was not found
 */
auto SymbolTable::lookupType(const std::string& name) -> Type* {
  // Check owned types first
  auto it = types.find(name);
  if (it != types.end()) {
    return it->second.get();
  }

  // Check referenced (imported) types
  auto refIt = typeRefs.find(name);
  if (refIt != typeRefs.end()) {
    return refIt->second;
  }

  // Check parent scope
  if (parent == nullptr) {
    return nullptr;
  }
  return parent->lookupType(name);
}

/**
 * Insert a non-owning type reference into the current symbol table.
 * Used for imported types that are owned by another scope.
 *
 * @param name Name of the type
 * @param type Pointer to type (caller must ensure Type outlives this
 * SymbolTable)
 */
auto SymbolTable::insertTypeRef(const std::string& name, Type* type) -> void {
  typeRefs.insert_or_assign(name, type);
}

auto SymbolTable::releaseOwnedTypesInto(std::vector<std::unique_ptr<Type>>& dest) -> void {
  for (auto& [name, owned] : types) {
    typeRefs.insert_or_assign(name, owned.get());
    dest.push_back(std::move(owned));
  }
  types.clear();
  for (auto& [childName, child] : children) {
    (void) childName;
    child->releaseOwnedTypesInto(dest);
  }
}

/**
 * Create a child leaf for the tree of symbol tables and return it
 *
 * @param blockName Name of the child scope
 * @return Newly created child table
 */
auto SymbolTable::createChildBlock(const std::string& blockName) -> SymbolTable* {
  int idx = 1;
  while (children.contains(blockName + std::to_string(idx))) {
    idx++;
  }
  auto key = blockName + std::to_string(idx);
  auto child = std::make_unique<SymbolTable>(this);
  auto* childPtr = child.get();
  children.emplace(std::move(key), std::move(child));
  return childPtr;
}

/**
 * Navigate to parent table of the current one in the tree structure
 *
 * @return Pointer to the parent symbol table
 */
auto SymbolTable::getParent() -> SymbolTable* { return parent; }

/**
 * Navigate to a child table of the current one in the tree structure
 *
 * @param scopeId Name of the child scope
 * @return Pointer to the child symbol table
 */
auto SymbolTable::getChild(const std::string& scopeId) -> SymbolTable* {
  if (children.empty()) {
    return nullptr;
  }
  auto it = children.find(scopeId);
  if (it == children.end()) {
    return nullptr;
  }
  return it->second.get();
}

auto SymbolTable::cloneSubtreeForCodegen(SymbolTable* newParent,
                                         std::unordered_map<SymbolTable*, SymbolTable*>& oldToNew)
    -> std::unique_ptr<SymbolTable> {
  auto owned = std::make_unique<SymbolTable>(newParent);
  SymbolTable* dst = owned.get();
  oldToNew[this] = dst;

  for (const auto& sym : symbols) {
    auto c = std::make_unique<Value>(*sym);
    c->setLlvmValue(nullptr);
    dst->insertSymbol(std::move(c));
  }
  for (const auto& [k, t] : types) {
    dst->insertTypeRef(k, t.get());
  }
  for (const auto& [k, t] : typeRefs) {
    dst->insertTypeRef(k, t);
  }
  for (const auto& [childKey, childPtr] : children) {
    auto clonedChild = childPtr->cloneSubtreeForCodegen(dst, oldToNew);
    dst->children.emplace(childKey, std::move(clonedChild));
  }
  return owned;
}

auto SymbolTable::attachClonedChild(std::string const& blockName,
                                    std::unique_ptr<SymbolTable> child) -> SymbolTable* {
  int idx = 1;
  while (children.contains(blockName + std::to_string(idx))) {
    idx++;
  }
  auto key = blockName + std::to_string(idx);
  SymbolTable* ptr = child.get();
  children.emplace(std::move(key), std::move(child));
  return ptr;
}

auto SymbolTable::remapValueBodyScopesForCodegenClone(
    std::unordered_map<SymbolTable*, SymbolTable*> const& oldToNew) -> void {
  for (auto* sym : getSymbols()) {
    SymbolTable* bs = sym->getBodyScope();
    if (bs != nullptr) {
      if (auto it = oldToNew.find(bs); it != oldToNew.end()) {
        sym->setBodyScope(it->second);
      }
    }
  }
  for (auto& [k, ch] : children) {
    (void) k;
    ch->remapValueBodyScopesForCodegenClone(oldToNew);
  }
}
