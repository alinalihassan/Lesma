#include "TypeUtils.h"

#include <algorithm>
#include <sstream>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>

#include "liblesma/Symbol/Type.h"

namespace lesma::TypeUtils {
auto findIndexInFields(Type* structType, const std::string& field) -> int {
  for (unsigned int i = 0; i < structType->getFields().size(); i++) {
    if (structType->getFields()[i]->name == field) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

auto findIndexInEnumVariants(const Type* enumType, const std::string& variantName) -> int {
  if (enumType == nullptr || !enumType->is(BaseType::TY_ENUM)) {
    return -1;
  }
  auto variants = enumType->getEnumVariants();
  for (size_t i = 0; i < variants.size(); ++i) {
    if (variants[i] != nullptr && variants[i]->name == variantName) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

auto findEnumVariant(const Type* enumType, const std::string& variantName) -> const EnumVariant* {
  if (enumType == nullptr || !enumType->is(BaseType::TY_ENUM)) {
    return nullptr;
  }
  for (EnumVariant* variant : enumType->getEnumVariants()) {
    if (variant != nullptr && variant->name == variantName) {
      return variant;
    }
  }
  return nullptr;
}

auto classDataFieldStructIndex(Type* classTy, unsigned logicalIndex) -> unsigned {
  if (classTy != nullptr && classTy->is(BaseType::TY_CLASS)) {
    return logicalIndex + 1U;
  }
  return logicalIndex;
}

auto findTypeInFields(Type* structType, const std::string& field) -> Type* {
  for (const auto& i : structType->getFields()) {
    if (i->name == field) {
      return i->type;
    }
  }
  return nullptr;
}

auto findFieldInFields(Type* structType, const std::string& field) -> Field* {
  for (Field* candidate : structType->getFields()) {
    if (candidate != nullptr && candidate->name == field) {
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
    if (candidate != nullptr && candidate->name == field) {
      return candidate;
    }
  }
  return nullptr;
}

auto isNominalTypeForIdentity(Type const* t) -> bool {
  return t != nullptr && (t->isNominal() || t->is(BaseType::TY_ARRAY));
}

auto passesByPointerInAbi(Type const* t) -> bool {
  if (t == nullptr) {
    return false;
  }
  if (t->is(BaseType::TY_PTR)) {
    return true;
  }
  return t->is(BaseType::TY_CLASS) || t->is(BaseType::TY_TRAIT_EXISTENTIAL);
}

auto isFunctionType(Type const* t) -> bool { return t != nullptr && t->is(BaseType::TY_FUNCTION); }

auto isArcReferenceType(Type const* t) -> bool {
  if (t == nullptr) {
    return false;
  }
  if (t->is(BaseType::TY_CLASS) || t->is(BaseType::TY_ARRAY)) {
    return true;
  }
  return t->is(BaseType::TY_PTR) && t->getElementType() != nullptr &&
         t->getElementType()->is(BaseType::TY_CLASS);
}

auto containsArcManagedValue(Type const* t, std::unordered_set<Type const*>& visited) -> bool {
  if (t == nullptr || visited.contains(t)) {
    return false;
  }
  visited.insert(t);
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
      if (variant == nullptr) {
        return false;
      }
      return std::ranges::any_of(variant->payloadTypes, [&](Type const* payload) {
        return containsArcManagedValue(payload, visited);
      });
    });
  case BaseType::TY_UNION:
    return std::ranges::any_of(t->getUnionMembers(),
                               [&](Type const* member) { return containsArcManagedValue(member, visited); });
  default:
    return false;
  }
}

auto isRawPointerLike(Type const* t) -> bool {
  if (t == nullptr) {
    return false;
  }
  if (t->is(BaseType::TY_STRING)) {
    return true;
  }
  return t->is(BaseType::TY_PTR) &&
         (t->getElementType() == nullptr || !t->getElementType()->is(BaseType::TY_CLASS));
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
    // toString() is just "Function"; list<func(int) -> int> is not list<func(str) -> str>.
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
  std::ostringstream key;
  key << classTemplate->toString();
  for (const auto& name : genericParamNames) {
    auto it = env.find(name);
    key << "|";
    if (it != env.end()) {
      std::unordered_set<Type const*> active;
      key << specializationArgKey(it->second, active);
      continue;
    }
    key << "<unbound:" << name << ">";
  }
  return key.str();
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
  std::vector<Type*> unique;
  unique.reserve(flat.size());
  for (Type* m : flat) {
    bool duplicate = false;
    for (Type* u : unique) {
      if (m->isEqual(u)) {
        duplicate = true;
        break;
      }
    }
    if (!duplicate) {
      unique.push_back(m);
    }
  }
  std::ranges::sort(unique, [](Type* a, Type* b) { return a->toString() < b->toString(); });
  std::string displayName;
  for (size_t i = 0; i < unique.size(); ++i) {
    if (i > 0U) {
      displayName += " | ";
    }
    displayName += unique[i]->toString();
  }
  return {std::move(unique), std::move(displayName)};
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
} // namespace lesma::TypeUtils
