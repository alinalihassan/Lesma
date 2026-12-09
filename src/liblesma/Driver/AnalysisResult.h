#pragma once

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "llvm/Support/SMLoc.h"
#include "llvm/Support/SourceMgr.h"

#include "liblesma/Driver/AnalysisDiagnostic.h"
#include "liblesma/Driver/Driver.h"
#include "liblesma/Frontend/Parser.h"
#include "liblesma/Symbol/SymbolTable.h"
#include "liblesma/Symbol/Type.h"

namespace lesma {
class Compound;
class Expression;
class Statement;
class Timer;
class TypeExpr;
class Typechecker;

struct IndexedDeclarationIdentity {
  std::string filePath;
  llvm::SMRange span;
};

enum class IndexedTokenKind : std::uint8_t {
  Namespace = 0,
  Class = 1,
  Enum = 2,
  EnumMember = 3,
  Type = 4,
  TypeParameter = 5,
  Function = 6,
  Method = 7,
  Parameter = 8,
  Variable = 9,
  Property = 10,
};

namespace analysis_index_modifier {
constexpr unsigned DECLARATION = 1U << 0U;
}

struct IndexedSymbolOccurrence {
  std::string name;
  std::optional<std::string> dotBase;
  llvm::SMRange span;
  /** Non-owning; if set, hover uses this type instead of the resolved symbol's declared type. */
  Type* flowSensitiveType = nullptr;
  /** Non-owning resolved/declared type for this occurrence (used by LSP when no symbol lookup
   * fits). */
  Type* resolvedType = nullptr;
  /** When set, semantic tokens use this range instead of \c span (e.g. operator glyphs only). */
  std::optional<llvm::SMRange> semanticHighlightSpan;
  std::optional<IndexedDeclarationIdentity> declaration;
  bool isTypePosition = false;
  bool isMemberAccess = false;
  unsigned modifiers = 0U;
  std::optional<IndexedTokenKind> fallbackTokenKind;
};

struct AnalysisIndex {
  std::vector<IndexedSymbolOccurrence> symbolOccurrences;
};

using ImportAliasMap = std::unordered_map<std::string, std::string>;
using ImportedNameSourceMap = std::unordered_map<std::string, std::pair<std::string, std::string>>;

struct ImportedModuleAnalysis {
  std::shared_ptr<llvm::SourceMgr> sourceMgr;
  unsigned mainBufferId = 0;
  std::string mainFilePath;

  std::unique_ptr<Parser> parser;
  /** Types must outlive \c rootScope: symbols hold raw \c Type* into this cache. */
  std::vector<std::unique_ptr<Type>> typeCache;
  std::unique_ptr<SymbolTable> rootScope;
  AnalysisIndex index;

  ImportAliasMap importAliasToPath;
  ImportedNameSourceMap importedNameToSource;
  std::unordered_map<std::string, std::shared_ptr<ImportedModuleAnalysis>> importedModules;

  /** Specializations this module's typecheck created (also merged into each importer), so
   *  codegen can reuse this analysis instead of typechecking the module again. */
  std::unordered_map<Type*, std::unordered_map<std::string, Type*>> specializedTypeEnv;
  std::unordered_map<Type*, Type*> specializedTypeToTemplate;
  std::unordered_map<std::string, Type*> specializedClassTypes;
  /** The requirement signatures (trait -> method -> overloads) of the traits this module declares,
   *  as its own typecheck resolved them: an importer could not resolve the types they name. */
  std::unordered_map<std::string, std::unordered_map<std::string, std::vector<Type*>>>
      traitMethodSignatures;
  /** Non-generic function bodies were left unchecked (Typechecker::skipStdlibFunctionBodies):
   *  lowering can only generate declarations for this module. */
  bool functionBodiesSkipped = false;
  /** The module's typechecker, kept so lowering can have its generic functions checked for the
   *  type arguments the program uses (Typechecker::checkInstantiation). */
  std::shared_ptr<Typechecker> checker;
};

/** Every module analyzed for one program, by normalized path. Shared by all typecheckers of the
 *  program so each file is parsed and typechecked once, and importers see the same types. */
using ProgramImportRegistry =
    std::unordered_map<std::string, std::shared_ptr<ImportedModuleAnalysis>>;

/**
 * Result of running the compiler pipeline up to (and including) typecheck,
 * without codegen. Used by the LSP and by Driver for the full compile path.
 */
struct AnalysisResult {
  std::shared_ptr<llvm::SourceMgr> sourceMgr;
  unsigned mainBufferId = 0;
  std::string mainFilePath;

  /** Errors stop analysis; warnings may appear on success. */
  std::vector<AnalysisDiagnostic> diagnostics;
  /** Copied from Options for Driver printing (warnings are still stored in \c diagnostics). */
  bool suppressWarnings = false;
  /** Copied from Options: also print the warnings of other packages' files. */
  bool dependencyWarnings = false;
  /** The program's packages (Options::packages); null for a program outside a project. */
  std::shared_ptr<const PackageGraph> packages;

  /** Set when parse succeeded (and possibly typecheck). */
  std::unique_ptr<Parser> parser;
  /** Types must outlive \c rootScope: symbols hold raw \c Type* into this cache. */
  std::vector<std::unique_ptr<Type>> typeCache;
  std::unique_ptr<SymbolTable> rootScope;
  /** Generic bindings for specialized classes (e.g. list<int>); keys align with \p typeCache. */
  std::unordered_map<Type*, std::unordered_map<std::string, Type*>> specializedTypeEnv;
  /** Specialized class → template class type (same keys as specialized-type entries in
   * \p specializedTypeEnv). */
  std::unordered_map<Type*, Type*> specializedTypeToTemplate;
  /** Stable registry key -> canonical specialized class type from typecheck. */
  std::unordered_map<std::string, Type*> specializedClassTypes;
  AnalysisIndex index;
  ImportAliasMap importAliasToPath;
  ImportedNameSourceMap importedNameToSource;
  std::unordered_map<std::string, std::shared_ptr<ImportedModuleAnalysis>> importedModules;
  /** Every module analyzed for the program (nested and implicit imports too); codegen reuses
   *  these instead of typechecking imports again. */
  std::unique_ptr<ProgramImportRegistry> programImports;
  /** The main module's typechecker (see ImportedModuleAnalysis::checker). */
  std::shared_ptr<Typechecker> checker;

  [[nodiscard]] auto hasErrors() const -> bool {
    return std::ranges::any_of(diagnostics, [](const AnalysisDiagnostic& d) {
      return d.severity == AnalysisDiagnosticSeverity::Error;
    });
  }
};

/** Run lexer, parser, and typechecker. Does not run codegen.
 *  When \p phaseTimer is non-null, the driver passes an enabled Timer so phases are recorded
 *  (Reading, Lexing, Parsing, Typecheck). */
auto analyze(std::unique_ptr<Options> options, Timer* phaseTimer = nullptr) -> AnalysisResult;
auto buildAnalysisIndex(const Compound* ast, llvm::SourceMgr* srcMgr, unsigned bufferId,
                        const std::string& mainFilePath) -> AnalysisIndex;

[[nodiscard]] auto indexedTokenKindFromResolvedSymbol(const Value* resolvedSymbol,
                                                      bool isTypePosition, bool isMemberAccess,
                                                      IndexedTokenKind fallbackKind)
    -> IndexedTokenKind;

} // namespace lesma
