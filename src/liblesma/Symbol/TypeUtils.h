#pragma once

#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace lesma {
struct Field;
struct EnumVariant;
class Type;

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
} // namespace TypeUtils
} // namespace lesma
