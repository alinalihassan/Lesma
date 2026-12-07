#include "LspAnalysisGraph.h"

#include <cstdio>
#include <filesystem>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/MemoryBuffer.h>

#include "LspAstWalk.h"
#include "LspSourceHelpers.h"
#include "WorkspaceLesFiles.h"

#include "liblesma/AST/AST.h"
#include "liblesma/Common/Stdlib.h"
#include "liblesma/Driver/Driver.h"
#include "liblesma/Driver/PackageGraph.h"
#include "liblesma/Driver/ProjectManifest.h"
#include "liblesma/Package/ProjectPackages.h"
#include "liblesma/Symbol/Value.h"

namespace lesma::lsp_srv {
namespace {

/** What packageGraphForFile last failed with, per source file. */
struct ManifestProblems {
  std::mutex mutex;
  std::unordered_map<std::string, std::string> byFile;
  std::unordered_set<std::string> logged;
};
auto manifestProblems() -> ManifestProblems& {
  static ManifestProblems problems;
  return problems;
}

using DependencySet = std::unordered_set<std::string>;

struct DependencyNode {
  DependencySet imports;
  DependencySet importedBy;
};

struct LazyImportedAnalysisCacheState {
  std::unordered_map<std::string, std::shared_ptr<lesma::ImportedModuleAnalysis>> cache;
  std::unordered_map<std::string, DependencyNode> graph;
  std::mutex cacheMutex;
};

auto lazyImportedAnalysisCacheState() -> LazyImportedAnalysisCacheState& {
  static LazyImportedAnalysisCacheState state;
  return state;
}

auto eraseDependencyNodeIfUnused(LazyImportedAnalysisCacheState& state, const std::string& path)
    -> void {
  auto node = state.graph.find(path);
  if (node != state.graph.end() && !state.cache.contains(path) && node->second.imports.empty() &&
      node->second.importedBy.empty()) {
    state.graph.erase(node);
  }
}

/** Removes \p path from the `side` (imports or importedBy) of every node in \p others, dropping
 * nodes that end up unused. */
auto unlinkFrom(LazyImportedAnalysisCacheState& state, const std::string& path,
                const DependencySet& others, DependencySet DependencyNode::* side) -> void {
  for (std::string const& other : std::vector<std::string>(others.begin(), others.end())) {
    if (auto node = state.graph.find(other); node != state.graph.end()) {
      (node->second.*side).erase(path);
      eraseDependencyNodeIfUnused(state, other);
    }
  }
}

/** Replaces the edges from \p importer with those to the modules \p imported depends on. */
auto recordDependencyEdgesForImporter(LazyImportedAnalysisCacheState& state,
                                      const std::string& importer,
                                      const lesma::ImportedModuleAnalysis& imported) -> void {
  if (auto node = state.graph.find(importer); node != state.graph.end()) {
    unlinkFrom(state, importer, node->second.imports, &DependencyNode::importedBy);
    node->second.imports.clear();
    eraseDependencyNodeIfUnused(state, importer);
  }
  DependencySet dependencies;
  auto add = [&](const std::string& path) -> void {
    if (std::string normalized = normalizePath(path);
        !normalized.empty() && normalized != importer) {
      dependencies.insert(std::move(normalized));
    }
  };
  for (auto const& [path, module] : imported.importedModules) {
    add(path.empty() && module != nullptr ? module->mainFilePath : path);
  }
  for (auto const& [alias, path] : imported.importAliasToPath) {
    add(path);
  }
  for (auto const& [localName, source] : imported.importedNameToSource) {
    add(source.first);
  }
  for (std::string const& dependency : dependencies) {
    state.graph[importer].imports.insert(dependency);
    state.graph[dependency].importedBy.insert(importer);
  }
}

auto eraseCachedAnalysisEntry(LazyImportedAnalysisCacheState& state, const std::string& path)
    -> void {
  state.cache.erase(path);
  auto node = state.graph.find(path);
  if (node == state.graph.end()) {
    return;
  }
  unlinkFrom(state, path, node->second.imports, &DependencyNode::importedBy);
  unlinkFrom(state, path, node->second.importedBy, &DependencyNode::imports);
  state.graph.erase(path);
}

auto resolveImportAbsolutePath(const AnalysisView& analysis, const lesma::Import* importNode)
    -> std::string {
  if (importNode == nullptr) {
    return {};
  }
  // The typechecker records what the import resolved to (a dependency, the stdlib or a file).
  if (!importNode->getResolvedPath().empty()) {
    return normalizePath(importNode->getResolvedPath());
  }
  if (importNode->isModuleName()) {
    return importNode->isDotted() ? std::string()
                                  : lesma::Stdlib::modulePath(importNode->getTarget() + ".les");
  }
  if (analysis.mainFilePath == nullptr || analysis.mainFilePath->empty()) {
    return importNode->getTarget();
  }
  std::filesystem::path const baseDir =
      std::filesystem::absolute(std::filesystem::path(*analysis.mainFilePath)).parent_path();
  return normalizePath((baseDir / importNode->getTarget()).string());
}

auto getLazyImportedAnalysis(const std::string& path)
    -> std::shared_ptr<lesma::ImportedModuleAnalysis>;

auto collectAnalysisViewsRecursive(
    const std::unordered_map<std::string, std::shared_ptr<lesma::ImportedModuleAnalysis>>& modules,
    std::unordered_set<std::string>& visited, std::vector<AnalysisView>& out) -> void {
  for (auto const& [path, module] : modules) {
    if (module == nullptr) {
      continue;
    }
    std::string normalized = normalizePath(path.empty() ? module->mainFilePath : path);
    if (!normalized.empty() && !visited.insert(normalized).second) {
      continue;
    }
    out.push_back(makeAnalysisView(*module));
    collectAnalysisViewsRecursive(module->importedModules, visited, out);
  }
}

auto findWorkspaceRoot(const std::string& mainFilePath) -> std::string {
  if (mainFilePath.empty()) {
    return {};
  }
  std::error_code ec;
  std::filesystem::path current =
      std::filesystem::absolute(std::filesystem::path(mainFilePath), ec).parent_path();
  if (ec) {
    return {};
  }
  while (!current.empty()) {
    if (std::filesystem::exists(current / ".git", ec)) {
      return current.lexically_normal().string();
    }
    std::filesystem::path parent = current.parent_path();
    if (parent == current) {
      break;
    }
    current = parent;
  }
  return std::filesystem::path(mainFilePath).parent_path().lexically_normal().string();
}

auto collectLesFilePathsInWorkspace(std::string const& workspaceRoot) -> std::vector<std::string> {
  if (std::optional<std::vector<std::string>> viaGit =
          tryListLesFilesViaGitRepository(workspaceRoot)) {
    std::vector<std::string> paths;
    paths.reserve(viaGit->size());
    for (std::string const& p : *viaGit) {
      paths.push_back(normalizePath(p));
    }
    return paths;
  }

  std::vector<std::string> paths;
  std::error_code ec;
  std::filesystem::recursive_directory_iterator const end;
  std::filesystem::recursive_directory_iterator it(
      workspaceRoot, std::filesystem::directory_options::skip_permission_denied, ec);
  if (ec) {
    return paths;
  }
  while (it != end) {
    std::filesystem::path const path = it->path();
    if (it->is_directory(ec)) {
      if (path.filename() == ".git") {
        it.disable_recursion_pending();
      }
      it.increment(ec);
      if (ec) {
        break;
      }
      continue;
    }
    if (!ec && it->is_regular_file(ec) && path.extension() == ".les") {
      paths.push_back(normalizePath(path.lexically_normal().string()));
    }
    it.increment(ec);
    if (ec) {
      break;
    }
  }
  return paths;
}

auto makeImportedModuleAnalysis(AnalysisResult analyzed)
    -> std::shared_ptr<lesma::ImportedModuleAnalysis> {
  auto imported = std::make_shared<lesma::ImportedModuleAnalysis>();
  imported->sourceMgr = std::move(analyzed.sourceMgr);
  imported->mainBufferId = analyzed.mainBufferId;
  imported->mainFilePath = std::move(analyzed.mainFilePath);
  imported->parser = std::move(analyzed.parser);
  imported->typeCache = std::move(analyzed.typeCache);
  imported->rootScope = std::move(analyzed.rootScope);
  imported->index = std::move(analyzed.index);
  imported->importAliasToPath = std::move(analyzed.importAliasToPath);
  imported->importedNameToSource = std::move(analyzed.importedNameToSource);
  imported->importedModules = std::move(analyzed.importedModules);
  return imported;
}

auto getLazyImportedAnalysis(const std::string& path)
    -> std::shared_ptr<lesma::ImportedModuleAnalysis> {
  std::string normalized = normalizePath(path);
  if (normalized.empty()) {
    return nullptr;
  }
  auto& cacheState = lazyImportedAnalysisCacheState();

  auto lookupCached = [&]() -> std::shared_ptr<lesma::ImportedModuleAnalysis> {
    std::lock_guard<std::mutex> lock(cacheState.cacheMutex);
    auto it = cacheState.cache.find(normalized);
    return it != cacheState.cache.end() ? it->second : nullptr;
  };

  if (std::shared_ptr<lesma::ImportedModuleAnalysis> hit = lookupCached()) {
    return hit;
  }

  auto options = std::make_unique<Options>(Options{
      .sourceType = SourceType::FILE,
      .source = normalized,
      .debug = Debug::NONE,
      .outputFilename = "output",
      .timer = false,
      .implicitFilePath = "",
  });
  options->packages = packageGraphForFile(normalized);
  AnalysisResult analyzed = lesma::analyze(std::move(options));
  AnalysisView view = makeAnalysisView(analyzed);
  if (!isUsableAnalysis(view)) {
    return lookupCached();
  }

  std::shared_ptr<lesma::ImportedModuleAnalysis> imported =
      makeImportedModuleAnalysis(std::move(analyzed));
  std::lock_guard<std::mutex> lock(cacheState.cacheMutex);
  if (auto it = cacheState.cache.find(normalized); it != cacheState.cache.end()) {
    return it->second;
  }
  cacheState.cache[normalized] = imported;
  recordDependencyEdgesForImporter(cacheState, normalized, *imported);
  return imported;
}

} // namespace

/** AnalysisResult and ImportedModuleAnalysis hold the same members. */
template <typename Analysis>
auto analysisViewOf(Analysis& result) -> AnalysisView {
  return AnalysisView{
      .sourceMgr = result.sourceMgr.get(),
      .bufferId = result.mainBufferId,
      .mainFilePath = &result.mainFilePath,
      .ast = result.parser ? result.parser->getAst() : nullptr,
      .index = &result.index,
      .rootScope = result.rootScope.get(),
      .importAliasToPath = &result.importAliasToPath,
      .importedNameToSource = &result.importedNameToSource,
      .importedModules = &result.importedModules,
  };
}

auto makeAnalysisView(AnalysisResult& result) -> AnalysisView { return analysisViewOf(result); }

auto makeAnalysisView(lesma::ImportedModuleAnalysis& result) -> AnalysisView {
  return analysisViewOf(result);
}

auto isUsableAnalysis(const AnalysisView& analysis) -> bool {
  return analysis.sourceMgr != nullptr && analysis.rootScope != nullptr &&
         analysis.ast != nullptr && analysis.mainFilePath != nullptr;
}

auto AnalysisView::text() const -> llvm::StringRef {
  return sourceMgr->getMemoryBuffer(bufferId)->getBuffer();
}

auto AnalysisView::offsetOf(llvm::SMLoc loc) const -> unsigned {
  return getOffsetFromSMLoc(sourceMgr, bufferId, loc);
}

auto AnalysisView::offsetAt(const ::lsp::Position& position) const -> unsigned {
  return static_cast<unsigned>(
      bufferByteOffsetFromLspPosition(text(), position.line, position.character));
}

auto AnalysisView::range(llvm::SMRange span) const -> ::lsp::Range {
  return smRangeToLspRange(sourceMgr, bufferId, span);
}

auto AnalysisView::contains(llvm::SMRange span, unsigned offset) const -> bool {
  return span.isValid() && offset >= offsetOf(span.Start) && offset < offsetOf(span.End);
}

auto findInnermostFuncContaining(const AnalysisView& analysis, unsigned offset) -> InnermostFunc {
  InnermostFunc best;
  unsigned bestLen = 0U;
  auto scan = [&](auto& self, const AST* node, const Class* cls, const Enum* enumNode) -> void {
    if (auto const* klass = llvm::dyn_cast<Class>(node)) {
      cls = klass;
      enumNode = nullptr;
    } else if (auto const* enumDecl = llvm::dyn_cast<Enum>(node)) {
      cls = nullptr;
      enumNode = enumDecl;
    } else if (auto const* func = llvm::dyn_cast<FuncDecl>(node);
               func != nullptr && func->getBody() != nullptr &&
               func->getBody()->getSpan().isValid()) {
      llvm::SMRange const span = func->getBody()->getSpan();
      unsigned const len = analysis.offsetOf(span.End) - analysis.offsetOf(span.Start);
      if (analysis.contains(span, offset) && (best.func == nullptr || len < bestLen)) {
        best = InnermostFunc{.func = func, .enclosingClass = cls, .enclosingEnum = enumNode};
        bestLen = len;
      }
    }
    forEachAstChild(node, [&](const AST* child) -> void { self(self, child, cls, enumNode); });
  };
  if (analysis.ast != nullptr) {
    scan(scan, analysis.ast, nullptr, nullptr);
  }
  return best;
}

auto scopeAt(const AnalysisView& analysis, unsigned offset) -> lesma::SymbolTable* {
  if (isUsableAnalysis(analysis)) {
    if (auto const* func = findInnermostFuncContaining(analysis, offset).func;
        func != nullptr && func->getResolvedSymbol() != nullptr &&
        func->getResolvedSymbol()->getBodyScope() != nullptr) {
      return func->getResolvedSymbol()->getBodyScope();
    }
  }
  return analysis.rootScope;
}

auto findTopLevelClass(const lesma::Compound* ast, std::string_view name) -> const lesma::Class* {
  if (ast != nullptr) {
    for (lesma::Statement* stmt : ast->getChildren()) {
      if (auto const* klass = llvm::dyn_cast_if_present<lesma::Class>(stmt);
          klass != nullptr && klass->getIdentifier() == name) {
        return klass;
      }
    }
  }
  return nullptr;
}

auto declarationPath(const lesma::Value* value, const AnalysisView& fallbackOwner) -> std::string {
  std::string path = value->getDeclarationFilePath();
  return path.empty() && fallbackOwner.mainFilePath != nullptr ? *fallbackOwner.mainFilePath : path;
}

auto normalizePath(const std::string& path) -> std::string {
  if (path.empty()) {
    return {};
  }
  std::filesystem::path fsPath(path);
  std::error_code ec;
  std::filesystem::path normalized = std::filesystem::weakly_canonical(fsPath, ec);
  if (!ec) {
    return normalized.make_preferred().string();
  }
  normalized = std::filesystem::absolute(fsPath, ec);
  if (!ec) {
    normalized = normalized.lexically_normal();
    return normalized.make_preferred().string();
  }
  normalized = fsPath.lexically_normal();
  return normalized.make_preferred().string();
}

auto packageGraphForFile(const std::string& sourceFile)
    -> std::shared_ptr<const lesma::PackageGraph> {
  if (sourceFile.empty()) {
    return nullptr;
  }
  auto& problems = manifestProblems();
  try {
    std::shared_ptr<const lesma::PackageGraph> graph =
        lesma::ProjectPackages::graphForEditor(sourceFile);
    std::lock_guard<std::mutex> const lock(problems.mutex);
    problems.byFile.erase(sourceFile);
    return graph;
  } catch (const lesma::ProjectManifestError& e) {
    // The file is still analyzed (its dependencies' imports fail); the problem is shown on it and
    // logged once (stderr is the editor's log of the server).
    std::lock_guard<std::mutex> const lock(problems.mutex);
    std::string const message = e.what();
    problems.byFile.insert_or_assign(sourceFile, message);
    if (problems.logged.insert(message).second) {
      std::fprintf(stderr, "lesma lsp: %s\n", message.c_str());
    }
    return nullptr;
  }
}

auto projectManifestProblem(const std::string& sourceFile) -> std::optional<std::string> {
  auto& problems = manifestProblems();
  std::lock_guard<std::mutex> const lock(problems.mutex);
  auto it = problems.byFile.find(sourceFile);
  if (it == problems.byFile.end()) {
    return std::nullopt;
  }
  return it->second;
}

auto invalidateLazyImportedAnalysesAffectedBy(const std::string& path) -> void {
  std::string normalized = normalizePath(path);
  if (normalized.empty()) {
    return;
  }
  auto& cacheState = lazyImportedAnalysisCacheState();
  std::lock_guard<std::mutex> lock(cacheState.cacheMutex);
  DependencySet affected;
  std::vector<std::string> pending{normalized};
  while (!pending.empty()) {
    std::string current = std::move(pending.back());
    pending.pop_back();
    if (!affected.insert(current).second) {
      continue;
    }
    auto node = cacheState.graph.find(current);
    if (node == cacheState.graph.end()) {
      continue;
    }
    pending.insert(pending.end(), node->second.importedBy.begin(), node->second.importedBy.end());
  }
  for (std::string const& affectedPath : affected) {
    eraseCachedAnalysisEntry(cacheState, affectedPath);
  }
}

auto uriFromPath(const std::string& path) -> ::lsp::DocumentUri {
  std::string normalized = normalizePath(path);
  return ::lsp::FileUri::fromPath(normalized.empty() ? path : normalized);
}

/** The LSP position of \p loc in \p bufferId, in the negotiated encoding. LLVM's
 * `getLineAndColumn` gives 1-based lines and byte columns. */
auto smLocToLspPosition(llvm::SourceMgr* srcMgr, unsigned bufferId, llvm::SMLoc loc)
    -> ::lsp::Position {
  auto [line, column] = srcMgr->getLineAndColumn(loc, bufferId);
  std::size_t const bytesBefore = column > 0U ? column - 1U : 0U;
  return ::lsp::Position{
      .line = line > 0U ? line - 1U : 0U,
      .character =
          PositionEncoding::unitsIn(llvm::StringRef(loc.getPointer() - bytesBefore, bytesBefore)),
  };
}

/** \p span → LSP range, in the negotiated position encoding. */
auto smRangeToLspRange(llvm::SourceMgr* srcMgr, unsigned bufferId, llvm::SMRange span)
    -> ::lsp::Range {
  if (!span.isValid()) {
    return ::lsp::Range{
        .start = ::lsp::Position{.line = 0U, .character = 0U},
        .end = ::lsp::Position{.line = 0U, .character = 0U},
    };
  }
  return ::lsp::Range{.start = smLocToLspPosition(srcMgr, bufferId, span.Start),
                      .end = smLocToLspPosition(srcMgr, bufferId, span.End)};
}

auto findModuleImportPathByAlias(const AnalysisView& analysis, const std::string& alias)
    -> std::optional<std::string> {
  if (!isUsableAnalysis(analysis)) {
    return std::nullopt;
  }
  if (analysis.importAliasToPath != nullptr) {
    auto pathIt = analysis.importAliasToPath->find(alias);
    if (pathIt != analysis.importAliasToPath->end()) {
      return normalizePath(pathIt->second);
    }
  }
  for (lesma::Statement* stmt : analysis.ast->getChildren()) {
    auto const* importNode = llvm::dyn_cast_if_present<lesma::Import>(stmt);
    if (importNode == nullptr) {
      continue;
    }
    if (importNode->getAlias() == alias) {
      std::string path = resolveImportAbsolutePath(analysis, importNode);
      if (!path.empty()) {
        return path;
      }
    }
  }
  return std::nullopt;
}

auto findLocalImportBindingLocation(const AnalysisView& analysis, const std::string& name,
                                    bool preferModuleAlias) -> std::optional<::lsp::Location> {
  if (!isUsableAnalysis(analysis)) {
    return std::nullopt;
  }
  std::optional<::lsp::Location> fallbackLocation;
  for (lesma::Statement* stmt : analysis.ast->getChildren()) {
    auto const* importNode = llvm::dyn_cast_if_present<lesma::Import>(stmt);
    if (importNode == nullptr) {
      continue;
    }
    for (const lesma::NamedSpan& binding : lesma::getImportLocalBindings(importNode)) {
      llvm::SMRange const aliasSpan = importNode->getAliasSpan();
      bool const isModuleAlias = aliasSpan.isValid() && binding.name == importNode->getAlias() &&
                                 binding.span.isValid() && binding.span.Start == aliasSpan.Start &&
                                 binding.span.End == aliasSpan.End;
      if (binding.name != name || !binding.span.isValid()) {
        continue;
      }
      ::lsp::Location location{.uri = uriFromPath(*analysis.mainFilePath),
                               .range = analysis.range(binding.span)};
      if (preferModuleAlias == isModuleAlias) {
        return location;
      }
      if (!fallbackLocation.has_value()) {
        fallbackLocation = std::move(location);
      }
    }
  }
  return fallbackLocation;
}

auto collectAnalysisViews(AnalysisResult& result) -> std::vector<AnalysisView> {
  std::vector<AnalysisView> out;
  AnalysisView mainView = makeAnalysisView(result);
  if (!isUsableAnalysis(mainView)) {
    return out;
  }
  out.push_back(mainView);
  std::unordered_set<std::string> visited;
  std::string mainPath = normalizePath(result.mainFilePath);
  if (!mainPath.empty()) {
    visited.insert(mainPath);
  }
  collectAnalysisViewsRecursive(result.importedModules, visited, out);
  return out;
}

/** Whether \p text contains \p name as a whole identifier. */
auto mentionsIdentifier(llvm::StringRef text, llvm::StringRef name) -> bool {
  auto isIdentifierChar = [](char c) -> bool { return llvm::isAlnum(c) || c == '_'; };
  for (size_t at = text.find(name); at != llvm::StringRef::npos; at = text.find(name, at + 1U)) {
    size_t const end = at + name.size();
    if ((at == 0U || !isIdentifierChar(text[at - 1U])) &&
        (end == text.size() || !isIdentifierChar(text[end]))) {
      return true;
    }
  }
  return false;
}

auto collectReferenceAnalysisViews(AnalysisResult& result, bool includeWorkspace,
                                   llvm::StringRef name) -> std::vector<AnalysisView> {
  std::vector<AnalysisView> out = collectAnalysisViews(result);
  if (!includeWorkspace) {
    return out;
  }
  std::unordered_set<std::string> visited;
  for (const AnalysisView& analysis : out) {
    if (analysis.mainFilePath != nullptr) {
      visited.insert(normalizePath(*analysis.mainFilePath));
    }
  }
  std::string const workspaceRoot = findWorkspaceRoot(result.mainFilePath);
  if (workspaceRoot.empty()) {
    return out;
  }
  for (std::string const& normalized : collectLesFilePathsInWorkspace(workspaceRoot)) {
    if (!normalized.empty() && visited.insert(normalized).second) {
      // Analyzing a file is a parse and a typecheck: only files whose text mentions the name can
      // refer to it (an alias is introduced by an import that spells the name).
      auto text = llvm::MemoryBuffer::getFile(normalized);
      if (!text || !mentionsIdentifier((*text)->getBuffer(), name)) {
        continue;
      }
      if (std::shared_ptr<lesma::ImportedModuleAnalysis> imported =
              getLazyImportedAnalysis(normalized)) {
        AnalysisView analysis = makeAnalysisView(*imported);
        if (isUsableAnalysis(analysis)) {
          out.push_back(analysis);
        }
      }
    }
  }
  return out;
}

auto findAnalysisViewForPath(AnalysisResult& result, const std::string& path)
    -> std::optional<AnalysisView> {
  std::string target = normalizePath(path);
  for (const AnalysisView& view : collectAnalysisViews(result)) {
    if (view.mainFilePath != nullptr && normalizePath(*view.mainFilePath) == target) {
      return view;
    }
  }
  if (std::shared_ptr<lesma::ImportedModuleAnalysis> imported = getLazyImportedAnalysis(target)) {
    return makeAnalysisView(*imported);
  }
  return std::nullopt;
}

auto findUsableAnalysisViewForPath(AnalysisResult& result, const std::string& path)
    -> std::optional<AnalysisView> {
  std::optional<AnalysisView> view = findAnalysisViewForPath(result, path);
  return view && isUsableAnalysis(*view) ? view : std::nullopt;
}

auto documentationCommentAboveDeclaration(AnalysisResult& result, lesma::Value* value,
                                          const AnalysisView& fallbackOwner) -> std::string {
  using Kind = lesma::ValueDeclarationKind;
  if (value == nullptr ||
      !llvm::is_contained({Kind::CLASS, Kind::ENUM, Kind::FUNCTION, Kind::METHOD, Kind::TRAIT},
                          value->getDeclarationKind())) {
    return {};
  }
  llvm::SMRange const declSpan = value->getDeclarationSpan();
  if (!declSpan.isValid()) {
    return {};
  }
  // The span lies in the file that declares the value (the owner's when none is recorded).
  std::string const declPath = declarationPath(value, fallbackOwner);
  std::optional<AnalysisView> declView = declPath.empty()
                                             ? std::optional(fallbackOwner)
                                             : findUsableAnalysisViewForPath(result, declPath);
  if (!declView || declView->sourceMgr == nullptr ||
      declView->sourceMgr->FindBufferContainingLoc(declSpan.Start) != declView->bufferId) {
    return {};
  }
  unsigned const offset = declView->offsetOf(declSpan.Start);
  std::string doc = extractBlockCommentDocumentationAboveDecl(declView->text(), offset);
  return doc.empty() ? extractLineCommentDocumentationAboveDecl(declView->text(), offset) : doc;
}

} // namespace lesma::lsp_srv
