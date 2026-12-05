#pragma once

#include <string>

#include <llvm/Support/SMLoc.h>

namespace lesma {
class Type;

namespace MangleUtils {
auto getTypeMangledName(llvm::SMRange span, Type* type) -> std::string;
auto isMethod(const std::string& mangledName) -> bool;
/** Stable global symbol for exported module variables (cross-module linkage). Symbols named
 *  after a module path name a stdlib module the same wherever the stdlib is (Stdlib::portablePath).
 */
auto getGlobalVariableSymbolName(const std::string& modulePathNormalized,
                                 const std::string& variableName) -> std::string;
/** The prefix of an imported module's mangled names: its own name, whatever it is imported as
 *  (`import m`, `import m as x` and `from m import f` build it alike). A stdlib module's name is
 *  unique; a user module's gets a hash of its path, since two files may share a name. */
auto getModuleSymbolPrefix(const std::string& modulePathNormalized) -> std::string;
/** Unique per-module top-level init symbol for JIT (replaces internal `main`). */
auto getImportedModuleInitSymbolName(const std::string& modulePathNormalized) -> std::string;
/** Unique per-module ARC cleanup symbol for JIT shutdown ordering. */
auto getImportedModuleFiniSymbolName(const std::string& modulePathNormalized) -> std::string;
} // namespace MangleUtils
} // namespace lesma
