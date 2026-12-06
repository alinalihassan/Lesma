#include "liblesma/Formatter/SourceFormatter.h"

#include <algorithm>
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
// Prefix operators (`-x`, `*p`, `not x`): their operands are formatted at this precedence.
constexpr int UNARY_OPERAND_PRECEDENCE = 80;
// Layout width for expressions inside string interpolation (${...}): intentionally large so the
// pretty-printer keeps each fragment on one line (no breaks inside ${...}).
constexpr int INTERPOLATION_FLAT_WIDTH = 10'000;

[[nodiscard]] auto clampWidth(int width) -> int { return std::max(width, DEFAULT_MIN_WIDTH); }

[[nodiscard]] auto isMajorDeclaration(const Statement* node) -> bool {
  return llvm::dyn_cast_if_present<FuncDecl>(node) != nullptr ||
         llvm::dyn_cast_if_present<ExternFuncDecl>(node) != nullptr ||
         llvm::dyn_cast_if_present<Class>(node) != nullptr ||
         llvm::dyn_cast_if_present<TraitDecl>(node) != nullptr ||
         llvm::dyn_cast_if_present<Enum>(node) != nullptr;
}

[[nodiscard]] auto operatorSpelling(TokenType type) -> std::string_view {
  switch (type) {
  case TokenType::PLUS:
    return "+";
  case TokenType::MINUS:
    return "-";
  case TokenType::STAR:
    return "*";
  case TokenType::SLASH:
    return "/";
  case TokenType::MOD:
    return "%";
  case TokenType::POWER:
    return "**";
  case TokenType::XOR:
    return "^";
  case TokenType::AMPERSAND:
    return "&";
  case TokenType::PIPE:
    return "|";
  case TokenType::TILDE:
    return "~";
  case TokenType::SHIFT_LEFT:
    return "<<";
  case TokenType::SHIFT_RIGHT:
    return ">>";
  case TokenType::EQUAL_EQUAL:
    return "==";
  case TokenType::BANG_EQUAL:
    return "!=";
  case TokenType::LESS:
    return "<";
  case TokenType::LESS_EQUAL:
    return "<=";
  case TokenType::GREATER:
    return ">";
  case TokenType::GREATER_EQUAL:
    return ">=";
  case TokenType::AND:
    return "and";
  case TokenType::OR:
    return "or";
  case TokenType::AWAIT:
    return "await";
  case TokenType::NOT:
    return "not";
  case TokenType::BANG:
    return "!";
  case TokenType::IS:
    return "is";
  case TokenType::IS_NOT:
    return "is not";
  case TokenType::NULL_COALESCE:
    return "??";
  case TokenType::EQUAL:
    return "=";
  case TokenType::PLUS_EQUAL:
    return "+=";
  case TokenType::MINUS_EQUAL:
    return "-=";
  case TokenType::STAR_EQUAL:
    return "*=";
  case TokenType::SLASH_EQUAL:
    return "/=";
  case TokenType::MOD_EQUAL:
    return "%=";
  case TokenType::POWER_EQUAL:
    return "**=";
  case TokenType::AMPERSAND_EQUAL:
    return "&=";
  case TokenType::PIPE_EQUAL:
    return "|=";
  case TokenType::XOR_EQUAL:
    return "^=";
  case TokenType::SHIFT_LEFT_EQUAL:
    return "<<=";
  case TokenType::SHIFT_RIGHT_EQUAL:
    return ">>=";
  case TokenType::NULL_COALESCE_EQUAL:
    return "?"
           "?=";
  default:
    return "?";
  }
}

[[nodiscard]] auto unaryNeedsSpace(TokenType type) -> bool {
  return type == TokenType::NOT || type == TokenType::AWAIT;
}

[[nodiscard]] auto isVoidType(const TypeExpr* type) -> bool {
  return type != nullptr && type->getType() == TokenType::VOID_TYPE;
}

[[nodiscard]] auto precedence(const Expression* expr) -> int {
  if (llvm::dyn_cast_if_present<DotOp>(expr) != nullptr ||
      llvm::dyn_cast_if_present<SubscriptOp>(expr) != nullptr ||
      llvm::dyn_cast_if_present<FuncCall>(expr) != nullptr ||
      llvm::dyn_cast_if_present<CallExpr>(expr) != nullptr) {
    return 90;
  }
  if (llvm::dyn_cast_if_present<LambdaExpr>(expr) != nullptr) {
    // Its body extends as far right as it can: a called or operated-on lambda needs parentheses.
    return 1;
  }
  if (auto const* unary = llvm::dyn_cast_if_present<UnaryOp>(expr); unary != nullptr) {
    // `not` binds looser than comparisons (`not a == b` is `not (a == b)`), so `(not a) == b`
    // keeps its parentheses; its operand is still formatted at unary precedence.
    return unary->getOperator() == TokenType::NOT ? 25 : UNARY_OPERAND_PRECEDENCE;
  }
  if (llvm::dyn_cast_if_present<MatchExpr>(expr) != nullptr) {
    return 5;
  }
  if (llvm::dyn_cast_if_present<CastOp>(expr) != nullptr) {
    // Tighter than `**` (`a ** b as T` is `a ** (b as T)`), looser than prefix operators.
    return 75;
  }
  if (llvm::dyn_cast_if_present<BinaryOp>(expr) != nullptr ||
      llvm::dyn_cast_if_present<IsOp>(expr) != nullptr) {
    if (auto const* bin = llvm::dyn_cast_if_present<BinaryOp>(expr); bin != nullptr) {
      switch (bin->getOperator()) {
      case TokenType::OR:
        return 10;
      case TokenType::AND:
        return 20;
      case TokenType::EQUAL_EQUAL:
      case TokenType::BANG_EQUAL:
      case TokenType::LESS:
      case TokenType::LESS_EQUAL:
      case TokenType::GREATER:
      case TokenType::GREATER_EQUAL:
        return 30;
      case TokenType::NULL_COALESCE:
        return 35;
      case TokenType::PIPE:
        return 36;
      case TokenType::XOR:
        return 37;
      case TokenType::AMPERSAND:
        return 38;
      case TokenType::SHIFT_LEFT:
      case TokenType::SHIFT_RIGHT:
        return 45;
      case TokenType::PLUS:
      case TokenType::MINUS:
        return 50;
      case TokenType::STAR:
      case TokenType::SLASH:
      case TokenType::MOD:
        return 60;
      case TokenType::POWER:
        return 70;
      default:
        return 0;
      }
    }
    return 30;
  }
  return 100;
}

[[nodiscard]] auto escapeString(std::string_view value) -> std::string {
  std::string escaped;
  escaped.reserve(value.size());
  for (char ch : value) {
    switch (ch) {
    case '\n':
      escaped += "\\n";
      break;
    case '\r':
      escaped += "\\r";
      break;
    case '\t':
      escaped += "\\t";
      break;
    case '\b':
      escaped += "\\b";
      break;
    case '\0':
      escaped += "\\0";
      break;
    case '"':
      escaped += "\\\"";
      break;
    case '\\':
      escaped += "\\\\";
      break;
    case '$':
      escaped += "\\$";
      break;
    case static_cast<char>(0x1B):
      escaped += "\\e";
      break;
    default:
      escaped.push_back(ch);
      break;
    }
  }
  return escaped;
}

[[nodiscard]] auto quoteString(std::string_view value) -> std::string {
  return "\"" + escapeString(value) + "\"";
}

[[nodiscard]] auto formatImportTarget(const Import* node) -> std::string {
  if (node->isStd()) {
    return getBasename(node->getFilePath());
  }
  return quoteString(node->getFilePath());
}

[[nodiscard]] auto defaultImportAlias(const Import* node) -> std::string {
  return getBasename(node->getFilePath());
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
    if (!content.empty() && content.front() == '*') {
      content.remove_prefix(1U);
      if (!content.empty() && content.front() == ' ') {
        content.remove_prefix(1U);
      }
    }
    out.push_back(hardLine());
    out.push_back(docText(content.empty() ? " *" : " * " + std::string(content)));
  }

  // Text before the closing `*/` on the last line (`*  second line. */`) is a line of its own.
  std::string_view last = trimLeft(lines.back());
  if (last.ends_with("*/")) {
    last.remove_suffix(2U);
  }
  last = trimRight(last);
  if (!last.empty() && last.front() == '*') {
    last.remove_prefix(1U);
    if (!last.empty() && last.front() == ' ') {
      last.remove_prefix(1U);
    }
  }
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
  bool first = true;
  for (const CommentTrivia& comment : comments) {
    if (!first) {
      out.push_back(hardLine());
      if (comment.blankLinesBefore > 0U) {
        out.push_back(repeatHardLines(comment.blankLinesBefore));
      }
    }
    if (comment.text.starts_with("/*") && comment.text.find('\n') != std::string::npos) {
      out.push_back(formatMultilineBlockComment(comment.text));
    } else {
      out.push_back(docText(comment.text));
    }
    first = false;
  }
  return docs(std::move(out));
}

class SourceFormatter {
public:
  explicit SourceFormatter(const FormattingParseResult& parsed)
      : parsed(parsed), srcMgr(parsed.sourceMgr.get()) {}

  [[nodiscard]] auto format(int width) -> std::string {
    Compound* root = parsed.parser->getAst();
    Doc body = formatStatements(root != nullptr ? root->getChildren() : std::vector<Statement*>{},
                                root, true);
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

  [[nodiscard]] static auto isComparisonOperator(TokenType op) -> bool {
    switch (op) {
    case TokenType::EQUAL_EQUAL:
    case TokenType::BANG_EQUAL:
    case TokenType::LESS:
    case TokenType::LESS_EQUAL:
    case TokenType::GREATER:
    case TokenType::GREATER_EQUAL:
      return true;
    default:
      return false;
    }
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
      tailDocs.push_back(docs({docText("."), formatExpression(segment, precedence(expr))}));
    }

    return docGroup(docs({
        formatExpression(base, precedence(expr)),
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
          std::vector<Doc> bindingDocs;
          bindingDocs.reserve(arm.pattern.bindings.size());
          for (std::string const& binding : arm.pattern.bindings) {
            bindingDocs.push_back(docText(binding));
          }
          patternParts.push_back(wrapDelimited("(", bindingDocs, ")"));
        }
        patternDoc = docs(std::move(patternParts));
      }
      std::vector<Doc> armParts;
      Doc leading = formatCommentDocs(node->getArmLeadingComments(i));
      bool const hasLeading = !isNilDoc(leading);
      if (hasLeading) {
        armParts.push_back(leading);
        armParts.push_back(hardLine());
      }
      if (node->getArmExtraBlankLinesBefore(i) > 0U) {
        armParts.push_back(repeatHardLines(node->getArmExtraBlankLinesBefore(i)));
      }
      armParts.push_back(
          docs({std::move(patternDoc), docText(" => "), formatExpression(arm.body.get())}));
      armDocs.push_back(docs(std::move(armParts)));
    }
    std::vector<Doc> bodyInner;
    bodyInner.reserve(4U);
    bodyInner.push_back(hardLine());
    bodyInner.push_back(docJoin(hardLine(), armDocs));
    Doc trailingDetached = lesma::pretty::nil();
    if (!node->getTrailingDetachedComments().empty()) {
      std::vector<Doc> trailingParts;
      if (node->getExtraBlankLinesBeforeTrailingDetachedComments() > 0U) {
        trailingParts.push_back(
            repeatHardLines(node->getExtraBlankLinesBeforeTrailingDetachedComments()));
      }
      trailingParts.push_back(formatCommentDocs(node->getTrailingDetachedComments()));
      trailingDetached = docs(std::move(trailingParts));
    }
    if (!isNilDoc(trailingDetached)) {
      bodyInner.push_back(hardLine());
      bodyInner.push_back(trailingDetached);
    }
    return docGroup(docs({
        docText("match "),
        formatExpression(node->getScrutinee(), precedence(node)),
        docText(" {"),
        docNest(INDENT_WIDTH, docs(std::move(bodyInner))),
        hardLine(),
        docText("}"),
    }));
  }

  auto collectRepeatedBinaryOperands(const Expression* expr, TokenType op,
                                     std::vector<const Expression*>& operands) const -> bool {
    auto const* binary = llvm::dyn_cast_if_present<BinaryOp>(expr);
    if (binary == nullptr || binary->getOperator() != op || op == TokenType::POWER ||
        isComparisonOperator(op)) {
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

  [[nodiscard]] auto formatRepeatedBinaryChain(const BinaryOp* binary, int currentPrecedence)
      -> Doc {
    std::vector<const Expression*> operands;
    collectRepeatedBinaryOperands(binary, binary->getOperator(), operands);

    std::vector<Doc> parts;
    parts.reserve(operands.size() * 2U);
    parts.push_back(formatExpression(operands.front(), currentPrecedence));
    for (size_t i = 1; i < operands.size(); ++i) {
      parts.push_back(
          docNest(INDENT_WIDTH,
                  docs({softLine(), docText(std::string(operatorSpelling(binary->getOperator()))),
                        docText(" "), formatExpression(operands[i], currentPrecedence + 1)})));
    }
    return docGroup(docs(std::move(parts)));
  }

  [[nodiscard]] auto formatCommaSeparated(const std::vector<Doc>& items) -> Doc {
    if (items.empty()) {
      return lesma::pretty::nil();
    }
    return docGroup(docJoin(docs({docText(","), softLine()}), items));
  }

  [[nodiscard]] auto formatClassOrTraitHead(std::vector<Doc> head,
                                            std::optional<Doc> wrappedSuffix = std::nullopt)
      -> Doc {
    if (wrappedSuffix.has_value()) {
      head.push_back(docNest(INDENT_WIDTH, docs({softLine(), *wrappedSuffix})));
    }
    return docGroup(docs(std::move(head)));
  }

  [[nodiscard]] auto formatLeadingComments(const Statement* node) -> Doc {
    return node == nullptr ? lesma::pretty::nil() : formatCommentDocs(node->getLeadingComments());
  }

  [[nodiscard]] auto formatTrailingComment(const Statement* node) -> Doc {
    if (node == nullptr || !node->getTrailingComment().has_value()) {
      return lesma::pretty::nil();
    }
    return docText(" " + node->getTrailingComment()->text);
  }

  [[nodiscard]] auto formatTrailingDetachedComments(const Statement* node) -> Doc {
    if (node == nullptr || node->getTrailingDetachedComments().empty()) {
      return lesma::pretty::nil();
    }
    std::vector<Doc> out;
    if (node->getExtraBlankLinesBeforeTrailingDetachedComments() > 0U) {
      out.push_back(repeatHardLines(node->getExtraBlankLinesBeforeTrailingDetachedComments()));
    }
    out.push_back(formatCommentDocs(node->getTrailingDetachedComments()));
    return docs(std::move(out));
  }

  // Canonical statement spacing:
  // - one newline between statements
  // - top-level import blocks and major declarations keep at least one separating blank line
  // - user-authored blank lines may request one extra blank line, but spacing is capped
  // - comments stay attached to the following statement or trailing container position
  [[nodiscard]] auto formatStatements(const std::vector<Statement*>& statements,
                                      const Statement* container, bool topLevel) -> Doc {
    std::vector<Doc> out;
    Statement const* previous = nullptr;
    for (Statement* statement : statements) {
      if (statement == nullptr) {
        continue;
      }
      if (previous != nullptr) {
        unsigned structuralExtraBlankLines =
            topLevel && isMajorDeclaration(previous) && isMajorDeclaration(statement) ? 1U : 0U;
        bool const prevIsImport = llvm::dyn_cast_if_present<Import>(previous) != nullptr;
        bool const stmtIsImport = llvm::dyn_cast_if_present<Import>(statement) != nullptr;
        if (topLevel && (prevIsImport || stmtIsImport) && prevIsImport != stmtIsImport) {
          structuralExtraBlankLines = std::max(structuralExtraBlankLines, 1U);
        }
        if (llvm::dyn_cast_if_present<VarDecl>(previous) != nullptr &&
            llvm::dyn_cast_if_present<FuncDecl>(statement) != nullptr) {
          structuralExtraBlankLines = std::max(structuralExtraBlankLines, 1U);
        }
        unsigned const totalHardLines =
            1U + std::max(structuralExtraBlankLines, statement->getExtraBlankLinesBefore());
        out.push_back(repeatHardLines(totalHardLines));
      }
      Doc leadingComments = formatLeadingComments(statement);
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
    if (auto const* import = llvm::dyn_cast_if_present<Import>(node); import != nullptr) {
      return formatImport(import);
    }
    if (auto const* typeAlias = llvm::dyn_cast_if_present<TypeAlias>(node); typeAlias != nullptr) {
      std::vector<Doc> parts;
      if (typeAlias->isExported()) {
        parts.push_back(docText("export "));
      }
      parts.push_back(docText("type "));
      parts.push_back(docText(typeAlias->getIdentifier()));
      parts.push_back(docText(" = "));
      parts.push_back(formatType(typeAlias->getAliasedType()));
      return docs(std::move(parts));
    }
    if (auto const* enumDecl = llvm::dyn_cast_if_present<Enum>(node); enumDecl != nullptr) {
      return formatEnum(enumDecl);
    }
    if (auto const* classDecl = llvm::dyn_cast_if_present<Class>(node); classDecl != nullptr) {
      return formatClass(classDecl);
    }
    if (auto const* traitDecl = llvm::dyn_cast_if_present<TraitDecl>(node); traitDecl != nullptr) {
      return formatTrait(traitDecl);
    }
    if (auto const* varDecl = llvm::dyn_cast_if_present<VarDecl>(node); varDecl != nullptr) {
      return formatVarDecl(varDecl);
    }
    if (auto const* ifStmt = llvm::dyn_cast_if_present<If>(node); ifStmt != nullptr) {
      return formatIf(ifStmt);
    }
    if (auto const* whileStmt = llvm::dyn_cast_if_present<While>(node); whileStmt != nullptr) {
      return formatWhile(whileStmt);
    }
    if (auto const* forStmt = llvm::dyn_cast_if_present<ForIn>(node); forStmt != nullptr) {
      return formatForIn(forStmt);
    }
    if (auto const* funcDecl = llvm::dyn_cast_if_present<FuncDecl>(node); funcDecl != nullptr) {
      return formatFuncDecl(funcDecl);
    }
    if (auto const* externDecl = llvm::dyn_cast_if_present<ExternFuncDecl>(node);
        externDecl != nullptr) {
      return formatExternFuncDecl(externDecl);
    }
    if (auto const* assignment = llvm::dyn_cast_if_present<Assignment>(node);
        assignment != nullptr) {
      // The parser finds an assignment by its `=` on the statement's first line, so the target
      // never breaks (`self\n.h = ...` would not parse).
      return docs({flatDoc(formatExpression(assignment->getLeftHandSide())), docText(" "),
                   docText(std::string(operatorSpelling(assignment->getOperator()))), docText(" "),
                   formatExpression(assignment->getRightHandSide())});
    }
    if (auto const* exprStmt = llvm::dyn_cast_if_present<ExpressionStatement>(node);
        exprStmt != nullptr) {
      return formatExpression(exprStmt->getExpression());
    }
    if (llvm::dyn_cast_if_present<Break>(node) != nullptr) {
      return docText("break");
    }
    if (llvm::dyn_cast_if_present<Continue>(node) != nullptr) {
      return docText("continue");
    }
    if (auto const* returnStmt = llvm::dyn_cast_if_present<Return>(node); returnStmt != nullptr) {
      if (returnStmt->getValue() == nullptr) {
        return docText("return");
      }
      return docs({docText("return "), formatExpression(returnStmt->getValue())});
    }
    if (auto const* deferStmt = llvm::dyn_cast_if_present<Defer>(node); deferStmt != nullptr) {
      return docs({docText("defer "), formatStatement(deferStmt->getStatement())});
    }
    if (auto const* unimplemented = llvm::dyn_cast_if_present<UnimplementedStatement>(node);
        unimplemented != nullptr) {
      return docText(unimplemented->getMessage());
    }
    llvm::report_fatal_error("SourceFormatter: unhandled Statement subclass");
  }

  [[nodiscard]] auto formatBlock(const Compound* block) -> Doc {
    std::vector<Statement*> children =
        block != nullptr ? block->getChildren() : std::vector<Statement*>{};
    Doc body = formatStatements(children, block, false);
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

  [[nodiscard]] auto formatBlockExpr(const BlockExpr* block) -> Doc {
    std::vector<Statement*> children = block != nullptr && block->getBody() != nullptr
                                           ? block->getBody()->getChildren()
                                           : std::vector<Statement*>{};
    std::vector<Doc> lines;
    Doc body = formatStatements(children, block != nullptr ? block->getBody() : nullptr, false);
    if (!isNilDoc(body)) {
      lines.push_back(body);
    }
    if (block != nullptr && block->getTailExpr() != nullptr) {
      if (!lines.empty()) {
        lines.push_back(hardLine());
      }
      lines.push_back(formatExpression(block->getTailExpr()));
    }
    if (lines.empty()) {
      return docText("{}");
    }
    return docs({
        docText("{"),
        docNest(INDENT_WIDTH, docs({hardLine(), docs(std::move(lines))})),
        hardLine(),
        docText("}"),
    });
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
    std::vector<Doc> names;
    for (const ImportedNameBinding& binding : node->getImportedNames()) {
      if (binding.alias.empty() || binding.alias == binding.name) {
        names.push_back(docText(binding.name));
      } else {
        names.push_back(docs({docText(binding.name), docText(" as "), docText(binding.alias)}));
      }
    }
    return docs(
        {docText("from "), docText(target), docText(" import "), docJoin(docText(", "), names)});
  }

  [[nodiscard]] auto formatEnum(const Enum* node) -> Doc {
    std::vector<Doc> head;
    if (node->isExported()) {
      head.push_back(docText("export "));
    }
    head.push_back(docText("enum "));
    head.push_back(docText(node->getIdentifier()));
    head.push_back(formatGenericParams(node->getGenericParamDecls()));

    std::vector<Doc> bodyDocs;
    std::vector<EnumValueDecl> const& values = node->getValueDecls();
    for (size_t i = 0; i < values.size(); ++i) {
      if (i > 0U) {
        bodyDocs.push_back(hardLine());
        if (values[i].extraBlankLinesBefore > 0U) {
          bodyDocs.push_back(repeatHardLines(values[i].extraBlankLinesBefore));
        }
      }
      Doc leading = formatCommentDocs(values[i].leadingComments);
      if (!isNilDoc(leading)) {
        bodyDocs.push_back(leading);
        bodyDocs.push_back(hardLine());
      }
      std::vector<Doc> valueParts{docText(values[i].name)};
      std::vector<TypeExpr*> payloadTypes = values[i].getPayloadTypes();
      if (!payloadTypes.empty()) {
        std::vector<Doc> payloadDocs;
        payloadDocs.reserve(payloadTypes.size());
        for (TypeExpr* payloadType : payloadTypes) {
          payloadDocs.push_back(formatType(payloadType));
        }
        valueParts.push_back(wrapDelimited("(", payloadDocs, ")"));
      }
      bodyDocs.push_back(docs(std::move(valueParts)));
      if (values[i].trailingComment.has_value()) {
        bodyDocs.push_back(docText(" " + values[i].trailingComment->text));
      }
    }
    {
      ScopedNominalMemberContext memberContext(nominalMemberDepth);
      std::vector<Statement*> methodStatements;
      for (FuncDecl* method : node->getMethods()) {
        methodStatements.push_back(method);
      }
      Doc methodsDoc = formatStatements(methodStatements, node, false);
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
    Doc body = docs(std::move(bodyDocs));
    if (isNilDoc(body)) {
      return docs({docs(std::move(head)), docText(" {}")});
    }
    return docs({
        docs(std::move(head)),
        docText(" {"),
        docNest(INDENT_WIDTH, docs({hardLine(), body})),
        hardLine(),
        docText("}"),
    });
  }

  [[nodiscard]] auto formatTrait(const TraitDecl* node) -> Doc {
    std::vector<Doc> head;
    if (node->isExported()) {
      head.push_back(docText("export "));
    }
    head.push_back(docText("trait "));
    head.push_back(docText(node->getIdentifier()));
    head.push_back(formatGenericParams(node->getGenericParamDecls()));
    Doc headDoc = formatClassOrTraitHead(std::move(head));
    std::vector<Statement*> requirements;
    for (FuncDecl* requirement : node->getRequirements()) {
      requirements.push_back(requirement);
    }
    ScopedNominalMemberContext memberContext(nominalMemberDepth);
    Doc body = formatStatements(requirements, node, false);
    if (isNilDoc(body)) {
      return docs({headDoc, docText(" {}")});
    }
    return docs({
        headDoc,
        docText(" {"),
        docNest(INDENT_WIDTH, docs({hardLine(), body})),
        hardLine(),
        docText("}"),
    });
  }

  [[nodiscard]] auto formatClass(const Class* node) -> Doc {
    std::vector<Doc> head;
    if (node->isExported()) {
      head.push_back(docText("export "));
    }
    head.push_back(docText("class "));
    head.push_back(docText(node->getIdentifier()));
    head.push_back(formatGenericParams(node->getGenericParamDecls()));
    if (node->getBaseType() != nullptr) {
      head.push_back(docText(" : "));
      head.push_back(formatType(node->getBaseType()));
    }
    std::optional<Doc> implSuffix;
    if (!node->getImplTraitNames().empty()) {
      std::vector<Doc> implDocs;
      auto const& traitNames = node->getImplTraitNames();
      auto const& traitTypeArgs = node->getImplTraitTypeArgs();
      for (size_t i = 0; i < traitNames.size(); ++i) {
        std::vector<Doc> traitDoc{docText(traitNames[i])};
        if (i < traitTypeArgs.size() && !traitTypeArgs[i].empty()) {
          std::vector<Doc> args;
          for (const auto& typeArg : traitTypeArgs[i]) {
            args.push_back(formatType(typeArg.get()));
          }
          traitDoc.push_back(wrapDelimited("<", args, ">"));
        }
        implDocs.push_back(docs(std::move(traitDoc)));
      }
      implSuffix = docs({docText("impl "), formatCommaSeparated(implDocs)});
    }
    Doc headDoc = formatClassOrTraitHead(std::move(head), std::move(implSuffix));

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
    Doc body = formatStatements(members, node, false);
    if (isNilDoc(body)) {
      return docs({headDoc, docText(" {}")});
    }
    return docs({
        headDoc,
        docText(" {"),
        docNest(INDENT_WIDTH, docs({hardLine(), body})),
        hardLine(),
        docText("}"),
    });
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
    std::vector<Doc> vars;
    for (Literal* literal : node->getVarLiterals()) {
      vars.push_back(docText(literal->getValue()));
    }
    // `let a, b = f()` stays on one line: a break between the names would not parse back as one
    // declaration.
    parts.push_back(docJoin(docText(", "), vars));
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
    std::vector<Expression*> conds = node->getConds();
    std::vector<Compound*> blocks = node->getBlocks();
    if (conds.empty() || blocks.empty()) {
      return docText("if true {}");
    }
    std::vector<Doc> parts{
        docText("if "),
        formatExpression(conds[0]),
        docText(" "),
        formatBlock(blocks[0]),
    };
    for (size_t i = 1; i < conds.size() && i < blocks.size(); ++i) {
      Doc leading = formatCommentDocs(node->getBranchLeadingComments(i));
      bool const breakBeforeElse =
          !isNilDoc(leading) || node->getBranchExtraBlankLinesBefore(i) > 0U;
      if (!isNilDoc(leading)) {
        parts.push_back(hardLine());
        if (node->getBranchExtraBlankLinesBefore(i) > 0U) {
          parts.push_back(repeatHardLines(node->getBranchExtraBlankLinesBefore(i)));
        }
        parts.push_back(leading);
        parts.push_back(hardLine());
      } else if (node->getBranchExtraBlankLinesBefore(i) > 0U) {
        parts.push_back(hardLine());
        parts.push_back(repeatHardLines(node->getBranchExtraBlankLinesBefore(i)));
      }
      parts.push_back(docText(breakBeforeElse ? "else " : " else "));
      if (llvm::dyn_cast_if_present<Else>(conds[i]) != nullptr) {
        parts.push_back(formatBlock(blocks[i]));
      } else {
        parts.push_back(docText("if "));
        parts.push_back(formatExpression(conds[i]));
        parts.push_back(docText(" "));
        parts.push_back(formatBlock(blocks[i]));
      }
    }
    return docs(std::move(parts));
  }

  [[nodiscard]] auto formatWhile(const While* node) -> Doc {
    return docs({docText("while "), formatExpression(node->getCond()), docText(" "),
                 formatBlock(node->getBlock())});
  }

  [[nodiscard]] auto formatForIn(const ForIn* node) -> Doc {
    return docs({docText("for "), docText(node->getIdentifier()->getValue()), docText(" in "),
                 formatExpression(node->getIterable()), docText(" "),
                 formatBlock(node->getBlock())});
  }

  [[nodiscard]] auto formatFuncDecl(const FuncDecl* node) -> Doc {
    std::vector<Doc> parts;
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
    parts.push_back(formatGenericParams(node->getGenericParamDecls()));
    parts.push_back(formatParameters(node->getParameters(), node->getVarArgs()));
    if (!isVoidType(node->getReturnType())) {
      parts.push_back(docText(" -> "));
      parts.push_back(formatType(node->getReturnType()));
    }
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
    if (!isVoidType(node->getReturnType())) {
      parts.push_back(docText(" -> "));
      parts.push_back(formatType(node->getReturnType()));
    }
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
      std::vector<Doc> paramDocs{docText(param.name)};
      if (!param.traitBounds.empty()) {
        std::vector<Doc> bounds;
        bounds.reserve(param.traitBounds.size());
        for (const std::string& bound : param.traitBounds) {
          bounds.push_back(docText(bound));
        }
        paramDocs.push_back(docText(": "));
        paramDocs.push_back(docJoin(docText(" & "), bounds));
      }
      docsOut.push_back(docs(std::move(paramDocs)));
    }
    return wrapDelimited("<", docsOut, ">");
  }

  [[nodiscard]] auto formatParameters(const std::vector<Parameter*>& parameters, bool varargs)
      -> Doc {
    std::vector<Doc> docsOut;
    for (const Parameter* parameter : parameters) {
      std::vector<Doc> parts{docText(parameter->name)};
      if (parameter->type != nullptr) {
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
    if (type == nullptr) {
      return docText("void");
    }
    switch (type->getType()) {
    case TokenType::PTR_TYPE:
      return docs({docText("*"), formatType(type->getElementType())});
    case TokenType::CUSTOM_TYPE: {
      std::vector<TypeExpr*> typeArgs = type->getTypeArgs();
      if (typeArgs.empty()) {
        return docText(type->getName());
      }
      std::vector<Doc> argDocs;
      argDocs.reserve(typeArgs.size());
      for (TypeExpr* typeArg : typeArgs) {
        argDocs.push_back(formatType(typeArg));
      }
      // Type arguments stay on one line: breaking `list<str>` to fit a long declaration (which
      // then wraps its value anyway) only made it unreadable.
      return docs(
          {docText(type->getLookupName() + "<"), docJoin(docText(", "), argDocs), docText(">")});
    }
    case TokenType::FUNC_TYPE: {
      std::vector<Doc> params;
      for (TypeExpr* param : type->getParams()) {
        params.push_back(formatType(param));
      }
      std::vector<Doc> parts{docText("func"), wrapDelimited("(", params, ")")};
      if (!isVoidType(type->getReturnType())) {
        parts.push_back(docText(" -> "));
        parts.push_back(formatType(type->getReturnType()));
      }
      return docs(std::move(parts));
    }
    case TokenType::TUPLE_TYPE: {
      std::vector<Doc> elements;
      for (TypeExpr* element : type->getParams()) {
        elements.push_back(formatType(element));
      }
      if (elements.size() == 1U) {
        return docs({docText("("), elements.front(), docText(",)")});
      }
      return wrapDelimited("(", elements, ")");
    }
    case TokenType::UNION_TYPE: {
      std::vector<TypeExpr*> unionArms = type->getParams();
      if (unionArms.size() == 2U) {
        TypeExpr* nonNullArm = nullptr;
        for (TypeExpr* arm : unionArms) {
          if (arm != nullptr && arm->getType() == TokenType::NIL) {
            continue;
          }
          nonNullArm = arm;
        }
        if (nonNullArm != nullptr && std::ranges::any_of(unionArms, [](TypeExpr* arm) {
              return arm->getType() == TokenType::NIL;
            })) {
          return docs({formatType(nonNullArm), docText("?")});
        }
      }
      std::vector<Doc> arms;
      for (TypeExpr* arm : unionArms) {
        arms.push_back(formatType(arm));
      }
      return docJoin(docText(" | "), arms);
    }
    default:
      return docText(type->getName());
    }
  }

  [[nodiscard]] auto formatExpression(const Expression* expr, int parentPrecedence = 0) -> Doc {
    if (expr == nullptr) {
      return docText("nil");
    }
    Doc result;
    if (auto const* literal = llvm::dyn_cast_if_present<Literal>(expr); literal != nullptr) {
      result = formatLiteral(literal);
    } else if (auto const* stringInterpolation =
                   llvm::dyn_cast_if_present<StringInterpolation>(expr);
               stringInterpolation != nullptr) {
      result = formatStringInterpolation(stringInterpolation);
    } else if (auto const* typeExpr = llvm::dyn_cast_if_present<TypeExpr>(expr);
               typeExpr != nullptr) {
      result = formatType(typeExpr);
    } else if (auto const* lambda = llvm::dyn_cast_if_present<LambdaExpr>(expr);
               lambda != nullptr) {
      result = formatLambda(lambda);
    } else if (auto const* funcCall = llvm::dyn_cast_if_present<FuncCall>(expr);
               funcCall != nullptr) {
      result = formatFuncCall(funcCall);
    } else if (auto const* callExpr = llvm::dyn_cast_if_present<CallExpr>(expr);
               callExpr != nullptr) {
      std::vector<Doc> argDocs;
      for (Expression* arg : callExpr->getArguments()) {
        argDocs.push_back(formatExpression(arg));
      }
      result = docs({formatExpression(callExpr->getCallee(), precedence(expr)),
                     wrapDelimited("(", argDocs, ")")});
    } else if (llvm::dyn_cast_if_present<SuperExpr>(expr) != nullptr) {
      result = docText("super");
    } else if (auto const* binary = llvm::dyn_cast_if_present<BinaryOp>(expr); binary != nullptr) {
      int const currentPrecedence = precedence(expr);
      std::vector<const Expression*> operands;
      bool const repeatedChain =
          collectRepeatedBinaryOperands(binary, binary->getOperator(), operands);
      // A comparison whose operand is a comparison keeps the parentheses: `(a < b) == c` parses
      // without them, but reads as a chained comparison.
      int const leftPrecedence =
          isComparisonOperator(binary->getOperator()) ? currentPrecedence + 1 : currentPrecedence;
      if (repeatedChain && operands.size() > 2U) {
        result = formatRepeatedBinaryChain(binary, currentPrecedence);
      } else {
        result = formatGroupedInfix(formatExpression(binary->getLeft(), leftPrecedence),
                                    std::string(operatorSpelling(binary->getOperator())),
                                    formatExpression(binary->getRight(), currentPrecedence + 1));
      }
    } else if (auto const* subscript = llvm::dyn_cast_if_present<SubscriptOp>(expr);
               subscript != nullptr) {
      result = docs({formatExpression(subscript->getLeft(), precedence(expr)), docText("["),
                     formatExpression(subscript->getIndex()), docText("]")});
    } else if (auto const* dot = llvm::dyn_cast_if_present<DotOp>(expr); dot != nullptr) {
      result = formatDotChain(dot);
    } else if (auto const* cast = llvm::dyn_cast_if_present<CastOp>(expr); cast != nullptr) {
      int const currentPrecedence = precedence(expr);
      result = formatGroupedInfix(formatExpression(cast->getExpression(), currentPrecedence), "as",
                                  formatType(cast->getType()));
    } else if (auto const* isOp = llvm::dyn_cast_if_present<IsOp>(expr); isOp != nullptr) {
      int const currentPrecedence = precedence(expr);
      result = formatGroupedInfix(formatExpression(isOp->getLeft(), currentPrecedence),
                                  std::string(operatorSpelling(isOp->getOperator())),
                                  formatType(isOp->getRight()));
    } else if (auto const* unary = llvm::dyn_cast_if_present<UnaryOp>(expr); unary != nullptr) {
      // Operands of every prefix operator, `not` included, are parenthesized unless they are
      // postfix or primary expressions (`not (a == b)` keeps its parentheses).
      int currentPrecedence = UNARY_OPERAND_PRECEDENCE;
      if (auto const* inner = llvm::dyn_cast_if_present<UnaryOp>(unary->getExpression());
          inner != nullptr && unary->getOperator() == TokenType::NOT &&
          inner->getOperator() == TokenType::NOT) {
        currentPrecedence = precedence(inner); // `not not x`
      }
      std::string const op = std::string(operatorSpelling(unary->getOperator()));
      result = docs({docText(op),
                     unaryNeedsSpace(unary->getOperator()) ? docText(" ") : lesma::pretty::nil(),
                     formatExpression(unary->getExpression(), currentPrecedence)});
    } else if (auto const* match = llvm::dyn_cast_if_present<MatchExpr>(expr); match != nullptr) {
      result = formatMatchExpr(match);
    } else if (auto const* block = llvm::dyn_cast_if_present<BlockExpr>(expr); block != nullptr) {
      result = formatBlockExpr(block);
    } else if (auto const* list = llvm::dyn_cast_if_present<ListLiteral>(expr); list != nullptr) {
      std::vector<Doc> elements;
      for (Expression* element : list->getElements()) {
        elements.push_back(formatExpression(element));
      }
      result = wrapDelimited("[", elements, "]");
    } else if (auto const* dict = llvm::dyn_cast_if_present<DictLiteral>(expr); dict != nullptr) {
      std::vector<Doc> entries;
      std::vector<Expression*> keys = dict->getKeys();
      std::vector<Expression*> values = dict->getValues();
      for (size_t i = 0; i < keys.size() && i < values.size(); ++i) {
        entries.push_back(
            docs({formatExpression(keys[i]), docText(": "), formatExpression(values[i])}));
      }
      result = wrapDelimited("{", entries, "}");
    } else if (auto const* tuple = llvm::dyn_cast_if_present<TupleLiteral>(expr);
               tuple != nullptr) {
      std::vector<Doc> elements;
      for (Expression* element : tuple->getElements()) {
        elements.push_back(formatExpression(element));
      }
      if (elements.size() == 1U) {
        result = docs({docText("("), elements.front(), docText(",)")});
      } else {
        result = wrapDelimited("(", elements, ")");
      }
    } else if (llvm::dyn_cast_if_present<Else>(expr) != nullptr) {
      result = docText("else");
    } else {
      llvm::report_fatal_error("SourceFormatter: unhandled Expression subclass");
    }

    if (precedence(expr) < parentPrecedence) {
      return docs({docText("("), result, docText(")")});
    }
    return result;
  }

  [[nodiscard]] auto formatLiteral(const Literal* literal) -> Doc {
    if (literal->getType() == TokenType::STRING) {
      return docText(quoteString(literal->getValue()));
    }
    return docText(literal->getValue());
  }

  [[nodiscard]] auto formatStringInterpolation(const StringInterpolation* interpolation) -> Doc {
    std::string rendered = "\"";
    std::vector<std::string> const& chunks = interpolation->getChunks();
    std::vector<Expression*> exprs = interpolation->getExprs();
    for (size_t i = 0; i < exprs.size(); ++i) {
      rendered += escapeString(chunks[i]);
      rendered += "${";
      rendered +=
          lesma::pretty::layout(formatExpression(exprs[i]), clampWidth(INTERPOLATION_FLAT_WIDTH));
      while (!rendered.empty() && rendered.back() == '\n') {
        rendered.pop_back();
      }
      rendered += "}";
    }
    rendered += escapeString(chunks.back());
    rendered += "\"";
    return docText(rendered);
  }

  [[nodiscard]] auto formatLambda(const LambdaExpr* node) -> Doc {
    std::vector<Doc> parts{docText("func"), formatGenericParams(node->getGenericParamDecls()),
                           formatParameters(node->getParameters(), false)};
    if (node->getReturnType() != nullptr && !isVoidType(node->getReturnType())) {
      parts.push_back(docText(" -> "));
      parts.push_back(formatType(node->getReturnType()));
    }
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
    std::vector<TypeExpr*> explicitTypeArgs = node->getExplicitTypeArgs();
    if (!explicitTypeArgs.empty()) {
      std::vector<Doc> typeDocs;
      typeDocs.reserve(explicitTypeArgs.size());
      for (TypeExpr* typeArg : explicitTypeArgs) {
        typeDocs.push_back(formatType(typeArg));
      }
      parts.push_back(wrapDelimited("<", typeDocs, ">"));
    }
    std::vector<Doc> argDocs;
    for (Expression* arg : node->getArguments()) {
      argDocs.push_back(formatExpression(arg));
    }
    parts.push_back(wrapDelimited("(", argDocs, ")"));
    return docs(std::move(parts));
  }
};

} // namespace

auto lesma::parseFileForFormatting(const std::filesystem::path& path)
    -> std::expected<FormattingParseResult, FormattingError> {
  auto sourceMgr = std::make_shared<llvm::SourceMgr>();
  unsigned mainBufferId = 0;
  std::string filePath = std::filesystem::absolute(path).string();

  try {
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
    mainBufferId = sourceMgr->AddNewSourceBuffer(std::move(*buffer), llvm::SMLoc());
  } catch (const LesmaError& err) {
    return std::unexpected(FormattingError{
        .message = err.what(),
        .span = err.getSpan(),
        .sourceMgr = sourceMgr,
        .bufferId = mainBufferId,
        .filePath = filePath,
    });
  }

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

auto lesma::parseSourceForFormatting(std::string source, std::string logicalPath)
    -> std::expected<FormattingParseResult, FormattingError> {
  auto sourceMgr = std::make_shared<llvm::SourceMgr>();
  unsigned mainBufferId = 0;

  try {
    auto buffer = llvm::MemoryBuffer::getMemBufferCopy(source, logicalPath);
    mainBufferId = sourceMgr->AddNewSourceBuffer(std::move(buffer), llvm::SMLoc());
  } catch (const LesmaError& err) {
    return std::unexpected(FormattingError{
        .message = err.what(),
        .span = err.getSpan(),
        .sourceMgr = sourceMgr,
        .bufferId = mainBufferId,
        .filePath = std::move(logicalPath),
    });
  }

  try {
    auto lexer = std::make_unique<Lexer>(sourceMgr, nullptr, logicalPath);
    lexer->scanAll();

    auto parser =
        std::make_unique<Parser>(lexer->getTokens(), nullptr, sourceMgr, mainBufferId, logicalPath);
    parser->parseWithTrivia();
    return FormattingParseResult{
        .sourceMgr = std::move(sourceMgr),
        .mainBufferId = mainBufferId,
        .filePath = std::move(logicalPath),
        .lexer = std::move(lexer),
        .parser = std::move(parser),
    };
  } catch (const LesmaError& err) {
    return std::unexpected(FormattingError{
        .message = err.what(),
        .span = err.getSpan(),
        .sourceMgr = sourceMgr,
        .bufferId = mainBufferId,
        .filePath = std::move(logicalPath),
    });
  }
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
