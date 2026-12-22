#include "LspServer.h"

#include <algorithm>
#include <compare>
#include <cstdint>
#include <iostream>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include <llvm/ADT/STLExtras.h>
#include <llvm/Support/SourceMgr.h>

#include "DocumentStore.h"
#include "LspAnalysisGraph.h"
#include "LspAstWalk.h"
#include "LspCompletion.h"
#include "LspSourceHelpers.h"
#include "LspTypeFormat.h"
#include <lsp/connection.h>
#include <lsp/io/standardio.h>
#include <lsp/messagehandler.h>
#include <lsp/messages.h>
#include <lsp/types.h>

#include "liblesma/AST/AST.h"
#include "liblesma/Common/IntegerLiteralParse.h"
#include "liblesma/Common/LesmaVersion.h"
#include "liblesma/Common/OperatorUtils.h"
#include "liblesma/Common/Stdlib.h"
#include "liblesma/Common/Utils.h"
#include "liblesma/Driver/AnalysisResult.h"
#include "liblesma/Driver/Driver.h"
#include "liblesma/Driver/PackageGraph.h"
#include "liblesma/Formatter/SourceFormatter.h"
#include "liblesma/Symbol/SymbolTable.h"
#include "liblesma/Symbol/Type.h"
#include "liblesma/Symbol/TypeUtils.h"
#include "liblesma/Symbol/Value.h"

namespace {

using namespace lesma;
using namespace lesma::lsp_srv;

/** Analysis of each open document, redone when its text or version changes. */
class AnalysisCache {
  struct Entry {
    std::string content;
    int version;
    AnalysisResult result;
  };
  std::unordered_map<std::string, Entry> cache;

public:
  auto getOrAnalyze(const ::lsp::DocumentUri& uri, const DocumentStore& docStore,
                    const std::string& content, int version) -> AnalysisResult& {
    std::string key = docStore.uriToKey(uri);
    auto it = cache.find(key);
    if (it != cache.end() && it->second.version == version && it->second.content == content) {
      return it->second.result;
    }
    auto options = std::make_unique<Options>(Options{
        .sourceType = SourceType::STRING,
        .source = content,
        .debug = Debug::NONE,
        .outputFilename = "output",
        .timer = false,
        .implicitFilePath = docStore.getAnalyzeMainFilePath(uri).value_or(""),
    });
    options->packages = packageGraphForFile(options->implicitFilePath);
    Entry& entry = cache[key];
    entry = Entry{.content = content, .version = version, .result = analyze(std::move(options))};
    return entry.result;
  }

  void invalidate(const ::lsp::DocumentUri& uri, const DocumentStore& docStore) {
    cache.erase(docStore.uriToKey(uri));
  }
};

struct ResolvedSymbol {
  Value* value = nullptr;
  AnalysisView owner;
};

struct SymbolIdentity {
  std::string path;
  ::lsp::Range range;
  std::string name;
};

auto rangeEquals(const ::lsp::Range& lhs, const ::lsp::Range& rhs) -> bool {
  return lhs.start.line == rhs.start.line && lhs.start.character == rhs.start.character &&
         lhs.end.line == rhs.end.line && lhs.end.character == rhs.end.character;
}

/** True if the first parameter of a function type's \p fields is `self`. */
auto takesSelf(const std::vector<Field*>& fields) -> bool {
  return !fields.empty() && fields[0] != nullptr && fields[0]->name == "self";
}

/** The symbol of the \p i-th name a `let`/`var` declares. */
auto varDeclSymbol(const VarDecl* varDecl, size_t i, size_t nameCount) -> Value* {
  std::vector<Value*> const& symbols = varDecl->getResolvedSymbols();
  if (i < symbols.size()) {
    return symbols[i];
  }
  return nameCount == 1U ? varDecl->getResolvedSymbol() : nullptr;
}

/** The symbol \p node itself declares at \p declarationSpan (its name, a generic parameter, a
 * parameter, an enum value), or null. */
auto resolveDeclarationSymbolInNode(const AST* node, const AnalysisView& view,
                                    llvm::SMRange declarationSpan) -> Value* {
  auto at = [&](llvm::SMRange span) -> bool {
    return smRangesEqual(view.sourceMgr, view.bufferId, span, declarationSpan);
  };
  auto named = [&](const auto* decl) -> Value* {
    if (at(decl->getNameSpan())) {
      return decl->getResolvedSymbol();
    }
    if (decl->getGenericScope() != nullptr) {
      for (const GenericParamDecl& genericParam : decl->getGenericParamDecls()) {
        if (at(genericParam.span)) {
          return decl->getGenericScope()->lookup(genericParam.name);
        }
      }
    }
    return nullptr;
  };
  auto funcLike = [&](const auto* decl) -> Value* {
    if (Value* value = named(decl)) {
      return value;
    }
    for (Parameter* param : decl->getParameters()) {
      if (param != nullptr && at(param->nameSpan)) {
        return param->getResolvedSymbol();
      }
    }
    return nullptr;
  };
  if (auto const* varDecl = llvm::dyn_cast<VarDecl>(node)) {
    std::vector<Literal*> const names = varDecl->getVarLiterals();
    for (size_t i = 0; i < names.size(); ++i) {
      if (names[i] != nullptr && at(names[i]->getSpan())) {
        return varDeclSymbol(varDecl, i, names.size());
      }
    }
    return nullptr;
  }
  if (auto const* func = llvm::dyn_cast<FuncDecl>(node)) {
    return funcLike(func);
  }
  if (auto const* ext = llvm::dyn_cast<ExternFuncDecl>(node)) {
    return funcLike(ext);
  }
  if (auto const* klass = llvm::dyn_cast<Class>(node)) {
    return named(klass);
  }
  if (auto const* enumNode = llvm::dyn_cast<Enum>(node)) {
    if (Value* value = named(enumNode)) {
      return value;
    }
    if (enumNode->getResolvedSymbol() != nullptr &&
        enumNode->getResolvedSymbol()->getType() != nullptr) {
      std::vector<Field*> const fields = enumNode->getResolvedSymbol()->getType()->getFields();
      std::vector<NamedSpan> const valueDecls = getEnumValueDecls(enumNode);
      for (size_t i = 0; i < valueDecls.size() && i < fields.size(); ++i) {
        if (at(valueDecls[i].span)) {
          return fields[i] != nullptr ? fields[i]->getDeclarationSymbol() : nullptr;
        }
      }
    }
    return nullptr;
  }
  if (auto const* forNode = llvm::dyn_cast<ForIn>(node);
      forNode != nullptr && forNode->getDestructure() == nullptr) {
    Literal* ident = forNode->getIdentifier();
    return ident != nullptr && at(ident->getSpan()) ? ident->getResolvedSymbol() : nullptr;
  }
  return nullptr;
}

auto resolveSymbolByDeclarationIdentity(AnalysisResult& result,
                                        const IndexedDeclarationIdentity& declaration)
    -> std::optional<ResolvedSymbol> {
  std::optional<AnalysisView> analysis =
      findUsableAnalysisViewForPath(result, declaration.filePath);
  if (!analysis) {
    return std::nullopt;
  }
  Value* found = nullptr;
  auto visit = [&](const AST* node) -> bool {
    if (found == nullptr) {
      found = resolveDeclarationSymbolInNode(node, *analysis, declaration.span);
    }
    return found == nullptr;
  };
  walkAst(analysis->ast, visit);
  if (found == nullptr) {
    return std::nullopt;
  }
  return ResolvedSymbol{.value = found, .owner = *analysis};
}

auto locationForIndexedDeclaration(AnalysisResult& result,
                                   const IndexedDeclarationIdentity& declaration)
    -> std::optional<::lsp::Location> {
  std::optional<AnalysisView> analysis =
      findUsableAnalysisViewForPath(result, declaration.filePath);
  if (!analysis) {
    return std::nullopt;
  }
  return ::lsp::Location{
      .uri = uriFromPath(declaration.filePath),
      .range = analysis->range(declaration.span),
  };
}

/** `Value::declarationSpan` lives in `getDeclarationFilePath()`; `ResolvedSymbol::owner` is often
 * the referring document. Map the span using the defining file's SourceMgr buffer. When the
 * declaration path is known but that module has no usable AnalysisView, returns std::nullopt so
 * callers do not pair `uriFromPath(declPath)` with coordinates from the referring buffer. */
auto lspRangeForValueDeclaration(AnalysisResult& result, Value* value,
                                 const AnalysisView& fallbackOwner) -> std::optional<::lsp::Range> {
  if (value == nullptr || !value->getDeclarationSpan().isValid()) {
    return ::lsp::Range{};
  }
  std::string const declPath = declarationPath(value, fallbackOwner);
  if (declPath.empty()) {
    return fallbackOwner.range(value->getDeclarationSpan());
  }
  std::optional<AnalysisView> declView = findUsableAnalysisViewForPath(result, declPath);
  return declView ? std::optional(declView->range(value->getDeclarationSpan())) : std::nullopt;
}

/** Where \p value is declared, when its declaration has a span in a file that was analyzed. */
auto declarationLocation(AnalysisResult& result, Value* value, const AnalysisView& owner)
    -> std::optional<::lsp::Location> {
  std::string const declPath = declarationPath(value, owner);
  if (!value->getDeclarationSpan().isValid() || declPath.empty()) {
    return std::nullopt;
  }
  std::optional<::lsp::Range> range = lspRangeForValueDeclaration(result, value, owner);
  if (!range) {
    return std::nullopt;
  }
  return ::lsp::Location{.uri = uriFromPath(declPath), .range = *range};
}

auto runAnalyzeAndPublish(const ::lsp::DocumentUri& uri, const DocumentStore& docStore,
                          const std::string& content, int version, AnalysisCache& analysisCache,
                          ::lsp::MessageHandler& messageHandler) -> void {
  std::optional<std::string> const path = docStore.getPath(uri);
  if (path) {
    invalidateLazyImportedAnalysesAffectedBy(*path);
  }
  AnalysisResult& result = analysisCache.getOrAnalyze(uri, docStore, content, version);
  std::string const primaryNorm = path ? normalizePath(*path) : std::string{};

  // The edited file's warnings are always shown; another package's warnings are its author's
  // business (as the CLI hides them), so they are not published as if they were the user's.
  const PackageGraph* packages = result.packages.get();
  const Package* primaryPackage =
      packages != nullptr ? packages->packageContaining(result.mainFilePath) : nullptr;
  std::vector<::lsp::Diagnostic> primaryDiags;
  std::unordered_map<std::string, std::vector<::lsp::Diagnostic>> otherDiags;
  for (const auto& d : result.diagnostics) {
    llvm::SourceMgr* mgr = nullptr;
    unsigned bufId = 0;
    std::string displayPath;
    resolveAnalysisDiagnosticSource(result, d, mgr, bufId, displayPath);
    std::string const dNorm =
        normalizePath(!displayPath.empty() ? displayPath : result.mainFilePath);
    bool const inOtherFile = !primaryNorm.empty() && !dNorm.empty() && dNorm != primaryNorm;
    if (inOtherFile && packages != nullptr && d.severity == AnalysisDiagnosticSeverity::Warning) {
      const Package* package = packages->packageContaining(dNorm);
      if (package != nullptr && package != primaryPackage) {
        continue;
      }
    }
    std::vector<::lsp::Diagnostic>& diags = inOtherFile ? otherDiags[dNorm] : primaryDiags;
    diags.push_back(::lsp::Diagnostic{
        .range = smRangeToLspRange(mgr, bufId, d.span),
        .message = d.message,
        .severity = ::lsp::Opt<::lsp::DiagnosticSeverityEnum>(
            d.severity == AnalysisDiagnosticSeverity::Warning ? ::lsp::DiagnosticSeverity::Warning
                                                              : ::lsp::DiagnosticSeverity::Error),
    });
  }

  // An invalid les.jsonc leaves the file without its project: say so on the file.
  if (std::optional<std::string> problem =
          projectManifestProblem(docStore.getAnalyzeMainFilePath(uri).value_or(""))) {
    primaryDiags.push_back(::lsp::Diagnostic{
        .range =
            ::lsp::Range{.start = {.line = 0, .character = 0}, .end = {.line = 0, .character = 0}},
        .message = "the project's les.jsonc cannot be used, so its dependencies cannot be "
                   "imported: " +
                   *problem,
        .severity = ::lsp::Opt<::lsp::DiagnosticSeverityEnum>(::lsp::DiagnosticSeverity::Error),
    });
  }

  using Publish = ::lsp::notifications::TextDocument_PublishDiagnostics;
  messageHandler.sendNotification<Publish>(
      ::lsp::PublishDiagnosticsParams{.uri = uri, .diagnostics = std::move(primaryDiags)});
  for (auto& [otherPath, diagnostics] : otherDiags) {
    messageHandler.sendNotification<Publish>(::lsp::PublishDiagnosticsParams{
        .uri = uriFromPath(otherPath), .diagnostics = std::move(diagnostics)});
  }
}

/** Build hover text from a symbol: name, kind, and type in readable Markdown. */
auto formatHoverContent(Value* value, SymbolTable* rootScope, Type* typeDisplayOverride)
    -> std::string {
  Type* type = typeDisplayOverride != nullptr ? typeDisplayOverride : value->getType();
  std::string const& name = value->getName();
  // Class/enum names from the symbol table, lists as `list<T>`, unions from their members.
  std::string const typeStr = formatTypeName(type, rootScope);

  if (value->getDeclarationKind() == ValueDeclarationKind::ENUM_MEMBER) {
    return "enum member `" + name + "`\n\nType: `" + typeStr + "`";
  }
  switch (value->getCategory()) {
  case ValueCategory::CALLABLE_SYMBOL: {
    auto spell = OperatorUtils::surfaceSpellingForMangledOperator(name);
    return "**" + (spell ? std::string(*spell) : name) + "**\n\nType: `" +
           formatTypeName(type, rootScope) + "`";
  }
  case ValueCategory::TYPE_SYMBOL:
    if (type != nullptr && type->is(BaseType::TY_GENERIC)) {
      return type->isPack() ? "type parameter pack `" + name + "...`"
                            : "type parameter `" + name + "`";
    }
    if (value->getDeclarationKind() == ValueDeclarationKind::TYPE) {
      return "type `" + name + "` = `" + (type != nullptr ? type->toString() : "?") + "`";
    }
    if (type != nullptr && type->is(BaseType::TY_ENUM)) {
      return "enum `" + name + "`";
    }
    if ((type != nullptr && type->is(BaseType::TY_TRAIT_EXISTENTIAL)) ||
        value->getDeclarationKind() == ValueDeclarationKind::TRAIT) {
      return "trait `" + name + "`";
    }
    return "class `" + name + "`";
  case ValueCategory::MODULE_SYMBOL:
    return "**" + name + "**\n\n(import)";
  case ValueCategory::ADDRESSABLE_STORAGE:
  case ValueCategory::DIRECT_VALUE:
    break;
  }
  return "**" + name + "**\n\nType: `" + typeStr + "`";
}

auto isBuiltinTypeName(const std::string& name) -> bool {
  return name == "int" || name == "float" || name == "bool" || name == "cstr" || name == "void";
}

/** True if the cursor is in the signature of \p decl (its name or any parameter name). */
template <typename DeclT>
[[nodiscard]] auto cursorInSignature(const DeclT* decl, const AnalysisView& view, unsigned offset)
    -> bool {
  return view.contains(decl->getSpan(), offset) || view.contains(decl->getNameSpan(), offset) ||
         llvm::any_of(decl->getParameters(), [&](const Parameter* param) -> bool {
           return param != nullptr && view.contains(param->nameSpan, offset);
         });
}

/** Find function (or method) whose signature contains the cursor (name or any parameter).
 * Used so parameter names in "func foo(x: int)" resolve to the parameter symbol. */
auto findFuncWithCursorInSignature(const AnalysisView& view, unsigned offset) -> InnermostFunc {
  InnermostFunc out;
  auto scan = [&](auto& self, const AST* node, const Class* cls, const Enum* en) -> void {
    if (out.func != nullptr) {
      return;
    }
    if (auto const* func = llvm::dyn_cast<FuncDecl>(node);
        func != nullptr && cursorInSignature(func, view, offset)) {
      out = InnermostFunc{.func = func, .enclosingClass = cls, .enclosingEnum = en};
      return;
    }
    if (auto const* klass = llvm::dyn_cast<Class>(node)) {
      cls = klass;
      en = nullptr;
    } else if (auto const* enumDecl = llvm::dyn_cast<Enum>(node)) {
      cls = nullptr;
      en = enumDecl;
    }
    forEachAstChild(node, [&](const AST* child) -> void { self(self, child, cls, en); });
  };
  scan(scan, view.ast, nullptr, nullptr);
  return out;
}

auto findExternFuncWithCursorInSignature(const AnalysisView& view, unsigned offset)
    -> const ExternFuncDecl* {
  const ExternFuncDecl* out = nullptr;
  auto visit = [&](const AST* node) -> bool {
    if (auto const* ext = llvm::dyn_cast<ExternFuncDecl>(node);
        out == nullptr && ext != nullptr && cursorInSignature(ext, view, offset)) {
      out = ext;
    }
    return out == nullptr;
  };
  walkAst(view.ast, visit);
  return out;
}

/** The innermost class or enum whose declaration contains the cursor (`func` stays null). */
auto findEnclosingNominalContaining(const AnalysisView& view, unsigned offset) -> InnermostFunc {
  InnermostFunc out;
  unsigned bestLen = 0U;
  auto visit = [&](const AST* node) -> bool {
    auto const* klass = llvm::dyn_cast<Class>(node);
    auto const* enumDecl = llvm::dyn_cast<Enum>(node);
    if ((klass != nullptr || enumDecl != nullptr) && view.contains(node->getSpan(), offset)) {
      unsigned const len =
          view.offsetOf(node->getSpan().End) - view.offsetOf(node->getSpan().Start);
      if ((out.enclosingClass == nullptr && out.enclosingEnum == nullptr) || len < bestLen) {
        out.enclosingClass = klass;
        out.enclosingEnum = enumDecl;
        bestLen = len;
      }
    }
    return true;
  };
  walkAst(view.ast, visit);
  return out;
}

auto lookupNameInCallableContext(const FuncLikeDeclView& decl, SymbolTable* root,
                                 const std::string& name, bool isTypePosition) -> Value* {
  Value* funcSym = decl.resolvedSymbol != nullptr ? decl.resolvedSymbol : root->lookup(decl.name);
  if (funcSym != nullptr && name == decl.name) {
    return funcSym;
  }
  if (isTypePosition && decl.genericScope != nullptr) {
    if (Value* value = decl.genericScope->lookup(name)) {
      return value;
    }
  }
  return funcSym != nullptr && funcSym->getBodyScope() != nullptr
             ? funcSym->getBodyScope()->lookup(name)
             : nullptr;
}

auto lookupValueForHover(const AnalysisView& view, unsigned offset, const std::string& name,
                         bool isTypePosition) -> Value* {
  auto inCallable = [&](const auto* decl) -> Value* {
    return decl != nullptr ? lookupNameInCallableContext(makeFuncLikeDeclView(decl), view.rootScope,
                                                         name, isTypePosition)
                           : nullptr;
  };
  // If cursor is in a function's signature (e.g. on a parameter or function name), use the symbol
  // the typechecker resolved for this exact overload (getResolvedSymbol).
  if (Value* value = inCallable(findFuncWithCursorInSignature(view, offset).func)) {
    return value;
  }
  if (Value* value = inCallable(findExternFuncWithCursorInSignature(view, offset))) {
    return value;
  }
  // Cursor in a function body: use the innermost function's resolved symbol (correct overload).
  if (Value* value = inCallable(findInnermostFuncContaining(view, offset).func)) {
    return value;
  }
  if (isTypePosition) {
    auto inGenericScope = [&](const auto* decl) -> Value* {
      return decl != nullptr && decl->getGenericScope() != nullptr
                 ? decl->getGenericScope()->lookup(name)
                 : nullptr;
    };
    InnermostFunc const nominal = findEnclosingNominalContaining(view, offset);
    if (Value* value = inGenericScope(nominal.enclosingClass)) {
      return value;
    }
    if (Value* value = inGenericScope(nominal.enclosingEnum)) {
      return value;
    }
  }
  return view.rootScope->lookup(name);
}

/** The indexed identifier at \p offset: the shortest one containing it, else one ending there. */
auto findIndexedSymbolOccurrenceAt(const AnalysisView& analysis, unsigned offset)
    -> const IndexedSymbolOccurrence* {
  if (!isUsableAnalysis(analysis) || analysis.index == nullptr) {
    return nullptr;
  }
  const IndexedSymbolOccurrence* best = nullptr;
  unsigned bestLen = 0U;
  bool bestContains = false;
  for (const IndexedSymbolOccurrence& occurrence : analysis.index->symbolOccurrences) {
    if (!occurrence.span.isValid()) {
      continue;
    }
    unsigned const start = analysis.offsetOf(occurrence.span.Start);
    unsigned const end = analysis.offsetOf(occurrence.span.End);
    bool const contains = offset >= start && offset < end;
    if (!contains && offset != end) {
      continue;
    }
    unsigned const len = end > start ? end - start : 0U;
    if (best == nullptr || (contains && !bestContains) ||
        (contains == bestContains && len < bestLen)) {
      best = &occurrence;
      bestLen = len;
      bestContains = contains;
    }
  }
  return best;
}

struct ActiveCallSite {
  const FuncCall* call = nullptr;
  const Expression* receiver = nullptr;
  unsigned spanLength = 0U;
  /** Position in the walk, which orders calls with equal spans. */
  size_t order = 0U;
};

struct CallableCandidate {
  Value* value = nullptr;
  unsigned paramOffset = 0U;
};

auto expressionType(const AnalysisView& view, unsigned offset, const Expression* expr) -> Type*;

/** The types of a call's arguments, or nullopt when one is unknown (or, with \p rejectTypeNames,
 * names a class instead of a value). */
auto callArgumentTypes(const AnalysisView& view, unsigned offset, const FuncCall* call,
                       bool rejectTypeNames = false) -> std::optional<std::vector<Type*>> {
  std::vector<Type*> argTypes;
  for (Expression* arg : call->getArguments()) {
    Type* argType = expressionType(view, offset, arg);
    if (argType == nullptr || (rejectTypeNames && argType->is(BaseType::TY_CLASS))) {
      return std::nullopt;
    }
    argTypes.push_back(argType);
  }
  return argTypes;
}

auto receiverMatchesSelf(Type* receiverType, Type* selfType) -> bool {
  if (receiverType == nullptr || selfType == nullptr) {
    return false;
  }
  if (receiverType->is(BaseType::TY_UNION)) {
    return llvm::any_of(receiverType->getUnionMembers(), [selfType](Type* member) -> bool {
      return receiverMatchesSelf(member, selfType);
    });
  }
  return receiverType->isEqual(selfType) || pointee(receiverType)->isEqual(selfType) ||
         receiverType->isEqual(pointee(selfType));
}

/** Extract the base class name from a display name like "list<T>" or "list<int>" -> "list". */
[[nodiscard]] auto extractClassBaseName(const std::string& displayName) -> std::string {
  return displayName.substr(0, displayName.find('<'));
}

auto receiverMatchesStaticOwner(Type* receiverType, Type* ownerType, bool receiverIsTypeSymbol)
    -> bool {
  if (receiverType == nullptr || ownerType == nullptr || !receiverIsTypeSymbol) {
    return false;
  }
  receiverType = pointee(receiverType);
  ownerType = pointee(ownerType);
  std::string const receiverName = extractClassBaseName(receiverType->getDisplayName());
  return receiverType->isEqual(ownerType) ||
         (!receiverName.empty() &&
          receiverName == extractClassBaseName(ownerType->getDisplayName()));
}

auto collectCallableCandidates(SymbolTable* scope, const std::string& name, Type* receiverType,
                               bool receiverIsTypeSymbol, const std::vector<Type*>& typedArgs)
    -> std::vector<CallableCandidate> {
  std::vector<CallableCandidate> candidates;
  std::unordered_set<Value*> seen;
  for (SymbolTable* current = scope; current != nullptr; current = current->getParent()) {
    for (Value* sym : current->getSymbols()) {
      if (sym == nullptr || sym->getCategory() != ValueCategory::CALLABLE_SYMBOL ||
          sym->getName() != name || sym->getType() == nullptr ||
          !sym->getType()->is(BaseType::TY_FUNCTION) || !seen.insert(sym).second) {
        continue;
      }
      std::vector<Field*> fields = sym->getType()->getFields();
      unsigned paramOffset = 0U;
      if (receiverType == nullptr) {
        if (takesSelf(fields)) {
          continue;
        }
      } else if (sym->isStaticMethod()) {
        if (!receiverMatchesStaticOwner(receiverType, sym->getMemberDeclaredInClass(),
                                        receiverIsTypeSymbol)) {
          continue;
        }
      } else {
        if (!takesSelf(fields) || !receiverMatchesSelf(receiverType, fields[0]->type)) {
          continue;
        }
        paramOffset = 1U;
      }
      // A variadic parameter (`xs: T...`) takes any number of arguments, of its element type.
      bool const variadic = sym->getType()->isVariadic();
      if (typedArgs.size() > fields.size() - paramOffset && !sym->getType()->isVarArgs() &&
          !variadic) {
        continue;
      }
      bool matches = true;
      for (size_t i = 0; i < typedArgs.size() && matches; ++i) {
        if (paramOffset + i >= fields.size() - (variadic ? 1U : 0U)) {
          matches = sym->getType()->isVarArgs() || variadic;
          break;
        }
        Type* expected = fields[paramOffset + i]->type;
        // A class is passed by reference: `Point` and a pointer to it are the same argument.
        matches = expected == nullptr || typedArgs[i] == nullptr ||
                  pointee(expected)->isEqual(pointee(typedArgs[i])) ||
                  expected->is(BaseType::TY_GENERIC);
      }
      if (matches) {
        candidates.push_back(CallableCandidate{.value = sym, .paramOffset = paramOffset});
      }
    }
  }
  return candidates;
}

/** Instance methods named \p methodName that \p klass declares, when \p receiverType is that class
 * (for generic classes the base names are compared: "list<int>" matches "list<T>"). */
[[nodiscard]] auto collectClassMethodCandidates(const Class* klass, const std::string& methodName,
                                                Type* receiverType)
    -> std::vector<CallableCandidate> {
  std::vector<CallableCandidate> candidates;
  Type* const baseReceiver = pointee(receiverType);
  if (!baseReceiver->is(BaseType::TY_CLASS) ||
      extractClassBaseName(baseReceiver->getDisplayName()) != klass->getIdentifier()) {
    return candidates;
  }
  for (FuncDecl* method : klass->getMethods()) {
    Value* sym = method != nullptr && method->getName() == methodName ? method->getResolvedSymbol()
                                                                      : nullptr;
    if (sym != nullptr && sym->getType() != nullptr && sym->getType()->is(BaseType::TY_FUNCTION) &&
        takesSelf(sym->getType()->getFields())) {
      candidates.push_back(CallableCandidate{.value = sym, .paramOffset = 1U});
    }
  }
  return candidates;
}

/** Find method candidates for a receiver type by searching class ASTs: the file that declares the
 * type first, then every analyzed file (the type may come from an import). */
[[nodiscard]] auto findMethodCandidatesForReceiverType(AnalysisResult& result, Type* receiverType,
                                                       const std::string& methodName)
    -> std::vector<CallableCandidate> {
  std::vector<CallableCandidate> candidates;
  Type* const baseType = pointee(receiverType);
  if (baseType == nullptr ||
      (!baseType->is(BaseType::TY_CLASS) && !baseType->is(BaseType::TY_GENERIC))) {
    return candidates;
  }
  std::string const className = extractClassBaseName(baseType->getDisplayName());
  if (className.empty()) {
    return candidates;
  }
  std::vector<AnalysisView> views = collectAnalysisViews(result);
  if (!baseType->getDeclarationFilePath().empty()) {
    if (std::optional<AnalysisView> declView =
            findUsableAnalysisViewForPath(result, baseType->getDeclarationFilePath())) {
      views.insert(views.begin(), *declView);
    }
  }
  std::unordered_set<Value*> seen;
  for (const AnalysisView& view : views) {
    if (!isUsableAnalysis(view)) {
      continue;
    }
    if (const Class* klass = findTopLevelClass(view.ast, className)) {
      for (const CallableCandidate& candidate :
           collectClassMethodCandidates(klass, methodName, receiverType)) {
        if (seen.insert(candidate.value).second) {
          candidates.push_back(candidate);
        }
      }
    }
  }
  return candidates;
}

auto resolveMethodReturnType(const AnalysisView& view, unsigned offset, const FuncCall* call,
                             const Expression* receiver) -> Type* {
  Type* const receiverType = pointee(expressionType(view, offset, receiver));
  std::optional<std::vector<Type*>> argTypes = callArgumentTypes(view, offset, call, true);
  if (receiverType == nullptr || !argTypes) {
    return nullptr;
  }
  if (receiverType->is(BaseType::TY_PTR)) {
    argTypes->insert(argTypes->begin(), receiverType);
  }
  Value* method = scopeAt(view, offset)->lookupFunction(call->getName(), *argTypes);
  return method != nullptr && method->getType() != nullptr ? method->getType()->getReturnType()
                                                           : nullptr;
}

auto resolveSubscriptResultType(const AnalysisView& view, unsigned offset, Type* baseType,
                                Type* indexType) -> Type* {
  std::vector<Type*> indexArgs;
  if (indexType != nullptr) {
    indexArgs.push_back(indexType);
  }
  std::vector<CallableCandidate> candidates = collectCallableCandidates(
      scopeAt(view, offset), std::string{OperatorUtils::SUBSCRIPT_GET_NAME}, baseType, false,
      indexArgs);
  return candidates.empty() ? nullptr : candidates.front().value->getType()->getReturnType();
}

/** The type of \p expr as far as the typechecker recorded it, else looked up in the scope at
 * \p offset. */
auto expressionType(const AnalysisView& view, unsigned offset, const Expression* expr) -> Type* {
  if (expr == nullptr) {
    return nullptr;
  }
  SymbolTable* const root = view.rootScope;
  if (auto const* lit = llvm::dyn_cast<Literal>(expr)) {
    if (lit->getResolvedSymbol() != nullptr && lit->getResolvedSymbol()->getType() != nullptr) {
      return lit->getLspFlowSensitiveType() != nullptr ? lit->getLspFlowSensitiveType()
                                                       : lit->getResolvedSymbol()->getType();
    }
    switch (lit->getType()) {
    case TokenType::BOOL:
    case TokenType::BOOL_TYPE:
      return root->lookupType("bool");
    case TokenType::INTEGER:
    case TokenType::INT_TYPE:
      return root->lookupType("int");
    case TokenType::DOUBLE:
    case TokenType::FLOAT_TYPE:
      return root->lookupType("float");
    case TokenType::STRING_TYPE:
      return root->lookupType("cstr");
    case TokenType::STRING:
      return root->lookupType("str");
    case TokenType::IDENTIFIER: {
      Value* value = scopeAt(view, offset)->lookup(lit->getValue());
      return value != nullptr ? value->getType() : nullptr;
    }
    default:
      return nullptr;
    }
  }
  if (auto const* call = llvm::dyn_cast<FuncCall>(expr)) {
    std::optional<std::vector<Type*>> argTypes = callArgumentTypes(view, offset, call, true);
    Value* callee =
        argTypes ? scopeAt(view, offset)->lookupFunction(call->getName(), *argTypes) : nullptr;
    return callee != nullptr && callee->getType() != nullptr ? callee->getType()->getReturnType()
                                                             : nullptr;
  }
  if (auto const* dot = llvm::dyn_cast<DotOp>(expr)) {
    Type* baseType = expressionType(view, offset, dot->getLeft());
    if (baseType == nullptr) {
      return nullptr;
    }
    if (auto const* memberCall = llvm::dyn_cast_if_present<FuncCall>(dot->getRight())) {
      return resolveMethodReturnType(view, offset, memberCall, dot->getLeft());
    }
    auto const* rightLit = llvm::dyn_cast_if_present<Literal>(dot->getRight());
    return rightLit != nullptr && rightLit->getType() == TokenType::IDENTIFIER
               ? TypeUtils::findTypeInFields(pointee(baseType), rightLit->getValue())
               : nullptr;
  }
  if (auto const* callExpr = llvm::dyn_cast<CallExpr>(expr)) {
    Type* calleeType = expressionType(view, offset, callExpr->getCallee());
    return calleeType != nullptr && calleeType->is(BaseType::TY_FUNCTION)
               ? calleeType->getReturnType()
               : nullptr;
  }
  if (auto const* subscript = llvm::dyn_cast<SubscriptOp>(expr)) {
    Type* const baseType = pointee(expressionType(view, offset, subscript->getLeft()));
    if (baseType == nullptr) {
      return nullptr;
    }
    if (baseType->is(BaseType::TY_ARRAY) && baseType->getElementType() != nullptr) {
      return baseType->getElementType();
    }
    return resolveSubscriptResultType(view, offset, baseType,
                                      expressionType(view, offset, subscript->getIndex()));
  }
  if (auto const* unary = llvm::dyn_cast<UnaryOp>(expr)) {
    Type* operand = expressionType(view, offset, unary->getExpression());
    if (operand == nullptr) {
      return nullptr;
    }
    switch (unary->getOperator()) {
    case TokenType::MINUS:
      return operand->isOneOf(
                 {BaseType::TY_INT, BaseType::TY_FLOAT, BaseType::TY_FLOAT32, BaseType::TY_GENERIC})
                 ? operand
                 : nullptr;
    case TokenType::BANG:
    case TokenType::NOT:
      return root->lookupType("bool");
    case TokenType::STAR:
      return pointee(operand) != operand ? pointee(operand) : nullptr;
    default:
      return nullptr;
    }
  }
  if (auto const* match = llvm::dyn_cast<MatchExpr>(expr)) {
    return match->getResolvedType();
  }
  if (auto const* block = llvm::dyn_cast<BlockExpr>(expr)) {
    return block->getResolvedType();
  }
  if (auto const* tryExpr = llvm::dyn_cast<TryExpr>(expr)) {
    return tryExpr->getResolvedType();
  }
  if (auto const* sip = llvm::dyn_cast<StringInterpolation>(expr)) {
    return sip->getResolvedStrClassType() != nullptr ? sip->getResolvedStrClassType()
                                                     : root->lookupType("str");
  }
  if (auto const* list = llvm::dyn_cast<ListLiteral>(expr)) {
    return list->getResolvedType();
  }
  if (auto const* dict = llvm::dyn_cast<DictLiteral>(expr)) {
    return dict->getResolvedType();
  }
  if (auto const* tup = llvm::dyn_cast<TupleLiteral>(expr)) {
    return tup->getResolvedType();
  }
  return nullptr;
}

/** Calls \p onCall(call, receiver) for every call under \p node, where receiver is the left side
 * of `receiver.call(...)` (else null). Expressions that \p enter rejects are skipped with
 * everything inside them. */
template <typename Enter, typename OnCall>
void walkCalls(const AST* node, const Expression* receiver, const Enter& enter,
               const OnCall& onCall) {
  if (auto const* expr = llvm::dyn_cast<Expression>(node); expr != nullptr && !enter(expr)) {
    return;
  }
  if (auto const* call = llvm::dyn_cast<FuncCall>(node)) {
    onCall(call, receiver);
  }
  auto const* dot = llvm::dyn_cast<DotOp>(node);
  forEachAstChild(node, [&](const AST* child) -> void {
    walkCalls(child, dot != nullptr && child == dot->getRight() ? dot->getLeft() : nullptr, enter,
              onCall);
  });
}

/** The calls whose span contains the cursor (its end included), innermost first. */
auto findActiveCallSites(const AnalysisView& analysis, unsigned offset)
    -> std::vector<ActiveCallSite> {
  std::vector<ActiveCallSite> sites;
  if (!isUsableAnalysis(analysis)) {
    return sites;
  }
  auto spanLength = [&](const Expression* expr) -> std::optional<unsigned> {
    llvm::SMRange const span = expr->getSpan();
    unsigned const start = analysis.offsetOf(span.Start);
    unsigned const end = analysis.offsetOf(span.End);
    if (!span.isValid() || offset < start || offset > end) {
      return std::nullopt;
    }
    return end - start;
  };
  walkCalls(
      analysis.ast, nullptr,
      [&](const Expression* expr) -> bool { return spanLength(expr).has_value(); },
      [&](const FuncCall* call, const Expression* receiver) -> void {
        sites.push_back({.call = call,
                         .receiver = receiver,
                         .spanLength = *spanLength(call),
                         .order = sites.size()});
      });
  // Not stable_sort: libstdc++ 12's (the Linux builds) uses the deprecated get_temporary_buffer.
  std::ranges::sort(sites, {}, [](const ActiveCallSite& site) -> std::pair<unsigned, size_t> {
    return {site.spanLength, site.order};
  });
  return sites;
}

/** The innermost call whose span contains the cursor (its end included). */
auto findActiveCallSite(const AnalysisView& analysis, unsigned offset)
    -> std::optional<ActiveCallSite> {
  std::vector<ActiveCallSite> sites = findActiveCallSites(analysis, offset);
  return sites.empty() ? std::nullopt : std::optional(sites.front());
}

/** Index of the argument the cursor is in: the top-level commas between the call's `(` and it. */
auto activeParameterIndex(const AnalysisView& view, const FuncCall* call, unsigned offset)
    -> unsigned {
  llvm::StringRef const text = view.text();
  unsigned const scanEnd = std::min(offset, view.offsetOf(call->getSpan().End));
  size_t const openParen =
      text.find('(', view.offsetOf(call->getSpan().Start) + call->getName().size());
  if (openParen == llvm::StringRef::npos) {
    return 0U;
  }
  unsigned argIndex = 0U;
  int depth = 0;
  for (size_t i = openParen + 1U; i < scanEnd; ++i) {
    char const ch = text[i];
    if (ch == '(' || ch == '[' || ch == '{') {
      ++depth;
    } else if (ch == ')' || ch == ']' || ch == '}') {
      depth = std::max(depth - 1, 0);
    } else if (ch == ',' && depth == 0) {
      ++argIndex;
    }
  }
  return argIndex;
}

/** The type of the `receiver` in `receiver.call(...)` and whether it names a type (a static call).
 */
struct CallReceiver {
  Type* type = nullptr;
  bool isTypeSymbol = false;
};

auto callReceiver(const AnalysisView& view, unsigned offset, const Expression* receiver)
    -> CallReceiver {
  auto symbolIsType = [](const Value* symbol) -> bool {
    return symbol != nullptr && symbol->getCategory() == ValueCategory::TYPE_SYMBOL;
  };
  CallReceiver out{.type = expressionType(view, offset, receiver)};
  if (auto const* lit = llvm::dyn_cast_if_present<Literal>(receiver)) {
    out.isTypeSymbol = symbolIsType(lit->getResolvedSymbol()) ||
                       (lit->getType() == TokenType::IDENTIFIER &&
                        symbolIsType(scopeAt(view, offset)->lookup(lit->getValue())));
  } else if (auto const* dot = llvm::dyn_cast_if_present<DotOp>(receiver)) {
    auto const* rightLit = llvm::dyn_cast_if_present<Literal>(dot->getRight());
    out.isTypeSymbol = rightLit != nullptr && symbolIsType(rightLit->getResolvedSymbol());
  }
  return out;
}

/** The signatures \p site can be calling, with the cursor's argument active; none if unknown. */
auto signatureHelpForCall(AnalysisResult& result, const AnalysisView& analysis, unsigned offset,
                          const ActiveCallSite& site) -> std::optional<::lsp::SignatureHelp> {
  const std::string& name = site.call->getName();
  std::vector<Type*> argTypes;
  for (Expression* arg : site.call->getArguments()) {
    if (Type* argType = expressionType(analysis, offset, arg)) {
      argTypes.push_back(argType);
    }
  }
  CallReceiver const receiver = callReceiver(analysis, offset, site.receiver);
  SymbolTable* const scope = scopeAt(analysis, offset);
  std::vector<CallableCandidate> candidates =
      collectCallableCandidates(scope, name, receiver.type, receiver.isTypeSymbol, argTypes);
  // The arguments written so far may fit no overload yet (or be wrong): show every one then.
  if (candidates.empty() && !argTypes.empty()) {
    candidates = collectCallableCandidates(scope, name, receiver.type, receiver.isTypeSymbol, {});
  }
  // Methods of generic classes are not in the symbol table: look in the class's declaration.
  if (candidates.empty() && receiver.type != nullptr) {
    candidates = findMethodCandidatesForReceiverType(result, receiver.type, name);
  }
  // `Point(...)` calls the class's constructors.
  if (candidates.empty() && site.receiver == nullptr) {
    if (Value* named = scope->lookup(name);
        named != nullptr && named->getCategory() == ValueCategory::TYPE_SYMBOL) {
      candidates = findMethodCandidatesForReceiverType(result, named->getType(), "new");
    }
  }

  unsigned const activeParam = activeParameterIndex(analysis, site.call, offset);
  ::lsp::SignatureHelp help{
      .signatures = {},
      .activeSignature = ::lsp::Opt<unsigned>(0U),
      .activeParameter = ::lsp::Opt<unsigned>(activeParam),
  };
  for (const CallableCandidate& candidate : candidates) {
    Type* const fnType = candidate.value->getType();
    std::vector<Field*> fields = fnType->getFields();
    ::lsp::SignatureInformation sig;
    sig.label = name + "(";
    sig.parameters.emplace();
    for (size_t i = candidate.paramOffset; i < fields.size(); ++i) {
      if (fields[i] == nullptr) {
        continue;
      }
      std::string paramLabel =
          fields[i]->name + ": " + formatParameterTypeName(fnType, i, analysis.rootScope);
      sig.label += (sig.parameters->empty() ? "" : ", ") + paramLabel;
      ::lsp::ParameterInformation paramInfo;
      paramInfo.label = std::move(paramLabel);
      sig.parameters->push_back(std::move(paramInfo));
    }
    sig.label += ")";
    if (Type* returnType = fnType->getReturnType();
        returnType != nullptr && !returnType->is(BaseType::TY_VOID)) {
      sig.label += " -> " + formatTypeName(returnType, analysis.rootScope);
    }
    // Every argument from a variadic parameter's on is that parameter's.
    unsigned active = activeParam;
    if (fnType->isVariadic() && fields.size() > candidate.paramOffset) {
      active = std::min(active, static_cast<unsigned>(fields.size() - candidate.paramOffset - 1U));
    }
    sig.activeParameter = ::lsp::Opt<unsigned>(active);
    help.signatures.push_back(std::move(sig));
  }
  return help.signatures.empty() ? std::nullopt : std::optional(std::move(help));
}

auto buildSignatureHelp(AnalysisResult& result, const ::lsp::Position& position)
    -> std::optional<::lsp::SignatureHelp> {
  AnalysisView const analysis = makeAnalysisView(result);
  if (!isUsableAnalysis(analysis)) {
    return std::nullopt;
  }
  unsigned const offset = analysis.offsetAt(position);
  // A call nothing is known about (a class without a written constructor, an unresolved name)
  // yields to the call it is an argument of.
  for (const ActiveCallSite& site : findActiveCallSites(analysis, offset)) {
    if (auto help = signatureHelpForCall(result, analysis, offset, site)) {
      return help;
    }
  }
  return std::nullopt;
}

/** `: T` after the names of `let`/`var` declarations without a type annotation. */
auto appendVarTypeInlayHints(const AnalysisView& view, unsigned rangeStart, unsigned rangeEnd,
                             std::vector<::lsp::InlayHint>& hints) -> void {
  auto visit = [&](const AST* node) -> bool {
    auto const* varDecl = llvm::dyn_cast<VarDecl>(node);
    if (varDecl == nullptr || varDecl->getType() != nullptr) {
      return true;
    }
    std::vector<Literal*> const names = varDecl->getVarLiterals();
    for (size_t i = 0; i < names.size(); ++i) {
      Value* symbol = varDeclSymbol(varDecl, i, names.size());
      if (names[i] == nullptr || symbol == nullptr || symbol->getType() == nullptr ||
          !names[i]->getSpan().isValid()) {
        continue;
      }
      unsigned const end = view.offsetOf(names[i]->getSpan().End);
      if (end < rangeStart || end > rangeEnd) {
        continue;
      }
      ::lsp::Position const insertPos = view.range(names[i]->getSpan()).end;
      std::string typeText = ": " + formatTypeName(symbol->getType(), view.rootScope);
      ::lsp::InlayHint hint;
      hint.position = insertPos;
      hint.label = ::lsp::String(typeText);
      hint.kind = ::lsp::Opt<::lsp::InlayHintKindEnum>(::lsp::InlayHintKind::Type);
      hint.textEdits = ::lsp::Opt<::lsp::Array<::lsp::TextEdit>>({::lsp::TextEdit{
          .range = ::lsp::Range{.start = insertPos, .end = insertPos},
          .newText = std::move(typeText),
      }});
      hint.tooltip = ::lsp::Opt<::lsp::OneOf<::lsp::String, ::lsp::MarkupContent>>(
          ::lsp::String("Insert inferred type annotation"));
      hints.push_back(std::move(hint));
    }
    return true;
  };
  walkAst(view.ast, visit);
}

/** The one function a call's parameter-name hints describe, if it is unambiguous. */
auto calleeForParameterHints(const AnalysisView& view, const FuncCall* call,
                             const Expression* receiver) -> std::optional<CallableCandidate> {
  Value* resolvedSym = call->getResolvedSymbol();
  if (resolvedSym != nullptr && resolvedSym->getType() != nullptr &&
      resolvedSym->getType()->is(BaseType::TY_FUNCTION)) {
    bool const skipSelf = receiver != nullptr && takesSelf(resolvedSym->getType()->getFields());
    return CallableCandidate{.value = resolvedSym, .paramOffset = skipSelf ? 1U : 0U};
  }
  unsigned const callStart = view.offsetOf(call->getSpan().Start);
  std::optional<std::vector<Type*>> argTypes = callArgumentTypes(view, callStart, call);
  CallReceiver const callee = callReceiver(view, callStart, receiver);
  if (!argTypes || (receiver != nullptr && callee.type == nullptr)) {
    return std::nullopt;
  }
  std::vector<CallableCandidate> candidates = collectCallableCandidates(
      scopeAt(view, callStart), call->getName(), callee.type, callee.isTypeSymbol, *argTypes);
  // The candidate the typechecker resolved the call to, else the only one.
  auto resolved = llvm::find_if(candidates, [&](const CallableCandidate& candidate) -> bool {
    return candidate.value == resolvedSym;
  });
  if (resolved != candidates.end()) {
    return *resolved;
  }
  return candidates.size() == 1U ? std::optional(candidates.front()) : std::nullopt;
}

/** `name:` before the arguments of calls whose callee is known. */
auto appendCallParameterInlayHints(const AnalysisView& view, unsigned rangeStart, unsigned rangeEnd,
                                   std::vector<::lsp::InlayHint>& hints) -> void {
  auto hintCall = [&](const FuncCall* call, const Expression* receiver) -> void {
    std::optional<CallableCandidate> callee =
        call->getSpan().isValid() ? calleeForParameterHints(view, call, receiver) : std::nullopt;
    if (!callee) {
      return;
    }
    std::vector<Field*> fields = callee->value->getType()->getFields();
    std::vector<Expression*> const args = call->getArguments();
    for (size_t i = 0; i < args.size() && callee->paramOffset + i < fields.size(); ++i) {
      Field* field = fields[callee->paramOffset + i];
      llvm::SMRange const argSpan = args[i]->getSpan();
      if (field == nullptr || field->name.empty() || !argSpan.isValid()) {
        continue;
      }
      unsigned const argStart = view.offsetOf(argSpan.Start);
      if (argStart < rangeStart || argStart > rangeEnd) {
        continue;
      }
      ::lsp::InlayHint hint;
      hint.position = view.range(argSpan).start;
      hint.label = ::lsp::String(field->name + ":");
      hint.kind = ::lsp::Opt<::lsp::InlayHintKindEnum>(::lsp::InlayHintKind::Parameter);
      hints.push_back(std::move(hint));
    }
  };
  walkCalls(view.ast, nullptr, [](const Expression*) -> bool { return true; }, hintCall);
}

auto collectInlayHints(AnalysisResult& result, const ::lsp::Range& range)
    -> std::vector<::lsp::InlayHint> {
  std::vector<::lsp::InlayHint> hints;
  AnalysisView const view = makeAnalysisView(result);
  if (isUsableAnalysis(view)) {
    unsigned const rangeStart = view.offsetAt(range.start);
    unsigned const rangeEnd = view.offsetAt(range.end);
    appendVarTypeInlayHints(view, rangeStart, rangeEnd, hints);
    appendCallParameterInlayHints(view, rangeStart, rangeEnd, hints);
  }
  return hints;
}

/** The argument types of the call at the cursor when that call is `id` itself (`name(...)`, or
 * `base.name(...)` for a dotted identifier). */
auto resolveCallArgumentTypesAtCursor(const AnalysisView& analysis, unsigned offset,
                                      const IndexedSymbolOccurrence& id)
    -> std::optional<std::vector<Type*>> {
  std::optional<ActiveCallSite> activeCall = findActiveCallSite(analysis, offset);
  if (!activeCall || activeCall->call->getName() != id.name) {
    return std::nullopt;
  }
  auto const* receiverLit = llvm::dyn_cast_if_present<Literal>(activeCall->receiver);
  bool const receiverFits = id.dotBase.has_value()
                                ? receiverLit != nullptr &&
                                      receiverLit->getType() == TokenType::IDENTIFIER &&
                                      receiverLit->getValue() == *id.dotBase
                                : activeCall->receiver == nullptr;
  return receiverFits ? callArgumentTypes(analysis, offset, activeCall->call) : std::nullopt;
}

auto resolveImportedSymbol(AnalysisResult& result, const AnalysisView& analysis,
                           const std::string& modulePath, const std::string& symbolName,
                           unsigned offset, const IndexedSymbolOccurrence& id)
    -> std::optional<ResolvedSymbol> {
  std::optional<AnalysisView> target = findUsableAnalysisViewForPath(result, modulePath);
  if (!target) {
    return std::nullopt;
  }
  std::vector<Type*> const argTypes =
      resolveCallArgumentTypesAtCursor(analysis, offset, id).value_or(std::vector<Type*>{});
  Value* resolved = target->rootScope->lookupFunction(symbolName, argTypes);
  if (resolved == nullptr) {
    resolved = target->rootScope->lookup(symbolName);
  }
  if (resolved == nullptr) {
    return std::nullopt;
  }
  // A name the module re-exports (`export Name`) is declared where it was imported from.
  if (const auto& [sourcePath, sourceName] = resolved->getReExportSource();
      !sourcePath.empty() && normalizePath(sourcePath) != normalizePath(modulePath)) {
    if (std::optional<ResolvedSymbol> original =
            resolveImportedSymbol(result, analysis, sourcePath, sourceName, offset, id)) {
      return original;
    }
  }
  if (resolved->getCategory() == ValueCategory::MODULE_SYMBOL &&
      target->importedNameToSource != nullptr) {
    if (auto it = target->importedNameToSource->find(symbolName);
        it != target->importedNameToSource->end() &&
        normalizePath(it->second.first) != normalizePath(modulePath)) {
      if (std::optional<ResolvedSymbol> original =
              resolveImportedSymbol(result, analysis, it->second.first, it->second.second, offset,
                                    id)) {
        return original;
      }
    }
  }
  return ResolvedSymbol{.value = resolved, .owner = *target};
}

/** `__buffer<T>` dot calls (the buffer intrinsics) share semantics
 * with `export class list` in stdlib/base.les. */
auto findBuiltinBufferListMethodInStdlib(AnalysisResult& result, const std::string& methodName)
    -> std::optional<ResolvedSymbol> {
  for (const AnalysisView& view : collectAnalysisViews(result)) {
    if (!isUsableAnalysis(view) || !normalizePath(*view.mainFilePath).ends_with("base.les")) {
      continue;
    }
    const Class* listClass = findTopLevelClass(view.ast, "list");
    if (listClass == nullptr) {
      continue;
    }
    for (FuncDecl* method : listClass->getMethods()) {
      if (method != nullptr && method->getName() == methodName &&
          method->getResolvedSymbol() != nullptr) {
        return ResolvedSymbol{.value = method->getResolvedSymbol(), .owner = view};
      }
    }
  }
  return std::nullopt;
}

/** The method \p name of \p receiverType's class, found in the class's declaration (methods of
 * generic classes are not in the symbol table), owned by the analysis of the file declaring it. */
auto resolveMethodInClassAst(AnalysisResult& result, const AnalysisView& analysis,
                             Type* receiverType, const std::string& name)
    -> std::optional<ResolvedSymbol> {
  std::vector<CallableCandidate> candidates =
      findMethodCandidatesForReceiverType(result, receiverType, name);
  if (candidates.empty()) {
    return std::nullopt;
  }
  Value* const method = candidates.front().value;
  std::string const declPath = normalizePath(method->getDeclarationFilePath());
  for (const AnalysisView& view : collectAnalysisViews(result)) {
    if (isUsableAnalysis(view) && normalizePath(*view.mainFilePath) == declPath) {
      return ResolvedSymbol{.value = method, .owner = view};
    }
  }
  return ResolvedSymbol{.value = method, .owner = analysis};
}

auto resolveMethodSymbolAtCursor(AnalysisResult& result, const AnalysisView& analysis,
                                 unsigned offset, const IndexedSymbolOccurrence& id)
    -> std::optional<ResolvedSymbol> {
  std::optional<ActiveCallSite> activeCall = findActiveCallSite(analysis, offset);
  if (!activeCall || activeCall->receiver == nullptr || activeCall->call->getName() != id.name) {
    return std::nullopt;
  }
  if (auto const* receiverLit = llvm::dyn_cast<Literal>(activeCall->receiver);
      id.dotBase.has_value() && receiverLit != nullptr &&
      receiverLit->getType() == TokenType::IDENTIFIER && receiverLit->getValue() != *id.dotBase) {
    return std::nullopt;
  }
  std::optional<std::vector<Type*>> argTypes =
      callArgumentTypes(analysis, offset, activeCall->call);
  CallReceiver const receiver = callReceiver(analysis, offset, activeCall->receiver);
  if (!argTypes || receiver.type == nullptr) {
    return std::nullopt;
  }
  for (const AnalysisView& candidateAnalysis : collectAnalysisViews(result)) {
    if (!isUsableAnalysis(candidateAnalysis)) {
      continue;
    }
    std::vector<CallableCandidate> candidates = collectCallableCandidates(
        candidateAnalysis.rootScope, id.name, receiver.type, receiver.isTypeSymbol, *argTypes);
    if (!candidates.empty()) {
      return ResolvedSymbol{.value = candidates.front().value, .owner = candidateAnalysis};
    }
  }
  if (std::optional<ResolvedSymbol> method =
          resolveMethodInClassAst(result, analysis, receiver.type, id.name)) {
    return method;
  }
  if (pointee(receiver.type)->is(BaseType::TY_ARRAY) &&
      OperatorUtils::isBuiltinListMethodName(id.name)) {
    return findBuiltinBufferListMethodInStdlib(result, id.name);
  }
  return std::nullopt;
}

/** Try to resolve a method symbol directly from the class AST using the declaration identity.
 * This is a fallback when resolveSymbolByDeclarationIdentity fails to find the symbol
 * by walking the AST (e.g., for imported module methods). */
[[nodiscard]] auto tryResolveMethodFromClassAst(AnalysisResult& result,
                                                const IndexedDeclarationIdentity& declaration,
                                                const std::string& methodName)
    -> std::optional<ResolvedSymbol> {
  std::optional<AnalysisView> view = findUsableAnalysisViewForPath(result, declaration.filePath);
  if (!view) {
    return std::nullopt;
  }
  auto methodOf = [&](const auto* nominal) -> Value* {
    if (nominal != nullptr) {
      for (FuncDecl* method : nominal->getMethods()) {
        if (method != nullptr && method->getName() == methodName &&
            smRangesEqual(view->sourceMgr, view->bufferId, method->getNameSpan(),
                          declaration.span) &&
            method->getResolvedSymbol() != nullptr) {
          return method->getResolvedSymbol();
        }
      }
    }
    return nullptr;
  };
  for (Statement* stmt : view->ast->getChildren()) {
    Value* sym = methodOf(llvm::dyn_cast_if_present<Class>(stmt));
    if (sym == nullptr) {
      sym = methodOf(llvm::dyn_cast_if_present<Enum>(stmt));
    }
    if (sym != nullptr) {
      return ResolvedSymbol{.value = sym, .owner = *view};
    }
  }
  return std::nullopt;
}

/** The symbol the identifier \p id (an indexed occurrence in \p analysis, at \p offset) refers to,
 * with the analysis of the file that owns it. */
auto resolveCanonicalSymbolAtCursor(AnalysisResult& result, const AnalysisView& analysis,
                                    unsigned offset, const IndexedSymbolOccurrence& id)
    -> std::optional<ResolvedSymbol> {
  if (!isUsableAnalysis(analysis)) {
    return std::nullopt;
  }
  if (id.dotBase.has_value()) {
    if (std::optional<std::string> modulePath =
            findModuleImportPathByAlias(analysis, *id.dotBase)) {
      if (std::optional<ResolvedSymbol> imported =
              resolveImportedSymbol(result, analysis, *modulePath, id.name, offset, id)) {
        return imported;
      }
    }
  }
  if (std::optional<ResolvedSymbol> method =
          resolveMethodSymbolAtCursor(result, analysis, offset, id)) {
    return method;
  }
  // When there is no call site to resolve the method from, look the receiver variable up in scope
  // and search its class's declaration.
  if (id.dotBase.has_value()) {
    Value* receiverValue = lookupValueForHover(analysis, offset, *id.dotBase, false);
    if (receiverValue != nullptr && receiverValue->getType() != nullptr) {
      if (std::optional<ResolvedSymbol> method =
              resolveMethodInClassAst(result, analysis, receiverValue->getType(), id.name)) {
        return method;
      }
    }
  }

  Value* local = lookupValueForHover(analysis, offset, id.name, id.isTypePosition);
  // The module and exported name a `from ... import` binds this name to.
  const ImportedNameSourceMap::mapped_type* importedSource = nullptr;
  if (!id.dotBase.has_value() && analysis.importedNameToSource != nullptr) {
    if (auto it = analysis.importedNameToSource->find(id.name);
        it != analysis.importedNameToSource->end()) {
      importedSource = &it->second;
    }
  }
  auto resolveImported = [&]() -> std::optional<ResolvedSymbol> {
    return resolveImportedSymbol(result, analysis, importedSource->first, importedSource->second,
                                 offset, id);
  };
  if (local != nullptr && importedSource != nullptr) {
    std::string const importedDeclPath = normalizePath(importedSource->first);
    if (!importedDeclPath.empty() &&
        normalizePath(local->getDeclarationFilePath()) == importedDeclPath) {
      if (std::optional<ResolvedSymbol> imported = resolveImported()) {
        return imported;
      }
    }
  }
  if (local != nullptr && local->getType() != nullptr &&
      !local->getType()->is(BaseType::TY_IMPORT)) {
    return ResolvedSymbol{.value = local, .owner = analysis};
  }

  if (const IndexedSymbolOccurrence* occurrence = findIndexedSymbolOccurrenceAt(analysis, offset);
      occurrence != nullptr && occurrence->declaration.has_value()) {
    if (occurrence->isMemberAccess && occurrence->fallbackTokenKind == IndexedTokenKind::Method) {
      if (std::optional<ResolvedSymbol> method =
              tryResolveMethodFromClassAst(result, *occurrence->declaration, id.name)) {
        return method;
      }
    }
    if (std::optional<ResolvedSymbol> resolved =
            resolveSymbolByDeclarationIdentity(result, *occurrence->declaration)) {
      return resolved;
    }
  }
  if (importedSource != nullptr) {
    if (std::optional<ResolvedSymbol> imported = resolveImported()) {
      return imported;
    }
  }
  if (local != nullptr && local->getCategory() != ValueCategory::MODULE_SYMBOL) {
    return ResolvedSymbol{.value = local, .owner = analysis};
  }
  return std::nullopt;
}

auto symbolIdentityForResolved(AnalysisResult& result, const ResolvedSymbol& resolved)
    -> std::optional<SymbolIdentity> {
  if (!isUsableAnalysis(resolved.owner) || !resolved.value->getDeclarationSpan().isValid()) {
    return std::nullopt;
  }
  std::optional<::lsp::Range> declRange =
      lspRangeForValueDeclaration(result, resolved.value, resolved.owner);
  if (!declRange) {
    return std::nullopt;
  }
  return SymbolIdentity{
      .path = normalizePath(declarationPath(resolved.value, resolved.owner)),
      .range = *declRange,
      .name = resolved.value->getName(),
  };
}

auto symbolIdentityForIndexedDeclaration(AnalysisResult& result,
                                         const IndexedDeclarationIdentity& declaration,
                                         const std::string& name) -> std::optional<SymbolIdentity> {
  std::optional<::lsp::Location> location = locationForIndexedDeclaration(result, declaration);
  if (!location) {
    return std::nullopt;
  }
  return SymbolIdentity{
      .path = normalizePath(declaration.filePath),
      .range = location->range,
      .name = name,
  };
}

namespace semantic_token_modifier {
constexpr unsigned DECLARATION = 1U << 0U;
constexpr unsigned DEFAULT_LIBRARY = 1U << 1U;
constexpr unsigned STATIC = 1U << 2U;
} // namespace semantic_token_modifier

/** One semantic token; ordered by position, as the LSP's delta encoding needs. */
struct RawSemanticToken {
  unsigned line = 0U;
  unsigned startChar = 0U;
  unsigned length = 0U;
  /** An IndexedTokenKind: its values are the indices of the advertised legend's token types. */
  unsigned typeIndex = 0U;
  unsigned modifiers = 0U;

  auto operator<=>(const RawSemanticToken&) const = default;
};

/** \p modifiers plus those of the symbol an occurrence at \p occurrenceRange of the file
 * \p currentPath resolved to. */
auto semanticTokenModifiers(AnalysisResult& result, const ResolvedSymbol& resolved,
                            const std::string& currentPath, const ::lsp::Range& occurrenceRange,
                            unsigned modifiers) -> unsigned {
  Value* const value = resolved.value;
  std::string const declPath = declarationPath(value, resolved.owner);
  if (value->getDeclarationSpan().isValid() && !declPath.empty() &&
      normalizePath(declPath) == currentPath) {
    if (std::optional<::lsp::Range> declRange =
            lspRangeForValueDeclaration(result, value, resolved.owner);
        declRange && rangeEquals(*declRange, occurrenceRange)) {
      modifiers |= semantic_token_modifier::DECLARATION;
    }
  }
  if (value->getType() != nullptr &&
      value->getType()->isOneOf({BaseType::TY_INT, BaseType::TY_FLOAT, BaseType::TY_FLOAT32,
                                 BaseType::TY_STRING, BaseType::TY_BOOL, BaseType::TY_VOID})) {
    modifiers |= semantic_token_modifier::DEFAULT_LIBRARY;
  }
  Type* const declClass = value->getMemberDeclaredInClass();
  if (value->isStaticMethod() ||
      (declClass != nullptr &&
       TypeUtils::findStaticFieldInClass(declClass, value->getName()) != nullptr)) {
    modifiers |= semantic_token_modifier::STATIC;
  }
  return modifiers;
}

auto collectSemanticTokens(AnalysisResult& result) -> std::vector<std::uint32_t> {
  AnalysisView const analysis = makeAnalysisView(result);
  if (!isUsableAnalysis(analysis)) {
    return {};
  }
  llvm::SourceMgr* srcMgr = analysis.sourceMgr;
  llvm::StringRef const text = analysis.text();
  std::string const currentPath = normalizePath(result.mainFilePath);
  std::vector<RawSemanticToken> rawTokens;
  auto appendToken = [&](llvm::SMRange span, IndexedTokenKind kind, unsigned modifiers) -> void {
    auto [line, startCol] = srcMgr->getLineAndColumn(span.Start, analysis.bufferId);
    auto [endLine, endCol] = srcMgr->getLineAndColumn(span.End, analysis.bufferId);
    size_t const startOffset = analysis.offsetOf(span.Start);
    size_t lengthBytes = 0U;
    if (endLine == line && endCol >= startCol) {
      lengthBytes = endCol - startCol;
    } else {
      // A token cannot span lines: end it at the end of its first line.
      size_t const lineEnd = std::min(text.find('\n', startOffset), text.size());
      lengthBytes = lineEnd > startOffset ? lineEnd - startOffset : 0U;
    }
    if (lengthBytes != 0U) {
      size_t const bytesBefore = startCol > 0U ? startCol - 1U : 0U;
      rawTokens.push_back(RawSemanticToken{
          .line = line > 0U ? line - 1U : 0U,
          .startChar =
              PositionEncoding::unitsIn(text.slice(startOffset - bytesBefore, startOffset)),
          .length = PositionEncoding::unitsIn(text.substr(startOffset, lengthBytes)),
          .typeIndex = static_cast<unsigned>(kind),
          .modifiers = modifiers,
      });
    }
  };

  for (const IndexedSymbolOccurrence& occurrence : analysis.index->symbolOccurrences) {
    llvm::SMRange const highlightSpan = occurrence.semanticHighlightSpan.value_or(occurrence.span);
    if (!occurrence.span.isValid() || !highlightSpan.isValid() ||
        (!occurrence.isTypePosition && !occurrence.isMemberAccess &&
         !occurrence.dotBase.has_value() && occurrence.name == "self")) {
      continue;
    }
    if (std::optional<ResolvedSymbol> resolved = resolveCanonicalSymbolAtCursor(
            result, analysis, analysis.offsetOf(occurrence.span.Start), occurrence)) {
      appendToken(highlightSpan,
                  indexedTokenKindFromResolvedSymbol(resolved->value, occurrence.isTypePosition,
                                                     occurrence.isMemberAccess,
                                                     IndexedTokenKind::Variable),
                  semanticTokenModifiers(result, *resolved, currentPath,
                                         analysis.range(occurrence.span), occurrence.modifiers));
    } else if (occurrence.fallbackTokenKind.has_value()) {
      appendToken(highlightSpan, *occurrence.fallbackTokenKind, occurrence.modifiers);
    }
  }

  std::ranges::sort(rawTokens);
  rawTokens.erase(std::ranges::unique(rawTokens).begin(), rawTokens.end());

  std::vector<std::uint32_t> data;
  data.reserve(rawTokens.size() * 5U);
  unsigned prevLine = 0U;
  unsigned prevChar = 0U;
  for (const RawSemanticToken& token : rawTokens) {
    bool const newLine = token.line > prevLine;
    data.insert(data.end(), {newLine ? token.line - prevLine : 0U,
                             newLine ? token.startChar : token.startChar - prevChar, token.length,
                             token.typeIndex, token.modifiers});
    prevLine = token.line;
    prevChar = token.startChar;
  }
  return data;
}

auto collectReferences(AnalysisResult& result, const ::lsp::Position& position,
                       bool includeDeclaration) -> std::vector<::lsp::Location> {
  std::vector<::lsp::Location> locations;
  AnalysisView const mainAnalysis = makeAnalysisView(result);
  if (!isUsableAnalysis(mainAnalysis)) {
    return locations;
  }
  unsigned const offset = mainAnalysis.offsetAt(position);
  const IndexedSymbolOccurrence* target = findIndexedSymbolOccurrenceAt(mainAnalysis, offset);
  if (target == nullptr) {
    return locations;
  }
  // What an occurrence refers to: its resolved symbol's declaration, else the indexed one.
  auto identityOf = [&](const std::optional<ResolvedSymbol>& resolved,
                        const IndexedSymbolOccurrence& occurrence,
                        bool alsoWhenResolved) -> std::optional<SymbolIdentity> {
    std::optional<SymbolIdentity> identity;
    if (resolved) {
      identity = symbolIdentityForResolved(result, *resolved);
    }
    if (!identity && (alsoWhenResolved || !resolved) && occurrence.declaration.has_value()) {
      identity =
          symbolIdentityForIndexedDeclaration(result, *occurrence.declaration, occurrence.name);
    }
    return identity;
  };
  std::optional<ResolvedSymbol> targetResolved =
      resolveCanonicalSymbolAtCursor(result, mainAnalysis, offset, *target);
  std::optional<SymbolIdentity> const targetIdentity = identityOf(targetResolved, *target, true);
  if (!targetIdentity) {
    return locations;
  }

  std::unordered_set<std::string> seen;
  bool const includeWorkspace = targetResolved && targetResolved->value->isExported();
  for (const AnalysisView& analysis :
       collectReferenceAnalysisViews(result, includeWorkspace, targetIdentity->name)) {
    if (analysis.index == nullptr) {
      continue;
    }
    ::lsp::DocumentUri const uri = uriFromPath(*analysis.mainFilePath);
    for (const IndexedSymbolOccurrence& occurrence : analysis.index->symbolOccurrences) {
      std::optional<ResolvedSymbol> resolved = resolveCanonicalSymbolAtCursor(
          result, analysis, analysis.offsetOf(occurrence.span.Start), occurrence);
      if (!resolved) {
        resolved = resolveCanonicalSymbolAtCursor(
            result, analysis, analysis.offsetOf(occurrence.span.End), occurrence);
      }
      std::optional<SymbolIdentity> const identity = identityOf(resolved, occurrence, false);
      ::lsp::Range const range = analysis.range(occurrence.span);
      if (!identity || identity->path != targetIdentity->path ||
          identity->name != targetIdentity->name ||
          !rangeEquals(identity->range, targetIdentity->range) ||
          (!includeDeclaration && rangeEquals(range, targetIdentity->range))) {
        continue;
      }
      std::string const key = uri.toString() + ":" + std::to_string(range.start.line) + ":" +
                              std::to_string(range.start.character) + ":" +
                              std::to_string(range.end.line) + ":" +
                              std::to_string(range.end.character);
      if (seen.insert(key).second) {
        locations.push_back(::lsp::Location{.uri = uri, .range = range});
      }
    }
  }
  return locations;
}

/** Parser records FuncDecl span only through the return type; outline should cover the whole
 * function. */
auto funcDeclFullSpan(const FuncDecl* func) -> llvm::SMRange {
  llvm::SMRange const sig = func->getSpan();
  if (func->getBody() != nullptr && func->getBody()->getSpan().isValid()) {
    return llvm::SMRange{sig.Start, func->getBody()->getSpan().End};
  }
  return sig;
}

auto collectDocumentSymbols(AnalysisResult& result) -> std::vector<::lsp::DocumentSymbol> {
  std::vector<::lsp::DocumentSymbol> symbols;
  AnalysisView const view = makeAnalysisView(result);
  if (view.sourceMgr == nullptr || view.ast == nullptr) {
    return symbols;
  }
  auto before = [](const ::lsp::Position& lhs, const ::lsp::Position& rhs) -> bool {
    return lhs.line < rhs.line || (lhs.line == rhs.line && lhs.character < rhs.character);
  };
  auto symbolFor = [&](std::string name, ::lsp::SymbolKind kind, llvm::SMRange span,
                       llvm::SMRange nameSpan,
                       const std::optional<std::string>& detail = {}) -> ::lsp::DocumentSymbol {
    ::lsp::DocumentSymbol symbol{
        .name = std::move(name),
        .kind = kind,
        .range = view.range(span),
        .selectionRange = view.range(nameSpan),
    };
    // A symbol's range must contain its selection range (the name).
    if (before(symbol.selectionRange.start, symbol.range.start)) {
      symbol.range.start = symbol.selectionRange.start;
    }
    if (before(symbol.range.end, symbol.selectionRange.end)) {
      symbol.range.end = symbol.selectionRange.end;
    }
    if (detail && !detail->empty()) {
      symbol.detail = *detail;
    }
    return symbol;
  };
  auto typeDetail = [&](Type* type) -> std::optional<std::string> {
    return formatTypeName(type, view.rootScope);
  };
  auto withStatic = [](std::optional<std::string> detail,
                       bool isStatic) -> std::optional<std::string> {
    if (!isStatic) {
      return detail;
    }
    return detail && !detail->empty() ? *detail + " (static)" : "static";
  };
  // A function's detail is its return type.
  auto funcSymbol = [&](const auto* func, ::lsp::SymbolKind kind, llvm::SMRange span,
                        bool isStatic) -> ::lsp::DocumentSymbol {
    auto spell = OperatorUtils::surfaceSpellingForMangledOperator(func->getName());
    Value* value = func->getResolvedSymbol();
    Type* returnType = value != nullptr && value->getType() != nullptr
                           ? value->getType()->getReturnType()
                           : nullptr;
    return symbolFor(
        spell ? std::string(*spell) : func->getName(), kind, span, func->getNameSpan(),
        withStatic(returnType != nullptr ? typeDetail(returnType) : std::nullopt, isStatic));
  };

  for (Statement* stmt : view.ast->getChildren()) {
    if (auto* varDecl = llvm::dyn_cast_if_present<VarDecl>(stmt)) {
      std::vector<Literal*> const names = varDecl->getVarLiterals();
      for (size_t i = 0; i < names.size(); ++i) {
        if (names[i] == nullptr) {
          continue;
        }
        Value* value = varDeclSymbol(varDecl, i, names.size());
        symbols.push_back(symbolFor(
            names[i]->getValue(), ::lsp::SymbolKind::Variable, varDecl->getSpan(),
            names[i]->getSpan(), value != nullptr ? typeDetail(value->getType()) : std::nullopt));
      }
    } else if (auto* func = llvm::dyn_cast_if_present<FuncDecl>(stmt)) {
      symbols.push_back(
          funcSymbol(func, ::lsp::SymbolKind::Function, funcDeclFullSpan(func), false));
    } else if (auto* ext = llvm::dyn_cast_if_present<ExternFuncDecl>(stmt)) {
      symbols.push_back(funcSymbol(ext, ::lsp::SymbolKind::Function, ext->getSpan(), false));
    } else if (auto* enumNode = llvm::dyn_cast_if_present<Enum>(stmt)) {
      ::lsp::DocumentSymbol symbol = symbolFor(enumNode->getIdentifier(), ::lsp::SymbolKind::Enum,
                                               enumNode->getSpan(), enumNode->getNameSpan());
      symbol.children.emplace();
      for (const NamedSpan& valueDecl : getEnumValueDecls(enumNode)) {
        symbol.children->push_back(symbolFor(valueDecl.name, ::lsp::SymbolKind::EnumMember,
                                             valueDecl.span, valueDecl.span));
      }
      symbols.push_back(std::move(symbol));
    } else if (auto* klass = llvm::dyn_cast_if_present<Class>(stmt)) {
      ::lsp::DocumentSymbol symbol = symbolFor(klass->getIdentifier(), ::lsp::SymbolKind::Class,
                                               klass->getSpan(), klass->getNameSpan());
      symbol.children.emplace();
      for (VarDecl* field : klass->getFields()) {
        Value* value = field->getResolvedSymbol();
        symbol.children->push_back(
            symbolFor(field->getIdentifier()->getValue(), ::lsp::SymbolKind::Field,
                      field->getSpan(), field->getIdentifier()->getSpan(),
                      withStatic(value != nullptr ? typeDetail(value->getType()) : std::nullopt,
                                 field->getIsStatic())));
      }
      for (FuncDecl* method : klass->getMethods()) {
        symbol.children->push_back(funcSymbol(method, ::lsp::SymbolKind::Method,
                                              funcDeclFullSpan(method), method->getIsStatic()));
      }
      symbols.push_back(std::move(symbol));
    } else if (auto* extension = llvm::dyn_cast_if_present<Extension>(stmt)) {
      // `extension int { ... }`: its methods under the type's name.
      ::lsp::DocumentSymbol symbol =
          symbolFor("extension " + extension->getTarget()->getName(), ::lsp::SymbolKind::Namespace,
                    extension->getSpan(), extension->getTarget()->getSpan());
      symbol.children.emplace();
      for (FuncDecl* method : extension->getMethods()) {
        symbol.children->push_back(funcSymbol(method, ::lsp::SymbolKind::Method,
                                              funcDeclFullSpan(method), method->getIsStatic()));
      }
      symbols.push_back(std::move(symbol));
    }
  }
  return symbols;
}

/** When the receiver is a class union and multiple methods match, return every definition. */
auto tryResolveUnionMultiMethodDefinitionLocations(AnalysisResult& result,
                                                   const ::lsp::Position& position)
    -> std::vector<::lsp::Location> {
  AnalysisView const analysis = makeAnalysisView(result);
  if (!isUsableAnalysis(analysis)) {
    return {};
  }
  unsigned const offset = analysis.offsetAt(position);
  const IndexedSymbolOccurrence* id = findIndexedSymbolOccurrenceAt(analysis, offset);
  std::optional<ActiveCallSite> activeCall = findActiveCallSite(analysis, offset);
  if (id == nullptr || !activeCall || activeCall->receiver == nullptr ||
      activeCall->call->getName() != id->name) {
    return {};
  }
  std::optional<std::vector<Type*>> argTypes =
      callArgumentTypes(analysis, offset, activeCall->call);
  if (!argTypes) {
    return {};
  }
  CallReceiver receiver = callReceiver(analysis, offset, activeCall->receiver);
  // Prefer the flow-narrowed type of the receiver when the receiver is that one identifier.
  if (llvm::SMRange const receiverSpan = activeCall->receiver->getSpan(); receiverSpan.isValid()) {
    unsigned const recvStart = analysis.offsetOf(receiverSpan.Start);
    if (const IndexedSymbolOccurrence* recvOcc = findIndexedSymbolOccurrenceAt(analysis, recvStart);
        recvOcc != nullptr && recvOcc->flowSensitiveType != nullptr &&
        analysis.offsetOf(recvOcc->span.Start) >= recvStart &&
        analysis.offsetOf(recvOcc->span.End) <= analysis.offsetOf(receiverSpan.End)) {
      receiver.type = recvOcc->flowSensitiveType;
    }
  }
  if (receiver.type == nullptr || !receiver.type->is(BaseType::TY_UNION)) {
    return {};
  }
  std::vector<::lsp::Location> out;
  size_t candidateCount = 0U;
  std::unordered_set<std::string> seen;
  for (const AnalysisView& candidateAnalysis : collectAnalysisViews(result)) {
    if (!isUsableAnalysis(candidateAnalysis)) {
      continue;
    }
    for (const CallableCandidate& candidate :
         collectCallableCandidates(candidateAnalysis.rootScope, id->name, receiver.type,
                                   receiver.isTypeSymbol, *argTypes)) {
      ++candidateCount;
      std::string const declPath = declarationPath(candidate.value, candidateAnalysis);
      std::optional<::lsp::Range> range =
          lspRangeForValueDeclaration(result, candidate.value, candidateAnalysis);
      if (declPath.empty() || !range) {
        continue;
      }
      std::string key = normalizePath(declPath) + "#" + std::to_string(range->start.line) + ":" +
                        std::to_string(range->start.character);
      if (seen.insert(std::move(key)).second) {
        out.push_back(::lsp::Location{.uri = uriFromPath(declPath), .range = *range});
      }
    }
  }
  return candidateCount > 1U ? out : std::vector<::lsp::Location>{};
}

/** Resolve definition location using compiler metadata from Value. */
auto tryResolveDefinitionLocation(AnalysisResult& result, const ::lsp::Position& position)
    -> std::optional<::lsp::Location> {
  AnalysisView const analysis = makeAnalysisView(result);
  if (analysis.sourceMgr == nullptr || analysis.ast == nullptr) {
    return std::nullopt;
  }
  unsigned const offset = analysis.offsetAt(position);
  const IndexedSymbolOccurrence* id = findIndexedSymbolOccurrenceAt(analysis, offset);
  if (id == nullptr) {
    return std::nullopt;
  }
  std::optional<ResolvedSymbol> resolved =
      resolveCanonicalSymbolAtCursor(result, analysis, offset, *id);
  if (resolved) {
    if (std::optional<::lsp::Location> location =
            declarationLocation(result, resolved->value, resolved->owner)) {
      return location;
    }
  }
  if (id->declaration.has_value()) {
    if (std::optional<::lsp::Location> location =
            locationForIndexedDeclaration(result, *id->declaration)) {
      return location;
    }
  }
  // A module alias has no declaration span: go to the top of the module's file.
  if (resolved && !resolved->value->getDeclarationSpan().isValid() && !id->dotBase) {
    if (std::optional<std::string> modulePath = findModuleImportPathByAlias(analysis, id->name)) {
      std::optional<AnalysisView> imported = findAnalysisViewForPath(result, *modulePath);
      return ::lsp::Location{
          .uri = uriFromPath(imported ? *imported->mainFilePath : *modulePath),
          .range = ::lsp::Range{},
      };
    }
  }
  return std::nullopt;
}

auto tryResolveDeclarationLocation(AnalysisResult& result, const ::lsp::Position& position)
    -> std::optional<::lsp::Location> {
  AnalysisView const analysis = makeAnalysisView(result);
  if (analysis.sourceMgr == nullptr || analysis.ast == nullptr) {
    return std::nullopt;
  }
  const IndexedSymbolOccurrence* id =
      findIndexedSymbolOccurrenceAt(analysis, analysis.offsetAt(position));
  if (id == nullptr) {
    return std::nullopt;
  }
  // The import that binds the name (or the module alias before the dot) in this file.
  std::optional<::lsp::Location> localImport =
      id->dotBase ? findLocalImportBindingLocation(analysis, *id->dotBase, true)
                  : findLocalImportBindingLocation(analysis, id->name, false);
  if (!localImport && !id->dotBase) {
    localImport = findLocalImportBindingLocation(analysis, id->name, true);
  }
  return localImport ? localImport : tryResolveDefinitionLocation(result, position);
}

auto buildHover(AnalysisResult& result, const ::lsp::Position& position)
    -> ::lsp::TextDocument_HoverResult {
  AnalysisView const analysis = makeAnalysisView(result);
  if (analysis.ast == nullptr) {
    return {};
  }
  unsigned const offset = analysis.offsetAt(position);
  const IndexedSymbolOccurrence* id = findIndexedSymbolOccurrenceAt(analysis, offset);
  if (id == nullptr) {
    return {};
  }
  auto hover = [&](std::string markdown) -> ::lsp::TextDocument_HoverResult {
    ::lsp::Hover out;
    out.contents = ::lsp::MarkupContent{
        .kind = ::lsp::MarkupKindEnum(::lsp::MarkupKind::Markdown),
        .value = std::move(markdown),
    };
    // The identifier's range, so the client does not show the symbol twice.
    out.range = analysis.range(id->span);
    return {std::move(out)};
  };
  if (integerLiteralHasExplicitRadix(id->name)) {
    if (auto dec = parseLesmaIntegerLiteral(id->name)) {
      return hover("**Decimal:** `" + std::to_string(*dec) + "`\n\nType: `int`");
    }
  }
  std::optional<ResolvedSymbol> resolved =
      resolveCanonicalSymbolAtCursor(result, analysis, offset, *id);
  if (resolved && resolved->value->getType() != nullptr) {
    std::string text =
        formatHoverContent(resolved->value, resolved->owner.rootScope, id->flowSensitiveType);
    if (std::string doc =
            documentationCommentAboveDeclaration(result, resolved->value, resolved->owner);
        !doc.empty()) {
      text += "\n\n---\n\n" + doc;
    }
    return hover(std::move(text));
  }
  if (id->resolvedType != nullptr) {
    Type* const type = id->flowSensitiveType != nullptr ? id->flowSensitiveType : id->resolvedType;
    return hover("`" + id->name + "`: `" + formatTypeName(type, analysis.rootScope) + "`");
  }
  if (!id->isTypePosition) {
    return {};
  }
  if (isBuiltinTypeName(id->name)) {
    return hover("built-in type `" + id->name + "`");
  }
  auto declaresGeneric = [&](const auto* decl) -> bool {
    return decl != nullptr && llvm::is_contained(decl->getGenericParams(), id->name);
  };
  auto inGenericScope = [&](const InnermostFunc& context) -> bool {
    return declaresGeneric(context.func) || declaresGeneric(context.enclosingClass) ||
           declaresGeneric(context.enclosingEnum);
  };
  if (inGenericScope(findFuncWithCursorInSignature(analysis, offset)) ||
      inGenericScope(findInnermostFuncContaining(analysis, offset))) {
    return hover("generic type parameter `" + id->name + "`");
  }
  return {};
}

/** Registers handlers of requests about an open document: \p fn(result, params) gets the
 * document's analysis; a document that is not open gets the request's empty (null) result. */
struct DocumentRequests {
  ::lsp::MessageHandler& messageHandler;
  const DocumentStore& docStore;
  AnalysisCache& analysisCache;

  template <typename Request, typename Fn>
  auto on(Fn fn) -> void {
    messageHandler.add<Request>(
        [this, fn](const typename Request::Params& params) -> typename Request::Result {
          const ::lsp::DocumentUri& uri = params.textDocument.uri;
          std::optional<DocumentStore::Document> doc = docStore.getDocument(uri);
          if (!doc) {
            return {};
          }
          return fn(analysisCache.getOrAnalyze(uri, docStore, doc->text, doc->version), params);
        });
  }
};

auto serverCapabilities(::lsp::PositionEncodingKind positionEncoding) -> ::lsp::ServerCapabilities {
  ::lsp::ServerCapabilities caps;
  caps.positionEncoding = positionEncoding;
  caps.textDocumentSync = ::lsp::TextDocumentSyncOptions{
      .openClose = true, .change = ::lsp::TextDocumentSyncKind::Full};
  caps.hoverProvider = true;
  caps.definitionProvider = true;
  caps.declarationProvider = true;
  // Letters are not listed here: listing a–z would request completion on every identifier
  // keystroke. Import paths live in strings; VS Code/Cursor need
  // editor.quickSuggestions.strings (defaults in tools/vscode/package.json) so typing inside
  // "…" still triggers completion.
  caps.completionProvider = ::lsp::CompletionOptions{
      .triggerCharacters = ::lsp::Array<::lsp::String>{"\"", "/", "."},
  };
  caps.signatureHelpProvider = ::lsp::SignatureHelpOptions{
      .triggerCharacters = ::lsp::Array<::lsp::String>{"(", ","},
      .retriggerCharacters = ::lsp::Array<::lsp::String>{","},
  };
  caps.referencesProvider = true;
  caps.documentSymbolProvider = true;
  caps.documentFormattingProvider = true;
  caps.semanticTokensProvider = ::lsp::SemanticTokensOptions{
      .legend =
          ::lsp::SemanticTokensLegend{
              // In the order of IndexedTokenKind's values.
              .tokenTypes =
                  ::lsp::Array<::lsp::String>{"namespace", "class", "enum", "enumMember", "type",
                                              "typeParameter", "function", "method", "parameter",
                                              "variable", "property"},
              .tokenModifiers =
                  ::lsp::Array<::lsp::String>{"declaration", "defaultLibrary", "static"},
          },
      .full = true,
  };
  caps.inlayHintProvider = true;
  return caps;
}

} // namespace

/** Everything a running server holds; handlers keep references into it. */
struct lesma::lsp_srv::LanguageServer::State {
  explicit State(::lsp::io::Stream& stream) : connection(stream), messageHandler(connection) {}

  ::lsp::Connection connection;
  ::lsp::MessageHandler messageHandler;
  DocumentStore docStore;
  AnalysisCache analysisCache;
  DocumentRequests requests{
      .messageHandler = messageHandler, .docStore = docStore, .analysisCache = analysisCache};
  bool running = true;
  bool shutdownRequested = false;
};

lesma::lsp_srv::LanguageServer::~LanguageServer() = default;

auto lesma::lsp_srv::LanguageServer::processMessage() -> bool {
  state->messageHandler.processIncomingMessages();
  return state->running;
}

auto lesma::lsp_srv::LanguageServer::exitCode() const -> int {
  return state->shutdownRequested ? 0 : 1;
}

lesma::lsp_srv::LanguageServer::LanguageServer(::lsp::io::Stream& stream)
    : state(std::make_unique<State>(stream)) {
  // Editors open go-to-definition targets as files: with the built-in stdlib in use, put it on disk
  // once (~/.lesma/cache/stdlib-<hash>/) and work with that copy.
  lesma::Stdlib::useOnDiskCopy();
  ::lsp::MessageHandler& messageHandler = state->messageHandler;
  DocumentStore& docStore = state->docStore;
  AnalysisCache& analysisCache = state->analysisCache;
  DocumentRequests& requests = state->requests;
  namespace req = ::lsp::requests;
  namespace note = ::lsp::notifications;

  messageHandler.add<req::Initialize>([](const req::Initialize::Params& params)
                                          -> req::Initialize::Result {
    ::lsp::PositionEncodingKind const encoding = PositionEncoding::negotiate(
        params.capabilities.general ? params.capabilities.general->positionEncodings
                                    : ::lsp::Opt<::lsp::Array<::lsp::PositionEncodingKindEnum>>{});
    PositionEncoding::use(encoding);
    return req::Initialize::Result{
        .capabilities = serverCapabilities(encoding),
        .serverInfo = ::lsp::InitializeResultServerInfo{.name = "lesma", .version = LESMA_VERSION},
    };
  });
  messageHandler.add<req::Shutdown>([this]() -> req::Shutdown::Result {
    state->shutdownRequested = true;
    return {};
  });
  messageHandler.add<note::Exit>([this]() { state->running = false; });
  messageHandler.add<note::Initialized>([](const note::Initialized::Params&) -> void {});

  messageHandler.add<note::TextDocument_DidOpen>(
      [&](const note::TextDocument_DidOpen::Params& params) {
        const auto& doc = params.textDocument;
        docStore.open(doc.uri, doc.version, doc.text);
        runAnalyzeAndPublish(doc.uri, docStore, doc.text, doc.version, analysisCache,
                             messageHandler);
      });

  messageHandler.add<note::TextDocument_DidChange>(
      [&](const note::TextDocument_DidChange::Params& params) {
        const auto& uri = params.textDocument.uri;
        auto doc = docStore.getDocument(uri);
        if (!doc) {
          return;
        }
        // Full-document sync: the first whole-text change is the new content.
        std::string text;
        for (auto const& change : params.contentChanges) {
          if (auto const* whole =
                  std::get_if<::lsp::TextDocumentContentChangeEvent_Text>(&change)) {
            text = whole->text;
            break;
          }
        }
        if (text.empty()) {
          text = doc->text;
        }
        if (!text.empty()) {
          docStore.change(uri, params.textDocument.version, text);
          runAnalyzeAndPublish(uri, docStore, text, params.textDocument.version, analysisCache,
                               messageHandler);
        }
      });

  messageHandler.add<note::TextDocument_DidClose>(
      [&](const note::TextDocument_DidClose::Params& params) {
        const auto& uri = params.textDocument.uri;
        if (std::optional<std::string> path = docStore.getPath(uri)) {
          invalidateLazyImportedAnalysesAffectedBy(*path);
        }
        docStore.close(uri);
        analysisCache.invalidate(uri, docStore);
        messageHandler.sendNotification<note::TextDocument_PublishDiagnostics>(
            ::lsp::PublishDiagnosticsParams{.uri = uri, .diagnostics = {}});
      });

  messageHandler.add<req::TextDocument_Formatting>(
      [&docStore](const req::TextDocument_Formatting::Params& params)
          -> req::TextDocument_Formatting::Result {
        std::optional<DocumentStore::Document> document =
            docStore.getDocument(params.textDocument.uri);
        if (!document) {
          return {};
        }
        auto formatted = lesma::formatSource(
            document->text, document->path.empty() ? "untitled.les" : document->path, 100);
        if (!formatted || *formatted == document->text) {
          return {};
        }
        // One edit that replaces the whole document.
        return std::vector<::lsp::TextEdit>{::lsp::TextEdit{
            .range =
                ::lsp::Range{
                    .start = ::lsp::Position{.line = 0U, .character = 0U},
                    .end = lspPositionAtBufferOffset(document->text, document->text.size()),
                },
            .newText = std::move(*formatted),
        }};
      });

  requests.on<req::TextDocument_Hover>(
      [](AnalysisResult& result, const auto& params) -> ::lsp::TextDocument_HoverResult {
        return buildHover(result, params.position);
      });

  requests.on<req::TextDocument_SemanticTokens_Full>(
      [](AnalysisResult& result, const auto&) -> ::lsp::TextDocument_SemanticTokens_FullResult {
        return {::lsp::SemanticTokens{.data = collectSemanticTokens(result)}};
      });

  requests.on<req::TextDocument_InlayHint>(
      [](AnalysisResult& result, const auto& params) -> ::lsp::TextDocument_InlayHintResult {
        return {collectInlayHints(result, params.range)};
      });

  requests.on<req::TextDocument_SignatureHelp>(
      [](AnalysisResult& result, const auto& params) -> ::lsp::TextDocument_SignatureHelpResult {
        auto help = buildSignatureHelp(result, params.position);
        if (!help) {
          return {};
        }
        return {std::move(*help)};
      });

  requests.on<req::TextDocument_Completion>(
      [](AnalysisResult& result, const auto& params) -> ::lsp::TextDocument_CompletionResult {
        CompletionOutcome outcome =
            completionItems(result, params.position.line, params.position.character);
        if (outcome.isIncomplete) {
          return ::lsp::CompletionList{.isIncomplete = true, .items = std::move(outcome.items)};
        }
        if (outcome.items.empty()) {
          return {};
        }
        return {std::move(outcome.items)};
      });

  requests.on<req::TextDocument_References>(
      [](AnalysisResult& result, const auto& params) -> ::lsp::TextDocument_ReferencesResult {
        std::vector<::lsp::Location> refs =
            collectReferences(result, params.position, params.context.includeDeclaration);
        if (refs.empty()) {
          return {};
        }
        return {std::move(refs)};
      });

  // Definition and declaration answer with every candidate when a method is called on a union
  // of classes, else with the one location.
  requests.on<req::TextDocument_Definition>(
      [](AnalysisResult& result, const auto& params) -> ::lsp::TextDocument_DefinitionResult {
        std::vector<::lsp::Location> multiple =
            tryResolveUnionMultiMethodDefinitionLocations(result, params.position);
        if (multiple.size() > 1U) {
          return {::lsp::Definition(std::move(multiple))};
        }
        auto loc = tryResolveDefinitionLocation(result, params.position);
        if (!loc) {
          return {};
        }
        return {::lsp::Definition(std::move(*loc))};
      });

  requests.on<req::TextDocument_Declaration>(
      [](AnalysisResult& result, const auto& params) -> ::lsp::TextDocument_DeclarationResult {
        std::vector<::lsp::Location> multiple =
            tryResolveUnionMultiMethodDefinitionLocations(result, params.position);
        if (multiple.size() > 1U) {
          return {::lsp::Declaration(std::move(multiple))};
        }
        auto loc = tryResolveDeclarationLocation(result, params.position);
        if (!loc) {
          return {};
        }
        return {::lsp::Declaration(std::move(*loc))};
      });

  requests.on<req::TextDocument_DocumentSymbol>(
      [](AnalysisResult& result, const auto&) -> ::lsp::TextDocument_DocumentSymbolResult {
        std::vector<::lsp::DocumentSymbol> symbols = collectDocumentSymbols(result);
        if (symbols.empty()) {
          return {};
        }
        return {std::move(symbols)};
      });
}

auto lesma::lsp_srv::runLanguageServer() -> int {
  try {
    LanguageServer server(::lsp::io::standardIO());
    bool running = true;
    while (running) {
      running = server.processMessage();
    }
    return server.exitCode();
  } catch (const std::exception& e) {
    std::cerr << "lesma lsp: " << e.what() << '\n';
    return 1;
  }
}
