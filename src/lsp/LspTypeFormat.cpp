#include "LspTypeFormat.h"

#include <string>
#include <vector>

#include "liblesma/Symbol/SymbolTable.h"
#include "liblesma/Symbol/Type.h"
#include "liblesma/Symbol/TypeUtils.h"
#include "liblesma/Symbol/Value.h"

namespace lesma::lsp_srv {

auto pointee(Type* type) -> Type* {
  return type != nullptr && type->is(BaseType::TY_PTR) && type->getElementType() != nullptr
             ? type->getElementType()
             : type;
}

auto getTypeName(Type* type, SymbolTable* rootScope) -> std::string {
  if (type == nullptr || rootScope == nullptr) {
    return "";
  }
  if (type->is(BaseType::TY_CLASS) || type->is(BaseType::TY_ENUM)) {
    for (SymbolTable* scope = rootScope; scope != nullptr; scope = scope->getParent()) {
      for (Value* sym : scope->getSymbols()) {
        if (sym->getCategory() == ValueCategory::TYPE_SYMBOL && sym->getType() == type) {
          return sym->getName();
        }
      }
    }
  }
  // Values are often *T at the type level; source syntax uses T for class/enum (no leading *).
  Type* const element = pointee(type);
  if (element != type && (element->is(BaseType::TY_CLASS) || element->is(BaseType::TY_ENUM))) {
    return getTypeName(element, rootScope);
  }
  return "";
}

auto formatParameterTypeName(Type* functionType, size_t index, SymbolTable* rootScope)
    -> std::string {
  Type* parameter = functionType->getField(index)->type;
  // A variadic parameter, a `list<T>`, is declared `T...`.
  Type* list = pointee(parameter);
  if (functionType->isVariadic() && index + 1U == functionType->getFieldCount() &&
      list != nullptr && list->getSpecializationArgs().size() == 1U) {
    return formatTypeName(list->getSpecializationArgs().front(), rootScope) + "...";
  }
  return formatTypeName(parameter, rootScope);
}

auto formatTypeName(Type* type, SymbolTable* rootScope) -> std::string {
  if (type == nullptr) {
    return "?";
  }
  if (type->is(BaseType::TY_FUNCTION)) {
    // `func(T, ...) -> R`, without the `self` of a method.
    std::string out = "func(";
    std::vector<Field*> const fields = type->getFields();
    bool const takesSelf = !fields.empty() && fields[0] != nullptr && fields[0]->name == "self";
    bool first = true;
    for (size_t i = takesSelf ? 1U : 0U; i < fields.size(); ++i) {
      if (fields[i] == nullptr || fields[i]->type == nullptr) {
        continue;
      }
      out += (first ? "" : ", ") + formatParameterTypeName(type, i, rootScope);
      first = false;
    }
    if (type->isVarArgs()) {
      out += first ? "..." : ", ...";
    }
    out += ")";
    Type* const ret = type->getReturnType();
    if (ret != nullptr && !ret->is(BaseType::TY_VOID)) {
      out += " -> " + formatTypeName(ret, rootScope);
    }
    return out;
  }
  if (std::string namedType = getTypeName(type, rootScope); !namedType.empty()) {
    return namedType;
  }
  if (Type* elem = pointee(type); elem != type) {
    bool const nominal = elem->is(BaseType::TY_CLASS) || elem->is(BaseType::TY_ENUM);
    return (nominal ? "" : "*") + formatTypeName(elem, rootScope);
  }
  if (type->is(BaseType::TY_UNION) && !type->getUnionMembers().empty() &&
      !TypeUtils::isNamedUnion(type)) {
    // An unnamed union (`T?` too) is spelled from its members, each formatted for the editor
    // (`Box<int> | null`, not `*Box<int> | null`). An alias (`JsonValue`) keeps its name.
    std::string out;
    for (Type* member : type->getUnionMembers()) {
      std::string const name = formatTypeName(member, rootScope);
      // `(func(int) -> int) | null`: unparenthesized, `| null` would read as the result's.
      out += (out.empty() ? "" : " | ") +
             (member != nullptr && member->is(BaseType::TY_FUNCTION) ? "(" + name + ")" : name);
    }
    return out;
  }
  if (type->is(BaseType::TY_ARRAY) && type->getElementType() != nullptr) {
    return "list<" + formatTypeName(type->getElementType(), rootScope) + ">";
  }
  if (type->is(BaseType::TY_INT)) {
    std::string const name = type->isSigned() ? "int" : "uint";
    return type->getIntWidth() == 64U ? name : name + std::to_string(type->getIntWidth());
  }
  static constexpr std::pair<BaseType, const char*> NAMES[] = {
      {BaseType::TY_FLOAT, "float"}, {BaseType::TY_FLOAT32, "float32"},
      {BaseType::TY_STRING, "cstr"}, {BaseType::TY_BOOL, "bool"},
      {BaseType::TY_VOID, "void"},
  };
  for (auto const& [base, name] : NAMES) {
    if (type->is(base)) {
      return name;
    }
  }
  return type->toString();
}

auto formatBufferArrayTypeName(Type* arrayType, SymbolTable* rootScope) -> std::string {
  if (arrayType == nullptr || !arrayType->is(BaseType::TY_ARRAY) ||
      arrayType->getElementType() == nullptr) {
    return "?";
  }
  return "__buffer<" + formatTypeName(arrayType->getElementType(), rootScope) + ">";
}

} // namespace lesma::lsp_srv
