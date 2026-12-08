#pragma once

#include <cstddef>
#include <string>

namespace lesma {
class SymbolTable;
class Type;
} // namespace lesma

namespace lesma::lsp_srv {

/** \p type, or what it points to. */
auto pointee(Type* type) -> Type*;

/** Resolve display name for class/enum (and some pointer forms) via the symbol table. */
auto getTypeName(Type* type, SymbolTable* rootScope) -> std::string;

/** Human-readable type spelling for LSP (matches list<T> for array-backed lists, etc.). */
auto formatTypeName(Type* type, SymbolTable* rootScope) -> std::string;

/** The type of parameter \p index of the function type \p functionType as declared: `T...` for a
 *  variadic one (a `list<T>`). */
auto formatParameterTypeName(Type* functionType, size_t index, SymbolTable* rootScope)
    -> std::string;

/** TY_ARRAY as raw `__buffer<T>` (matches codegen buffer `.copy` / typechecker, not sugared
 * `list<T>`). */
auto formatBufferArrayTypeName(Type* arrayType, SymbolTable* rootScope) -> std::string;

} // namespace lesma::lsp_srv
