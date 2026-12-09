#include "TypeUtils.h"

#include <algorithm>
#include <memory>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "liblesma/Symbol/Type.h"

namespace lesma::TypeUtils {
auto findIndexInFields(Type* structType, const std::string& field) -> int {
  int index = 0;
  for (const Field* candidate : structType->getFields()) {
    if (candidate->name == field) {
      return index;
    }
    ++index;
  }
  return -1;
}

auto findIndexInEnumVariants(const Type* enumType, const std::string& variantName) -> int {
  if (enumType == nullptr || !enumType->is(BaseType::TY_ENUM)) {
    return -1;
  }
  int index = 0;
  for (const EnumVariant* variant : enumType->getEnumVariants()) {
    if (variant->name == variantName) {
      return index;
    }
    ++index;
  }
  return -1;
}

auto findEnumVariant(const Type* enumType, const std::string& variantName) -> const EnumVariant* {
  const int index = findIndexInEnumVariants(enumType, variantName);
  return index >= 0 ? enumType->getEnumVariants()[static_cast<size_t>(index)] : nullptr;
}

auto classDataFieldStructIndex(Type* classTy, unsigned logicalIndex) -> unsigned {
  return classTy != nullptr && classTy->is(BaseType::TY_CLASS) &&
                 !classTy->isClassWithoutVtableSlot()
             ? logicalIndex + 1U
             : logicalIndex;
}

auto findTypeInFields(Type* structType, const std::string& field) -> Type* {
  const Field* found = findFieldInFields(structType, field);
  return found != nullptr ? found->type : nullptr;
}

auto findFieldInFields(Type* structType, const std::string& field) -> Field* {
  for (Field* candidate : structType->getFields()) {
    if (candidate->name == field) {
      return candidate;
    }
  }
  return nullptr;
}

auto findStaticFieldInClass(Type* classType, const std::string& field) -> Field* {
  if (classType == nullptr || !classType->is(BaseType::TY_CLASS)) {
    return nullptr;
  }
  for (Field* candidate : classType->getStaticFields()) {
    if (candidate->name == field) {
      return candidate;
    }
  }
  return nullptr;
}

auto isNominalTypeForIdentity(Type const* t) -> bool {
  return t != nullptr && (t->isNominal() || t->is(BaseType::TY_ARRAY));
}

auto passesByPointerInAbi(Type const* t) -> bool {
  return t != nullptr &&
         t->isOneOf({BaseType::TY_PTR, BaseType::TY_CLASS, BaseType::TY_TRAIT_EXISTENTIAL});
}

auto isFunctionType(Type const* t) -> bool { return t != nullptr && t->is(BaseType::TY_FUNCTION); }

auto isArcReferenceType(Type const* t) -> bool {
  if (t == nullptr) {
    return false;
  }
  return t->isOneOf({BaseType::TY_CLASS, BaseType::TY_ARRAY}) ||
         (t->is(BaseType::TY_PTR) && t->getElementType() != nullptr &&
          t->getElementType()->is(BaseType::TY_CLASS));
}

auto containsArcManagedValue(Type const* t, std::unordered_set<Type const*>& visited) -> bool {
  if (t == nullptr || !visited.insert(t).second) {
    return false;
  }
  if (isArcReferenceType(t)) {
    return true;
  }
  switch (t->getBaseType()) {
  case BaseType::TY_FUNCTION:
  case BaseType::TY_ANY:
  case BaseType::TY_TRAIT_EXISTENTIAL:
    return true;
  case BaseType::TY_TUPLE:
    return std::ranges::any_of(t->getFields(), [&](Field const* field) {
      return field != nullptr && containsArcManagedValue(field->type, visited);
    });
  case BaseType::TY_ENUM:
    return std::ranges::any_of(t->getEnumVariants(), [&](EnumVariant const* variant) {
      return std::ranges::any_of(variant->payloadTypes, [&](Type const* payload) {
        return containsArcManagedValue(payload, visited);
      });
    });
  case BaseType::TY_UNION:
    return std::ranges::any_of(t->getUnionMembers(), [&](Type const* member) {
      return containsArcManagedValue(member, visited);
    });
  default:
    return false;
  }
}

auto isRawPointerLike(Type const* t) -> bool {
  if (t == nullptr) {
    return false;
  }
  return t->is(BaseType::TY_STRING) ||
         (t->is(BaseType::TY_PTR) &&
          (t->getElementType() == nullptr || !t->getElementType()->is(BaseType::TY_CLASS)));
}

auto mayBorrowRawStorage(Type const* t) -> bool {
  if (t == nullptr) {
    return false;
  }
  if (isRawPointerLike(t)) {
    return true;
  }
  if (t->is(BaseType::TY_UNION)) {
    return std::ranges::any_of(t->getUnionMembers(), [](Type const* member) -> bool {
      return mayBorrowRawStorage(member);
    });
  }
  Type const* classTy = t;
  if (t->is(BaseType::TY_PTR) && t->getElementType() != nullptr) {
    classTy = t->getElementType();
  }
  if (!classTy->is(BaseType::TY_CLASS) || classTy->isBuiltinStringClass()) {
    return false;
  }
  return std::ranges::any_of(classTy->getFields(),
                             [](Field const* f) -> bool { return isRawPointerLike(f->type); });
}

auto containsArcManagedValue(Type const* t) -> bool {
  std::unordered_set<Type const*> visited;
  return containsArcManagedValue(t, visited);
}

auto specializationArgKey(Type* t, std::unordered_set<Type const*>& active) -> std::string {
  if (t == nullptr) {
    return "?";
  }
  if (t->is(BaseType::TY_GENERIC)) {
    // Not the class of the same name: `list<V>` in `dict<K, V>` is not `list<V>` for `class V`.
    return "'" + t->getGenericName();
  }
  if (!active.insert(t).second) {
    return t->toString();
  }
  std::string key;
  auto join = [&](const std::vector<Type*>& parts, const char* sep) -> std::string {
    std::string out;
    for (size_t i = 0; i < parts.size(); ++i) {
      if (i > 0U) {
        out += sep;
      }
      out += specializationArgKey(parts[i], active);
    }
    return out;
  };
  auto fieldTypes = [](Type* type) -> std::vector<Type*> {
    std::vector<Type*> out;
    for (Field* field : type->getFields()) {
      out.push_back(field->type);
    }
    return out;
  };
  if (t->is(BaseType::TY_PTR)) {
    key = "*" + specializationArgKey(t->getElementType(), active);
  } else if (t->is(BaseType::TY_FUNCTION)) {
    // Spelled from the specialization keys of its parts, like the other compound types.
    key = "func(" + join(fieldTypes(t), ", ") + ") -> " +
          specializationArgKey(t->getReturnType(), active);
  } else if (t->is(BaseType::TY_TUPLE)) {
    key = "tuple<" + join(fieldTypes(t), ", ") + ">";
  } else if (t->is(BaseType::TY_UNION)) {
    key = "(" + join(t->getUnionMembers(), " | ") + ")";
  } else if (t->isNominal() && t->getSpecializationTemplate() != nullptr) {
    key = t->getSpecializationTemplate()->toString() + "<" +
          join(t->getSpecializationArgs(), ", ") + ">";
  } else {
    key = t->toString();
  }
  active.erase(t);
  return key;
}

auto makeSpecializedClassKey(Type* classTemplate, const std::vector<std::string>& genericParamNames,
                             const std::unordered_map<std::string, Type*>& env) -> std::string {
  std::string key = classTemplate->toString();
  for (const auto& name : genericParamNames) {
    std::unordered_set<Type const*> active;
    auto it = env.find(name);
    key += "|" +
           (it != env.end() ? specializationArgKey(it->second, active) : "<unbound:" + name + ">");
  }
  return key;
}

auto recordSpecialization(Type* specialized, Type* classTemplate,
                          const std::vector<std::string>& genericParamNames,
                          const std::unordered_map<std::string, Type*>& env) -> void {
  if (specialized == nullptr || classTemplate == nullptr || specialized == classTemplate) {
    return;
  }
  std::vector<Type*> args;
  args.reserve(genericParamNames.size());
  for (const auto& name : genericParamNames) {
    auto it = env.find(name);
    if (it == env.end() || it->second == nullptr) {
      return;
    }
    args.push_back(it->second);
  }
  specialized->setSpecialization(classTemplate, std::move(args));
}

auto canonicalizeUnionMembers(std::vector<Type*> arms)
    -> std::pair<std::vector<Type*>, std::string> {
  std::vector<Type*> flat;
  flat.reserve(arms.size());
  auto appendFlattened = [&](Type* cur, auto&& self) -> void {
    if (cur == nullptr) {
      return;
    }
    if (cur->is(BaseType::TY_UNION)) {
      for (Type* inner : cur->getUnionMembers()) {
        self(inner, self);
      }
    } else {
      flat.push_back(cur);
    }
  };
  for (Type* a : arms) {
    appendFlattened(a, appendFlattened);
  }
  // Each member's name is computed once: it is both the sort key and its part of the display name.
  std::vector<std::pair<std::string, Type*>> named;
  named.reserve(flat.size());
  for (Type* m : flat) {
    if (std::ranges::none_of(named, [m](const auto& u) -> bool { return m->isEqual(u.second); })) {
      named.emplace_back(m->toString(), m);
    }
  }
  std::ranges::sort(named, [](const auto& a, const auto& b) { return a.first < b.first; });
  std::vector<Type*> unique;
  unique.reserve(named.size());
  std::string displayName;
  for (const auto& [name, member] : named) {
    // `(func(int) -> int) | null`: unparenthesized, the `| null` would read as the result's.
    displayName += (unique.empty() ? "" : " | ") +
                   (member->is(BaseType::TY_FUNCTION) ? "(" + name + ")" : name);
    unique.push_back(member);
  }
  return {std::move(unique), std::move(displayName)};
}

auto isNamedUnion(Type const* type) -> bool {
  // An alias name is an identifier; a spelled-out union has at least two arms joined by `|`.
  return type != nullptr && type->is(BaseType::TY_UNION) && !type->getDisplayName().empty() &&
         type->getDisplayName().find('|') == std::string::npos;
}

auto computeOptionalPayloadMembers(Type* type) -> std::optional<OptionalPayloadMembers> {
  if (type == nullptr || !type->is(BaseType::TY_UNION)) {
    return std::nullopt;
  }
  std::vector<Type*> payloadMembers;
  bool sawNull = false;
  for (Type* member : type->getUnionMembers()) {
    if (member == nullptr) {
      continue;
    }
    if (member->is(BaseType::TY_NULL)) {
      sawNull = true;
      continue;
    }
    payloadMembers.push_back(member);
  }
  if (!sawNull || payloadMembers.empty()) {
    return std::nullopt;
  }
  auto [canonical, displayName] = canonicalizeUnionMembers(std::move(payloadMembers));
  return OptionalPayloadMembers{std::move(canonical), std::move(displayName)};
}
auto makePackTuple(const std::vector<Type*>& parameterTypes) -> std::unique_ptr<Type> {
  std::vector<std::unique_ptr<Field>> fields;
  std::string displayName = "tuple<";
  for (Type* parameterType : parameterTypes) {
    Type* element = parameterType;
    if (element != nullptr && element->is(BaseType::TY_PTR) &&
        element->getElementType() != nullptr && element->getElementType()->is(BaseType::TY_CLASS)) {
      element = element->getElementType();
    }
    displayName += (fields.empty() ? "" : ", ") + (element != nullptr ? element->toString() : "?");
    fields.push_back(std::make_unique<Field>("_" + std::to_string(fields.size()), element));
  }
  displayName += ">";
  auto tuple = std::make_unique<Type>(BaseType::TY_TUPLE, nullptr, std::move(fields));
  tuple->setDisplayName(displayName);
  return tuple;
}

auto packParameterTypes(Type* tuple, llvm::function_ref<Type*(Type*)> pointerTo)
    -> std::vector<Type*> {
  std::vector<Type*> out;
  for (Field* field : tuple->getFields()) {
    out.push_back(field->type != nullptr && field->type->is(BaseType::TY_CLASS)
                      ? pointerTo(field->type)
                      : field->type);
  }
  return out;
}

auto packParameterName(const std::string& packName, size_t index) -> std::string {
  return packName + "." + std::to_string(index);
}

auto mentionsPack(Type const* type) -> bool {
  if (type == nullptr) {
    return false;
  }
  switch (type->getBaseType()) {
  case BaseType::TY_GENERIC:
    return type->isPack();
  case BaseType::TY_PTR:
  case BaseType::TY_ARRAY:
    return mentionsPack(type->getElementType());
  case BaseType::TY_FUNCTION:
  case BaseType::TY_TUPLE:
    return mentionsPack(type->getReturnType()) ||
           std::ranges::any_of(type->getFields(),
                               [](const Field* field) { return mentionsPack(field->type); });
  case BaseType::TY_UNION:
    return std::ranges::any_of(type->getUnionMembers(), mentionsPack);
  default:
    return false;
  }
}

auto isLosslessNumericWidening(Type const* from, Type const* to) -> bool {
  if (from == nullptr || to == nullptr) {
    return false;
  }
  if (from->is(BaseType::TY_FLOAT32)) {
    return to->is(BaseType::TY_FLOAT);
  }
  if (!from->is(BaseType::TY_INT) || !to->is(BaseType::TY_INT)) {
    return false;
  }
  if (from->isSigned() == to->isSigned()) {
    return to->getIntWidth() > from->getIntWidth();
  }
  return to->isSigned() && to->getIntWidth() > from->getIntWidth();
}

auto makePackSpread(const std::string& name) -> std::unique_ptr<Type> {
  auto spread = std::make_unique<Type>(name);
  spread->setPack(true);
  spread->setPackSpread(true);
  return spread;
}
} // namespace lesma::TypeUtils
