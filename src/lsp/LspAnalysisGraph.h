#pragma once

#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <llvm/Support/SourceMgr.h>

#include <lsp/types.h>

#include "liblesma/Driver/AnalysisResult.h"

namespace lesma {
class PackageGraph;
class Value;
} // namespace lesma

namespace lesma::lsp_srv {

struct AnalysisView {
  llvm::SourceMgr* sourceMgr = nullptr;
  unsigned bufferId = 0;
  const std::string* mainFilePath = nullptr;
  lesma::Compound* ast = nullptr;
  const lesma::AnalysisIndex* index = nullptr;
  lesma::SymbolTable* rootScope = nullptr;
  const lesma::ImportAliasMap* importAliasToPath = nullptr;
  const lesma::ImportedNameSourceMap* importedNameToSource = nullptr;
  const std::unordered_map<std::string, std::shared_ptr<lesma::ImportedModuleAnalysis>>*
      importedModules = nullptr;

  [[nodiscard]] auto text() const -> llvm::StringRef;
  /** Byte offset of \p loc in this file (0 when it is invalid or in another buffer). */
  [[nodiscard]] auto offsetOf(llvm::SMLoc loc) const -> unsigned;
  [[nodiscard]] auto offsetAt(const ::lsp::Position& position) const -> unsigned;
  [[nodiscard]] auto range(llvm::SMRange span) const -> ::lsp::Range;
  /** True if \p offset is inside \p span (end exclusive). */
  [[nodiscard]] auto contains(llvm::SMRange span, unsigned offset) const -> bool;
};

/** A function and the class or enum it is a method of (both null for a free function). */
struct InnermostFunc {
  const lesma::FuncDecl* func = nullptr;
  const lesma::Class* enclosingClass = nullptr;
  const lesma::Enum* enclosingEnum = nullptr;
};

/** The innermost function whose body contains \p offset. */
[[nodiscard]] auto findInnermostFuncContaining(const AnalysisView& analysis, unsigned offset)
    -> InnermostFunc;
/** The scope names at \p offset resolve in: the innermost function's body, else the root. */
[[nodiscard]] auto scopeAt(const AnalysisView& analysis, unsigned offset) -> lesma::SymbolTable*;
/** The top-level class \p name of a file. */
[[nodiscard]] auto findTopLevelClass(const lesma::Compound* ast, std::string_view name)
    -> const lesma::Class*;

auto makeAnalysisView(AnalysisResult& result) -> AnalysisView;
auto makeAnalysisView(lesma::ImportedModuleAnalysis& result) -> AnalysisView;
auto isUsableAnalysis(const AnalysisView& analysis) -> bool;

auto normalizePath(const std::string& path) -> std::string;
/** The packages of the project \p sourceFile belongs to (the nearest les.jsonc), so imports
 *  resolve as the compiler resolves them: GitHub dependencies from les.lock and the package store
 *  only (never downloaded; one that is not installed is reported on its import). Null without a
 *  project or with an invalid les.jsonc (see projectManifestProblem). */
auto packageGraphForFile(const std::string& sourceFile)
    -> std::shared_ptr<const lesma::PackageGraph>;
/** Why the project of \p sourceFile could not be loaded the last time packageGraphForFile tried
 *  (an invalid les.jsonc, its own or a dependency's); nullopt when it could. */
auto projectManifestProblem(const std::string& sourceFile) -> std::optional<std::string>;
auto invalidateLazyImportedAnalysesAffectedBy(const std::string& path) -> void;
auto uriFromPath(const std::string& path) -> ::lsp::DocumentUri;
auto smLocToLspPosition(llvm::SourceMgr* srcMgr, unsigned bufferId, llvm::SMLoc loc)
    -> ::lsp::Position;
auto smRangeToLspRange(llvm::SourceMgr* srcMgr, unsigned bufferId, llvm::SMRange span)
    -> ::lsp::Range;

auto findModuleImportPathByAlias(const AnalysisView& analysis, const std::string& alias)
    -> std::optional<std::string>;
auto findLocalImportBindingLocation(const AnalysisView& analysis, const std::string& name,
                                    bool preferModuleAlias) -> std::optional<::lsp::Location>;

auto collectAnalysisViews(AnalysisResult& result) -> std::vector<AnalysisView>;
auto collectReferenceAnalysisViews(AnalysisResult& result, bool includeWorkspace,
                                   llvm::StringRef name) -> std::vector<AnalysisView>;
auto findAnalysisViewForPath(AnalysisResult& result, const std::string& path)
    -> std::optional<AnalysisView>;
/** findAnalysisViewForPath, but only an analysis that parsed and typechecked. */
auto findUsableAnalysisViewForPath(AnalysisResult& result, const std::string& path)
    -> std::optional<AnalysisView>;
/** Where \p value is declared: its own file, else the file of \p fallbackOwner. */
auto declarationPath(const lesma::Value* value, const AnalysisView& fallbackOwner) -> std::string;

/** Leading slash-star-star doc block, or if absent contiguous slash-slash line comments, above a
 * class or function-like declaration (see LspSourceHelpers). */
[[nodiscard]] auto documentationCommentAboveDeclaration(AnalysisResult& result, lesma::Value* value,
                                                        const AnalysisView& fallbackOwner)
    -> std::string;

} // namespace lesma::lsp_srv
