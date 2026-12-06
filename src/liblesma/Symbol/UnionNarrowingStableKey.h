#pragma once

#include <cstddef>
#include <functional>
#include <string>
#include <string_view>
#include <unordered_map>

#include "llvm/Support/SMLoc.h"

#include "liblesma/Symbol/Value.h"

namespace lesma {

/** Stable identity for union narrowing maps: declaration site after resolving lambda capture
 *  shadows, or the anchored \c Value* when no declaration span is recorded. */
struct UnionNarrowingStableKey {
  std::string_view declarationFilePath;
  llvm::SMRange declarationSpan;
  const Value* fallbackAnchor = nullptr;
  std::string accessPath;

  /** Same declaration root, ignoring \c accessPath. */
  [[nodiscard]] static auto rootsEqual(const UnionNarrowingStableKey& a,
                                       const UnionNarrowingStableKey& b) noexcept -> bool {
    const bool aLoc = a.declarationSpan.isValid();
    const bool bLoc = b.declarationSpan.isValid();
    if (aLoc && bLoc) {
      return a.declarationFilePath == b.declarationFilePath &&
             a.declarationSpan.Start == b.declarationSpan.Start &&
             a.declarationSpan.End == b.declarationSpan.End;
    }
    if (!aLoc && !bLoc) {
      return a.fallbackAnchor == b.fallbackAnchor;
    }
    return false;
  }

  [[nodiscard]] friend bool operator==(const UnionNarrowingStableKey& a,
                                       const UnionNarrowingStableKey& b) noexcept {
    return rootsEqual(a, b) && a.accessPath == b.accessPath;
  }
};

struct UnionNarrowingStableKeyHash {
  [[nodiscard]] auto operator()(const UnionNarrowingStableKey& k) const noexcept -> std::size_t {
    std::size_t h = 0;
    auto mix = [&h](std::size_t part) -> void { h ^= part + 0x9e3779b9U + (h << 6U) + (h >> 2U); };
    if (k.declarationSpan.isValid()) {
      h = std::hash<std::string_view>{}(k.declarationFilePath);
      mix(std::hash<const void*>{}(k.declarationSpan.Start.getPointer()));
      mix(std::hash<const void*>{}(k.declarationSpan.End.getPointer()));
    } else {
      h = std::hash<const void*>{}(k.fallbackAnchor);
    }
    mix(std::hash<std::string>{}(k.accessPath));
    return h;
  }
};

struct UnionNarrowingStableKeyEq {
  [[nodiscard]] auto operator()(const UnionNarrowingStableKey& a,
                                const UnionNarrowingStableKey& b) const noexcept -> bool {
    return a == b;
  }
};

/** Narrowed type per storage identity (one frame of flow-sensitive union narrowing). */
using UnionNarrowingMap =
    std::unordered_map<UnionNarrowingStableKey, Type*, UnionNarrowingStableKeyHash,
                       UnionNarrowingStableKeyEq>;

[[nodiscard]] inline auto unionNarrowingStableRootKeyForSymbol(Value* sym)
    -> UnionNarrowingStableKey {
  Value* anchor = sym;
  while (anchor != nullptr && anchor->getClosureSlotOuter() != nullptr) {
    anchor = anchor->getClosureSlotOuter();
  }
  if (anchor == nullptr) {
    return {std::string_view{}, llvm::SMRange(), nullptr, ""};
  }
  llvm::SMRange span = anchor->getDeclarationSpan();
  if (span.isValid()) {
    return {std::string_view(anchor->getDeclarationFilePath()), span, nullptr, ""};
  }
  return {std::string_view{}, llvm::SMRange(), anchor, ""};
}

[[nodiscard]] inline auto unionNarrowingStableKeyForSymbol(Value* sym, std::string accessPath = {})
    -> UnionNarrowingStableKey {
  UnionNarrowingStableKey key = unionNarrowingStableRootKeyForSymbol(sym);
  key.accessPath = std::move(accessPath);
  return key;
}

} // namespace lesma
