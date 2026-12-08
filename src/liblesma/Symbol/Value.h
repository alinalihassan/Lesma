// Copyright (c) 2021-2022 ChilliBits. All rights reserved.

#pragma once

#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include <llvm/IR/Type.h>
#include <llvm/IR/Value.h>
#include <llvm/Support/SMLoc.h>
#include <llvm/Support/raw_ostream.h>

#include "Type.h"

#include "liblesma/Common/DeclarationAttributes.h"

namespace lesma {
class SymbolTable;
class LambdaExpr;

enum class SymbolState : std::uint8_t { DECLARED, INITIALIZED };
enum class ValueCategory : std::uint8_t {
  DIRECT_VALUE,
  ADDRESSABLE_STORAGE,
  CALLABLE_SYMBOL,
  TYPE_SYMBOL,
  MODULE_SYMBOL,
};
enum class ValueDeclarationKind : std::uint8_t {
  UNKNOWN,
  NAMESPACE,
  CLASS,
  ENUM,
  ENUM_MEMBER,
  TYPE,
  TYPE_PARAMETER,
  FUNCTION,
  TRAIT,
  METHOD,
  PARAMETER,
  VARIABLE,
  PROPERTY,
};

/**
 * Entry of a symbol table, representing an individual symbol with all its
 * properties
 */
class Value : public DeclarationSite {
  /** The type of a Value that created its own. Copies of the Value refer to it without owning
   *  it, so they must not outlive the original. */
  struct OwnedType : std::unique_ptr<Type> {
    OwnedType() = default;
    explicit OwnedType(std::unique_ptr<Type> owned) : std::unique_ptr<Type>(std::move(owned)) {}
    OwnedType(const OwnedType& /*other*/) noexcept {}
    auto operator=(const OwnedType& other) noexcept -> OwnedType& {
      if (this != &other) {
        reset();
      }
      return *this;
    }
    OwnedType(OwnedType&&) = default;
    auto operator=(OwnedType&&) -> OwnedType& = default;
    ~OwnedType() = default;
  };

public:
  // Constructors that take ownership of Type
  explicit Value(std::unique_ptr<Type> type) : ownedType(std::move(type)), type(ownedType.get()) {}

  // `mangledName` starts empty ("not mangled yet"); codegen sets it via setMangledName(). The
  // constructors used to read the moved-from `name` parameter, which left it empty as well.
  Value(std::string name, std::unique_ptr<Type> type)
      : name(std::move(name)), ownedType(std::move(type)), type(ownedType.get()) {}

  Value(std::string name, std::unique_ptr<Type> type, llvm::Value* value)
      : name(std::move(name)), ownedType(std::move(type)), type(ownedType.get()), llvmValue(value) {
  }

  // Constructors with non-owning Type reference (existing behavior)
  explicit Value(Type* type) : type(type) {}

  Value(std::string name, Type* type) : name(std::move(name)), type(type) {}

  Value(std::string name, Type* type, llvm::Value* value)
      : name(std::move(name)), type(type), llvmValue(value) {}

  // \p state is not recorded: nothing reads it.
  Value(std::string name, Type* type, SymbolState /*state*/) : Value(std::move(name), type) {}

  // A copy shares the type without owning it (see OwnedType); everything else is copied.
  Value(const Value&) = default;
  auto operator=(const Value&) -> Value& = default;
  ~Value() = default;
  Value(Value&&) = default;
  auto operator=(Value&&) -> Value& = default;

  [[nodiscard]] auto getName() const -> std::string { return name; }
  /** The name it is declared with: getName(), except for a copy a module re-exports under
   * another name (`export first as head`). */
  [[nodiscard]] auto getDeclaredName() const -> std::string {
    return declaredName.empty() ? name : declaredName;
  }
  [[nodiscard]] auto getMangledName() const -> std::string { return mangledName; }
  [[nodiscard]] auto getLlvmValue() const -> llvm::Value* { return llvmValue; }
  [[nodiscard]] auto getMutability() const -> bool { return mutableVar; }
  [[nodiscard]] auto getType() const -> Type* { return type; }
  [[nodiscard]] auto getCategory() const -> ValueCategory { return category; }
  [[nodiscard]] auto getConstructor() const -> lesma::Value* { return constructor; }
  [[nodiscard]] auto getBodyScope() const -> SymbolTable* { return bodyScope; }
  [[nodiscard]] auto getDeclarationKind() const -> ValueDeclarationKind { return declarationKind; }
  /** Opaque pointer to the Class* AST for generic class templates (used when
   *  specializing imported generics). Codegen interprets this as const Class*.
   */
  [[nodiscard]] auto getGenericClassTemplate() const -> const void* { return genericClassTemplate; }
  [[nodiscard]] auto isExported() const -> bool { return exported; }
  /** A function generic code of its module calls: every module that instantiates that code calls
   *  it, so it is linkable from them although it is not exported (not a name importers see). */
  [[nodiscard]] auto isCalledFromGenericCode() const -> bool { return calledFromGenericCode; }
  /** Module-level variable read or written inside a function: it needs module storage (a global),
   *  not a slot in the module's top-level code. */
  [[nodiscard]] auto isReferencedFromFunction() const -> bool { return referencedFromFunction; }
  auto setReferencedFromFunction(bool value) -> void { referencedFromFunction = value; }
  /** The variable of a `for ... in` loop: a lambda in the body captures its current value. */
  [[nodiscard]] auto isLoopVariable() const -> bool { return loopVariable; }
  auto setLoopVariable(bool value) -> void { loopVariable = value; }
  [[nodiscard]] auto isUsed() const -> bool { return used; }

  auto setLlvmValue(llvm::Value* value) -> void { llvmValue = value; }
  auto setName(const std::string& value) -> void { name = value; }
  /** For a copy a module re-exports (`export Name`): the module it was imported from and its
   * name there; empty otherwise. */
  [[nodiscard]] auto getReExportSource() const -> const std::pair<std::string, std::string>& {
    return reExportSource;
  }
  auto setReExportSource(std::string path, std::string sourceName) -> void {
    reExportSource = {std::move(path), std::move(sourceName)};
  }
  /** Renames a re-exported copy, keeping the name it is declared with (getDeclaredName). */
  auto renameAsReExport(const std::string& exported) -> void {
    if (exported != name) {
      declaredName = getDeclaredName();
      name = exported;
    }
  }
  auto setMangledName(const std::string& value) -> void { mangledName = value; }
  auto setType(Type* value) -> void {
    // Re-setting the owned type must not free it (callers may pass back getType()).
    if (value != ownedType.get()) {
      ownedType.reset();
    }
    type = value;
  }
  auto setUsed(bool value) -> void {
    used = value;
    if (value && usageOrigin != nullptr) {
      usageOrigin->setUsed(true);
    }
  }
  /** A generic specialization's copy of a member symbol forwards uses to the template's symbol,
   *  which is the one unused-member diagnostics look at. \p origin must outlive this value. */
  auto setUsageOrigin(Value* origin) -> void { usageOrigin = origin; }
  auto setMutable(bool value) -> void { mutableVar = value; }
  auto setCategory(ValueCategory value) -> void { category = value; }
  auto setExported(bool value) -> void { exported = value; }
  auto setCalledFromGenericCode(bool value) -> void { calledFromGenericCode = value; }
  auto setConstructor(lesma::Value* value) -> void { constructor = value; }
  auto setGenericClassTemplate(const void* ptr) -> void { genericClassTemplate = ptr; }
  auto setBodyScope(SymbolTable* value) -> void { bodyScope = value; }
  auto setDeclarationKind(ValueDeclarationKind value) -> void { declarationKind = value; }
  /** Class field or method: visible only in methods of the declaring class (not subclasses). */
  [[nodiscard]] auto isPrivateMember() const -> bool { return privateMember; }
  [[nodiscard]] auto getMemberDeclaredInClass() const -> Type* { return memberDeclaredInClass; }
  auto setPrivateMember(bool value) -> void { privateMember = value; }
  auto setMemberDeclaredInClass(Type* classType) -> void { memberDeclaredInClass = classType; }
  [[nodiscard]] auto usesAddressableStorage() const -> bool {
    return category == ValueCategory::ADDRESSABLE_STORAGE;
  }
  [[nodiscard]] auto usesDirectLlvmValue() const -> bool { return !usesAddressableStorage(); }

  /** Outer bindings captured by a lambda (synthetic __lambda_N symbol); order matches env layout.
   */
  [[nodiscard]] auto getClosureCaptureOuters() const -> const std::vector<Value*>& {
    return closureCaptureOuters;
  }
  auto clearClosureCaptureOuters() -> void { closureCaptureOuters.clear(); }
  auto pushClosureCaptureOuterIfNew(Value* outer) -> void {
    if (outer != nullptr &&
        std::ranges::find(closureCaptureOuters, outer) == closureCaptureOuters.end()) {
      closureCaptureOuters.push_back(outer);
    }
  }
  /** Lambda body shadow slot; non-null ⇒ load this binding from the closure env. */
  [[nodiscard]] auto getClosureSlotOuter() const -> Value* { return closureSlotOuter; }
  auto setClosureSlotOuter(Value* outer) -> void { closureSlotOuter = outer; }
  /** The variable a (possibly nested) lambda's shadow stands for: itself when not a shadow. */
  [[nodiscard]] auto getCaptureOrigin() -> Value* {
    Value* origin = this;
    while (origin->closureSlotOuter != nullptr) {
      origin = origin->closureSlotOuter;
    }
    return origin;
  }
  /** A local variable a lambda captures (set on the declared variable, not on the lambda's shadow
   *  of it). */
  [[nodiscard]] auto isCapturedByLambda() const -> bool { return capturedByLambda; }
  auto setCapturedByLambda(bool v) -> void { capturedByLambda = v; }
  /** A variable assigned after its declaration (or whose address is taken). */
  [[nodiscard]] auto isReassigned() const -> bool { return reassigned; }
  auto setReassigned(bool v) -> void { reassigned = v; }
  /** Captured and reassigned: the enclosing function and every lambda that captures it share one
   *  heap box, so they all see each other's assignments. */
  [[nodiscard]] auto needsSharedBox() const -> bool { return capturedByLambda && reassigned; }
  /** Codegen: the LLVM value is the payload of an ARC box (the box's own pointer) rather than a
   *  stack slot; a lambda capturing this symbol captures the box. */
  [[nodiscard]] auto isStoredInBox() const -> bool { return storedInBox; }
  auto setStoredInBox(bool v) -> void { storedInBox = v; }
  /** The name a lambda has inside its own body (LambdaExpr::getSelfName): the lambda itself. */
  [[nodiscard]] auto isLambdaSelfReference() const -> bool { return lambdaSelfReference; }
  auto setLambdaSelfReference(bool v) -> void { lambdaSelfReference = v; }
  /** Function values stored as `{ code*, env* }` (env null when no captures). */
  [[nodiscard]] auto getStoresFuncValuePair() const -> bool { return storesFuncValuePair; }
  auto setStoresFuncValuePair(bool v) -> void { storesFuncValuePair = v; }
  /** Variable initialized from a lambda AST; used to specialize generic lambdas at call sites. */
  [[nodiscard]] auto getOriginLambdaExpr() const -> const LambdaExpr* { return originLambdaExpr; }
  auto setOriginLambdaExpr(const LambdaExpr* expr) -> void { originLambdaExpr = expr; }
  /** True when this SSA value currently owns a +1 ARC reference and may be moved into storage. */
  [[nodiscard]] auto getArcOwnedValue() const -> bool { return arcOwnedValue; }
  auto setArcOwnedValue(bool v) -> void { arcOwnedValue = v; }

  /** Indirect call must pass closure env as first argument (lambda with captures). */
  [[nodiscard]] auto getClosureCalleeUsesEnvParameter() const -> bool {
    return closureCalleeUsesEnvParameter;
  }
  auto setClosureCalleeUsesEnvParameter(bool v) -> void { closureCalleeUsesEnvParameter = v; }

  [[nodiscard]] auto isStaticMethod() const -> bool { return staticMethod; }
  auto setStaticMethod(bool v) -> void { staticMethod = v; }
  /** The constructor of an enum variant (`Shape.Circle`): the one member a bare name reaches
   *  (`Circle(1.0)`, `Ok(1)`). */
  [[nodiscard]] auto isEnumVariantConstructor() const -> bool { return enumVariantConstructor; }
  auto setEnumVariantConstructor(bool v) -> void { enumVariantConstructor = v; }
  /** What the built-in decorators say about the function, class or enum declared; null for
   *  most. */
  [[nodiscard]] auto getAttributes() const -> const DeclarationAttributes* {
    return attributes.get();
  }
  auto setAttributes(std::shared_ptr<const DeclarationAttributes> value) -> void {
    attributes = std::move(value);
  }

private:
  std::string name;
  std::string mangledName;
  OwnedType ownedType;  // Owned Type (when Value creates its own)
  Type* type = nullptr; // The value's type: \c ownedType, or one owned elsewhere
  llvm::Value* llvmValue = nullptr;
  ValueCategory category = ValueCategory::DIRECT_VALUE;
  // For analysis
  bool used = false;
  Value* usageOrigin = nullptr; // non-owning, see setUsageOrigin
  // For variables
  bool mutableVar = false;
  // For functions
  bool exported = false;
  bool calledFromGenericCode = false;
  std::string declaredName;
  std::pair<std::string, std::string> reExportSource;
  // For classes
  lesma::Value* constructor = nullptr;
  const void* genericClassTemplate = nullptr;
  SymbolTable* bodyScope = nullptr;
  ValueDeclarationKind declarationKind = ValueDeclarationKind::UNKNOWN;
  bool privateMember = false;
  Type* memberDeclaredInClass = nullptr;
  std::vector<Value*> closureCaptureOuters;
  Value* closureSlotOuter = nullptr;
  bool capturedByLambda = false;
  bool reassigned = false;
  bool storedInBox = false;
  bool lambdaSelfReference = false;
  bool storesFuncValuePair = false;
  const LambdaExpr* originLambdaExpr = nullptr;
  bool arcOwnedValue = false;
  bool closureCalleeUsesEnvParameter = false;
  bool staticMethod = false;
  bool enumVariantConstructor = false;
  /** Top-level variable read or written inside a function (needs module storage). */
  bool referencedFromFunction = false;
  bool loopVariable = false;
  std::shared_ptr<const DeclarationAttributes> attributes;
};
} // namespace lesma
