#include "LspCompletion.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <filesystem>
#include <limits>
#include <optional>
#include <string_view>
#include <unordered_set>

#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/SourceMgr.h"

#include "LspAnalysisGraph.h"
#include "LspAstWalk.h"
#include "LspSourceHelpers.h"
#include "LspTypeFormat.h"
#include <lsp/types.h>

#include "liblesma/AST/AST.h"
#include "liblesma/Common/OperatorUtils.h"
#include "liblesma/Driver/Driver.h"
#include "liblesma/Symbol/TypeUtils.h"
#include "liblesma/Symbol/Value.h"
#include "liblesma/Typecheck/Typechecker.h"

namespace lesma::lsp_srv {
namespace {

/** Inserted after `.` so `holder.` re-parses as member access (see completionItems). */
constexpr std::string_view MEMBER_COMPLETION_PLACEHOLDER = "__cursor__";

using Kind = ::lsp::CompletionItemKind;

struct CompletionContext {
  bool isMember = false;
  std::string prefix;
  unsigned prefixStart = 0U;
  std::string memberChain;
  unsigned memberChainStart = 0U;
};

/** Completion candidates by label: the first one offered for a label wins. */
class Candidates {
  struct Candidate {
    std::string label;
    Kind kind;
    std::string detail;
    std::string documentation;
  };
  std::vector<Candidate> candidates;
  std::unordered_set<std::string> seen;

public:
  void add(std::string label, Kind kind, std::string detail = {}, std::string documentation = {}) {
    if (!label.empty() && seen.insert(label).second) {
      candidates.push_back(Candidate{.label = std::move(label),
                                     .kind = kind,
                                     .detail = std::move(detail),
                                     .documentation = std::move(documentation)});
    }
  }

  /** The candidates whose label starts with \p prefix, sorted by label. */
  [[nodiscard]] auto toItems(llvm::StringRef prefix) const -> std::vector<::lsp::CompletionItem> {
    std::vector<::lsp::CompletionItem> items;
    for (const Candidate& candidate : candidates) {
      if (!llvm::StringRef(candidate.label).starts_with(prefix)) {
        continue;
      }
      ::lsp::CompletionItem item;
      item.label = candidate.label;
      item.kind = ::lsp::Opt<::lsp::CompletionItemKindEnum>(candidate.kind);
      if (!candidate.detail.empty()) {
        item.detail = candidate.detail;
      }
      if (!candidate.documentation.empty()) {
        item.documentation =
            ::lsp::MarkupContent{.kind = ::lsp::MarkupKindEnum(::lsp::MarkupKind::Markdown),
                                 .value = candidate.documentation};
      }
      items.push_back(std::move(item));
    }
    std::ranges::sort(items, {}, &::lsp::CompletionItem::label);
    return items;
  }
};

auto isIdentChar(char c) -> bool {
  return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
}

/** True if \p text (trimmed on the right) ends with \p word as a whole word. */
auto endsWithWholeWord(llvm::StringRef text, llvm::StringRef word) -> bool {
  text = text.rtrim(" \t\r");
  return text.ends_with(word) &&
         (text.size() == word.size() || !isIdentChar(text[text.size() - word.size() - 1U]));
}

/** Walks text[from, to) tracking double-quoted strings (with `\` escapes) and returns the offset
 * of the `"` that opens the string \p to is inside, if any. \p outside sees every other character
 * that is not in a string and stops the walk by returning true. */
template <typename Fn>
auto scanStrings(llvm::StringRef text, unsigned from, unsigned to, Fn outside)
    -> std::optional<unsigned> {
  std::optional<unsigned> open;
  bool escape = false;
  for (unsigned i = from; i < to && i < text.size(); ++i) {
    char const c = text[i];
    if (escape) {
      escape = false;
    } else if (open) {
      if (c == '\\') {
        escape = true;
      } else if (c == '"') {
        open.reset();
      }
    } else if (c == '"') {
      open = i;
    } else if (outside(i)) {
      break;
    }
  }
  return open;
}

auto lineStartOffsetAt(llvm::StringRef text, unsigned pos) -> unsigned {
  return static_cast<unsigned>(text.take_front(pos).rfind('\n') + 1U); // npos + 1 == 0
}

/** If \p offset is inside the string of an import path (`from "…"` or `import "…"`, not in a `//`
 * comment), the offset of that string's opening quote. */
auto importPathStringStart(llvm::StringRef text, unsigned offset) -> std::optional<unsigned> {
  std::optional<unsigned> const openQuote =
      scanStrings(text, 0U, offset, [](unsigned) -> bool { return false; });
  if (!openQuote || *openQuote == 0U) {
    return std::nullopt;
  }
  bool inLineComment = false;
  (void) scanStrings(text, lineStartOffsetAt(text, *openQuote), *openQuote,
                     [&](unsigned i) -> bool {
                       inLineComment = text.substr(i).starts_with("//");
                       return inLineComment;
                     });
  llvm::StringRef const before = text.take_front(*openQuote);
  bool const afterKeyword =
      endsWithWholeWord(before, "from") || endsWithWholeWord(before, "import");
  return !inLineComment && afterKeyword ? openQuote : std::nullopt;
}

auto resolveImportPathScanDirectory(const std::string& mainFilePath, llvm::StringRef dirSuffix)
    -> std::optional<std::filesystem::path> {
  std::filesystem::path scanDir = std::filesystem::path(mainFilePath).parent_path();
  llvm::SmallVector<llvm::StringRef, 4> parts;
  dirSuffix.split(parts, '/', -1, false);
  for (llvm::StringRef part : parts) {
    if (part == "..") {
      scanDir = scanDir.parent_path();
    } else if (part != ".") {
      scanDir /= std::string(part);
    }
  }
  std::error_code ec;
  if (!std::filesystem::is_directory(scanDir, ec)) {
    return std::nullopt;
  }
  return scanDir;
}

/** Directories and `.les` files for the import path being typed in the string that opens at
 * \p openQuote. */
auto importPathCompletionItems(llvm::StringRef text, unsigned openQuote, unsigned offset,
                               const std::string& mainFilePath)
    -> std::vector<::lsp::CompletionItem> {
  std::vector<::lsp::CompletionItem> items;
  if (mainFilePath.empty()) {
    return items;
  }
  unsigned const pathStart = openQuote + 1U;
  llvm::StringRef const partial = text.slice(pathStart, offset);
  std::size_t const lastSlash = partial.rfind('/');
  bool const hasDir = lastSlash != llvm::StringRef::npos;
  llvm::StringRef const dirSuffix = hasDir ? partial.take_front(lastSlash) : llvm::StringRef();
  llvm::StringRef const namePrefix = hasDir ? partial.drop_front(lastSlash + 1U) : partial;
  std::optional<std::filesystem::path> const scanDir =
      resolveImportPathScanDirectory(mainFilePath, dirSuffix);
  if (!scanDir.has_value()) {
    return items;
  }

  // (is a file, label): sorted, directories come first.
  std::vector<std::pair<bool, std::string>> matches;
  try {
    for (std::filesystem::directory_entry const& ent :
         std::filesystem::directory_iterator(*scanDir)) {
      std::string label = ent.path().filename().string();
      bool const isDir = ent.is_directory();
      if (label.starts_with('.') || (!isDir && ent.path().extension() != ".les")) {
        continue;
      }
      if (isDir) {
        label += "/";
      }
      if (llvm::StringRef(label).starts_with(namePrefix)) {
        matches.emplace_back(!isDir, std::move(label));
      }
    }
  } catch (const std::filesystem::filesystem_error&) {
    return items;
  }
  std::ranges::sort(matches);

  ::lsp::Range const replaceRange{.start = lspPositionAtBufferOffset(text, pathStart),
                                  .end = lspPositionAtBufferOffset(text, offset)};
  for (auto const& [isFile, label] : matches) {
    std::string newPath = hasDir ? std::string(dirSuffix) + "/" + label : label;
    ::lsp::CompletionItem item;
    item.label = label;
    // Clients filter against filterText using the text between the replace range start and the
    // cursor (often the full partial path). Using only `label` (e.g. `class.les`) makes
    // `nested/clas` match nothing after a backspace; full path keeps prefix filtering correct.
    item.filterText = newPath;
    item.kind = ::lsp::Opt<::lsp::CompletionItemKindEnum>(isFile ? Kind::File : Kind::Folder);
    item.sortText = (isFile ? "1" : "0") + label;
    item.textEdit = ::lsp::Opt<::lsp::OneOf<::lsp::TextEdit, ::lsp::InsertReplaceEdit>>(
        ::lsp::TextEdit{.range = replaceRange, .newText = std::move(newPath)});
    items.push_back(std::move(item));
  }
  return items;
}

auto splitChain(const std::string& chain) -> std::vector<std::string> {
  llvm::SmallVector<llvm::StringRef, 4> parts;
  llvm::StringRef(chain).split(parts, '.', -1, false);
  std::vector<std::string> out;
  for (llvm::StringRef part : parts) {
    out.push_back(part.str());
  }
  return out;
}

/** `name(param: T, ...) -> R` for a function, else the type. */
auto symbolDetail(Value* value, SymbolTable* root) -> std::string {
  if (value == nullptr || value->getType() == nullptr) {
    return {};
  }
  Type* type = value->getType();
  if (!type->is(BaseType::TY_FUNCTION)) {
    return formatTypeName(type, root);
  }
  std::string detail = value->getName() + "(";
  for (const auto& [i, field] : llvm::enumerate(type->getFields())) {
    detail += (i > 0U ? ", " : "") + field->name + ": " + formatParameterTypeName(type, i, root);
  }
  detail += ")";
  if (type->getReturnType() != nullptr && !type->getReturnType()->is(BaseType::TY_VOID)) {
    detail += " -> " + formatTypeName(type->getReturnType(), root);
  }
  return detail;
}

auto candidateKindForValue(Value* value) -> Kind {
  if (value == nullptr || value->getType() == nullptr) {
    return Kind::Text;
  }
  switch (value->getCategory()) {
  case ValueCategory::CALLABLE_SYMBOL:
    return Kind::Function;
  case ValueCategory::TYPE_SYMBOL:
    return value->getType()->is(BaseType::TY_ENUM) ? Kind::Enum : Kind::Class;
  case ValueCategory::MODULE_SYMBOL:
    return Kind::Module;
  case ValueCategory::ADDRESSABLE_STORAGE:
  case ValueCategory::DIRECT_VALUE:
    return Kind::Variable;
  }
  return Kind::Text;
}

auto extractCompletionContext(llvm::StringRef text, unsigned offset) -> CompletionContext {
  CompletionContext ctx;
  size_t cursor = static_cast<size_t>(offset);
  size_t prefixStart = cursor;
  while (prefixStart > 0U && isIdentChar(text[prefixStart - 1U])) {
    --prefixStart;
  }
  ctx.prefix = std::string(text.slice(prefixStart, cursor));
  ctx.prefixStart = static_cast<unsigned>(prefixStart);
  if (prefixStart == 0U || text[prefixStart - 1U] != '.') {
    return ctx;
  }

  ctx.isMember = true;
  size_t chainEnd = prefixStart - 1U;
  size_t chainStart = chainEnd;
  while (chainStart > 0U && (isIdentChar(text[chainStart - 1U]) || text[chainStart - 1U] == '.')) {
    --chainStart;
  }
  ctx.memberChain = std::string(text.slice(chainStart, chainEnd + 1U));
  ctx.memberChainStart = static_cast<unsigned>(chainStart);
  return ctx;
}

auto reanalyzeWithCompletionPlaceholder(const AnalysisResult& result, llvm::StringRef text,
                                        unsigned offset) -> AnalysisResult {
  std::string patchedText(text.data(), text.size());
  patchedText.insert(static_cast<size_t>(offset), MEMBER_COMPLETION_PLACEHOLDER);
  auto options = std::make_unique<Options>(Options{
      .sourceType = SourceType::STRING,
      .source = std::move(patchedText),
      .debug = Debug::NONE,
      .outputFilename = "output",
      .timer = false,
      .implicitFilePath = result.mainFilePath,
  });
  options->packages = packageGraphForFile(result.mainFilePath);
  return analyze(std::move(options));
}

auto returnTypeOf(const Value* function) -> Type* {
  return function != nullptr && function->getType() != nullptr
             ? function->getType()->getReturnType()
             : nullptr;
}

auto resolveMemberFieldType(Type* baseType, const std::string& name) -> Type* {
  baseType = pointee(baseType);
  if (baseType == nullptr ||
      (!baseType->is(BaseType::TY_CLASS) && !baseType->is(BaseType::TY_ENUM))) {
    return nullptr;
  }
  if (Type* fieldType = TypeUtils::findTypeInFields(baseType, name)) {
    return fieldType;
  }
  if (baseType->is(BaseType::TY_CLASS)) {
    for (Type* current = baseType; current != nullptr; current = current->getClassSuperclass()) {
      if (Field* staticField = TypeUtils::findStaticFieldInClass(current, name)) {
        return staticField->type;
      }
    }
  }
  return nullptr;
}

auto resolvedTypeForCompletionExpr(const Expression* expr) -> Type* {
  if (auto const* lit = llvm::dyn_cast_if_present<Literal>(expr)) {
    Value* resolved = lit->getResolvedSymbol();
    if (resolved == nullptr || resolved->getType() == nullptr) {
      return nullptr;
    }
    return lit->getLspFlowSensitiveType() != nullptr ? lit->getLspFlowSensitiveType()
                                                     : resolved->getType();
  }
  if (auto const* call = llvm::dyn_cast_if_present<FuncCall>(expr)) {
    return returnTypeOf(call->getResolvedSymbol());
  }
  if (auto const* dot = llvm::dyn_cast_if_present<DotOp>(expr)) {
    Type* baseType = pointee(resolvedTypeForCompletionExpr(dot->getLeft()));
    if (baseType == nullptr) {
      return nullptr;
    }
    if (auto const* rightLit = llvm::dyn_cast_if_present<Literal>(dot->getRight())) {
      return resolveMemberFieldType(baseType, rightLit->getValue());
    }
    if (auto const* rightCall = llvm::dyn_cast_if_present<FuncCall>(dot->getRight())) {
      return returnTypeOf(rightCall->getResolvedSymbol());
    }
  }
  if (auto const* match = llvm::dyn_cast_if_present<MatchExpr>(expr)) {
    return match->getResolvedType();
  }
  if (auto const* blockExpr = llvm::dyn_cast_if_present<BlockExpr>(expr)) {
    return blockExpr->getResolvedType();
  }
  if (auto const* tryExpr = llvm::dyn_cast_if_present<TryExpr>(expr)) {
    return tryExpr->getResolvedType();
  }
  return nullptr;
}

/** The analysis of the module imported as \p alias, if it was typechecked. */
auto importedModuleForAlias(const AnalysisResult& result, const std::string& alias)
    -> ImportedModuleAnalysis* {
  auto pathIt = result.importAliasToPath.find(alias);
  if (pathIt == result.importAliasToPath.end()) {
    return nullptr;
  }
  auto moduleIt = result.importedModules.find(pathIt->second);
  return moduleIt != result.importedModules.end() && moduleIt->second != nullptr &&
                 moduleIt->second->rootScope != nullptr
             ? moduleIt->second.get()
             : nullptr;
}

auto lookupImportedModuleSymbol(const AnalysisResult& result, const std::string& alias,
                                const std::string& symbolName) -> Value* {
  ImportedModuleAnalysis* module = importedModuleForAlias(result, alias);
  Value* value = module != nullptr ? module->rootScope->lookup(symbolName) : nullptr;
  return value != nullptr && value->isExported() ? value : nullptr;
}

auto findTraitDeclNamed(AnalysisResult& result, const Compound* mainAst, const std::string& name)
    -> const TraitDecl* {
  auto scanCompound = [&name](const Compound* compound) -> const TraitDecl* {
    if (compound != nullptr) {
      for (Statement* stmt : compound->getChildren()) {
        if (auto const* tr = llvm::dyn_cast_if_present<TraitDecl>(stmt);
            tr != nullptr && tr->getIdentifier() == name) {
          return tr;
        }
      }
    }
    return nullptr;
  };
  if (const TraitDecl* tr = scanCompound(mainAst)) {
    return tr;
  }
  for (const auto& [path, module] : result.importedModules) {
    if (module != nullptr && module->parser != nullptr) {
      if (const TraitDecl* tr = scanCompound(module->parser->getAst())) {
        return tr;
      }
    }
  }
  return nullptr;
}

/** Where \p classType is declared: recorded on the type, else on its symbol in \p root. */
auto declarationIdentityForType(Type* classType, SymbolTable* root)
    -> std::optional<IndexedDeclarationIdentity> {
  if (classType == nullptr) {
    return std::nullopt;
  }
  if (classType->getDeclarationSpan().isValid() && !classType->getDeclarationFilePath().empty()) {
    return IndexedDeclarationIdentity{
        .filePath = classType->getDeclarationFilePath(),
        .span = classType->getDeclarationSpan(),
    };
  }
  if (root == nullptr) {
    return std::nullopt;
  }
  for (Value* symbol : root->getSymbols()) {
    if (symbol != nullptr && symbol->getCategory() == ValueCategory::TYPE_SYMBOL &&
        symbol->getType() != nullptr && symbol->getType()->isEqual(classType) &&
        symbol->getDeclarationSpan().isValid() && !symbol->getDeclarationFilePath().empty()) {
      return IndexedDeclarationIdentity{
          .filePath = symbol->getDeclarationFilePath(),
          .span = symbol->getDeclarationSpan(),
      };
    }
  }
  return std::nullopt;
}

/** For types like list<int> or Box<int>, returns the template name before '<' (list, Box). */
auto genericSpecializationBaseName(Type* classType) -> std::optional<std::string> {
  if (classType == nullptr || !classType->is(BaseType::TY_CLASS)) {
    return std::nullopt;
  }
  std::string const& displayName = classType->getDisplayName();
  size_t const angle = displayName.find('<');
  if (angle == std::string::npos) {
    return std::nullopt;
  }
  return displayName.substr(0U, angle);
}

/** Everything one completion request works with; the `append*` members add the candidates of one
 * source each. */
class CompletionBuilder {
  AnalysisResult& result;
  AnalysisView view;
  unsigned offset;
  SymbolTable* root;
  /** The function the cursor is in, and its class or enum. */
  InnermostFunc cursorContext;
  Candidates candidates;

  /** Type an indexed occurrence of \p name starting at \p startOffset has (flow-narrowed if
   * known); the shortest occurrence when several start there. */
  [[nodiscard]] auto indexedOccurrenceTypeAt(const std::string& name, unsigned startOffset) const
      -> Type* {
    Type* bestType = nullptr;
    unsigned bestLen = 0U;
    for (const IndexedSymbolOccurrence& occurrence : view.index->symbolOccurrences) {
      if (occurrence.name != name || !occurrence.span.isValid() ||
          view.offsetOf(occurrence.span.Start) != startOffset) {
        continue;
      }
      unsigned const end = view.offsetOf(occurrence.span.End);
      unsigned const len = end > startOffset ? end - startOffset : 0U;
      Type* type = occurrence.flowSensitiveType != nullptr ? occurrence.flowSensitiveType
                                                           : occurrence.resolvedType;
      if (type != nullptr && (bestType == nullptr || len < bestLen)) {
        bestType = type;
        bestLen = len;
      }
    }
    return bestType;
  }

  [[nodiscard]] auto lookupName(SymbolTable* scope, const std::string& name) const -> Value* {
    Value* value = scope->lookup(name);
    return value != nullptr ? value : root->lookup(name);
  }

  auto findClassDeclarationForType(Type* classType) -> const Class* {
    if (std::optional<IndexedDeclarationIdentity> declaration =
            declarationIdentityForType(classType, root)) {
      if (std::optional<AnalysisView> analysis =
              findAnalysisViewForPath(result, declaration->filePath)) {
        const Class* found = nullptr;
        auto visit = [&](const AST* node) -> bool {
          if (auto const* klass = llvm::dyn_cast<Class>(node);
              found == nullptr && klass != nullptr &&
              smRangesEqual(analysis->sourceMgr, analysis->bufferId, klass->getNameSpan(),
                            declaration->span)) {
            found = klass;
          }
          return found == nullptr;
        };
        walkAst(analysis->ast, visit);
        if (found != nullptr) {
          return found;
        }
        if (std::optional<std::string> baseName = genericSpecializationBaseName(classType)) {
          if (const Class* klass = findTopLevelClass(analysis->ast, *baseName)) {
            return klass;
          }
        }
      }
    }
    // No recorded declaration: a top-level class of this file with that type, or (for a
    // specialization) the generic class with its base name.
    for (Statement* stmt : view.ast->getChildren()) {
      auto const* klass = llvm::dyn_cast_if_present<Class>(stmt);
      Type* type = klass != nullptr ? root->lookupType(klass->getIdentifier()) : nullptr;
      if (type == nullptr) {
        continue;
      }
      if (type->isEqual(classType) ||
          (type->is(BaseType::TY_CLASS) && !klass->getGenericParams().empty() &&
           genericSpecializationBaseName(classType) == klass->getIdentifier())) {
        return klass;
      }
    }
    return nullptr;
  }

  /** A method is offered after `TypeName.` when it is static or `new`, after a value otherwise;
   * private ones only inside their own class. */
  void appendMethodsForClass(const Class* klass, bool completingOnTypeName) {
    for (FuncDecl* method : klass->getMethods()) {
      if (method == nullptr ||
          (method->getName() == "new" || method->getIsStatic()) != completingOnTypeName ||
          (method->getIsPrivate() && klass != cursorContext.enclosingClass)) {
        continue;
      }
      Value* methodValue = method->getResolvedSymbol();
      candidates.add(method->getName(), Kind::Method, symbolDetail(methodValue, root),
                     documentationCommentAboveDeclaration(result, methodValue, view));
    }
  }

  /** A number's or `bool`'s methods: those of the extensions this file sees, and `str()`, which
   *  every one has (see Typechecker::visitDotOp). */
  void appendExtensionMethods(Type* builtinType, bool completingOnTypeName) {
    if (result.checker == nullptr) {
      return;
    }
    bool hasStr = false;
    for (Value* method : result.checker->builtinTypeMethods(builtinType)) {
      if (method->isStaticMethod() == completingOnTypeName) {
        hasStr = hasStr || method->getName() == "str";
        candidates.add(method->getName(), Kind::Method, symbolDetail(method, root),
                       documentationCommentAboveDeclaration(result, method, view));
      }
    }
    if (!completingOnTypeName && !hasStr) {
      candidates.add("str", Kind::Method, "str() -> str");
    }
  }

  /** `__buffer<T>` (TY_ARRAY): same dot-call surface as `list<T>` in codegen
   * (`callListMethodByName`). */
  void appendBuiltinBufferListMethods(Type* bufferType) {
    std::string const elem = bufferType->getElementType() != nullptr
                                 ? formatTypeName(bufferType->getElementType(), root)
                                 : std::string{"?"};
    std::array<std::pair<std::string_view, std::string>, 5> const details{{
        {"len", "len() -> int"},
        {"clear", "clear() -> void"},
        {"push", "push(value: " + elem + ") -> void"},
        {"pop", "pop() -> " + elem},
        {"copy", "copy() -> " + formatBufferArrayTypeName(bufferType, root)},
    }};
    for (std::string_view name : OperatorUtils::BUILTIN_LIST_METHOD_NAMES) {
      std::string detail{name};
      for (auto const& [method, signature] : details) {
        if (method == name) {
          detail = signature;
        }
      }
      candidates.add(std::string{name}, Kind::Method, std::move(detail));
    }
  }

  void appendFields(const std::vector<Field*>& fields, Kind kind) {
    for (Field* field : fields) {
      if (field == nullptr) {
        continue;
      }
      if (Value* decl = field->getDeclarationSymbol(); decl != nullptr && decl->isPrivateMember()) {
        continue;
      }
      candidates.add(field->name, kind, formatTypeName(field->type, root));
    }
  }

public:
  CompletionBuilder(AnalysisResult& result, const AnalysisView& view, unsigned offset)
      : result(result), view(view), offset(offset), root(view.rootScope),
        cursorContext(findInnermostFuncContaining(view, offset)) {}

  [[nodiscard]] auto items(llvm::StringRef prefix) const -> std::vector<::lsp::CompletionItem> {
    return candidates.toItems(prefix);
  }

  /** Resolves the type denoted by the chain \p parts before a member-completion dot: an indexed
   *  occurrence at \p chainStart, a local/root name, qualified imports (`alias.ExportedName`),
   *  nested type fields, and repeated `TY_IMPORT` steps when an import alias is bound in scope. */
  [[nodiscard]] auto resolveMemberChainType(const std::vector<std::string>& parts,
                                            unsigned chainStart) const -> Type* {
    if (parts.empty()) {
      return nullptr;
    }
    SymbolTable* const scope = scopeAt(view, offset);
    Type* ty = indexedOccurrenceTypeAt(parts[0], chainStart);
    Value* v = ty == nullptr ? lookupName(scope, parts[0]) : nullptr;
    size_t idx = 1U;
    if (v == nullptr && ty == nullptr && parts.size() >= 2U) {
      v = lookupImportedModuleSymbol(result, parts[0], parts[1]);
      idx = 2U;
    }
    if (v == nullptr && ty == nullptr) {
      return nullptr;
    }
    if (ty == nullptr) {
      ty = v->getType();
    }
    if (ty != nullptr && ty->is(BaseType::TY_IMPORT) && v == nullptr) {
      v = lookupName(scope, parts[0]);
      if (v == nullptr) {
        return nullptr;
      }
    }
    for (; idx < parts.size() && ty != nullptr; ++idx) {
      if (!ty->is(BaseType::TY_IMPORT)) {
        ty = resolveMemberFieldType(ty, parts[idx]);
        continue;
      }
      v = lookupImportedModuleSymbol(result, v->getName(), parts[idx]);
      if (v == nullptr) {
        return nullptr;
      }
      ty = v->getType();
    }
    return ty;
  }

  /** `self.` resolves to the enclosing class or enum. */
  [[nodiscard]] auto selfType() const -> Type* {
    if (cursorContext.enclosingClass != nullptr) {
      return root->lookupType(cursorContext.enclosingClass->getIdentifier());
    }
    return cursorContext.enclosingEnum != nullptr
               ? root->lookupType(cursorContext.enclosingEnum->getIdentifier())
               : nullptr;
  }

  /** Candidates a `match` around the cursor offers: the scrutinee's enum variants while a pattern
   * is being written, and the bindings of the arm the cursor is in. */
  void appendMatchArmBindings() {
    auto visit = [&](const AST* node) -> bool {
      llvm::SMRange const span = node->getSpan();
      if (!span.isValid() || offset < view.offsetOf(span.Start) ||
          offset > view.offsetOf(span.End)) {
        return false;
      }
      auto const* match = llvm::dyn_cast<MatchExpr>(node);
      if (match == nullptr) {
        return true;
      }
      Type* matchType = resolvedTypeForCompletionExpr(match->getScrutinee());
      for (const MatchArm& arm : match->getArms()) {
        if (arm.body == nullptr || !arm.body->getSpan().isValid()) {
          continue;
        }
        unsigned const armStart = view.offsetOf(arm.body->getSpan().Start);
        if (matchType != nullptr && matchType->is(BaseType::TY_ENUM) &&
            offset >= view.offsetOf(arm.pattern.span.Start) && offset <= armStart) {
          for (EnumVariant* variant : matchType->getEnumVariants()) {
            if (variant != nullptr) {
              candidates.add(variant->name, Kind::EnumMember, matchType->getDisplayName());
            }
          }
        }
        Type* enumType = arm.pattern.resolvedEnumType;
        if (offset < armStart || offset > view.offsetOf(arm.body->getSpan().End) ||
            enumType == nullptr) {
          continue;
        }
        const auto& variants = enumType->getEnumVariants();
        if (arm.pattern.resolvedVariantIndex >= variants.size() ||
            variants[arm.pattern.resolvedVariantIndex] == nullptr) {
          continue;
        }
        const auto& payloadTypes = variants[arm.pattern.resolvedVariantIndex]->payloadTypes;
        for (size_t i = 0; i < arm.pattern.bindings.size() && i < payloadTypes.size(); ++i) {
          if (arm.pattern.bindings[i] != "_") {
            candidates.add(arm.pattern.bindings[i], Kind::Variable,
                           formatTypeName(payloadTypes[i], root));
          }
        }
      }
      return true;
    };
    // Top-level statements, not the root: only nodes whose span contains the cursor are entered.
    for (Statement* stmt : view.ast->getChildren()) {
      walkAst(stmt, visit);
    }
  }

  /** Exported symbols of the module imported as \p alias. */
  void appendModuleMembers(const std::string& alias) {
    ImportedModuleAnalysis* module = importedModuleForAlias(result, alias);
    if (module == nullptr) {
      return;
    }
    AnalysisView const moduleView = makeAnalysisView(*module);
    for (Value* value : module->rootScope->getSymbols()) {
      if (value != nullptr && value->isExported()) {
        candidates.add(value->getName(), candidateKindForValue(value),
                       symbolDetail(value, moduleView.rootScope),
                       documentationCommentAboveDeclaration(result, value, moduleView));
      }
    }
  }

  /** Fields and methods of \p baseType: instance members after a value, static ones and `new`
   * when completing after the class's name. */
  void appendMembersForType(Type* baseType, bool completingOnTypeName) {
    baseType = pointee(baseType);
    if (baseType == nullptr) {
      return;
    }
    if (baseType->is(BaseType::TY_ARRAY)) {
      appendBuiltinBufferListMethods(baseType);
      return;
    }
    if (Typechecker::isExtensibleBuiltinType(baseType)) {
      appendExtensionMethods(baseType, completingOnTypeName);
      return;
    }
    bool const isClass = baseType->is(BaseType::TY_CLASS);
    if (!isClass && !baseType->is(BaseType::TY_ENUM)) {
      return;
    }
    if (!completingOnTypeName) {
      appendFields(baseType->getFields(), isClass ? Kind::Field : Kind::EnumMember);
    }
    if (!isClass) {
      return;
    }
    // Walk the inheritance chain so a subclass also offers its superclasses' members (the first
    // candidate for a name wins).
    if (completingOnTypeName) {
      for (Type* ty = baseType; ty != nullptr; ty = ty->getClassSuperclass()) {
        appendFields(ty->getStaticFields(), Kind::Field);
      }
    }
    for (Type* ty = baseType; ty != nullptr; ty = ty->getClassSuperclass()) {
      if (const Class* klass = findClassDeclarationForType(ty)) {
        appendMethodsForClass(klass, completingOnTypeName);
      }
    }
  }

  /** Requirements of the traits \p classType implements; private ones only inside the trait
   * \p enclosingTrait itself. */
  void appendTraitRequirementMethods(Type* classType, const TraitDecl* enclosingTrait) {
    // Match appendMembersForType: receivers like `self` are ptr-to-class; impl lists live on the
    // class.
    classType = pointee(classType);
    if (classType == nullptr || !classType->is(BaseType::TY_CLASS)) {
      return;
    }
    for (const std::string& traitName : classType->getImplTraitNames()) {
      const TraitDecl* tr = findTraitDeclNamed(result, view.ast, traitName);
      if (tr == nullptr) {
        continue;
      }
      for (FuncDecl* req : tr->getRequirements()) {
        if (req == nullptr || req->getName() == "new" ||
            (req->getIsPrivate() && tr != enclosingTrait)) {
          continue;
        }
        Value* methodValue = req->getResolvedSymbol();
        candidates.add(req->getName(), Kind::Method, symbolDetail(methodValue, root),
                       documentationCommentAboveDeclaration(result, methodValue, view));
      }
    }
  }

  /** Every symbol visible at the cursor. */
  void appendScopeSymbols() {
    for (SymbolTable* scope = scopeAt(view, offset); scope != nullptr; scope = scope->getParent()) {
      for (Value* value : scope->getSymbols()) {
        if (value != nullptr) {
          candidates.add(value->getName(), candidateKindForValue(value), symbolDetail(value, root),
                         documentationCommentAboveDeclaration(result, value, view));
        }
      }
    }
  }

  /** After `return` in a function that returns an enum: the enum's variants. */
  void appendReturnEnumVariants() {
    Value* funcSymbol =
        cursorContext.func != nullptr ? cursorContext.func->getResolvedSymbol() : nullptr;
    if (funcSymbol == nullptr || funcSymbol->getType() == nullptr ||
        !funcSymbol->getType()->is(BaseType::TY_FUNCTION)) {
      return;
    }
    Type* const returnType = pointee(funcSymbol->getType()->getReturnType());
    if (returnType == nullptr || !returnType->is(BaseType::TY_ENUM)) {
      return;
    }
    std::string const detail = !returnType->getDisplayName().empty()
                                   ? returnType->getDisplayName()
                                   : formatTypeName(returnType, root);
    for (EnumVariant* variant : returnType->getEnumVariants()) {
      if (variant != nullptr) {
        candidates.add(variant->name, Kind::EnumMember, detail);
      }
    }
  }

  void appendKeywords() {
    static constexpr std::array<std::string_view, 30> KEYWORDS = {
        "async",   "await",  "and",    "as",     "break", "class", "continue", "defer",
        "else",    "enum",   "export", "extern", "for",   "func",  "from",     "if",
        "import",  "in",     "is",     "let",    "match", "not",   "or",       "overload",
        "private", "return", "static", "super",  "var",   "while",
    };
    static constexpr std::array<std::string_view, 3> LITERALS = {"false", "null", "true"};
    static constexpr std::array<std::string_view, 11> BUILTIN_TYPES = {
        "bool",  "float", "float32", "float64", "int",  "int8",
        "int16", "int32", "int64",   "str",     "void",
    };
    for (std::string_view keyword : KEYWORDS) {
      candidates.add(std::string(keyword), Kind::Keyword);
    }
    for (std::string_view literal : LITERALS) {
      candidates.add(std::string(literal), Kind::Value);
    }
    for (std::string_view builtinType : BUILTIN_TYPES) {
      candidates.add(std::string(builtinType), Kind::Class, "built-in type");
    }
  }
};

/** Innermost `trait` declaration whose source span contains \p offset (for private req
 * filtering). */
[[nodiscard]] auto findInnermostTraitDeclContaining(const AnalysisView& view, unsigned offset)
    -> const TraitDecl* {
  const TraitDecl* best = nullptr;
  unsigned bestLen = std::numeric_limits<unsigned>::max();
  auto visit = [&](const AST* node) -> bool {
    if (auto const* tr = llvm::dyn_cast<TraitDecl>(node);
        tr != nullptr && view.contains(tr->getSpan(), offset)) {
      unsigned const len = view.offsetOf(tr->getSpan().End) - view.offsetOf(tr->getSpan().Start);
      if (len < bestLen) {
        best = tr;
        bestLen = len;
      }
    }
    return true;
  };
  walkAst(view.ast, visit);
  return best;
}

} // namespace

auto completionItems(AnalysisResult& result, unsigned line, unsigned character)
    -> CompletionOutcome {
  if (result.sourceMgr == nullptr) {
    return CompletionOutcome{};
  }
  llvm::StringRef const text = result.sourceMgr->getMemoryBuffer(result.mainBufferId)->getBuffer();
  auto const offset =
      static_cast<unsigned>(bufferByteOffsetFromLspPosition(text, line, character));
  if (std::optional<unsigned> openQuote = importPathStringStart(text, offset)) {
    return CompletionOutcome{
        .items = importPathCompletionItems(text, *openQuote, offset, result.mainFilePath),
        .isIncomplete = true};
  }
  CompletionContext const ctx = extractCompletionContext(text, offset);

  AnalysisResult patchedResult;
  AnalysisResult* activeResult = &result;
  if (ctx.isMember && (result.parser == nullptr || result.rootScope == nullptr)) {
    // `holder.` is syntactically incomplete, so the normal analysis may fail to parse.
    // Re-analyze with a temporary identifier after the dot so we can still resolve members.
    patchedResult = reanalyzeWithCompletionPlaceholder(result, text, offset);
    activeResult = &patchedResult;
  }
  AnalysisView const view = makeAnalysisView(*activeResult);
  if (!isUsableAnalysis(view)) {
    return CompletionOutcome{};
  }

  CompletionBuilder builder(*activeResult, view, offset);
  if (ctx.isMember) {
    std::vector<std::string> const parts = splitChain(ctx.memberChain);
    Type* const chainType = builder.resolveMemberChainType(parts, ctx.memberChainStart);
    // After `ClassName.` / `mod.Class.` the receiver denotes a class type: static members and
    // `new`, not instance members.
    bool const completingOnTypeName = chainType != nullptr && chainType->is(BaseType::TY_CLASS);
    bool const isSelf = parts.size() == 1U && parts.front() == "self";
    Type* const baseType = chainType == nullptr && isSelf ? builder.selfType() : chainType;
    if (parts.size() == 1U) {
      builder.appendModuleMembers(parts.front());
    }
    builder.appendMembersForType(baseType, completingOnTypeName);
    if (!completingOnTypeName) {
      builder.appendTraitRequirementMethods(baseType,
                                            findInnermostTraitDeclContaining(view, offset));
    }
  } else {
    builder.appendMatchArmBindings();
    builder.appendScopeSymbols();
    if (endsWithWholeWord(text.slice(lineStartOffsetAt(text, ctx.prefixStart), ctx.prefixStart),
                          "return")) {
      builder.appendReturnEnumVariants();
    }
    builder.appendKeywords();
  }
  return CompletionOutcome{.items = builder.items(ctx.prefix), .isIncomplete = false};
}

} // namespace lesma::lsp_srv
