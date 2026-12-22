#include "liblesma/Formatter/SourceFormatter.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <expected>
#include <filesystem>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/SourceMgr.h"

#include "liblesma/AST/AST.h"
#include "liblesma/Common/LesmaError.h"
#include "liblesma/Common/OperatorPrecedence.h"
#include "liblesma/Common/OperatorUtils.h"
#include "liblesma/Common/Utils.h"
#include "liblesma/Formatter/PrettyDoc.h"
#include "liblesma/Token/Token.h"
#include "liblesma/Token/TokenType.h"

using namespace lesma;

namespace {

using lesma::pretty::Doc;

constexpr int INDENT_WIDTH = 2;
constexpr int DEFAULT_MIN_WIDTH = 20;
// Layout width for expressions inside string interpolation (${...}): intentionally large so the
// pretty-printer keeps each fragment on one line (no breaks inside ${...}).
constexpr int INTERPOLATION_FLAT_WIDTH = 10'000;

[[nodiscard]] auto clampWidth(int width) -> int { return std::max(width, DEFAULT_MIN_WIDTH); }

[[nodiscard]] auto isMajorDeclaration(const Statement* node) -> bool {
  return llvm::isa<FuncDecl, ExternFuncDecl, Class, TraitDecl, Enum>(node);
}

[[nodiscard]] auto operatorSpelling(TokenType type) -> std::string_view {
  static constexpr std::pair<TokenType, std::string_view> SPELLINGS[] = {
      {TokenType::PLUS, "+"},
      {TokenType::MINUS, "-"},
      {TokenType::STAR, "*"},
      {TokenType::SLASH, "/"},
      {TokenType::MOD, "%"},
      {TokenType::POWER, "**"},
      {TokenType::XOR, "^"},
      {TokenType::AMPERSAND, "&"},
      {TokenType::PIPE, "|"},
      {TokenType::TILDE, "~"},
      {TokenType::SHIFT_LEFT, "<<"},
      {TokenType::SHIFT_RIGHT, ">>"},
      {TokenType::EQUAL_EQUAL, "=="},
      {TokenType::BANG_EQUAL, "!="},
      {TokenType::LESS, "<"},
      {TokenType::LESS_EQUAL, "<="},
      {TokenType::GREATER, ">"},
      {TokenType::GREATER_EQUAL, ">="},
      {TokenType::AND, "and"},
      {TokenType::OR, "or"},
      {TokenType::AWAIT, "await"},
      {TokenType::NOT, "not"},
      {TokenType::BANG, "!"},
      {TokenType::IS, "is"},
      {TokenType::IS_NOT, "is not"},
      {TokenType::NULL_COALESCE, "??"},
      {TokenType::EQUAL, "="},
      {TokenType::PLUS_EQUAL, "+="},
      {TokenType::MINUS_EQUAL, "-="},
      {TokenType::STAR_EQUAL, "*="},
      {TokenType::SLASH_EQUAL, "/="},
      {TokenType::MOD_EQUAL, "%="},
      {TokenType::POWER_EQUAL, "**="},
      {TokenType::AMPERSAND_EQUAL, "&="},
      {TokenType::PIPE_EQUAL, "|="},
      {TokenType::XOR_EQUAL, "^="},
      {TokenType::SHIFT_LEFT_EQUAL, "<<="},
      {TokenType::SHIFT_RIGHT_EQUAL, ">>="},
      {TokenType::NULL_COALESCE_EQUAL, "?"
                                       "?="}, // split: `??=` is a trigraph
  };
  for (const auto& [token, spelling] : SPELLINGS) {
    if (token == type) {
      return spelling;
    }
  }
  return "?";
}

[[nodiscard]] auto isVoidType(const TypeExpr* type) -> bool {
  return type != nullptr && type->getType() == TokenType::VOID_TYPE;
}

/** The parser's level for \p expr (`Parser::parseInfix`): an operand that binds looser than its
 *  position needs is written in parentheses. */
[[nodiscard]] auto precedence(const Expression* expr) -> Precedence {
  switch (expr->getKind()) {
  case ASTKind::DotOp:
  case ASTKind::SubscriptOp:
  case ASTKind::FuncCall:
  case ASTKind::CallExpr:
    return Precedence::Postfix;
  case ASTKind::LambdaExpr: // its body extends as far right as it can
  case ASTKind::TryExpr:    // covers everything to its right
  case ASTKind::MatchExpr:
    return Precedence::Lowest;
  case ASTKind::UnaryOp:
    return llvm::cast<UnaryOp>(expr)->getOperator() == TokenType::NOT ? Precedence::Not
                                                                      : Precedence::Prefix;
  case ASTKind::CastOp:
    return Precedence::Cast;
  case ASTKind::IsOp:
    return Precedence::Comparison;
  case ASTKind::BinaryOp:
    return infixPrecedence(llvm::cast<BinaryOp>(expr)->getOperator()).value_or(Precedence::Lowest);
  default:
    return Precedence::Primary;
  }
}

[[nodiscard]] auto escapeString(std::string_view value) -> std::string {
  std::string escaped;
  escaped.reserve(value.size());
  for (char ch : value) {
    // std::array's iterator is a pointer only in some standard libraries.
    // NOLINTNEXTLINE(readability-qualified-auto)
    const auto escape =
        std::ranges::find(Lexer::STRING_ESCAPES, ch, &std::pair<char, char>::second);
    // `'` can be written escaped, but needs no escape.
    if (escape != std::end(Lexer::STRING_ESCAPES) && ch != '\'') {
      escaped += '\\';
      escaped += escape->first;
    } else if ((static_cast<unsigned char>(ch) < 0x20U && ch != '\n') || ch == '\x7F') {
      // Other control bytes are written as `\xHH`, so the output has none.
      escaped += fmt::format("\\x{:02x}", static_cast<unsigned char>(ch));
    } else {
      escaped.push_back(ch);
    }
  }
  return escaped;
}

[[nodiscard]] auto quoteString(std::string_view value) -> std::string {
  return "\"" + escapeString(value) + "\"";
}

[[nodiscard]] auto formatImportTarget(const Import* node) -> std::string {
  if (node->isModuleName()) {
    return node->getTarget();
  }
  return quoteString(node->getTarget());
}

[[nodiscard]] auto defaultImportAlias(const Import* node) -> std::string {
  if (node->isModuleName()) {
    return node->getTarget().substr(node->getTarget().rfind('.') + 1);
  }
  return getBasename(node->getTarget());
}

[[nodiscard]] auto docText(std::string value) -> Doc {
  return lesma::pretty::text(std::move(value));
}

[[nodiscard]] auto docs(std::vector<Doc> values) -> Doc {
  return lesma::pretty::concat(std::move(values));
}

[[nodiscard]] auto softLine() -> Doc { return lesma::pretty::line(); }

[[nodiscard]] auto emptySoftLine() -> Doc { return lesma::pretty::line(""); }

[[nodiscard]] auto hardLine() -> Doc { return lesma::pretty::hardLine(); }

[[nodiscard]] auto docGroup(Doc value) -> Doc { return lesma::pretty::group(std::move(value)); }

[[nodiscard]] auto docIfBreak(std::string breakText, std::string flatText = "") -> Doc {
  return lesma::pretty::ifBreak(std::move(breakText), std::move(flatText));
}

[[nodiscard]] auto docNest(int indent, Doc value) -> Doc {
  return lesma::pretty::nest(indent, std::move(value));
}

[[nodiscard]] auto docJoin(const Doc& separator, const std::vector<Doc>& values) -> Doc {
  return lesma::pretty::join(separator, values);
}

[[nodiscard]] auto wrapDelimited(const std::string& open, const std::vector<Doc>& items,
                                 const std::string& close) -> Doc {
  if (items.empty()) {
    return docText(open + close);
  }
  Doc inner = docJoin(docs({docText(","), softLine()}), items);
  return docGroup(docs({
      docText(open),
      docNest(INDENT_WIDTH, docs({emptySoftLine(), inner})),
      docIfBreak(","),
      emptySoftLine(),
      docText(close),
  }));
}

[[nodiscard]] auto isNilDoc(const Doc& doc) -> bool {
  return doc.node == nullptr || doc.node->kind == lesma::pretty::DocKind::Nil;
}

[[nodiscard]] auto repeatHardLines(unsigned count) -> Doc {
  std::vector<Doc> out;
  out.reserve(count);
  for (unsigned i = 0; i < count; ++i) {
    out.push_back(hardLine());
  }
  return docs(std::move(out));
}

[[nodiscard]] auto formatGroupedInfix(Doc lhs, std::string op, Doc rhs) -> Doc {
  return docGroup(docs({
      std::move(lhs),
      docNest(INDENT_WIDTH,
              docs({softLine(), docText(std::move(op)), docText(" "), std::move(rhs)})),
  }));
}

[[nodiscard]] auto trimLeft(std::string_view value) -> std::string_view {
  size_t offset = 0;
  while (offset < value.size() && std::isspace(static_cast<unsigned char>(value[offset])) != 0) {
    ++offset;
  }
  return value.substr(offset);
}

[[nodiscard]] auto trimRight(std::string_view value) -> std::string_view {
  size_t end = value.size();
  while (end > 0 && std::isspace(static_cast<unsigned char>(value[end - 1U])) != 0) {
    --end;
  }
  return value.substr(0, end);
}

[[nodiscard]] auto splitLines(std::string_view value) -> std::vector<std::string> {
  std::vector<std::string> lines;
  size_t start = 0;
  while (start <= value.size()) {
    size_t end = value.find('\n', start);
    if (end == std::string_view::npos) {
      lines.emplace_back(value.substr(start));
      break;
    }
    lines.emplace_back(value.substr(start, end - start));
    start = end + 1U;
  }
  return lines;
}

/** \p line without the ` * ` that starts a line inside a block comment. */
[[nodiscard]] auto stripCommentStar(std::string_view line) -> std::string_view {
  if (line.starts_with('*')) {
    line.remove_prefix(line.starts_with("* ") ? 2U : 1U);
  }
  return line;
}

[[nodiscard]] auto formatMultilineBlockComment(std::string_view text) -> Doc {
  std::vector<std::string> lines = splitLines(text);
  if (lines.size() <= 1U) {
    return docText(std::string(text));
  }

  std::vector<Doc> out;
  out.reserve(lines.size() * 2U);
  out.push_back(docText(std::string(trimRight(lines.front()))));

  for (size_t i = 1; i + 1U < lines.size(); ++i) {
    std::string_view content = trimLeft(lines[i]);
    content = stripCommentStar(content);
    out.push_back(hardLine());
    out.push_back(docText(content.empty() ? " *" : " * " + std::string(content)));
  }

  // Text before the closing `*/` on the last line (`*  second line. */`) is a line of its own.
  std::string_view last = trimLeft(lines.back());
  if (last.ends_with("*/")) {
    last.remove_suffix(2U);
  }
  last = trimRight(last);
  last = stripCommentStar(last);
  if (!last.empty()) {
    out.push_back(hardLine());
    out.push_back(docText(" * " + std::string(last)));
  }
  out.push_back(hardLine());
  out.push_back(docText(" */"));
  return docs(std::move(out));
}

[[nodiscard]] auto formatCommentDocs(const std::vector<CommentTrivia>& comments) -> Doc {
  std::vector<Doc> out;
  for (const CommentTrivia& comment : comments) {
    if (!out.empty()) {
      out.push_back(repeatHardLines(1U + comment.blankLinesBefore));
    }
    if (comment.text.starts_with("/*") && comment.text.find('\n') != std::string::npos) {
      out.push_back(formatMultilineBlockComment(comment.text));
    } else {
      out.push_back(docText(comment.text));
    }
  }
  return docs(std::move(out));
}

class SourceFormatter {
public:
  explicit SourceFormatter(const FormattingParseResult& parsed)
      : parsed(parsed), srcMgr(parsed.sourceMgr.get()) {}

  [[nodiscard]] auto format(int width) -> std::string {
    Compound* root = parsed.parser->getAst();
    Doc body = formatStatements(root->getChildren(), root, true);
    std::string output = lesma::pretty::layout(body, clampWidth(width));
    if (output.empty() || output.back() != '\n') {
      output.push_back('\n');
    }
    return output;
  }

private:
  struct ScopedNominalMemberContext {
    int& depth;
    explicit ScopedNominalMemberContext(int& depth) : depth(depth) { ++this->depth; }
    ~ScopedNominalMemberContext() { --depth; }
  };

  const FormattingParseResult& parsed;
  llvm::SourceMgr* srcMgr = nullptr;
  int nominalMemberDepth = 0;

  /** One Doc per element of \p items. */
  template <typename Items, typename Format>
  [[nodiscard]] static auto mapDocs(const Items& items, Format format) -> std::vector<Doc> {
    std::vector<Doc> out;
    out.reserve(items.size());
    for (const auto& item : items) {
      out.push_back(format(item));
    }
    return out;
  }

  template <typename Types>
  [[nodiscard]] auto formatTypes(const Types& types) -> std::vector<Doc> {
    return mapDocs(types, [this](const auto& type) { return formatType(&*type); });
  }

  template <typename Exprs>
  [[nodiscard]] auto formatExpressions(const Exprs& exprs) -> std::vector<Doc> {
    return mapDocs(exprs, [this](const Expression* expr) { return formatExpression(expr); });
  }

  /** `{}` for an empty body, else the body indented between braces on lines of their own. */
  [[nodiscard]] static auto braced(const Doc& body) -> Doc {
    if (isNilDoc(body)) {
      return docText("{}");
    }
    return docs({
        docText("{"),
        docNest(INDENT_WIDTH, docs({hardLine(), body})),
        hardLine(),
        docText("}"),
    });
  }

  /** `[export ]keyword Name<T>`, the start of an enum, trait or class. */
  [[nodiscard]] auto declarationHead(bool exported, std::string_view keyword,
                                     const std::string& name,
                                     const std::vector<GenericParamDecl>& genericParams)
      -> std::vector<Doc> {
    return {docText(std::string(exported ? "export " : "") + std::string(keyword) + " " + name),
            formatGenericParams(genericParams)};
  }

  /** \p doc laid out on one line (its soft lines flat), as text. */
  [[nodiscard]] static auto flatDoc(const Doc& doc) -> Doc {
    return docText(lesma::pretty::layout(docGroup(doc), std::numeric_limits<int>::max() / 2));
  }

  auto collectDotChain(const Expression* expr, const Expression*& base,
                       std::vector<const Expression*>& segments) const -> bool {
    auto const* dot = llvm::dyn_cast_if_present<DotOp>(expr);
    if (dot == nullptr) {
      base = expr;
      return !segments.empty();
    }
    bool const isChain = collectDotChain(dot->getLeft(), base, segments);
    segments.push_back(dot->getRight());
    return isChain || !segments.empty();
  }

  [[nodiscard]] auto formatDotChain(const Expression* expr) -> Doc {
    const Expression* base = nullptr;
    std::vector<const Expression*> segments;
    collectDotChain(expr, base, segments);

    std::vector<Doc> tailDocs;
    tailDocs.reserve(segments.size() * 2U);
    for (const Expression* segment : segments) {
      tailDocs.push_back(emptySoftLine());
      tailDocs.push_back(docs({docText("."), formatExpression(segment, Precedence::Postfix)}));
    }

    return docGroup(docs({
        formatExpression(base, Precedence::Postfix),
        docNest(INDENT_WIDTH, docs(std::move(tailDocs))),
    }));
  }

  [[nodiscard]] auto formatMatchExpr(const MatchExpr* node) -> Doc {
    std::vector<Doc> armDocs;
    size_t const n = node->getArms().size();
    armDocs.reserve(n);
    for (size_t i = 0; i < n; ++i) {
      const MatchArm& arm = node->getArms()[i];
      Doc patternDoc;
      if (arm.pattern.kind == MatchPatternKind::WILDCARD) {
        patternDoc = docText("_");
      } else if (arm.pattern.kind == MatchPatternKind::ELSE_) {
        patternDoc = docText("else");
      } else if (arm.pattern.kind == MatchPatternKind::VALUE && arm.pattern.valueExpr != nullptr) {
        patternDoc = formatExpression(arm.pattern.valueExpr.get());
      } else {
        std::vector<Doc> patternParts;
        if (!arm.pattern.enumName.empty()) {
          patternParts.push_back(docText(arm.pattern.enumName));
          patternParts.push_back(docText("."));
        }
        patternParts.push_back(docText(arm.pattern.variantName));
        if (!arm.pattern.bindings.empty()) {
          patternParts.push_back(wrapDelimited("(", mapDocs(arm.pattern.bindings, docText), ")"));
        }
        patternDoc = docs(std::move(patternParts));
      }
      std::vector<Doc> armParts;
      Doc leading = formatCommentDocs(node->getArmLeadingComments(i));
      if (!isNilDoc(leading)) {
        armParts.push_back(leading);
        armParts.push_back(hardLine());
      }
      armParts.push_back(repeatHardLines(node->getArmExtraBlankLinesBefore(i)));
      armParts.push_back(
          docs({std::move(patternDoc), docText(" => "), formatExpression(arm.body.get())}));
      armDocs.push_back(docs(std::move(armParts)));
    }
    std::vector<Doc> bodyInner;
    bodyInner.reserve(4U);
    bodyInner.push_back(hardLine());
    bodyInner.push_back(docJoin(hardLine(), armDocs));
    Doc trailingDetached = formatTrailingDetachedComments(node);
    if (!isNilDoc(trailingDetached)) {
      bodyInner.push_back(hardLine());
      bodyInner.push_back(trailingDetached);
    }
    return docGroup(docs({
        docText("match "),
        formatExpression(node->getScrutinee(), Precedence::Or),
        docText(" {"),
        docNest(INDENT_WIDTH, docs(std::move(bodyInner))),
        hardLine(),
        docText("}"),
    }));
  }

  /** What an operator's left operand needs. A right-associative operator's left operand needs
   *  parentheses: `(a ?? b) ?? c` is not `a ?? b ?? c`. Some keep parentheses the parser does not
   *  need, because the code reads otherwise without them: `(a < b) == c` (a chained comparison),
   *  `(a ** b) ** c` and `(-a) ** b` (`**` binds tighter than `-` in other languages). */
  [[nodiscard]] static auto leftOperandPrecedence(Precedence level) -> Precedence {
    if (level == Precedence::Power) {
      return Precedence::Postfix;
    }
    return isRightAssociative(level) || level == Precedence::Comparison ? tighterPrecedence(level)
                                                                        : level;
  }

  [[nodiscard]] static auto rightOperandPrecedence(Precedence level) -> Precedence {
    return isRightAssociative(level) ? level : tighterPrecedence(level);
  }

  auto collectRepeatedBinaryOperands(const Expression* expr, TokenType op,
                                     std::vector<const Expression*>& operands) const -> bool {
    auto const* binary = llvm::dyn_cast_if_present<BinaryOp>(expr);
    if (binary == nullptr || binary->getOperator() != op ||
        leftOperandPrecedence(precedence(binary)) != precedence(binary)) {
      operands.push_back(expr);
      return false;
    }

    // Only the left spine: operators are left-associative, so `a - b - c` is `(a - b) - c`. A
    // right operand with the same operator was parenthesized (`a - (b - c)`) and stays one
    // operand (formatted with its parentheses); flattening it changed what the code computes.
    collectRepeatedBinaryOperands(binary->getLeft(), op, operands);
    operands.push_back(binary->getRight());
    return true;
  }

  /** An operand of an infix operator. A cast written in parentheses keeps them, which the parser
   *  does not need (`(n as int) % 3`): languages disagree on how tightly `as` binds. One written
   *  without them is left so (`n as int % 3`). */
  [[nodiscard]] auto formatInfixOperand(const Expression* operand, Precedence level,
                                        bool typeFollows) -> Doc {
    const auto* cast = llvm::dyn_cast<CastOp>(operand);
    return formatExpression(operand,
                            cast != nullptr && cast->isParenthesized() ? Precedence::Primary : level,
                            typeFollows);
  }

  /** \p operands joined by \p op; \p typeFollows as for `formatExpression`. */
  [[nodiscard]] auto formatRepeatedBinaryChain(TokenType op,
                                               const std::vector<const Expression*>& operands,
                                               Precedence level, bool typeFollows) -> Doc {
    std::vector<Doc> parts;
    parts.reserve(operands.size() * 2U);
    bool const opContinuesType = continuesType(op);
    parts.push_back(formatInfixOperand(operands.front(), level, opContinuesType));
    for (size_t i = 1; i < operands.size(); ++i) {
      bool const last = i + 1 == operands.size();
      parts.push_back(
          docNest(INDENT_WIDTH, docs({softLine(), docText(std::string(operatorSpelling(op)) + " "),
                                      formatInfixOperand(operands[i], tighterPrecedence(level),
                                                         last ? typeFollows : opContinuesType)})));
    }
    return docGroup(docs(std::move(parts)));
  }

  [[nodiscard]] auto formatTrailingComment(const Statement* node) -> Doc {
    if (!node->getTrailingComment().has_value()) {
      return lesma::pretty::nil();
    }
    return docText(" " + node->getTrailingComment()->text);
  }

  /** The comments before the closing brace of \p node (a Statement or a MatchExpr), if any. */
  template <typename Node>
  [[nodiscard]] auto formatTrailingDetachedComments(const Node* node) -> Doc {
    if (node == nullptr || node->getTrailingDetachedComments().empty()) {
      return lesma::pretty::nil();
    }
    return docs({repeatHardLines(node->getExtraBlankLinesBeforeTrailingDetachedComments()),
                 formatCommentDocs(node->getTrailingDetachedComments())});
  }

  // Canonical statement spacing:
  // - one newline between statements
  // - top-level import blocks and major declarations keep at least one separating blank line
  // - user-authored blank lines may request one extra blank line, but spacing is capped
  // - comments stay attached to the following statement or trailing container position
  template <typename Statements>
  [[nodiscard]] auto formatStatements(const Statements& statements, const Statement* container,
                                      bool topLevel) -> Doc {
    std::vector<Doc> out;
    Statement const* previous = nullptr;
    for (const Statement* statement : statements) {
      if (previous != nullptr) {
        unsigned structuralExtraBlankLines =
            topLevel && isMajorDeclaration(previous) && isMajorDeclaration(statement) ? 1U : 0U;
        if ((topLevel && llvm::isa<Import>(previous) != llvm::isa<Import>(statement)) ||
            (llvm::isa<VarDecl>(previous) && llvm::isa<FuncDecl>(statement))) {
          structuralExtraBlankLines = 1U;
        }
        unsigned const totalHardLines =
            1U + std::max(structuralExtraBlankLines, statement->getExtraBlankLinesBefore());
        out.push_back(repeatHardLines(totalHardLines));
      }
      Doc leadingComments = formatCommentDocs(statement->getLeadingComments());
      if (!isNilDoc(leadingComments)) {
        out.push_back(leadingComments);
        out.push_back(repeatHardLines(1U + statement->getExtraBlankLinesAfterLeadingComments()));
      }
      out.push_back(formatStatement(statement) + formatTrailingComment(statement));
      previous = statement;
    }
    Doc trailingComments = formatTrailingDetachedComments(container);
    if (!isNilDoc(trailingComments)) {
      if (previous != nullptr) {
        out.push_back(hardLine());
      }
      out.push_back(trailingComments);
    }
    return docs(std::move(out));
  }

  [[nodiscard]] auto formatStatement(const Statement* node) -> Doc {
    switch (node->getKind()) {
    case ASTKind::Import:
      return formatImport(llvm::cast<Import>(node));
    case ASTKind::ReExport: {
      std::vector<Doc> names;
      for (const ImportedNameBinding& binding : llvm::cast<ReExport>(node)->getNames()) {
        names.push_back(docText(binding.alias.empty() ? binding.name
                                                      : binding.name + " as " + binding.alias));
      }
      return docs({docText("export "), docJoin(docText(", "), names)});
    }
    case ASTKind::TypeAlias: {
      auto const* typeAlias = llvm::cast<TypeAlias>(node);
      return docs({docText(typeAlias->isExported() ? "export type " : "type "),
                   docText(typeAlias->getIdentifier()), docText(" = "),
                   formatType(typeAlias->getAliasedType())});
    }
    case ASTKind::Enum:
      return formatEnum(llvm::cast<Enum>(node));
    case ASTKind::Class:
      return formatClass(llvm::cast<Class>(node));
    case ASTKind::Extension:
      return formatExtension(llvm::cast<Extension>(node));
    case ASTKind::TraitDecl:
      return formatTrait(llvm::cast<TraitDecl>(node));
    case ASTKind::VarDecl:
      return formatVarDecl(llvm::cast<VarDecl>(node));
    case ASTKind::If:
      return formatIf(llvm::cast<If>(node));
    case ASTKind::While: {
      auto const* whileStmt = llvm::cast<While>(node);
      return docs({docText("while "), formatExpression(whileStmt->getCond()), docText(" "),
                   formatBlock(whileStmt->getBlock())});
    }
    case ASTKind::ForIn: {
      auto const* forStmt = llvm::cast<ForIn>(node);
      std::string names;
      for (Literal* name : forStmt->getLoopNames()) {
        names += (names.empty() ? "" : ", ") + name->getValue();
      }
      return docs({docText("for "), docText(names), docText(" in "),
                   formatExpression(forStmt->getIterable()), docText(" "),
                   formatBlock(forStmt->getBlock())});
    }
    case ASTKind::FuncDecl:
      return formatFuncDecl(llvm::cast<FuncDecl>(node));
    case ASTKind::ExternFuncDecl:
      return formatExternFuncDecl(llvm::cast<ExternFuncDecl>(node));
    case ASTKind::Assignment: {
      auto const* assignment = llvm::cast<Assignment>(node);
      if (assignment->assignsSeveral()) {
        // `a, b = b, a`: targets and values without parentheses.
        auto commaSeparated = [this](const std::vector<Expression*>& expressions) -> Doc {
          std::vector<Doc> parts;
          for (Expression* expression : expressions) {
            if (!parts.empty()) {
              parts.push_back(docText(", "));
            }
            parts.push_back(formatExpression(expression));
          }
          return docs(std::move(parts));
        };
        Expression* values = assignment->getRightHandSide();
        auto* valueList = llvm::dyn_cast<TupleLiteral>(values);
        return docs({flatDoc(commaSeparated(assignment->getTargets())), docText(" = "),
                     valueList != nullptr ? commaSeparated(valueList->getElements())
                                          : formatExpression(values)});
      }
      // The parser finds an assignment by its `=` on the statement's first line, so the target
      // never breaks (`self\n.h = ...` would not parse).
      return docs({flatDoc(formatExpression(assignment->getLeftHandSide())), docText(" "),
                   docText(std::string(operatorSpelling(assignment->getOperator()))), docText(" "),
                   formatExpression(assignment->getRightHandSide())});
    }
    case ASTKind::ExpressionStatement:
      return formatExpression(llvm::cast<ExpressionStatement>(node)->getExpression());
    case ASTKind::Break:
      return docText("break");
    case ASTKind::Continue:
      return docText("continue");
    case ASTKind::Return: {
      auto const* value = llvm::cast<Return>(node)->getValue();
      return value == nullptr ? docText("return")
                              : docs({docText("return "), formatExpression(value)});
    }
    case ASTKind::Defer:
      return docs({docText("defer "), formatStatement(llvm::cast<Defer>(node)->getStatement())});
    case ASTKind::Throw:
      return docs({docText("throw "), formatExpression(llvm::cast<Throw>(node)->getValue())});
    case ASTKind::UnimplementedStatement:
      return docText(llvm::cast<UnimplementedStatement>(node)->getMessage());
    default:
      llvm::report_fatal_error("SourceFormatter: unhandled Statement subclass");
    }
  }

  [[nodiscard]] auto formatBlock(const Compound* block) -> Doc {
    return braced(formatStatements(block->getChildren(), block, false));
  }

  [[nodiscard]] auto formatBlockExpr(const BlockExpr* block) -> Doc {
    std::vector<Doc> lines{
        formatStatements(block->getBody()->getChildren(), block->getBody(), false)};
    if (block->getTailExpr() != nullptr) {
      if (!isNilDoc(lines.front())) {
        lines.push_back(hardLine());
      }
      lines.push_back(formatExpression(block->getTailExpr()));
    }
    return braced(docs(std::move(lines)));
  }

  [[nodiscard]] auto formatImport(const Import* node) -> Doc {
    std::string const target = formatImportTarget(node);
    if (node->getImportAll() && !node->getImportScope()) {
      std::vector<Doc> parts{docText("import "), docText(target)};
      std::string const alias = node->getAlias();
      if (!alias.empty() && alias != defaultImportAlias(node)) {
        parts.push_back(docText(" as "));
        parts.push_back(docText(alias));
      }
      return docs(std::move(parts));
    }
    if (node->getImportAll() && node->getImportScope()) {
      return docs({docText("from "), docText(target), docText(" import *")});
    }
    std::vector<Doc> names =
        mapDocs(node->getImportedNames(), [](const ImportedNameBinding& binding) {
          bool const renamed = !binding.alias.empty() && binding.alias != binding.name;
          return docText(renamed ? binding.name + " as " + binding.alias : binding.name);
        });
    return docs(
        {docText("from "), docText(target), docText(" import "), docJoin(docText(", "), names)});
  }

  /** `@name(arguments)`, one per line, before the declaration they belong to. */
  [[nodiscard]] auto formatDecorators(const Decorated* node) -> Doc {
    std::vector<Doc> lines;
    for (const Decorator& decorator : node->getDecorators()) {
      lines.push_back(docText("@" + decorator.name));
      if (decorator.hasArgumentList) {
        lines.push_back(
            wrapDelimited("(", formatExpressions(NodeList<Expression>(decorator.arguments)), ")"));
      }
      lines.push_back(hardLine());
    }
    return docs(std::move(lines));
  }

  [[nodiscard]] auto formatEnum(const Enum* node) -> Doc {
    std::vector<Doc> head{formatDecorators(node)};
    llvm::append_range(head, declarationHead(node->isExported(), "enum", node->getIdentifier(),
                                             node->getGenericParamDecls()));
    std::vector<Doc> bodyDocs;
    std::vector<EnumValueDecl> const& values = node->getValueDecls();
    for (size_t i = 0; i < values.size(); ++i) {
      if (i > 0U) {
        bodyDocs.push_back(repeatHardLines(1U + values[i].extraBlankLinesBefore));
      }
      Doc leading = formatCommentDocs(values[i].leadingComments);
      if (!isNilDoc(leading)) {
        bodyDocs.push_back(leading);
        bodyDocs.push_back(hardLine());
      }
      bodyDocs.push_back(docText(values[i].name));
      if (!values[i].payloadTypes.empty()) {
        bodyDocs.push_back(wrapDelimited("(", formatTypes(values[i].payloadTypes), ")"));
      }
      if (values[i].trailingComment.has_value()) {
        bodyDocs.push_back(docText(" " + values[i].trailingComment->text));
      }
    }
    {
      ScopedNominalMemberContext memberContext(nominalMemberDepth);
      Doc methodsDoc = formatStatements(node->getMethods(), node, false);
      if (!isNilDoc(methodsDoc)) {
        if (!bodyDocs.empty()) {
          bodyDocs.push_back(hardLine());
          bodyDocs.push_back(hardLine());
        }
        bodyDocs.push_back(methodsDoc);
      }
    }
    Doc detached = formatTrailingDetachedComments(node);
    if (!isNilDoc(detached)) {
      if (!bodyDocs.empty()) {
        bodyDocs.push_back(hardLine());
      }
      bodyDocs.push_back(detached);
    }
    return docs({docs(std::move(head)), docText(" "), braced(docs(std::move(bodyDocs)))});
  }

  /// One index of `a[...]`; a slice as written, `start:end:step`, its `null` parts left out.
  [[nodiscard]] auto formatSubscriptIndex(const Expression* index) -> Doc {
    auto const* slice = llvm::dyn_cast<FuncCall>(index);
    if (slice == nullptr || !slice->isSliceSyntax()) {
      return formatExpression(index);
    }
    auto part = [this](const Expression* written) -> Doc {
      auto const* literal = llvm::dyn_cast<Literal>(written);
      return literal != nullptr && literal->getType() == TokenType::NIL ? docText("")
                                                                        : formatExpression(written);
    };
    std::vector<Expression*> const parts = slice->getArguments();
    std::vector<Doc> out{part(parts[0]), docText(":"), part(parts[1])};
    if (auto const* step = llvm::dyn_cast<Literal>(parts[2]);
        step == nullptr || step->getType() != TokenType::NIL) {
      out.push_back(docText(":"));
      out.push_back(part(parts[2]));
    }
    return docs(std::move(out));
  }

  [[nodiscard]] auto formatExtension(const Extension* node) -> Doc {
    ScopedNominalMemberContext memberContext(nominalMemberDepth);
    return docs({docText(node->isExported() ? "export extension " : "extension "),
                 formatType(node->getTarget()), docText(" "),
                 braced(formatStatements(node->getMethods(), node, false))});
  }

  [[nodiscard]] auto formatTrait(const TraitDecl* node) -> Doc {
    Doc headDoc = docGroup(docs(declarationHead(node->isExported(), "trait", node->getIdentifier(),
                                                node->getGenericParamDecls())));
    ScopedNominalMemberContext memberContext(nominalMemberDepth);
    return docs(
        {headDoc, docText(" "), braced(formatStatements(node->getRequirements(), node, false))});
  }

  [[nodiscard]] auto formatClass(const Class* node) -> Doc {
    std::vector<Doc> head = declarationHead(node->isExported(), "class", node->getIdentifier(),
                                            node->getGenericParamDecls());
    if (node->getBaseType() != nullptr) {
      head.push_back(docText(" : "));
      head.push_back(formatType(node->getBaseType()));
    }
    if (!node->getImplTraitNames().empty()) {
      std::vector<Doc> implDocs;
      auto const& traitNames = node->getImplTraitNames();
      auto const& traitTypeArgs = node->getImplTraitTypeArgs();
      for (size_t i = 0; i < traitNames.size(); ++i) {
        implDocs.push_back(docText(traitNames[i]));
        if (!traitTypeArgs[i].empty()) {
          implDocs.back() =
              implDocs.back() + wrapDelimited("<", formatTypes(traitTypeArgs[i]), ">");
        }
      }
      // The `impl` list moves to a line of its own when the head is too long.
      Doc implList = docGroup(docJoin(docs({docText(","), softLine()}), implDocs));
      head.push_back(docNest(INDENT_WIDTH, docs({softLine(), docText("impl "), implList})));
    }
    Doc headDoc = docs({formatDecorators(node), docGroup(docs(std::move(head)))});

    std::vector<Statement*> members;
    for (VarDecl* field : node->getFields()) {
      members.push_back(field);
    }
    for (FuncDecl* method : node->getMethods()) {
      members.push_back(method);
    }
    std::sort(members.begin(), members.end(), [](const Statement* lhs, const Statement* rhs) {
      return lhs->getStart().getPointer() < rhs->getStart().getPointer();
    });
    ScopedNominalMemberContext memberContext(nominalMemberDepth);
    return docs({headDoc, docText(" "), braced(formatStatements(members, node, false))});
  }

  [[nodiscard]] auto formatVarDecl(const VarDecl* node) -> Doc {
    std::vector<Doc> parts;
    if (node->isExported() && nominalMemberDepth == 0) {
      parts.push_back(docText("export "));
    }
    if (node->getIsPrivate()) {
      parts.push_back(docText("private "));
    }
    if (node->getIsStatic()) {
      parts.push_back(docText("static "));
    }
    parts.push_back(docText(node->getMutability() ? "var " : "let "));
    // `let a, b = f()` stays on one line: a break between the names would not parse back as one
    // declaration.
    parts.push_back(docJoin(docText(", "), mapDocs(node->getVarLiterals(), [](const Literal* var) {
                              return docText(var->getValue());
                            })));
    if (node->getType() != nullptr) {
      parts.push_back(docText(": "));
      parts.push_back(formatType(node->getType()));
    }
    if (node->getValue() != nullptr) {
      parts.push_back(docText(" = "));
      parts.push_back(formatExpression(node->getValue()));
    }
    return docs(std::move(parts));
  }

  [[nodiscard]] auto formatIf(const If* node) -> Doc {
    auto conds = node->getConds();
    auto blocks = node->getBlocks();
    std::vector<Doc> parts{
        docText("if "),
        formatExpression(conds[0]),
        docText(" "),
        formatBlock(blocks[0]),
    };
    for (size_t i = 1; i < conds.size(); ++i) {
      Doc leading = formatCommentDocs(node->getBranchLeadingComments(i));
      unsigned const blankLines = node->getBranchExtraBlankLinesBefore(i);
      bool const breakBeforeElse = !isNilDoc(leading) || blankLines > 0U;
      if (breakBeforeElse) {
        parts.push_back(repeatHardLines(1U + blankLines));
        if (!isNilDoc(leading)) {
          parts.push_back(leading);
          parts.push_back(hardLine());
        }
      }
      parts.push_back(docText(breakBeforeElse ? "else " : " else "));
      if (!llvm::isa<Else>(conds[i])) {
        parts.push_back(docText("if "));
        parts.push_back(formatExpression(conds[i]));
        parts.push_back(docText(" "));
      }
      parts.push_back(formatBlock(blocks[i]));
    }
    return docs(std::move(parts));
  }

  /** ` -> T`; nothing for `void`, which is not written. */
  [[nodiscard]] auto formatReturnType(const TypeExpr* type) -> Doc {
    return isVoidType(type) || type == nullptr ? lesma::pretty::nil()
                                               : docs({docText(" -> "), formatType(type)});
  }

  /** ` throws`, ` throws E`: between a parameter list and the result. */
  [[nodiscard]] auto formatThrows(bool present, const TypeExpr* errors) -> Doc {
    if (!present) {
      return lesma::pretty::nil();
    }
    return errors == nullptr ? docText(" throws") : docs({docText(" throws "), formatType(errors)});
  }

  [[nodiscard]] auto formatTryExpr(const TryExpr* node) -> Doc {
    static constexpr std::array<const char*, 4> KEYWORDS{"try ", "try? ", "try! ", "try "};
    if (node->coversAssignment()) {
      // `try a[i] = v`: the block holds the one assignment.
      const auto* block = llvm::cast<BlockExpr>(node->getOperand());
      return docs({docText(KEYWORDS.at(static_cast<size_t>(node->getMode()))),
                   formatStatement(block->getBody()->getChildren().front())});
    }
    // A `try` as the code of another is written in parentheses (the inner one would take the
    // outer one's `catch` otherwise).
    std::vector<Doc> parts{
        docText(KEYWORDS.at(static_cast<size_t>(node->getMode()))),
        formatExpression(node->getOperand(), llvm::isa<TryExpr>(node->getOperand())
                                                 ? Precedence::Or
                                                 : Precedence::Lowest)};
    for (const CatchClause& clause : node->getClauses()) {
      parts.push_back(docText(clause.name.empty() ? " catch " : " catch " + clause.name));
      if (clause.type != nullptr) {
        parts.push_back(docText(": "));
        parts.push_back(formatType(clause.type.get()));
      }
      if (!clause.name.empty()) {
        parts.push_back(docText(" "));
      }
      parts.push_back(formatExpression(clause.body.get()));
    }
    return docs(std::move(parts));
  }

  [[nodiscard]] auto formatFuncDecl(const FuncDecl* node) -> Doc {
    std::vector<Doc> parts{formatDecorators(node)};
    if (node->isExported() && nominalMemberDepth == 0) {
      parts.push_back(docText("export "));
    }
    if (node->getIsPrivate()) {
      parts.push_back(docText("private "));
    }
    if (node->getDeclaresOverload()) {
      parts.push_back(docText("overload "));
    }
    if (node->getIsStatic()) {
      parts.push_back(docText("static "));
    }
    if (node->isAsync()) {
      parts.push_back(docText("async "));
    }
    parts.push_back(docText("func "));
    parts.push_back(formatFunctionName(node->getName(), node->getOverloadGlyphSpan().isValid()));
    if (node->isFailable()) {
      parts.push_back(docText("?"));
    }
    parts.push_back(formatGenericParams(node->getGenericParamDecls()));
    parts.push_back(formatParameters(node->getParameters(), node->getVarArgs()));
    parts.push_back(formatThrows(node->canThrow(), node->getThrowsType()));
    parts.push_back(formatReturnType(node->getReturnType()));
    if (node->getBody() != nullptr) {
      parts.push_back(docText(" "));
      parts.push_back(formatBlock(node->getBody()));
    }
    return docs(std::move(parts));
  }

  [[nodiscard]] auto formatExternFuncDecl(const ExternFuncDecl* node) -> Doc {
    std::vector<Doc> parts;
    if (node->isExported()) {
      parts.push_back(docText("export "));
    }
    parts.push_back(docText("func extern "));
    if (!node->getLibrary().empty()) {
      parts.push_back(docText("\"" + escapeString(node->getLibrary()) + "\" "));
    }
    parts.push_back(docText(node->getName()));
    parts.push_back(formatGenericParams(node->getGenericParamDecls()));
    parts.push_back(formatParameters(node->getParameters(), node->getVarArgs()));
    parts.push_back(formatReturnType(node->getReturnType()));
    return docs(std::move(parts));
  }

  [[nodiscard]] auto formatFunctionName(const std::string& name, bool overloadSpanValid) -> Doc {
    if (overloadSpanValid) {
      if (auto surface = OperatorUtils::surfaceSpellingForMangledOperator(name);
          surface.has_value()) {
        return docText(std::string(*surface));
      }
    }
    return docText(name);
  }

  [[nodiscard]] auto formatGenericParams(const std::vector<GenericParamDecl>& genericParams)
      -> Doc {
    if (genericParams.empty()) {
      return lesma::pretty::nil();
    }
    std::vector<Doc> docsOut;
    for (const GenericParamDecl& param : genericParams) {
      docsOut.push_back(docText(param.isPack ? param.name + "..." : param.name));
      if (!param.traitBounds.empty()) {
        docsOut.back() = docs({docsOut.back(), docText(": "),
                               docJoin(docText(" & "), mapDocs(param.traitBounds, docText))});
      }
    }
    return wrapDelimited("<", docsOut, ">");
  }

  [[nodiscard]] auto formatParameters(NodeList<Parameter> parameters, bool varargs) -> Doc {
    std::vector<Doc> docsOut;
    for (const Parameter* parameter : parameters) {
      std::vector<Doc> parts{docText(parameter->name)};
      if (parameter->variadic && parameter->type != nullptr &&
          parameter->type->getTypeArgs().size() == 1U) {
        // `xs: T...`, which the parser holds as `list<T>`.
        parts.push_back(docText(": "));
        parts.push_back(formatType(parameter->type->getTypeArgs()[0]));
        parts.push_back(docText("..."));
      } else if (parameter->type != nullptr) {
        parts.push_back(docText(": "));
        parts.push_back(formatType(parameter->type.get()));
      }
      if (parameter->defaultVal != nullptr) {
        parts.push_back(docText(" = "));
        parts.push_back(formatExpression(parameter->defaultVal.get()));
      }
      docsOut.push_back(docs(std::move(parts)));
    }
    if (varargs) {
      docsOut.push_back(docText("..."));
    }
    return wrapDelimited("(", docsOut, ")");
  }

  [[nodiscard]] auto formatType(const TypeExpr* type) -> Doc {
    if (type != nullptr && type->isSpread()) {
      return docs({formatUnspreadType(type), docText("...")});
    }
    return formatUnspreadType(type);
  }

  /** A type as written, without the `...` of a pack (`A...`). */
  [[nodiscard]] auto formatUnspreadType(const TypeExpr* type) -> Doc {
    if (type == nullptr) {
      return docText("void");
    }
    switch (type->getType()) {
    case TokenType::PTR_TYPE:
      return docs({docText("*"), formatType(type->getElementType())});
    case TokenType::CUSTOM_TYPE: {
      if (type->getTypeArgs().empty()) {
        return docText(type->getName());
      }
      // Type arguments stay on one line: breaking `list<str>` to fit a long declaration (which
      // then wraps its value anyway) only made it unreadable.
      return docs({docText(type->getLookupName() + "<"),
                   docJoin(docText(", "), formatTypes(type->getTypeArgs())), docText(">")});
    }
    case TokenType::FUNC_TYPE: {
      return docs({docText("func"), wrapDelimited("(", formatTypes(type->getParams()), ")"),
                   formatThrows(type->isThrowing(), type->getThrowsType()),
                   formatReturnType(type->getReturnType())});
    }
    case TokenType::TUPLE_TYPE:
      return formatTuple(formatTypes(type->getParams()));
    case TokenType::UNION_TYPE: {
      auto arms = type->getParams();
      // A function member is parenthesized: `(func() -> int)?` is an optional function,
      // `func() -> int?` a function returning an optional.
      auto formatArm = [this](const TypeExpr* arm) -> Doc {
        Doc doc = formatType(arm);
        return arm->getType() == TokenType::FUNC_TYPE ? docs({docText("("), doc, docText(")")})
                                                      : doc;
      };
      // `T | null` (in either order) is written `T?`.
      if (arms.size() == 2U) {
        bool const firstIsNull = arms[0]->getType() == TokenType::NIL;
        if (firstIsNull != (arms[1]->getType() == TokenType::NIL)) {
          return docs({formatArm(arms[firstIsNull ? 1 : 0]), docText("?")});
        }
      }
      return docJoin(docText(" | "),
                     mapDocs(arms, [&](const auto& arm) { return formatArm(&*arm); }));
    }
    default:
      return docText(type->getName());
    }
  }

  /** `(a, b)`; a single element keeps its comma: `(a,)`. */
  [[nodiscard]] static auto formatTuple(const std::vector<Doc>& elements) -> Doc {
    if (elements.size() == 1U) {
      return docs({docText("("), elements.front(), docText(",)")});
    }
    return wrapDelimited("(", elements, ")");
  }

  /** \p expr where its parent needs at least \p parentPrecedence. \p typeFollows: the token
   *  written after it would continue a type (`(x as T) | y`, `(a + x as T) < b`), so an
   *  expression that ends with a type (`as T`, `is T`) needs parentheses. */
  [[nodiscard]] auto formatExpression(const Expression* expr,
                                      Precedence parentPrecedence = Precedence::Lowest,
                                      bool typeFollows = false) -> Doc {
    if (expr == nullptr) {
      return docText("nil");
    }
    bool const parenthesize =
        precedence(expr) < parentPrecedence || (typeFollows && llvm::isa<CastOp, IsOp>(expr));
    Doc result = formatUnparenthesized(expr, typeFollows && !parenthesize);
    if (parenthesize) {
      return docs({docText("("), result, docText(")")});
    }
    return result;
  }

  [[nodiscard]] auto formatUnparenthesized(const Expression* expr, bool typeFollows) -> Doc {
    Precedence const level = precedence(expr);
    switch (expr->getKind()) {
    case ASTKind::Literal:
      return formatLiteral(llvm::cast<Literal>(expr));
    case ASTKind::StringInterpolation:
      return formatStringInterpolation(llvm::cast<StringInterpolation>(expr));
    case ASTKind::TypeExpr:
      return formatType(llvm::cast<TypeExpr>(expr));
    case ASTKind::LambdaExpr:
      return formatLambda(llvm::cast<LambdaExpr>(expr));
    case ASTKind::FuncCall:
      return formatFuncCall(llvm::cast<FuncCall>(expr));
    case ASTKind::CallExpr: {
      auto const* callExpr = llvm::cast<CallExpr>(expr);
      return docs({formatExpression(callExpr->getCallee(), level),
                   formatCallArguments(callExpr->getCall())});
    }
    case ASTKind::SuperExpr:
      return docText("super");
    case ASTKind::BinaryOp: {
      auto const* binary = llvm::cast<BinaryOp>(expr);
      std::vector<const Expression*> operands;
      if (collectRepeatedBinaryOperands(binary, binary->getOperator(), operands) &&
          operands.size() > 2U) {
        return formatRepeatedBinaryChain(binary->getOperator(), operands, level, typeFollows);
      }
      return formatGroupedInfix(
          formatInfixOperand(binary->getLeft(), leftOperandPrecedence(level),
                             continuesType(binary->getOperator())),
          std::string(operatorSpelling(binary->getOperator())),
          formatInfixOperand(binary->getRight(), rightOperandPrecedence(level), typeFollows));
    }
    case ASTKind::SubscriptOp: {
      auto const* subscript = llvm::cast<SubscriptOp>(expr);
      std::vector<Doc> indices;
      for (Expression* index : subscript->getIndices()) {
        indices.push_back(formatSubscriptIndex(index));
      }
      return docs({formatExpression(subscript->getLeft(), level), docText("["),
                   docJoin(docText(", "), indices), docText("]")});
    }
    case ASTKind::DotOp:
      return formatDotChain(expr);
    case ASTKind::CastOp: {
      auto const* cast = llvm::cast<CastOp>(expr);
      return formatGroupedInfix(formatExpression(cast->getExpression(), level), "as",
                                formatType(cast->getType()));
    }
    case ASTKind::IsOp: {
      auto const* isOp = llvm::cast<IsOp>(expr);
      return formatGroupedInfix(formatExpression(isOp->getLeft(), leftOperandPrecedence(level)),
                                std::string(operatorSpelling(isOp->getOperator())),
                                formatType(isOp->getRight()));
    }
    case ASTKind::UnaryOp: {
      auto const* unary = llvm::cast<UnaryOp>(expr);
      // Operands of every prefix operator, `not` included, are parenthesized unless they are
      // postfix or primary expressions (`not (a == b)` keeps its parentheses, which the parser
      // does not need).
      Precedence operandPrecedence = Precedence::Prefix;
      if (auto const* inner = llvm::dyn_cast<UnaryOp>(unary->getExpression());
          inner != nullptr && unary->getOperator() == TokenType::NOT &&
          inner->getOperator() == TokenType::NOT) {
        operandPrecedence = Precedence::Not; // `not not x`
      }
      std::string op{operatorSpelling(unary->getOperator())};
      return docs({docText(unary->getOperator() == TokenType::NOT ||
                                   unary->getOperator() == TokenType::AWAIT
                               ? op + " "
                               : op),
                   formatExpression(unary->getExpression(), operandPrecedence, typeFollows)});
    }
    case ASTKind::MatchExpr:
      return formatMatchExpr(llvm::cast<MatchExpr>(expr));
    case ASTKind::BlockExpr:
      return formatBlockExpr(llvm::cast<BlockExpr>(expr));
    case ASTKind::TryExpr:
      return formatTryExpr(llvm::cast<TryExpr>(expr));
    case ASTKind::ListLiteral:
      return wrapDelimited("[", formatExpressions(llvm::cast<ListLiteral>(expr)->getElements()),
                           "]");
    case ASTKind::DictLiteral: {
      auto const* dict = llvm::cast<DictLiteral>(expr);
      std::vector<Doc> entries;
      for (size_t i = 0; i < dict->getKeys().size(); ++i) {
        entries.push_back(docs({formatExpression(dict->getKeys()[i]), docText(": "),
                                formatExpression(dict->getValues()[i])}));
      }
      return wrapDelimited("{", entries, "}");
    }
    case ASTKind::TupleLiteral:
      return formatTuple(formatExpressions(llvm::cast<TupleLiteral>(expr)->getElements()));
    case ASTKind::Else:
      return docText("else");
    default:
      llvm::report_fatal_error("SourceFormatter: unhandled Expression subclass");
    }
  }

  [[nodiscard]] auto formatLiteral(const Literal* literal) -> Doc {
    if (literal->getType() == TokenType::STRING) {
      // A string keeps its escapes as written (`\x1b`, `\e` and `\u{1b}` are the same value).
      llvm::SMRange const span = literal->getSpan();
      if (span.isValid() && span.End.getPointer() - span.Start.getPointer() >= 2 &&
          span.Start.getPointer()[0] == '"' && span.End.getPointer()[-1] == '"') {
        return docText(std::string(span.Start.getPointer(), span.End.getPointer()));
      }
      return docText(quoteString(literal->getValue()));
    }
    if (literal->getType() == TokenType::INTEGER || literal->getType() == TokenType::DOUBLE) {
      // A number keeps its digit separators as written (`1_000`); its value has none.
      llvm::SMRange const span = literal->getSpan();
      if (span.isValid()) {
        std::string written(span.Start.getPointer(), span.End.getPointer());
        std::string withoutSeparators = written;
        std::erase(withoutSeparators, '_');
        if (withoutSeparators == literal->getValue()) {
          return docText(written);
        }
      }
    }
    return docText(literal->getValue());
  }

  [[nodiscard]] auto formatStringInterpolation(const StringInterpolation* interpolation) -> Doc {
    std::string rendered = "\"";
    std::vector<std::string> const& chunks = interpolation->getChunks();
    std::vector<std::string> const& written = interpolation->getWrittenChunks();
    bool const keepWritten = written.size() == chunks.size();
    auto chunkText = [&](size_t i) {
      return keepWritten ? written[i] : escapeString(chunks[i]);
    };
    auto exprs = interpolation->getExprs();
    for (size_t i = 0; i < exprs.size(); ++i) {
      rendered += chunkText(i);
      rendered += "${";
      rendered +=
          lesma::pretty::layout(formatExpression(exprs[i]), clampWidth(INTERPOLATION_FLAT_WIDTH));
      while (!rendered.empty() && rendered.back() == '\n') {
        rendered.pop_back();
      }
      rendered += "}";
    }
    rendered += chunkText(chunks.size() - 1);
    rendered += "\"";
    return docText(rendered);
  }

  [[nodiscard]] auto formatLambda(const LambdaExpr* node) -> Doc {
    std::vector<Doc> parts{docText("func"), formatGenericParams(node->getGenericParamDecls()),
                           formatParameters(node->getParameters(), false)};
    parts.push_back(formatReturnType(node->getReturnType()));
    if (node->isExpressionBody()) {
      parts.push_back(docText(" => "));
      parts.push_back(formatExpression(node->getExpressionBody()));
    } else {
      parts.push_back(docText(" "));
      parts.push_back(formatBlock(node->getBlockBody()));
    }
    return docs(std::move(parts));
  }

  [[nodiscard]] auto formatFuncCall(const FuncCall* node) -> Doc {
    std::vector<Doc> parts{docText(node->getName())};
    if (!node->getExplicitTypeArgs().empty()) {
      parts.push_back(wrapDelimited("<", formatTypes(node->getExplicitTypeArgs()), ">"));
    }
    parts.push_back(formatCallArguments(node));
    return docs(std::move(parts));
  }

  /** `(a, b)`, or `(a, args...)` when the last argument is a pack. */
  [[nodiscard]] auto formatCallArguments(const FuncCall* node) -> Doc {
    std::vector<Doc> arguments = formatExpressions(node->getArguments());
    if (node->spreadsLastArgument() && !arguments.empty()) {
      arguments.back() = docs({arguments.back(), docText("...")});
    }
    return wrapDelimited("(", arguments, ")");
  }
};

} // namespace

// Lexes and parses (with comment trivia) the buffer \p mainBufferId of \p sourceMgr.
static auto parseBufferForFormatting(std::shared_ptr<llvm::SourceMgr> sourceMgr,
                                     unsigned mainBufferId, std::string filePath)
    -> std::expected<FormattingParseResult, FormattingError> {
  try {
    auto lexer = std::make_unique<Lexer>(sourceMgr, nullptr, filePath);
    lexer->scanAll();

    auto parser =
        std::make_unique<Parser>(lexer->getTokens(), nullptr, sourceMgr, mainBufferId, filePath);
    parser->parseWithTrivia();
    return FormattingParseResult{
        .sourceMgr = std::move(sourceMgr),
        .mainBufferId = mainBufferId,
        .filePath = std::move(filePath),
        .lexer = std::move(lexer),
        .parser = std::move(parser),
    };
  } catch (const LesmaError& err) {
    return std::unexpected(FormattingError{
        .message = err.what(),
        .span = err.getSpan(),
        .sourceMgr = sourceMgr,
        .bufferId = mainBufferId,
        .filePath = filePath,
    });
  }
}

auto lesma::parseFileForFormatting(const std::filesystem::path& path)
    -> std::expected<FormattingParseResult, FormattingError> {
  auto sourceMgr = std::make_shared<llvm::SourceMgr>();
  std::string filePath = std::filesystem::absolute(path).string();
  auto buffer = llvm::MemoryBuffer::getFileAsStream(filePath);
  if (!buffer) {
    return std::unexpected(FormattingError{
        .message = "Could not read file: " + filePath,
        .span = llvm::SMRange(),
        .sourceMgr = nullptr,
        .bufferId = 0,
        .filePath = filePath,
    });
  }
  unsigned const mainBufferId = sourceMgr->AddNewSourceBuffer(std::move(*buffer), llvm::SMLoc());
  return parseBufferForFormatting(std::move(sourceMgr), mainBufferId, std::move(filePath));
}

auto lesma::parseSourceForFormatting(std::string source, std::string logicalPath)
    -> std::expected<FormattingParseResult, FormattingError> {
  auto sourceMgr = std::make_shared<llvm::SourceMgr>();
  unsigned const mainBufferId = sourceMgr->AddNewSourceBuffer(
      llvm::MemoryBuffer::getMemBufferCopy(source, logicalPath), llvm::SMLoc());
  return parseBufferForFormatting(std::move(sourceMgr), mainBufferId, std::move(logicalPath));
}

auto lesma::formatParsedFile(const FormattingParseResult& parsed, int width) -> std::string {
  SourceFormatter formatter(parsed);
  return formatter.format(width);
}

auto lesma::formatFile(const std::filesystem::path& path, int width)
    -> std::expected<std::string, FormattingError> {
  auto parsed = parseFileForFormatting(path);
  if (!parsed.has_value()) {
    return std::unexpected(parsed.error());
  }
  return formatParsedFile(*parsed, width);
}

auto lesma::formatSource(std::string source, std::string logicalPath, int width)
    -> std::expected<std::string, FormattingError> {
  auto parsed = parseSourceForFormatting(std::move(source), std::move(logicalPath));
  if (!parsed.has_value()) {
    return std::unexpected(parsed.error());
  }
  return formatParsedFile(*parsed, width);
}
