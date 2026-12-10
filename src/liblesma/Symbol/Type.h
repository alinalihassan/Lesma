#pragma once

#include <algorithm>
#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include <llvm/ADT/ScopeExit.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Support/SMLoc.h>

namespace lesma {
class Value; // Forward declaration instead of include to break circular
             // dependency
enum class BaseType : std::uint8_t {
  TY_INVALID,
  TY_INT,
  TY_FLOAT,
  /** IEEE binary32 (`float` in LLVM); distinct from `TY_FLOAT` (typically f64). */
  TY_FLOAT32,
  TY_STRING,
  TY_BOOL,
  TY_PTR,
  TY_ARRAY,
  TY_ANY,
  TY_VOID,
  TY_NULL,
  TY_FUNCTION,
  TY_GENERIC,
  TY_CLASS,
  TY_ENUM,
  TY_IMPORT,
  /** Existential trait type (e.g. `Drawable` as a value type): layout { ptr payload, ptr witness }.
   */
  TY_TRAIT_EXISTENTIAL,
  /** Structural product type `(T1, T2, ...)` lowered to LLVM struct. */
  TY_TUPLE,
  /** Tagged union `T1 | T2 | ...` (canonical member order). */
  TY_UNION,
  /** `inout T` (element type `T`): an `inout` parameter's type, and what `&place` is. A call
   *  passes the place's value and stores what the function left in its parameter back into it
   *  (lowering: the function also returns its `inout` parameters). As a value outside such a
   *  call, `&place` is the place's address, a raw pointer to it. */
  TY_INOUT,
};

class Type;
class Expression;

/** Where a type, field, enum variant or symbol was declared (diagnostics, LSP go-to-definition). */
class DeclarationSite {
public:
  [[nodiscard]] auto getDeclarationSpan() const -> llvm::SMRange { return declarationSpan; }
  [[nodiscard]] auto getDeclarationFilePath() const -> const std::string& {
    return declarationFilePath;
  }
  auto setDeclarationSpan(llvm::SMRange span) -> void { declarationSpan = span; }
  auto setDeclarationFilePath(std::string path) -> void { declarationFilePath = std::move(path); }

protected:
  llvm::SMRange declarationSpan;
  std::string declarationFilePath;
};

struct Field : DeclarationSite {
  std::string name;
  Type* type;
  std::unique_ptr<Value> defaultValue;
  /// A parameter default evaluated at each call site (one that allocates, like a `str`): then
  /// \c defaultValue only marks that the parameter has a default and carries no LLVM value.
  const Expression* defaultExpression = nullptr;
  std::unique_ptr<Value> declarationSymbol;

  // Constructor for fields without default value
  Field(std::string n, Type* t);

  // Constructor for fields with default value
  Field(std::string n, Type* t, std::unique_ptr<Value> defVal);

  ~Field();
  Field(Field&&) noexcept;
  auto operator=(Field&&) noexcept -> Field&;
  Field(const Field&) = delete;
  auto operator=(const Field&) -> Field& = delete;

  [[nodiscard]] auto getDeclarationSymbol() const -> Value* { return declarationSymbol.get(); }
  auto setDeclarationSymbol(std::unique_ptr<Value> value) -> void;
};

struct EnumVariant : DeclarationSite {
  std::string name;
  std::vector<Type*> payloadTypes;

  EnumVariant(std::string n, std::vector<Type*> payloads)
      : name(std::move(n)), payloadTypes(std::move(payloads)) {}
};

/** What a function declared `throws` may throw. */
struct ThrowsSpec {
  /** The error classes, when they are known and `open` is false. */
  std::vector<Type*> errors;
  /** Any `Error`: `throws Error`, a bare `throws` on a function type or a requirement, or a
   *  body whose errors the compiler could not tell. */
  bool open = false;
  /** A bare `throws` on a function with a body: `errors` is what the body lets out, known
   *  once the module is checked (Typechecker::resolveInferredThrows). */
  bool inferred = false;
  /** `errors` is final (always for a written list). */
  bool resolved = true;
};

class Type : public DeclarationSite {
  BaseType baseType;

  // Non-owning references to other Types (owned elsewhere)
  Type* elementType = nullptr;
  Type* returnType = nullptr;
  /** For TY_CLASS: direct superclass (single inheritance), or nullptr. */
  Type* classSuperclass = nullptr;
  /** True once another class declares this type as its base (needs vtable dispatch via base ptr).
   */
  bool classHasDerivedClass = false;
  /** For TY_CLASS: objects have no vtable slot, since nothing can dispatch on them virtually: a
   *  non-generic class without a superclass or subclass that its module does not export (no
   *  other module can subclass it). Set when its module is checked
   *  (Typechecker::markClassesWithoutVtableSlot), copied with the type. */
  bool classWithoutVtableSlot = false;
  /** Marks the stdlib `str` class type so callers do not rely on display-name string checks. */
  bool builtinStringClass = false;
  /** TY_GENERIC: a pack (`A` of `<A...>`), which stands for a tuple of types. */
  bool pack = false;
  /** TY_GENERIC: a pack spread (`A...`), the last parameter of a function type. Substituting the
   *  pack's tuple for it gives the function one parameter per element. */
  bool packSpread = false;
  std::string genericName;
  std::string displayName;
  /** Declared generic parameter names in order (for TY_CLASS and TY_FUNCTION). */
  std::vector<std::string> genericParams;
  /** Parallel to genericParams: trait intersection bounds per generic parameter, as written. */
  std::vector<std::vector<std::string>> genericParamTraitBounds;
  /** Parallel to genericParamTraitBounds: each bound's trait key (traitKeysMatch). */
  std::vector<std::vector<std::string>> genericParamTraitBoundKeys;
  /** For TY_CLASS: explicit `impl Trait` names from the declaration. */
  std::vector<std::string> implTraitNames;
  /** Parallel to implTraitNames: the key of each trait the class implements. */
  std::vector<std::string> implTraitKeys;
  /** TY_TRAIT_EXISTENTIAL: what tells this trait from another of its name (traitKeysMatch). */
  std::string traitKey;
  /** Parallel to implTraitNames once the class is declared: each `impl`'s type arguments
   *  (`impl Store<int>`; empty for a trait without type parameters). */
  std::vector<std::vector<Type*>> implTraitTypeArgs;
  /** For TY_CLASS: instance method names in vtable order (root-to-leaf, overrides share a slot). */
  std::vector<std::string> classVtableMethodOrder;
  // Owned collection of Fields
  std::vector<std::unique_ptr<Field>> fields;
  /** For TY_CLASS: static `let`/`var` (not part of instance layout). */
  std::vector<std::unique_ptr<Field>> staticFields;
  /** C's variable arguments (`func extern printf(format: cstr, ...)`). */
  bool varArgs = false;
  /** For TY_FUNCTION: the last parameter is variadic (`xs: T...`), a `list<T>` that a call fills
   *  with its remaining arguments (see SymbolTable::VariadicCall). Not part of the type's
   *  identity: a variable of type `func(list<T>)` may hold the function. */
  bool variadic = false;
  /** For TY_FUNCTION: what the function may throw; null for one that cannot. The copies of a
   *  function type share it, so the errors found in a body reach them all. */
  std::shared_ptr<ThrowsSpec> throwsSpec;
  bool signedInt = true;
  /** For TY_INT when LLVM type is not yet set: 0 means default width (64). */
  std::uint16_t intWidth = 0;
  /** For TY_UNION: variant types in tag order (non-owning; same lifetime as type cache). */
  std::vector<Type*> unionMembers;
  /** For TY_ENUM: variant metadata in declaration order. */
  std::vector<std::unique_ptr<EnumVariant>> enumVariants;
  /** For a specialized generic TY_CLASS / TY_ENUM (`list<int>`, `list<T>` in a generic signature):
   *  the template it instantiates and its type arguments, parallel to the template's generic
   *  parameters. Lets overload matching unify `list<T>` with `list<int>` without a registry. */
  Type* specializationTemplate = nullptr;
  std::vector<Type*> specializationArgs;
  /** A class's or enum's name in mangled symbols (`MangleUtils::getTypeMangledName`), made once:
   *  its declared name qualified by its module. */
  std::string mangledNominalName;

public:
  explicit Type(BaseType baseType, std::nullptr_t = nullptr, Type* elementType = nullptr)
      : baseType(baseType), elementType(elementType) {}
  explicit Type(std::string genericName)
      : baseType(BaseType::TY_GENERIC), genericName(std::move(genericName)) {}
  Type(BaseType baseType, std::nullptr_t, std::vector<std::unique_ptr<Field>> fields)
      : baseType(baseType), fields(std::move(fields)) {}

  ~Type() = default;
  Type(const Type&) = delete;
  auto operator=(const Type&) -> Type& = delete;
  Type(Type&&) = default;
  auto operator=(Type&&) -> Type& = default;

  [[nodiscard]] auto is(BaseType type) const -> bool { return baseType == type; }
  /** `class` and `enum`: compared by nominal identity in \c isEqual (not structural shape). */
  [[nodiscard]] auto isNominal() const -> bool {
    return isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM});
  }
  [[nodiscard]] auto isFloatingPoint() const -> bool {
    return baseType == BaseType::TY_FLOAT || baseType == BaseType::TY_FLOAT32;
  }
  /** `cstr` or a pointer to a non-nominal type (`*int8`, `*int`, `*void`): plain memory, which
   *  explicit `as` casts may reinterpret as another raw pointer or as a 64-bit integer. */
  [[nodiscard]] auto isRawPointer() const -> bool {
    if (baseType == BaseType::TY_STRING) {
      return true;
    }
    return baseType == BaseType::TY_PTR && elementType != nullptr &&
           !elementType->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM,
                                  BaseType::TY_TRAIT_EXISTENTIAL, BaseType::TY_UNION,
                                  BaseType::TY_FUNCTION});
  }
  [[nodiscard]] auto isOneOf(std::initializer_list<BaseType> baseTypes) const -> bool {
    return std::ranges::any_of(baseTypes, [this](BaseType type) { return type == this->baseType; });
  }
  [[nodiscard]] auto getBaseType() const -> BaseType { return baseType; }
  [[nodiscard]] auto getElementType() const -> Type* { return elementType; }
  [[nodiscard]] auto getReturnType() const -> Type* { return returnType; }
  [[nodiscard]] auto getGenericName() const -> const std::string& { return genericName; }
  [[nodiscard]] auto isPack() const -> bool { return pack; }
  auto setPack(bool value) -> void { pack = value; }
  [[nodiscard]] auto isPackSpread() const -> bool { return packSpread; }
  auto setPackSpread(bool value) -> void { packSpread = value; }
  /** A function type whose last parameter is a pack spread (`func(S, A...) -> R`). */
  [[nodiscard]] auto endsInPackSpread() const -> bool {
    return baseType == BaseType::TY_FUNCTION && !fields.empty() && fields.back()->type != nullptr &&
           fields.back()->type->isPackSpread();
  }
  [[nodiscard]] auto getDisplayName() const -> const std::string& { return displayName; }
  /** Declared generic parameter names in order (for class/function types). */
  [[nodiscard]] auto getGenericParams() const -> const std::vector<std::string>& {
    return genericParams;
  }
  [[nodiscard]] auto isVarArgs() const -> bool { return varArgs; }
  [[nodiscard]] auto isVariadic() const -> bool { return variadic; }
  /** A function that may leave with an error instead of its result (`throws`). */
  [[nodiscard]] auto canThrow() const -> bool { return throwsSpec != nullptr; }
  [[nodiscard]] auto getThrowsSpec() const -> const std::shared_ptr<ThrowsSpec>& {
    return throwsSpec;
  }
  auto setThrowsSpec(std::shared_ptr<ThrowsSpec> spec) -> void { throwsSpec = std::move(spec); }
  [[nodiscard]] auto isSigned() const -> bool { return signedInt; }
  /** Resolved integer width for TY_INT (defaults to 64 for plain `int`). */
  [[nodiscard]] auto getIntWidth() const -> unsigned {
    if (baseType != BaseType::TY_INT) {
      return 0U;
    }
    return intWidth != 0 ? intWidth : 64U;
  }
  auto setIntWidth(std::uint16_t width) -> void { intWidth = width; }
  auto setSigned(bool value) -> void { signedInt = value; }

  // Raw pointers for non-owning access (a copy: it stays valid while the type's list changes).
  /** These three return a snapshot on purpose: specialization replaces a type's members
   *  (replaceFields, addField) while callers still walk the list they asked for. The copies are
   *  ~0.3% of a compile (see AGENTS.md, "Small vectors, arenas"). */
  [[nodiscard]] auto getFields() const -> std::vector<Field*> { return rawPointers(fields); }
  /** The number of fields, and one of them: for a hot loop that does not change the type. */
  [[nodiscard]] auto getFieldCount() const -> size_t { return fields.size(); }
  [[nodiscard]] auto getField(size_t index) const -> Field* { return fields[index].get(); }
  [[nodiscard]] auto getStaticFields() const -> std::vector<Field*> {
    return rawPointers(staticFields);
  }
  [[nodiscard]] auto getEnumVariants() const -> std::vector<EnumVariant*> {
    return rawPointers(enumVariants);
  }

  auto setBaseType(BaseType type) -> void { baseType = type; }
  auto setElementType(Type* type) -> void { elementType = type; }
  auto setReturnType(Type* type) -> void { returnType = type; }
  auto setGenericName(std::string name) -> void { genericName = std::move(name); }
  auto setDisplayName(std::string name) -> void { displayName = std::move(name); }
  auto setGenericParams(std::vector<std::string> params) -> void {
    genericParams = std::move(params);
  }
  [[nodiscard]] auto getGenericParamTraitBounds() const
      -> const std::vector<std::vector<std::string>>& {
    return genericParamTraitBounds;
  }
  auto setGenericParamTraitBounds(std::vector<std::vector<std::string>> bounds) -> void {
    genericParamTraitBounds = std::move(bounds);
  }
  [[nodiscard]] auto getGenericParamTraitBoundKeys() const
      -> const std::vector<std::vector<std::string>>& {
    return genericParamTraitBoundKeys;
  }
  auto setGenericParamTraitBoundKeys(std::vector<std::vector<std::string>> keys) -> void {
    genericParamTraitBoundKeys = std::move(keys);
  }
  [[nodiscard]] auto getImplTraitKeys() const -> const std::vector<std::string>& {
    return implTraitKeys;
  }
  auto setImplTraitKeys(std::vector<std::string> keys) -> void { implTraitKeys = std::move(keys); }
  [[nodiscard]] auto getTraitKey() const -> const std::string& { return traitKey; }
  auto setTraitKey(std::string key) -> void { traitKey = std::move(key); }
  /** A trait's key: the (normalized) file that declares it and its name, `<file>\n<name>`, so
   *  traits of one name in different modules are different traits. */
  static auto makeTraitKey(const std::string& declaringFile, const std::string& name)
      -> std::string {
    return declaringFile + "\n" + name;
  }
  /** The trait name a key ends in (without type arguments, for a key that is a display name:
   *  `Store<int>` is `Store`). */
  [[nodiscard]] static auto traitKeyName(const std::string& key) -> std::string {
    std::string::size_type const nl = key.rfind('\n');
    std::string name = nl == std::string::npos ? key : key.substr(nl + 1U);
    return name.substr(0U, name.find('<'));
  }
  /** Whether two trait keys name the same trait. A key without a file (a bare name) matches any
   *  trait of that name: the prelude's traits are named that way (no other module can declare a
   *  trait of their names), as are traits whose declaration was not found. */
  [[nodiscard]] static auto traitKeysMatch(const std::string& a, const std::string& b) -> bool {
    if (a == b) {
      return true;
    }
    bool const aHasFile = a.find('\n') != std::string::npos;
    bool const bHasFile = b.find('\n') != std::string::npos;
    return (!aHasFile || !bHasFile) && traitKeyName(a) == traitKeyName(b);
  }
  /** The key of the \p i-th trait of this class's `impl` list (its name when not resolved). */
  [[nodiscard]] auto implTraitKey(size_t i) const -> std::string {
    return i < implTraitKeys.size() && !implTraitKeys[i].empty() ? implTraitKeys[i]
                                                                 : implTraitNames[i];
  }
  [[nodiscard]] auto getImplTraitNames() const -> const std::vector<std::string>& {
    return implTraitNames;
  }
  auto setImplTraitNames(std::vector<std::string> names) -> void {
    implTraitNames = std::move(names);
  }
  [[nodiscard]] auto getImplTraitTypeArgs() const -> const std::vector<std::vector<Type*>>& {
    return implTraitTypeArgs;
  }
  auto setImplTraitTypeArgs(std::vector<std::vector<Type*>> args) -> void {
    implTraitTypeArgs = std::move(args);
  }
  /** Whether this class's `impl` list names the trait type \p traitDisplayName with the key
   *  \p traitKey: `HasArea`, or `Store<int>` (the same type arguments). */
  [[nodiscard]] auto declaresImplOf(const std::string& traitDisplayName,
                                    const std::string& traitKey) const -> bool {
    std::string::size_type const argsStart = traitDisplayName.find('<');
    for (size_t i = 0; i < implTraitNames.size(); ++i) {
      if (!traitKeysMatch(implTraitKey(i), traitKey)) {
        continue;
      }
      if (argsStart == std::string::npos) {
        return true;
      }
      if (i >= implTraitTypeArgs.size() || implTraitTypeArgs[i].empty()) {
        continue;
      }
      std::string spelled = traitDisplayName.substr(0U, argsStart) + "<";
      for (size_t j = 0; j < implTraitTypeArgs[i].size(); ++j) {
        spelled += (j > 0 ? ", " : "") + implTraitTypeArgs[i][j]->toString();
      }
      if (spelled + ">" == traitDisplayName) {
        return true;
      }
    }
    return false;
  }
  [[nodiscard]] auto getClassSuperclass() const -> Type* { return classSuperclass; }
  auto setClassSuperclass(Type* super) -> void { classSuperclass = super; }
  [[nodiscard]] auto getClassHasDerivedClass() const -> bool { return classHasDerivedClass; }
  auto setClassHasDerivedClass(bool value) -> void { classHasDerivedClass = value; }
  [[nodiscard]] auto isClassWithoutVtableSlot() const -> bool { return classWithoutVtableSlot; }
  auto setClassWithoutVtableSlot(bool value) -> void { classWithoutVtableSlot = value; }
  [[nodiscard]] auto isBuiltinStringClass() const -> bool { return builtinStringClass; }
  auto setBuiltinStringClass(bool value) -> void { builtinStringClass = value; }
  [[nodiscard]] auto getClassVtableMethodOrder() const -> const std::vector<std::string>& {
    return classVtableMethodOrder;
  }
  auto setClassVtableMethodOrder(std::vector<std::string> order) -> void {
    classVtableMethodOrder = std::move(order);
  }
  auto setVarArgs(bool value) -> void { varArgs = value; }
  auto setVariadic(bool value) -> void { variadic = value; }
  auto addField(std::unique_ptr<Field> field) -> void { fields.push_back(std::move(field)); }
  auto addStaticField(std::unique_ptr<Field> field) -> void {
    staticFields.push_back(std::move(field));
  }
  /** Replace all fields (e.g. refresh a placeholder specialization after the template is complete).
   */
  auto replaceFields(std::vector<std::unique_ptr<Field>> newFields) -> void {
    fields = std::move(newFields);
  }
  auto replaceStaticFields(std::vector<std::unique_ptr<Field>> newFields) -> void {
    staticFields = std::move(newFields);
  }
  auto addEnumVariant(std::unique_ptr<EnumVariant> variant) -> void {
    enumVariants.push_back(std::move(variant));
  }
  auto replaceEnumVariants(std::vector<std::unique_ptr<EnumVariant>> newVariants) -> void {
    enumVariants = std::move(newVariants);
  }

  [[nodiscard]] auto getUnionMembers() const -> const std::vector<Type*>& { return unionMembers; }
  [[nodiscard]] auto getSpecializationTemplate() const -> Type* { return specializationTemplate; }
  [[nodiscard]] auto getSpecializationArgs() const -> const std::vector<Type*>& {
    return specializationArgs;
  }
  auto setSpecialization(Type* tmpl, std::vector<Type*> args) -> void {
    specializationTemplate = tmpl;
    specializationArgs = std::move(args);
  }
  auto setUnionMembers(std::vector<Type*> members) -> void { unionMembers = std::move(members); }
  [[nodiscard]] auto getMangledNominalName() const -> const std::string& {
    return mangledNominalName;
  }
  auto setMangledNominalName(std::string name) -> void { mangledNominalName = std::move(name); }

  auto isEqual(Type* rhs) const -> bool {
    if (rhs == this) {
      return true;
    }
    // Pairs being compared further up the recursion (recursive types); nesting is shallow, so an
    // inline stack beats allocating a std::set on every comparison.
    ActivePairs active;
    return isEqualImpl(rhs, active);
  }

  /** When both sides are TY_FUNCTION: compares varargs, generic parameter names, and trait bounds.
   */
  [[nodiscard]] auto functionGenericSignatureEqual(Type const* rhs) const -> bool {
    return rhs != nullptr && baseType == BaseType::TY_FUNCTION &&
           rhs->baseType == BaseType::TY_FUNCTION && varArgs == rhs->varArgs &&
           genericParams == rhs->genericParams &&
           genericParamTraitBounds == rhs->genericParamTraitBounds &&
           genericParamTraitBoundKeys == rhs->genericParamTraitBoundKeys;
  }

  [[nodiscard]] auto toString() const -> std::string {
    if (baseType == BaseType::TY_FUNCTION) {
      // As written in source: `func(int, str) -> bool`, `func()` without a result. Objects are
      // passed by pointer, which the source does not spell (`func(str)`, not `func(*str)`).
      auto spelled = [](Type const* type) -> Type const* {
        return type != nullptr && type->is(BaseType::TY_PTR) && type->elementType != nullptr &&
                       type->elementType->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM})
                   ? type->elementType
                   : type;
      };
      std::string result =
          "func(" +
          joinTypeNames(fields, ", ",
                        [&](const auto& field) -> Type const* { return spelled(field->type); }) +
          ")";
      if (throwsSpec != nullptr) {
        result += " throws";
        if (!throwsSpec->open && !throwsSpec->errors.empty()) {
          result += " " + joinTypeNames(throwsSpec->errors, " | ",
                                        [](Type* error) -> Type const* { return error; });
        }
      }
      if (returnType != nullptr && !returnType->is(BaseType::TY_VOID)) {
        result += " -> " + spelled(returnType)->toString();
      }
      return result;
    }
    std::string result = baseName();
    if (elementType != nullptr && baseType != BaseType::TY_PTR && baseType != BaseType::TY_INOUT) {
      result += "<" + elementType->toString() + ">";
    }
    if (!fields.empty() &&
        !isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM, BaseType::TY_TUPLE, BaseType::TY_UNION})) {
      result += " { ";
      for (const auto& field : fields) {
        result += field->name + ": " + field->type->toString() + "; ";
      }
      result += '}';
    }
    if (returnType != nullptr) {
      result += " -> " + returnType->toString();
    }
    return result;
  }

private:
  using ActivePairs = llvm::SmallVector<std::pair<Type const*, Type const*>, 8>;
  using FieldList = std::vector<std::unique_ptr<Field>>;

  template <typename T>
  static auto rawPointers(const std::vector<std::unique_ptr<T>>& owned) -> std::vector<T*> {
    std::vector<T*> result;
    result.reserve(owned.size());
    for (const auto& item : owned) {
      result.push_back(item.get());
    }
    return result;
  }

  static auto equalOrBothNull(Type const* lhs, Type const* rhs, ActivePairs& active) -> bool {
    return lhs == nullptr || rhs == nullptr ? lhs == rhs : lhs->isEqualImpl(rhs, active);
  }
  static auto typesEqual(const std::vector<Type*>& lhs, const std::vector<Type*>& rhs,
                         ActivePairs& active) -> bool {
    return std::ranges::equal(
        lhs, rhs, [&](Type* l, Type* r) -> bool { return equalOrBothNull(l, r, active); });
  }
  static auto fieldsEqual(const FieldList& lhs, const FieldList& rhs, bool compareNames,
                          ActivePairs& active) -> bool {
    return std::ranges::equal(lhs, rhs, [&](const auto& l, const auto& r) -> bool {
      return (!compareNames || l->name == r->name) && equalOrBothNull(l->type, r->type, active);
    });
  }

  /** Class/enum types: when both have LLVM types, compare by pointer identity (or same non-empty
   *  displayName, then structure) for lowered/import variants. When neither is lowered yet,
   *  require matching non-empty displayName before structural comparison so distinct nominal types
   *  are not equated by shape alone. */
  auto nominalEqual(Type const* rhs, ActivePairs& active) const -> bool {
    // Classes declared in different files are different types, even with the same name and
    // fields (`a.Foo` and `b.Foo`: a call on a `b.Foo` resolved to `a.Foo`'s method).
    if (!declarationFilePath.empty() && !rhs->declarationFilePath.empty() &&
        declarationFilePath != rhs->declarationFilePath) {
      return false;
    }
    if (displayName.empty() || displayName != rhs->displayName) {
      return false;
    }
    return genericParams == rhs->genericParams && fieldsEqual(fields, rhs->fields, true, active) &&
           fieldsEqual(staticFields, rhs->staticFields, true, active) &&
           std::ranges::equal(
               enumVariants, rhs->enumVariants, [&](const auto& l, const auto& r) -> bool {
                 return l->name == r->name && typesEqual(l->payloadTypes, r->payloadTypes, active);
               });
  }

  /** Union members match in any order. */
  auto unionEqual(Type const* rhs, ActivePairs& active) const -> bool {
    // Members only: a union narrowed (`x is not bool`) or specialized (`T | null`) keeps the
    // declaration span of the one it was made from, so the span says nothing about its layout.
    const auto& others = rhs->unionMembers;
    if (unionMembers.size() != others.size()) {
      return false;
    }
    llvm::SmallVector<bool, 8> used(others.size(), false);
    for (Type* member : unionMembers) {
      size_t i = 0;
      while (i < others.size() && (used[i] || !equalOrBothNull(member, others[i], active))) {
        ++i;
      }
      if (i == others.size()) {
        return false;
      }
      used[i] = true;
    }
    return true;
  }

  auto isEqualImpl(Type const* rhs, ActivePairs& active) const -> bool {
    if (rhs == nullptr) {
      return false;
    }
    if (this == rhs) {
      return true;
    }
    if (baseType != rhs->baseType) {
      return false;
    }

    const auto pairKey = std::pair<Type const*, Type const*>(this, rhs);
    if (std::ranges::find(active, pairKey) != active.end()) {
      return true;
    }
    active.push_back(pairKey);
    auto const popPair = llvm::scope_exit([&active]() -> void { active.pop_back(); });

    switch (baseType) {
    case BaseType::TY_CLASS:
    case BaseType::TY_ENUM:
      return nominalEqual(rhs, active);
    case BaseType::TY_INT:
      return signedInt == rhs->signedInt && getIntWidth() == rhs->getIntWidth();
    case BaseType::TY_FLOAT:
    case BaseType::TY_FLOAT32:
    case BaseType::TY_STRING:
    case BaseType::TY_BOOL:
    case BaseType::TY_ANY:
    case BaseType::TY_VOID:
    case BaseType::TY_NULL:
    case BaseType::TY_IMPORT:
      return true;
    case BaseType::TY_INVALID:
      return displayName == rhs->displayName;
    case BaseType::TY_PTR:
    case BaseType::TY_ARRAY:
    case BaseType::TY_INOUT:
      return equalOrBothNull(elementType, rhs->elementType, active);
    case BaseType::TY_FUNCTION:
      // `throws` is not compared: a function that cannot throw is a value of the throwing type
      // (Typechecker::isAssignableTo and SymbolTable::matchGenericParameter check the direction).
      return functionGenericSignatureEqual(rhs) &&
             fieldsEqual(fields, rhs->fields, false, active) &&
             equalOrBothNull(returnType, rhs->returnType, active);
    case BaseType::TY_GENERIC:
      return genericName == rhs->genericName && packSpread == rhs->packSpread;
    case BaseType::TY_TRAIT_EXISTENTIAL:
      // Traits of one name declared in different modules are different traits.
      return displayName == rhs->displayName && !displayName.empty() &&
             traitKeysMatch(traitKey.empty() ? displayName : traitKey,
                            rhs->traitKey.empty() ? rhs->displayName : rhs->traitKey);
    case BaseType::TY_TUPLE:
      return fieldsEqual(fields, rhs->fields, false, active);
    case BaseType::TY_UNION:
      return unionEqual(rhs, active);
    }
    return false;
  }

  [[nodiscard]] auto namedOr(const char* fallback) const -> std::string {
    return displayName.empty() ? fallback : displayName;
  }

  template <typename Range, typename TypeOf>
  static auto joinTypeNames(const Range& items, const char* separator, TypeOf typeOf)
      -> std::string {
    std::string result;
    for (const auto& item : items) {
      if (&item != &*std::begin(items)) {
        result += separator;
      }
      Type const* type = typeOf(item);
      result += type != nullptr ? type->toString() : "?";
    }
    return result;
  }

  /** toString() without the element type, parameter list and return type. */
  [[nodiscard]] auto baseName() const -> std::string {
    switch (baseType) {
    case BaseType::TY_INVALID:
      return namedOr("Invalid");
    case BaseType::TY_INT: {
      const unsigned width = getIntWidth();
      return (signedInt ? "int" : "uint") + (width == 64U ? "" : std::to_string(width));
    }
    case BaseType::TY_FLOAT:
      return "float";
    case BaseType::TY_FLOAT32:
      return "float32";
    case BaseType::TY_STRING:
      return "cstr";
    case BaseType::TY_BOOL:
      return "bool";
    case BaseType::TY_PTR:
      if (elementType == nullptr) {
        return "Pointer";
      }
      // A raw pointer is written `Pointer<T>`; `*C` is how an object of class `C` is passed.
      return isRawPointer() ? "Pointer<" + elementType->toString() + ">"
                            : "*" + elementType->toString();
    case BaseType::TY_INOUT: {
      // An object is passed by pointer, which the source does not spell (`inout Doc`).
      Type const* spelled = elementType;
      if (spelled != nullptr && spelled->is(BaseType::TY_PTR) && spelled->elementType != nullptr &&
          spelled->elementType->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM})) {
        spelled = spelled->elementType;
      }
      return spelled != nullptr ? "inout " + spelled->toString() : "inout";
    }
    case BaseType::TY_ARRAY:
      return namedOr("list");
    case BaseType::TY_ANY:
      return "any";
    case BaseType::TY_VOID:
      return "void";
    case BaseType::TY_NULL:
      return "null";
    case BaseType::TY_FUNCTION:
      return "Function";
    case BaseType::TY_GENERIC:
      return packSpread ? genericName + "..." : genericName;
    case BaseType::TY_CLASS:
      return namedOr("Class");
    case BaseType::TY_ENUM:
      return namedOr("Enum");
    case BaseType::TY_IMPORT:
      return "Import";
    case BaseType::TY_TRAIT_EXISTENTIAL:
      return namedOr("trait");
    case BaseType::TY_TUPLE:
      if (!displayName.empty()) {
        return displayName;
      }
      return "tuple<" +
             joinTypeNames(fields, ", ", [](const auto& field) -> Type* { return field->type; }) +
             ">";
    case BaseType::TY_UNION: {
      if (!displayName.empty()) {
        return displayName;
      }
      // `T | null` reads `T?`.
      if (unionMembers.size() == 2U) {
        Type* nonNullMember = nullptr;
        bool sawNullMember = false;
        for (Type* member : unionMembers) {
          if (member != nullptr && member->is(BaseType::TY_NULL)) {
            sawNullMember = true;
            continue;
          }
          nonNullMember = member;
        }
        if (sawNullMember && nonNullMember != nullptr) {
          return nonNullMember->is(BaseType::TY_FUNCTION) ? "(" + nonNullMember->toString() + ")?"
                                                          : nonNullMember->toString() + "?";
        }
      }
      std::string joined;
      for (Type* member : unionMembers) {
        std::string const name = member != nullptr ? member->toString() : "?";
        joined +=
            (joined.empty() ? "" : " | ") +
            (member != nullptr && member->is(BaseType::TY_FUNCTION) ? "(" + name + ")" : name);
      }
      return joined;
    }
    }
    return {};
  }
};
} // namespace lesma
