#pragma once

#include <string>
#include <vector>

#include <llvm/Support/SMLoc.h>

namespace lesma {
class PackageGraph;
class Type;

namespace MangleUtils {
auto getTypeMangledName(llvm::SMRange span, Type* type) -> std::string;
auto getFunctionMangledName(llvm::SMRange span, const std::string& funcName,
                            const std::vector<Type*>& paramTypes,
                            const std::string& ownerClassName = "",
                            const std::string& moduleAlias = "") -> std::string;
auto isMethod(const std::string& mangledName) -> bool;
/** The path symbols named after a module use, the same wherever the module is installed: a
 *  stdlib module's path under Stdlib::EMBEDDED_ROOT (Stdlib::portablePath), a registry package's
 *  `<owner/repo@MAJOR>/<path in the package>` (PackageGraph::registryModulePath), any other file's
 *  normalized absolute path. \p packages is the program's graph (null without a project). */
auto portableModulePath(const std::string& modulePathNormalized, const PackageGraph* packages)
    -> std::string;
/** Stable global symbol for exported module variables (cross-module linkage), named after the
 *  module's portable path. */
auto getGlobalVariableSymbolName(const std::string& modulePathNormalized,
                                 const std::string& variableName, const PackageGraph* packages)
    -> std::string;
/** The prefix of an imported module's mangled names: its own name, whatever it is imported as
 *  (`import m`, `import m as x` and `from m import f` build it alike). A stdlib module's name is
 *  unique; any other module's gets a hash of its portable path, since two files may share a name
 *  (for a registry package that hash covers `owner/repo`, the major version and the path in the
 *  package, so it is the same on every machine). */
auto getModuleSymbolPrefix(const std::string& modulePathNormalized, const PackageGraph* packages)
    -> std::string;
/** Unique per-module top-level init symbol for JIT (replaces internal `main`). */
auto getImportedModuleInitSymbolName(const std::string& modulePathNormalized,
                                     const PackageGraph* packages) -> std::string;
/** Unique per-module ARC cleanup symbol for JIT shutdown ordering. */
auto getImportedModuleFiniSymbolName(const std::string& modulePathNormalized,
                                     const PackageGraph* packages) -> std::string;
} // namespace MangleUtils
} // namespace lesma
