#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <llvm/ADT/ArrayRef.h>
#include <llvm/ADT/SmallVector.h>

#include "Value.h"

#include "liblesma/Symbol/Type.h"

namespace lesma {

/** Controls how pointer-to-class parameters compare in overload lookup. */
enum class FunctionLookupKind : std::uint8_t {
  /// Allow *Derived to match a formal *Base (call sites and general resolution).
  VALUE,
  /// Require exact class type under pointers (registering / selecting an overload slot).
  OVERLOAD_IDENTITY,
};

class SymbolTable {
  [[nodiscard]] static auto sameResolvedModulePath(const std::string& a, const std::string& b)
      -> bool;

public:
  /**
   * The call being resolved, and how it passes a variadic parameter (`xs: T...`, a `list<T>`):
   * with its arguments one by one, as written (`f(1, 2)`, `f(items)`), which a variadic
   * function does not take (the typechecker then gathers them into a list and resolves the call
   * again), or with the list itself (`f(items...)`, or the list the typechecker gathered), which
   * only a variadic function (or a value of a pack's function type) takes. While one is alive,
   * overload lookups of functions named like the call (or `new`, for a constructor call) apply
   * it; other lookups, and every lookup without one, see a variadic parameter as the plain
   * `list<T>` it is. Nests: a call resolved inside another's arguments has its own.
   */
  /** While a module is typechecked: a function that can throw does not match a parameter whose
   *  type cannot (the callee would not look for the error). Codegen resolves the overloads the
   *  typechecker accepted again, with function types of its own that do not all say `throws`. */
  static thread_local bool checksThrows;
  /** Whether a type has a trait a type parameter's bound names (`T: Display`), as the
   *  typechecker of the code being checked decides it (Typechecker::satisfiesTraitBound): set
   *  while a module or an instantiation is checked, so overload resolution never chooses a
   *  candidate whose bounds the typechecker then rejects. Without one, a class or enum must
   *  name the trait in its (or a superclass's) `impl` clause. */
  using TraitBoundJudge = std::function<bool(Type* type, const std::string& trait)>;
  static thread_local const TraitBoundJudge* traitBoundJudge;

  class VariadicCall {
  public:
    VariadicCall(std::string name, bool passesList);
    ~VariadicCall();
    VariadicCall(const VariadicCall&) = delete;
    auto operator=(const VariadicCall&) -> VariadicCall& = delete;
    VariadicCall(VariadicCall&&) = delete;
    auto operator=(VariadicCall&&) -> VariadicCall& = delete;

    /** Where the variadic parameter of each variadic function a lookup turned away starts,
     *  counted in the call's \p argumentCount arguments (a receiver the lookup was given first
     *  is not one of them), largest first: the splits at which to gather the arguments. */
    [[nodiscard]] auto rejectedSplits(size_t argumentCount) const -> std::vector<size_t>;
    /** The call being resolved looks its function up under \p otherName too (an imported
     *  function's name, for a call through an alias). */
    static auto alsoNamed(const std::string& otherName) -> void;
    /** Whether a lookup for the call being resolved turned a variadic function away. */
    [[nodiscard]] static auto turnedVariadicAway() -> bool;
    /** Whether a lookup found a variadic function that takes the call's list. */
    [[nodiscard]] auto matchedVariadic() const -> bool { return matched; }

  private:
    friend class SymbolTable;
    std::string name;
    std::string alias;
    bool passesList;
    bool matched = false;
    VariadicCall* outer;
    /** Per variadic function turned away: the index of its variadic parameter among the
     *  lookup's arguments, and how many arguments the lookup had. */
    llvm::SmallVector<std::pair<size_t, size_t>, 2> rejected;
    static thread_local VariadicCall* active;
  };

  /** Whether the call being resolved (VariadicCall) may call \p functionType, a candidate named
   *  \p name (null: a candidate of the call itself) given \p argumentCount arguments from its
   *  parameter \p firstFormal on. */
  [[nodiscard]] static auto variadicCallAdmits(const std::string* name, Type* functionType,
                                               size_t firstFormal, size_t argumentCount,
                                               FunctionLookupKind lookupKind) -> bool;
  /** A lookup for the call being resolved (\p name as for variadicCallAdmits) found
   *  \p functionType. */
  static auto noteVariadicCallMatch(const std::string* name, Type* functionType) -> void;

  explicit SymbolTable(SymbolTable* parent) : parent(parent) {};
  ~SymbolTable() = default;

  SymbolTable(const SymbolTable&) = delete;
  auto operator=(const SymbolTable&) -> SymbolTable& = delete;
  SymbolTable(SymbolTable&&) = default;
  auto operator=(SymbolTable&&) -> SymbolTable& = default;

  auto lookupFunction(const std::string& symbolName, std::vector<lesma::Type*> paramTypes,
                      FunctionLookupKind kind = FunctionLookupKind::VALUE,
                      Type* excludeFormalReceiverClass = nullptr,
                      Type* requiredDeclaredInClass = nullptr,
                      std::optional<size_t> requiredGenericArity = std::nullopt) -> Value*;
  /** Like \c lookupFunction(Value), but only considers overloads for which \p receiverMatches
   * returns true for the class type under the first (receiver) pointer parameter. Used for
   * `super.method(self, …)` so the subclass overload is not chosen via subtyping.
   * \p staticSuperclassType is the declared immediate superclass (e.g. \c GBase<int>); the first
   * argument \c *Derived still matches when \p Derived subclasses it. Optional \p
   * seedGenericBindings supplies class type args (e.g. \c T -> int) so trailing parameters match.
   */
  auto lookupSuperClassMethod(const std::string& symbolName, std::vector<lesma::Type*> paramTypes,
                              const std::function<bool(Type* formalReceiverClass)>& receiverMatches,
                              Type* staticSuperclassType,
                              const std::unordered_map<std::string, Type*>* seedGenericBindings)
      -> Value*;
  /** Like \c lookupFunction, for a call by bare name (`f(x)`, `m.f(x)`, `from m import f`): only
   *  functions, not methods, except an enum variant's constructor (`Ok(1)`). */
  auto lookupFreeFunction(const std::string& symbolName, std::vector<lesma::Type*> paramTypes,
                          std::optional<size_t> requiredGenericArity = std::nullopt) -> Value*;
  /** Whether a bare name (not `T.name` or `value.name`) can denote \p symbol: anything but a
   *  method, except an enum variant's constructor. */
  [[nodiscard]] static auto isReachableByBareName(const Value* symbol) -> bool;
  /** The symbol \p name denotes here (a method only through its type, never by bare name). */
  auto lookup(const std::string& name) -> Value*;
  /** lookup for a name used as a value: a variable or parameter named like a type it shares a
   * scope with (`let list = ...` at the top level, beside the prelude's `list`) wins. */
  auto lookupValue(const std::string& name) -> Value*;
  /** Like \c lookup, but returns the \c MODULE_SYMBOL with \c TY_IMPORT if present for \p name,
   *  even when \c lookup would prefer another binding (e.g. an imported variable alias). */
  auto lookupImportModuleSymbol(const std::string& name) -> Value*;
  /** Symbols in this table only (no parent); for lambda capture shadows vs outer names. */
  auto lookupShallow(const std::string& name) -> Value*;
  /** Every function symbol named \p name in this scope and its parents (innermost first). */
  [[nodiscard]] auto functionsNamedInChain(const std::string& name) -> std::vector<Value*>;
  /** \c functionsNamedInChain without methods, as a call by bare name sees them. */
  [[nodiscard]] auto freeFunctionsNamedInChain(const std::string& name) -> std::vector<Value*>;
  /** Whether \p bindings leave every trait-bounded generic parameter of \p functionType a type
   *  that has the traits its bounds name (traitBoundJudge), so the candidate may be chosen. */
  [[nodiscard]] static auto
  traitBoundsCanHold(Type* functionType, const std::unordered_map<std::string, Type*>& bindings)
      -> bool;
  /** Whether \p classType or one of its superclasses lists the trait \p traitKey in its `impl`
   *  clause (Type::traitKeysMatch). */
  static auto classOrSuperclassDeclaresTrait(Type* classType, const std::string& traitKey) -> bool;
  /** The key of the trait type \p traitType (its template's, for `Store<int>`). */
  static auto traitKeyOf(Type* traitType) -> std::string;
  auto lookupStruct(const std::string& name) -> Value*;
  auto lookupType(const std::string& symbolName) -> Type*;
  /** Whether \p symbol was inserted into this table itself (not a parent or a child). */
  [[nodiscard]] auto declares(const Value* symbol) const -> bool {
    auto it = allSymbolsByName.find(symbol->getName());
    return it != allSymbolsByName.end() && llvm::is_contained(it->second, symbol);
  }
  auto insertSymbol(std::unique_ptr<Value> symbol) -> void;
  /** The symbols named \p name in this scope that lookups see (a copy: hiding changes it). */
  [[nodiscard]] auto visibleSymbolsNamed(const std::string& name) const -> std::vector<Value*>;
  /** Keeps \p symbol (owned here) but makes lookups by name skip it, until unhideSymbol. */
  auto hideSymbol(Value* symbol) -> void;
  auto unhideSymbol(Value* symbol) -> void;
  auto insertType(const std::string& name, std::unique_ptr<Type> type) -> void;
  // For imported types - stores non-owning reference (caller must ensure Type
  // outlives SymbolTable)
  auto insertTypeRef(const std::string& name, Type* type) -> void;
  auto createChildBlock() -> SymbolTable*;
  auto getParent() -> SymbolTable*;

  // Returns raw pointers for non-owning access (zero-allocation view).
  [[nodiscard]] auto getSymbols() const noexcept -> const std::vector<Value*>& {
    return rawSymbols;
  }

  /** O(1) lookup of all visible symbols with the given name in this scope only. */
  [[nodiscard]] auto symbolsNamed(const std::string& name) const -> llvm::ArrayRef<Value*> {
    auto it = symbolsByName.find(name);
    return it == symbolsByName.end() ? llvm::ArrayRef<Value*>{}
                                     : llvm::ArrayRef<Value*>(it->second);
  }

  /** O(1) lookup of ALL symbols (including hidden, strictly in insertion order) with \p name. */
  [[nodiscard]] auto allSymbolsNamed(const std::string& name) const -> llvm::ArrayRef<Value*> {
    auto it = allSymbolsByName.find(name);
    return it == allSymbolsByName.end() ? llvm::ArrayRef<Value*>{}
                                        : llvm::ArrayRef<Value*>(it->second);
  }

  /** O(1) membership test for \p sym in this scope. */
  [[nodiscard]] auto containsSymbol(const Value* sym) const -> bool {
    if (sym == nullptr) {
      return false;
    }
    return llvm::is_contained(allSymbolsNamed(sym->getName()), sym);
  }

  /** Move owning entries from \c types into \p dest and record non-owning \c typeRefs so
   * \c lookupType still works after ownership is unified elsewhere. */
  auto releaseOwnedTypesInto(std::vector<std::unique_ptr<Type>>& dest) -> void;

  /** The best-matching overload among \p candidateFunctionTypes for \p argTypes (same rules as
   *  lookupFunction), or nullptr. Formal parameters before \p firstFormal are ignored; skipping
   *  the receiver this way also skips the trait-bound check. */
  [[nodiscard]] static auto selectBestFunctionType(const std::vector<Type*>& candidateFunctionTypes,
                                                   const std::vector<Type*>& argTypes,
                                                   size_t firstFormal) -> Type*;

  /** Whether \p type is or mentions (in arguments, elements, fields) a generic parameter. */
  [[nodiscard]] static auto typeContainsGeneric(Type* type) -> bool;

  /** Whether an argument of type \p argTy fits a parameter of type \p formalTy (as overload
   *  lookup decides), binding the generic parameters it mentions in \p genericBindings. */
  static auto matchGenericParameter(Type* formalTy, Type* argTy,
                                    std::unordered_map<std::string, Type*>& genericBindings,
                                    FunctionLookupKind lookupKind) -> bool;

private:
  using ActivePairs = llvm::SmallVector<std::pair<Type*, Type*>, 8>;

  static constexpr int RANK_EXACT = 5;
  /** A generic class or enum (`list<E>`, `Result<T, E>`): more specific than a bare `T`. */
  static constexpr int RANK_GENERIC_PATTERN = 4;
  static constexpr int RANK_GENERIC = 3;
  static constexpr int RANK_PTR_SUBCLASS = 3;
  /** A number widened without loss (`uint8` for an `int` parameter): any overload that takes
   *  the argument's own type, a generic one included, is a better match. */
  static constexpr int RANK_NUMERIC_WIDENING = 2;
  static constexpr int RANK_DEFAULTED = 1;
  static constexpr int RANK_VARARG = 0;

  auto lookupFunctionMatching(const std::string& symbolName, std::vector<lesma::Type*> paramTypes,
                              FunctionLookupKind kind, Type* excludeFormalReceiverClass,
                              Type* requiredDeclaredInClass,
                              std::optional<size_t> requiredGenericArity, bool bareNameOnly)
      -> Value*;
  /** One rank per parameter of an overload (inline: ranking runs for every candidate). */
  using OverloadRanks = llvm::SmallVector<int, 8>;
  [[nodiscard]] static auto rankVectorBetter(llvm::ArrayRef<int> ranksA, llvm::ArrayRef<int> ranksB)
      -> bool;
  /** \p cls is \p base or one of its subclasses. */
  [[nodiscard]] static auto isSubclassOf(Type* cls, Type* base) -> bool;
  [[nodiscard]] static auto isImportModuleSymbol(const Value* symbol) -> bool;
  /** Ranks \p functionType's parameters from \p firstFormal on against \p argTypes (one rank per
   *  parameter, appended to \p ranks); false when the arguments do not fit. With
   *  \p staticSuperclassType, a first argument `*Derived` fits a receiver of that superclass. */
  [[nodiscard]] static auto rankOverload(Type* functionType, size_t firstFormal,
                                         const std::vector<Type*>& argTypes,
                                         std::unordered_map<std::string, Type*>& genericBindings,
                                         FunctionLookupKind lookupKind, Type* staticSuperclassType,
                                         OverloadRanks& ranks) -> bool;
  [[nodiscard]] static auto superCallSelfPointerMatches(Type* formalTy, Type* argTy,
                                                        Type* staticSuperType) -> bool;
  [[nodiscard]] static auto receiverClassTypeForMethodFn(Type* fnTy) -> Type*;
  [[nodiscard]] static auto rankForMatchedOverloadParam(Type* formalTy, Type* argTy) -> int;

  static auto matchGenericParameter(Type* formalTy, Type* argTy,
                                    std::unordered_map<std::string, Type*>& genericBindings,
                                    FunctionLookupKind lookupKind, ActivePairs& activePairs)
      -> bool;
  /** `formalCls` is a specialization whose type arguments mention generic parameters (`list<T>`)
   *  and `argCls` specializes the same template: unify the arguments pairwise. Empty when the pair
   *  is not of that shape. */
  /** A function argument for a function type ending in a pack (`func(S, A...) -> R`): the
   *  fixed parameters pairwise, then the rest binds the pack to their tuple. */
  [[nodiscard]] static auto
  matchPackFunctionParameters(Type* formalTy, Type* argTy,
                              std::unordered_map<std::string, Type*>& genericBindings,
                              FunctionLookupKind lookupKind, ActivePairs& activePairs) -> bool;
  /** A pack's tuple for overload matching only (the bindings of a match are discarded), owned by
   *  this thread and shared by equal element lists. */
  [[nodiscard]] static auto scratchPackTuple(const std::vector<Type*>& parameterTypes) -> Type*;
  [[nodiscard]] static auto matchGenericSpecialization(
      Type* formalCls, Type* argCls, std::unordered_map<std::string, Type*>& genericBindings,
      FunctionLookupKind lookupKind, ActivePairs& activePairs) -> std::optional<bool>;
  [[nodiscard]] static auto
  matchGenericUnionAgainstUnion(const std::vector<Type*>& formalMembers, size_t formalIndex,
                                const std::vector<Type*>& argMembers, std::vector<bool>& usedArg,
                                std::unordered_map<std::string, Type*> trialBindings,
                                std::unordered_map<std::string, Type*>& genericBindings,
                                FunctionLookupKind lookupKind, ActivePairs& activePairs) -> bool;

  SymbolTable* parent;
  /** Owning types and symbols: destroy symbols before types (Values may point into \c types). */
  std::unordered_map<std::string, std::unique_ptr<Type>> types;
  /** In insertion order. Lookups that find several symbols of one name (overloads, a `self`
   *  re-declared by codegen) see them oldest first on every platform: an unordered_multimap left
   *  equal keys in library-specific order (libstdc++ differs from libc++), which made Linux
   *  resolve `self` to a stale slot. */
  std::vector<std::unique_ptr<Value>> symbols;
  std::vector<Value*> rawSymbols;
  std::unordered_map<std::string, llvm::SmallVector<Value*, 1>> symbolsByName;
  std::unordered_map<std::string, llvm::SmallVector<Value*, 1>> allSymbolsByName;
  // Non-owning references to imported Types (must outlive this SymbolTable)
  std::unordered_map<std::string, Type*> typeRefs;
  /** Child scopes last so they are destroyed before this table's types/symbols. Nothing looks a
   *  child up: lookups go from a child to its parent. */
  std::vector<std::unique_ptr<SymbolTable>> children;
};

/** Pick the best-matching overload from candidate function types (same rules as
 * SymbolTable::lookupFunction). Returns nullptr if none match. */
[[nodiscard]] inline auto
selectBestFunctionTypeMatch(const std::vector<Type*>& candidateFunctionTypes,
                            const std::vector<Type*>& paramTypes) -> Type* {
  return SymbolTable::selectBestFunctionType(candidateFunctionTypes, paramTypes, 0);
}

/** Like selectBestFunctionTypeMatch, but ignores the first formal parameter (implicit self).
 * Used when the receiver is a generic type parameter with trait bounds. */
[[nodiscard]] inline auto
selectBestFunctionTypeMatchTail(const std::vector<Type*>& candidateFunctionTypes,
                                const std::vector<Type*>& paramTypesAfterSelf) -> Type* {
  return SymbolTable::selectBestFunctionType(candidateFunctionTypes, paramTypesAfterSelf, 1);
}
} // namespace lesma
