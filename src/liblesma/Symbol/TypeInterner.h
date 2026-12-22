#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <unordered_map>
#include <utility>

#include "liblesma/Symbol/Type.h"

namespace lesma {

/**
 * Hands out one shared `Type` per primitive kind (bool, void, cstr, null, float, float32, any),
 * per integer width/signedness, and per pointee for pointer types, instead of a fresh type at
 * every use. Equal types are then usually the same pointer, which `Type::isEqual` checks first.
 *
 * The interner does not own its types: each one is created once and handed to the owner's type
 * cache (\c Codegen / \c Typechecker), which keeps it alive for as long as the types it caches.
 * Callers must not mutate a type they got from here; build a fresh one for that.
 */
class TypeInterner {
public:
  using CacheFn = std::function<Type*(std::unique_ptr<Type>)>;

  explicit TypeInterner(CacheFn cacheFn) : cache(std::move(cacheFn)) {}
  // The cache callback refers to its owner: an interner never outlives or follows it.
  TypeInterner(const TypeInterner&) = delete;
  auto operator=(const TypeInterner&) -> TypeInterner& = delete;
  TypeInterner(TypeInterner&&) = delete;
  auto operator=(TypeInterner&&) -> TypeInterner& = delete;
  ~TypeInterner() = default;

  /** \p kind is one of TY_BOOL, TY_VOID, TY_STRING, TY_NULL, TY_FLOAT, TY_FLOAT32, TY_ANY. */
  auto primitive(BaseType kind) -> Type* {
    Type*& slot = primitives.at(static_cast<std::size_t>(kind));
    if (slot == nullptr) {
      slot = cache(std::make_unique<Type>(kind));
    }
    return slot;
  }

  /** Integer type of \p width bits (0 = default 64), signed unless \p isSigned is false. */
  auto integer(std::uint16_t width, bool isSigned) -> Type* {
    auto const key = static_cast<std::uint32_t>(width) << 1U | (isSigned ? 1U : 0U);
    auto [it, inserted] = integers.try_emplace(key, nullptr);
    if (inserted) {
      auto type = std::make_unique<Type>(BaseType::TY_INT);
      type->setIntWidth(width);
      type->setSigned(isSigned);
      it->second = cache(std::move(type));
    }
    return it->second;
  }

  /** `*element` (also how class values are passed: a pointer to the class type). */
  auto pointerTo(Type* element) -> Type* {
    auto [it, inserted] = pointers.try_emplace(element, nullptr);
    if (inserted) {
      it->second = cache(std::make_unique<Type>(BaseType::TY_PTR, nullptr, element));
    }
    return it->second;
  }

  /** `inout element` (`TY_INOUT`). */
  auto inoutOf(Type* element) -> Type* {
    auto [it, inserted] = inouts.try_emplace(element, nullptr);
    if (inserted) {
      it->second = cache(std::make_unique<Type>(BaseType::TY_INOUT, nullptr, element));
    }
    return it->second;
  }

  /** `__buffer<element>` (`TY_ARRAY`). */
  auto arrayOf(Type* element) -> Type* {
    auto [it, inserted] = arrays.try_emplace(element, nullptr);
    if (inserted) {
      auto arr = std::make_unique<Type>(BaseType::TY_ARRAY, nullptr, element);
      arr->setDisplayName("__buffer");
      it->second = cache(std::move(arr));
    }
    return it->second;
  }

  /** Forget every type (the owner's cache was moved away or cleared). */
  auto clear() -> void {
    primitives.fill(nullptr);
    integers.clear();
    pointers.clear();
    inouts.clear();
    arrays.clear();
  }

private:
  CacheFn cache;
  std::array<Type*, static_cast<std::size_t>(BaseType::TY_INOUT) + 1U> primitives{};
  std::unordered_map<std::uint32_t, Type*> integers;
  std::unordered_map<const Type*, Type*> pointers;
  std::unordered_map<const Type*, Type*> inouts;
  std::unordered_map<const Type*, Type*> arrays;
};

} // namespace lesma
