#pragma once

#include <memory>
#include <optional>
#include <set>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <llvm/ADT/STLFunctionalExtras.h>
#include <llvm/ADT/SmallPtrSet.h>

namespace lesma {
struct Field;
struct EnumVariant;
class Type;
struct ThrowsSpec;

namespace TypeUtils {
struct OptionalPayloadMembers {
  std::vector<Type*> members;
  std::string displayName;
};

auto findIndexInFields(Type* structType, const std::string& field) -> int;
auto findIndexInEnumVariants(const Type* enumType, const std::string& variantName) -> int;
auto findEnumVariant(const Type* enumType, const std::string& variantName) -> const EnumVariant*;
/** LLVM struct index for the \p logicalIndex-th class data field (after the vtable pointer). */
auto classDataFieldStructIndex(Type* classTy, unsigned logicalIndex) -> unsigned;
auto findTypeInFields(Type* structType, const std::string& field) -> Type*;
auto findFieldInFields(Type* structType, const std::string& field) -> Field*;
/** Class static `let`/`var` only (not instance fields). */
auto findStaticFieldInClass(Type* classType, const std::string& field) -> Field*;
/** Class, enum, or array (buffer): types compared by `is` using display-name fallback when
 * `isEqual` is false. */
[[nodiscard]] auto isNominalTypeForIdentity(Type const* t) -> bool;
/** Return value is passed as a pointer (class instance, trait existential, or already a pointer).
 */
[[nodiscard]] auto passesByPointerInAbi(Type const* t) -> bool;
/** A function value: stored in aggregates as its closure pair (code, env, uses-env). */
auto isFunctionType(Type const* t) -> bool;
/** Shared ARC-managed heap handle (`class`, `__buffer`, or pointer-to-class). */
[[nodiscard]] auto isArcReferenceType(Type const* t) -> bool;
/** Type storage may contain ARC-managed references transitively. */
[[nodiscard]] auto containsArcManagedValue(Type const* t) -> bool;
/** Raw (non-ARC) pointer types: `cstr` and pointers to non-class values. */
[[nodiscard]] auto isRawPointerLike(Type const* t) -> bool;
/** A value of this type may hold a raw pointer into another object's storage: a raw pointer, or
 *  a class (other than the builtin `str`, which owns its bytes) with a raw-pointer field, e.g.
 *  `str_iter`. Optionals/unions are checked through their members. */
[[nodiscard]] auto mayBorrowRawStorage(Type const* t) -> bool;
/** Key for one type argument of a specialization: like toString(), but generic parameters,
 *  function signatures and nested specializations are spelled out so distinct types never share a
 *  key. \p active breaks cycles through recursive unions. */
[[nodiscard]] auto specializationArgKey(Type* t, std::unordered_set<Type const*>& active)
    -> std::string;
/** Stable specialization registry key shared by typecheck and codegen. */
auto makeSpecializedClassKey(Type* classTemplate, const std::vector<std::string>& genericParamNames,
                             const std::unordered_map<std::string, Type*>& env) -> std::string;
/** Record on \p specialized which template it instantiates and its type arguments (in
 *  \p genericParamNames order; see Type::getSpecializationArgs). */
auto recordSpecialization(Type* specialized, Type* classTemplate,
                          const std::vector<std::string>& genericParamNames,
                          const std::unordered_map<std::string, Type*>& env) -> void;
/** Flatten nested \c TY_UNION arms (null arms skipped, matching prior substitution behavior),
 *  dedupe with \c Type::isEqual, sort by \c toString(), and build the `a | b` display string.
 *  Used everywhere \c setUnionMembers runs so mangling and specialization caches stay stable. */
[[nodiscard]] auto canonicalizeUnionMembers(std::vector<Type*> arms)
    -> std::pair<std::vector<Type*>, std::string>;
/** A union named by a type alias (`JsonValue`), rather than spelled from its arms (`int | null`,
 *  which canonicalizeUnionMembers produces). A union substituted from a named one keeps its name;
 *  any other is spelled from its new arms, so it never reads `V | null` for `int | null`. */
[[nodiscard]] auto isNamedUnion(Type const* type) -> bool;
/** If \p type is an optional union (`T | null` or wider), return its canonical non-null payload
 *  members and display name; otherwise return \c std::nullopt. */
[[nodiscard]] auto computeOptionalPayloadMembers(Type* type)
    -> std::optional<OptionalPayloadMembers>;

// Packs (`<A...>`, see Type::isPack): a pack is bound to the tuple of the parameter types it
// stands for, and a function type ending in `A...` takes the tuple's elements as parameters.
/** The tuple a pack is bound to, for \p parameterTypes as a function type holds them (an object
 *  is its class here, as in any tuple, not the `*C` it is passed as). The caller owns it. */
[[nodiscard]] auto makePackTuple(const std::vector<Type*>& parameterTypes) -> std::unique_ptr<Type>;
/** The parameter types of a function ending in \p pack's spread, once bound to \p tuple:
 *  its elements, with objects passed as `*C` (\p pointerTo makes that type). */
[[nodiscard]] auto packParameterTypes(Type* tuple, llvm::function_ref<Type*(Type*)> pointerTo)
    -> std::vector<Type*>;
/** The name of a function type's parameter \p index taken from the pack parameter \p packName
 *  (`args.0`): never a name a program can write. */
[[nodiscard]] auto packParameterName(const std::string& packName, size_t index) -> std::string;
/** Whether \p type names a pack (in a function type's parameters or result, a tuple, a pointer,
 *  a list or a union; nominal types are not entered). */
[[nodiscard]] auto mentionsPack(Type const* type) -> bool;
/** Whether every value of numeric type \p from is a value of the different numeric type \p to,
 *  which is when a number converts without `as`: an integer to a wider one of the same
 *  signedness, an unsigned integer to a wider signed one (`uint8` to `int`), `float32` to
 *  `float`. Never signed to unsigned, and never between integers and floats. */
[[nodiscard]] auto isLosslessNumericWidening(Type const* from, Type const* to) -> bool;
/** `A...` (Type::isPackSpread) for pack \p name. The caller owns it. */
[[nodiscard]] auto makePackSpread(const std::string& name) -> std::unique_ptr<Type>;

/** Strip one level of `TY_PTR`, returning the pointee or \p t itself. */
[[nodiscard]] auto pointeeOrSelf(Type* t) -> Type*;
/** Strip one level of `TY_PTR` when the pointee is a `TY_CLASS`. */
[[nodiscard]] auto classPointeeOrSelf(Type* t) -> Type*;
/** True if \p sub is \p base or inherits from \p base. */
[[nodiscard]] auto isSubclassOf(Type* sub, Type* base) -> bool;

/** Build a canonical union from \p arms (collapsing singletons), copying alias metadata from
 *  \p like when provided. */
[[nodiscard]] auto makeUnionType(std::vector<Type*> arms, const Type* like,
                                 llvm::function_ref<Type*(std::unique_ptr<Type>)> cacheType)
    -> Type*;

enum class GenericCheckMode : std::uint8_t {
  /// Check `TY_GENERIC` and nominal `getSpecializationArgs()` (overload matching).
  SpecializationArgsOnly,
  /// Check `TY_GENERIC`, class fields, and static fields (codegen unbound-generic check).
  ClassFields,
  /// Full concreteness check: `TY_GENERIC`, specialization args / unspecialized generic params,
  /// superclass, fields, and enum variant payloads.
  FullConcrete,
};

/** Whether \p type contains any generic type parameter under \p mode. */
[[nodiscard]] auto typeContainsGeneric(Type* type, GenericCheckMode mode) -> bool;

/** Callbacks allowing Typechecker and Codegen to share one recursive type-substitution engine. */
struct TypeSubstituteHooks {
  llvm::function_ref<Type*(std::unique_ptr<Type>)> cacheType;
  llvm::function_ref<Type*(Type*)> pointerTo;
  llvm::function_ref<Type*(Type*)> wrapNominalReturn;
  /// Optional early exit for recursive nominal types already in `active`.
  llvm::function_ref<Type*(Type*, const std::unordered_map<std::string, Type*>&,
                           llvm::SmallPtrSetImpl<Type const*>&)>
      onActiveNominalReuse;
  /// Optional handler for `TY_TRAIT_EXISTENTIAL` (nullptr leaves it unchanged).
  llvm::function_ref<Type*(Type*, const std::unordered_map<std::string, Type*>&,
                           llvm::SmallPtrSetImpl<Type const*>&)>
      onTraitExistential;
  /// Handler for `TY_CLASS` / `TY_ENUM` substitution.
  llvm::function_ref<Type*(Type*, const std::unordered_map<std::string, Type*>&,
                           llvm::SmallPtrSetImpl<Type const*>&)>
      onNominal;
  /// Preserve `TY_ARRAY` displayName (e.g. "__buffer") on substituted arrays.
  bool preserveArrayDisplayName = false;
  /// Optional custom pack-spread field appender (if unset, appends `Field(packParameterName, t)`).
  llvm::function_ref<void(std::vector<std::unique_ptr<Field>>&, Type*, const std::string&)>
      appendPackFields;
  /// What a function type throws once its error parameters are bound (unset: unchanged).
  llvm::function_ref<std::shared_ptr<ThrowsSpec>(const std::shared_ptr<ThrowsSpec>&,
                                                 const std::unordered_map<std::string, Type*>&)>
      substituteThrows;
};

/** Recursively substitute `TY_GENERIC` parameters in \p t using \p env and \p hooks. */
[[nodiscard]] auto substituteType(Type* t, const std::unordered_map<std::string, Type*>& env,
                                  const TypeSubstituteHooks& hooks,
                                  llvm::SmallPtrSetImpl<Type const*>& active) -> Type*;
} // namespace TypeUtils
} // namespace lesma
