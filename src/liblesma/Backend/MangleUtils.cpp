#include "MangleUtils.h"

#include <optional>
#include <string>
#include <string_view>
#include <utility>

#include <llvm/IR/DerivedTypes.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/SMLoc.h>

#include "fmt/format.h"

#include "liblesma/Backend/CodegenError.h"
#include "liblesma/Common/Stdlib.h"
#include "liblesma/Common/Utils.h"
#include "liblesma/Driver/PackageGraph.h"
#include "liblesma/Symbol/Type.h"

namespace lesma::MangleUtils {
// FNV-1a 64-bit: published test-vector constants (same as Wikipedia / chongo’s FNV page),
// not magic picks — xor each byte into the hash, then multiply by the FNV prime.
// Deterministic everywhere; std::hash<std::string> is not.
static auto stableHash64(std::string_view data) -> unsigned long long {
  constexpr unsigned long long offsetBasis = 0xCBF29CE484222325ULL;
  constexpr unsigned long long prime = 0x100000001B3ULL;
  unsigned long long h = offsetBasis;
  for (char ch : data) {
    h ^= static_cast<unsigned char>(ch);
    h *= prime;
  }
  return h;
}

auto getTypeMangledName(llvm::SMRange span, Type* type) -> std::string {
  if (type->is(BaseType::TY_GENERIC)) {
    return "(gen_" + type->getGenericName() + ")";
  }
  if (type->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
    return "(exist_" + type->getDisplayName() + ")";
  }
  auto* llvmTy = type->getLlvmType();
  if (llvmTy == nullptr) {
    throw CodegenError(span, "Type has no LLVM type for mangling: {}", type->toString());
  }
  switch (type->getBaseType()) {
  case BaseType::TY_BOOL:
    return "b";
  case BaseType::TY_INT: {
    unsigned const width = llvmTy->getIntegerBitWidth();
    if (!type->isSigned()) {
      // Signed and unsigned overloads (`print(int)`, `print(uint64)`) need different symbols:
      // modules call each other's functions by name.
      return width == 64U ? "u" : "u" + std::to_string(width);
    }
    return width == 8U ? "c" : width == 16U || width == 32U ? "i" + std::to_string(width) : "i";
  }
  case BaseType::TY_FLOAT32:
    return "f32";
  case BaseType::TY_FLOAT:
    return "f";
  case BaseType::TY_STRING:
    return "str";
  case BaseType::TY_ANY:
    return "any";
  case BaseType::TY_VOID:
    return "void";
  case BaseType::TY_NULL:
    return "null";
  default:
    break;
  }
  if (type->is(BaseType::TY_ARRAY)) {
    return "(arr_" + getTypeMangledName(span, type->getElementType()) + ")";
  }
  if (type->is(BaseType::TY_PTR)) {
    return "(ptr_" + getTypeMangledName(span, type->getElementType()) + ")";
  }
  if (type->is(BaseType::TY_FUNCTION)) {
    std::string paramStr;
    for (const auto& field : type->getFields()) {
      paramStr += getTypeMangledName(span, field->type) + "_";
    }
    return "(func_" + paramStr + ")";
  }
  if (type->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM})) {
    if (auto* structTy = llvm::dyn_cast<llvm::StructType>(llvmTy)) {
      return "(struct_" + structTy->getName().str() + ")";
    }
    throw CodegenError(span, "Class/Enum type does not have LLVM struct type");
  }
  if (type->is(BaseType::TY_TUPLE)) {
    std::string s = "tup_";
    for (auto* f : type->getFields()) {
      if (f == nullptr) {
        throw CodegenError(span, "unresolved tuple field: null Field* in tuple type {}",
                           type->toString());
      }
      if (f->type == nullptr) {
        throw CodegenError(span, "unresolved tuple field type: field '{}' in tuple {}", f->name,
                           type->toString());
      }
      s += getTypeMangledName(span, f->type) + "_";
    }
    return "(" + s + ")";
  }
  if (type->is(BaseType::TY_UNION)) {
    std::string s = "union_";
    for (Type* m : type->getUnionMembers()) {
      if (m == nullptr) {
        throw CodegenError(span, "unresolved union member in {}", type->toString());
      }
      s += getTypeMangledName(span, m) + "_";
    }
    return "(" + s + ")";
  }

  throw CodegenError(span, "Unknown type found during mangling");
}

auto isMethod(const std::string& mangledName) -> bool {
  return mangledName.find("::") != std::string::npos;
}

auto portableModulePath(const std::string& modulePathNormalized, const PackageGraph* packages)
    -> std::string {
  if (packages != nullptr) {
    if (std::optional<std::string> registryPath =
            packages->registryModulePath(modulePathNormalized)) {
      return std::move(*registryPath);
    }
  }
  return Stdlib::portablePath(modulePathNormalized);
}

/** \p modulePathNormalized as module symbols name it (`<stdin>` for a program without a file). */
static auto symbolModulePath(const std::string& modulePathNormalized, const PackageGraph* packages)
    -> std::string {
  return modulePathNormalized.empty() ? std::string("<stdin>")
                                      : portableModulePath(modulePathNormalized, packages);
}

auto getGlobalVariableSymbolName(const std::string& modulePathNormalized,
                                 const std::string& variableName, const PackageGraph* packages)
    -> std::string {
  unsigned long long const h =
      stableHash64(symbolModulePath(modulePathNormalized, packages) + '\0' + variableName);
  return fmt::format("__lesma_g_{:x}_{}", h, variableName);
}

auto getModuleSymbolPrefix(const std::string& modulePathNormalized, const PackageGraph* packages)
    -> std::string {
  std::string const stem = llvm::sys::path::stem(modulePathNormalized).str();
  if (Stdlib::contains(modulePathNormalized)) {
    return stem;
  }
  return fmt::format(
      "{}#{:08x}", stem,
      static_cast<unsigned>(stableHash64(portableModulePath(modulePathNormalized, packages))));
}

auto getImportedModuleInitSymbolName(const std::string& modulePathNormalized,
                                     const PackageGraph* packages) -> std::string {
  return fmt::format("__lesma_mod_init_{:x}",
                     stableHash64(symbolModulePath(modulePathNormalized, packages)));
}

auto getImportedModuleFiniSymbolName(const std::string& modulePathNormalized,
                                     const PackageGraph* packages) -> std::string {
  return fmt::format("__lesma_mod_fini_{:x}",
                     stableHash64(symbolModulePath(modulePathNormalized, packages)));
}
} // namespace lesma::MangleUtils
