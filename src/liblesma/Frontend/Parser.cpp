#include "Parser.h"

#include <algorithm>
#include <memory>
#include <optional>
#include <string>
#include <tuple>
#include <utility>

#include <llvm/ADT/ScopeExit.h>
#include <llvm/Support/SMLoc.h>

#include "fmt/core.h"
#include "nameof.hpp"
#include <fmt/format.h>

#include "liblesma/AST/AST.h"
#include "liblesma/Common/OperatorUtils.h"
#include "liblesma/Common/Stdlib.h"
#include "liblesma/Common/Utils.h"
#include "liblesma/Token/Token.h"
#include "liblesma/Token/TokenType.h"

using namespace lesma;

auto Parser::lineOf(llvm::SourceMgr* srcMgr, llvm::SMLoc loc) -> unsigned {
  return srcMgr->getLineAndColumn(loc).first;
}

auto Parser::lineOf(llvm::SourceMgr* srcMgr, llvm::SMRange span, bool useEnd) -> unsigned {
  return lineOf(srcMgr, useEnd ? span.End : span.Start);
}

struct Parser::LeadingTriviaBlock {
  unsigned extraBlankLinesBefore = 0;
  std::vector<CommentTrivia> comments;
  /// A blank line between the last comment and the item (a file's header comment, say).
  unsigned extraBlankLinesAfterComments = 0;
};

class Parser::TriviaAttacher {
public:
  TriviaAttacher(llvm::SourceMgr* srcMgr, const std::vector<Token*>& tokens) : srcMgr(srcMgr) {
    if (srcMgr == nullptr) {
      return;
    }
    // Resolve comment lines once: every statement queries the comments around it, and scanning
    // all tokens per query made parsing quadratic (most of the parse time for the stdlib).
    for (Token* token : tokens) {
      if (isCommentToken(token->type)) {
        comments.push_back(CommentLines{.token = token,
                                        .startLine = lineOf(srcMgr, token->span),
                                        .endLine = lineOf(srcMgr, token->span, true)});
      }
    }
  }

  auto attach(Compound* root) -> void {
    if (root == nullptr || srcMgr == nullptr) {
      return;
    }
    attachCompound(root, 0U);
  }

private:
  struct CommentLines {
    Token* token = nullptr;
    unsigned startLine = 0;
    unsigned endLine = 0;
  };

  llvm::SourceMgr* srcMgr = nullptr;
  /// Comment tokens in source order, so start lines are non-decreasing.
  std::vector<CommentLines> comments;

  /** First comment whose start line is greater than \p line. */
  [[nodiscard]] auto firstCommentAfterLine(unsigned line) const
      -> std::vector<CommentLines>::const_iterator {
    return std::ranges::upper_bound(comments, line, {}, &CommentLines::startLine);
  }

  [[nodiscard]] auto commentTokensBetween(unsigned previousEndLine, unsigned currentStartLine) const
      -> std::vector<Token*> {
    std::vector<Token*> out;
    for (auto it = firstCommentAfterLine(previousEndLine);
         it != comments.end() && it->startLine < currentStartLine; ++it) {
      if (it->endLine < currentStartLine) {
        out.push_back(it->token);
      }
    }
    return out;
  }

  [[nodiscard]] auto collectLeadingTrivia(unsigned previousEndLine, unsigned currentStartLine) const
      -> LeadingTriviaBlock {
    LeadingTriviaBlock block;
    if (currentStartLine <= previousEndLine + 1U) {
      return block;
    }

    bool sawBlankLine = false;
    bool sawComment = false;
    unsigned previousCommentEndLine = previousEndLine;
    for (Token* comment : commentTokensBetween(previousEndLine, currentStartLine)) {
      unsigned const commentStartLine = lineOf(srcMgr, comment->span);
      unsigned const commentEndLine = lineOf(srcMgr, comment->span, true);
      sawBlankLine = commentStartLine > previousCommentEndLine + 1U;
      CommentTrivia trivia{
          .text = comment->lexeme,
          .span = comment->span,
          .blankLinesBefore = 0U,
      };
      if (!sawComment) {
        block.extraBlankLinesBefore = sawBlankLine ? 1U : 0U;
      } else {
        trivia.blankLinesBefore = sawBlankLine ? 1U : 0U;
      }
      sawBlankLine = false;
      sawComment = true;
      previousCommentEndLine = commentEndLine;
      block.comments.push_back(std::move(trivia));
    }

    if (!sawComment && currentStartLine > previousEndLine + 1U) {
      block.extraBlankLinesBefore = 1U;
    }
    if (sawComment && currentStartLine > previousCommentEndLine + 1U) {
      block.extraBlankLinesAfterComments = 1U;
    }
    return block;
  }

  [[nodiscard]] auto findTrailingComment(llvm::SMLoc endLoc) const -> std::optional<CommentTrivia> {
    if (comments.empty()) {
      return std::nullopt;
    }
    unsigned const targetLine = lineOf(srcMgr, endLoc);
    const char* const endPtr = endLoc.getPointer();
    for (auto it = firstCommentAfterLine(targetLine - 1U);
         it != comments.end() && it->startLine == targetLine; ++it) {
      if (it->token->getStart().getPointer() <= endPtr) {
        continue;
      }
      return CommentTrivia{
          .text = it->token->lexeme,
          .span = it->token->span,
          .blankLinesBefore = 0U,
      };
    }
    return std::nullopt;
  }

  auto attachCompound(Compound* node, unsigned baselineLine) -> void {
    if (node == nullptr) {
      return;
    }
    attachStatementList(node->getChildren(), node, baselineLine);
  }

  auto attachEnum(Enum* node, unsigned baselineLine) -> void {
    if (node == nullptr) {
      return;
    }
    unsigned previousEndLine = baselineLine;
    std::vector<EnumValueDecl> const& values = node->getValueDecls();
    for (size_t i = 0; i < values.size(); ++i) {
      LeadingTriviaBlock block =
          collectLeadingTrivia(previousEndLine, lineOf(srcMgr, values[i].span.Start));
      node->setValueTrivia(i, block.extraBlankLinesBefore, std::move(block.comments),
                           findTrailingComment(values[i].span.End));
      previousEndLine = lineOf(srcMgr, values[i].span.End);
    }
    std::vector<Statement*> methodStatements;
    for (FuncDecl* method : node->getMethods()) {
      if (method != nullptr) {
        methodStatements.push_back(method);
      }
    }
    std::sort(methodStatements.begin(), methodStatements.end(),
              [](const Statement* lhs, const Statement* rhs) {
                return lhs->getStart().getPointer() < rhs->getStart().getPointer();
              });
    if (!methodStatements.empty()) {
      attachStatementList(methodStatements, nullptr, previousEndLine);
      previousEndLine = lineOf(srcMgr, methodStatements.back()->getEnd());
    }
    LeadingTriviaBlock tail = collectLeadingTrivia(previousEndLine, lineOf(srcMgr, node->getEnd()));
    node->setExtraBlankLinesBeforeTrailingDetachedComments(tail.extraBlankLinesBefore);
    node->setTrailingDetachedComments(std::move(tail.comments));
  }

  auto attachMatchExpr(MatchExpr* node) -> void {
    if (node == nullptr) {
      return;
    }
    attachExpression(node->getScrutinee());
    if (node->getArms().empty()) {
      return;
    }
    unsigned previousEndLine = lineOf(srcMgr, node->getScrutinee()->getEnd());
    size_t const armCount = node->getArms().size();
    for (size_t i = 0; i < armCount; ++i) {
      llvm::SMLoc const patternStart = node->getArms()[i].pattern.span.Start;
      LeadingTriviaBlock block =
          collectLeadingTrivia(previousEndLine, lineOf(srcMgr, patternStart));
      node->setArmTrivia(i, block.extraBlankLinesBefore, std::move(block.comments));
      attachExpression(node->getArmBody(i));
      Expression* bodyExpr = node->getArmBody(i);
      if (bodyExpr != nullptr) {
        previousEndLine = lineOf(srcMgr, bodyExpr->getEnd());
      }
    }
    LeadingTriviaBlock tail = collectLeadingTrivia(previousEndLine, lineOf(srcMgr, node->getEnd()));
    node->setTrailingDetachedTrivia(tail.extraBlankLinesBefore, std::move(tail.comments));
  }

  auto attachIf(If* node) -> void {
    if (node == nullptr) {
      return;
    }
    std::vector<Expression*> const conds = node->getConds();
    std::vector<Compound*> const blocks = node->getBlocks();
    for (Compound* block : blocks) {
      if (block != nullptr) {
        attachCompound(block, lineOf(srcMgr, block->getStart()));
      }
    }
    for (size_t i = 1; i < conds.size() && i < blocks.size(); ++i) {
      LeadingTriviaBlock block = collectLeadingTrivia(lineOf(srcMgr, blocks[i - 1]->getEnd()),
                                                      lineOf(srcMgr, conds[i]->getStart()));
      node->setBranchTrivia(i, block.extraBlankLinesBefore, std::move(block.comments));
    }
  }

  auto attachStatementList(std::vector<Statement*> statements, Statement* container,
                           unsigned baselineLine) -> void {
    unsigned previousEndLine = baselineLine;
    for (Statement* statement : statements) {
      if (statement == nullptr) {
        continue;
      }
      LeadingTriviaBlock block =
          collectLeadingTrivia(previousEndLine, lineOf(srcMgr, statement->getStart()));
      statement->setExtraBlankLinesBefore(block.extraBlankLinesBefore);
      statement->setLeadingComments(std::move(block.comments));
      statement->setExtraBlankLinesAfterLeadingComments(block.extraBlankLinesAfterComments);
      statement->setTrailingComment(findTrailingComment(statement->getEnd()));
      attachNested(statement);
      previousEndLine = lineOf(srcMgr, statement->getEnd());
    }

    if (container == nullptr) {
      return;
    }
    LeadingTriviaBlock tail =
        collectLeadingTrivia(previousEndLine, lineOf(srcMgr, container->getEnd()));
    container->setExtraBlankLinesBeforeTrailingDetachedComments(tail.extraBlankLinesBefore);
    container->setTrailingDetachedComments(std::move(tail.comments));
  }

  auto attachExpression(Expression* expression) -> void {
    if (expression == nullptr) {
      return;
    }
    if (auto* lambda = llvm::dyn_cast_if_present<LambdaExpr>(expression); lambda != nullptr) {
      if (lambda->isExpressionBody()) {
        attachExpression(lambda->getExpressionBody());
      } else {
        attachCompound(lambda->getBlockBody(),
                       lambda->getBlockBody() != nullptr
                           ? lineOf(srcMgr, lambda->getBlockBody()->getStart())
                           : lineOf(srcMgr, lambda->getEnd()));
      }
      return;
    }
    if (auto* binary = llvm::dyn_cast_if_present<BinaryOp>(expression); binary != nullptr) {
      attachExpression(binary->getLeft());
      attachExpression(binary->getRight());
      return;
    }
    if (auto* unary = llvm::dyn_cast_if_present<UnaryOp>(expression); unary != nullptr) {
      attachExpression(unary->getExpression());
      return;
    }
    if (auto* cast = llvm::dyn_cast_if_present<CastOp>(expression); cast != nullptr) {
      attachExpression(cast->getExpression());
      return;
    }
    if (auto* isOp = llvm::dyn_cast_if_present<IsOp>(expression); isOp != nullptr) {
      attachExpression(isOp->getLeft());
      return;
    }
    if (auto* dot = llvm::dyn_cast_if_present<DotOp>(expression); dot != nullptr) {
      attachExpression(dot->getLeft());
      attachExpression(dot->getRight());
      return;
    }
    if (auto* subscript = llvm::dyn_cast_if_present<SubscriptOp>(expression);
        subscript != nullptr) {
      attachExpression(subscript->getLeft());
      attachExpression(subscript->getIndex());
      return;
    }
    if (auto* call = llvm::dyn_cast_if_present<FuncCall>(expression); call != nullptr) {
      for (Expression* argument : call->getArguments()) {
        attachExpression(argument);
      }
      return;
    }
    if (auto* callExpr = llvm::dyn_cast_if_present<CallExpr>(expression); callExpr != nullptr) {
      attachExpression(callExpr->getCallee());
      for (Expression* argument : callExpr->getArguments()) {
        attachExpression(argument);
      }
      return;
    }
    if (auto* interpolation = llvm::dyn_cast_if_present<StringInterpolation>(expression);
        interpolation != nullptr) {
      for (Expression* expr : interpolation->getExprs()) {
        attachExpression(expr);
      }
      return;
    }
    if (auto* list = llvm::dyn_cast_if_present<ListLiteral>(expression); list != nullptr) {
      for (Expression* element : list->getElements()) {
        attachExpression(element);
      }
      return;
    }
    if (auto* dict = llvm::dyn_cast_if_present<DictLiteral>(expression); dict != nullptr) {
      for (Expression* key : dict->getKeys()) {
        attachExpression(key);
      }
      for (Expression* value : dict->getValues()) {
        attachExpression(value);
      }
      return;
    }
    if (auto* tuple = llvm::dyn_cast_if_present<TupleLiteral>(expression); tuple != nullptr) {
      for (Expression* element : tuple->getElements()) {
        attachExpression(element);
      }
      return;
    }
    if (auto* blockExpr = llvm::dyn_cast_if_present<BlockExpr>(expression); blockExpr != nullptr) {
      if (blockExpr->getBody() != nullptr) {
        attachCompound(blockExpr->getBody(), lineOf(srcMgr, blockExpr->getBody()->getStart()));
      }
      attachExpression(blockExpr->getTailExpr());
      return;
    }
    if (auto* matchExpr = llvm::dyn_cast_if_present<MatchExpr>(expression); matchExpr != nullptr) {
      attachMatchExpr(matchExpr);
      return;
    }
  }

  auto attachNested(Statement* statement) -> void {
    if (auto* ifStmt = llvm::dyn_cast_if_present<If>(statement); ifStmt != nullptr) {
      for (Expression* condition : ifStmt->getConds()) {
        attachExpression(condition);
      }
      attachIf(ifStmt);
      return;
    }
    if (auto* whileStmt = llvm::dyn_cast_if_present<While>(statement); whileStmt != nullptr) {
      attachExpression(whileStmt->getCond());
      attachCompound(whileStmt->getBlock(), lineOf(srcMgr, whileStmt->getBlock()->getStart()));
      return;
    }
    if (auto* forStmt = llvm::dyn_cast_if_present<ForIn>(statement); forStmt != nullptr) {
      attachExpression(forStmt->getIterable());
      attachCompound(forStmt->getBlock(), lineOf(srcMgr, forStmt->getBlock()->getStart()));
      return;
    }
    if (auto* funcDecl = llvm::dyn_cast_if_present<FuncDecl>(statement); funcDecl != nullptr) {
      for (Parameter* parameter : funcDecl->getParameters()) {
        attachExpression(parameter->defaultVal.get());
      }
      attachCompound(funcDecl->getBody(), funcDecl->getBody() != nullptr
                                              ? lineOf(srcMgr, funcDecl->getBody()->getStart())
                                              : lineOf(srcMgr, funcDecl->getEnd()));
      return;
    }
    if (auto* traitDecl = llvm::dyn_cast_if_present<TraitDecl>(statement); traitDecl != nullptr) {
      std::vector<Statement*> requirements;
      for (FuncDecl* requirement : traitDecl->getRequirements()) {
        requirements.push_back(requirement);
      }
      attachStatementList(requirements, traitDecl, lineOf(srcMgr, traitDecl->getStart()));
      return;
    }
    if (auto* classDecl = llvm::dyn_cast_if_present<Class>(statement); classDecl != nullptr) {
      std::vector<Statement*> members;
      for (VarDecl* field : classDecl->getFields()) {
        members.push_back(field);
      }
      for (FuncDecl* method : classDecl->getMethods()) {
        members.push_back(method);
      }
      std::sort(members.begin(), members.end(), [](const Statement* lhs, const Statement* rhs) {
        return lhs->getStart().getPointer() < rhs->getStart().getPointer();
      });
      attachStatementList(members, classDecl, lineOf(srcMgr, classDecl->getStart()));
      return;
    }
    if (auto* enumDecl = llvm::dyn_cast_if_present<Enum>(statement); enumDecl != nullptr) {
      attachEnum(enumDecl, lineOf(srcMgr, enumDecl->getStart()));
      return;
    }
    if (auto* varDecl = llvm::dyn_cast_if_present<VarDecl>(statement); varDecl != nullptr) {
      attachExpression(varDecl->getValue());
      return;
    }
    if (auto* assignment = llvm::dyn_cast_if_present<Assignment>(statement);
        assignment != nullptr) {
      attachExpression(assignment->getLeftHandSide());
      attachExpression(assignment->getRightHandSide());
      return;
    }
    if (auto* exprStmt = llvm::dyn_cast_if_present<ExpressionStatement>(statement);
        exprStmt != nullptr) {
      attachExpression(exprStmt->getExpression());
      return;
    }
    if (auto* returnStmt = llvm::dyn_cast_if_present<Return>(statement); returnStmt != nullptr) {
      attachExpression(returnStmt->getValue());
      return;
    }
    if (auto* deferStmt = llvm::dyn_cast_if_present<Defer>(statement); deferStmt != nullptr) {
      attachNested(deferStmt->getStatement());
    }
  }
};

template <TokenType type, TokenType... remaining_types>
auto Parser::advanceIfMatchAny() -> bool {
  if (checkAny<type, remaining_types...>()) {
    advance();
    return true;
  }

  return false;
}

template <TokenType type, TokenType... remaining_types>
auto Parser::checkAny() -> bool {
  return checkAny<type, remaining_types...>(0);
}

template <TokenType type, TokenType... remaining_types>
auto Parser::checkAnyInLine() -> bool {
  int i = 0;
  while (!checkAny<TokenType::NEWLINE, TokenType::EOF_TOKEN>(i)) {
    if (checkAny<type, remaining_types...>(i)) {
      return true;
    }
    i++;
  }

  return false;
}

template <TokenType type, TokenType... remaining_types>
auto Parser::checkAny(unsigned long pos) -> bool {
  if (!check(type, pos)) {
    if constexpr (sizeof...(remaining_types) > 0) {
      return checkAny<remaining_types...>(pos);
    } else {
      return false;
    }
  }
  return true;
}

auto Parser::consume(TokenType type) -> Token* {
  return consume(type, std::string{"Expected: "} + std::string{NAMEOF_ENUM(type)} +
                           ", found: " + std::string{NAMEOF_ENUM(peek()->type)});
}

auto Parser::consume(TokenType type, const std::string& errorMessage) -> Token* {
  if (check(type)) {
    return advance();
  }
  error(peek(), errorMessage);
  return nullptr;
}

auto Parser::isTypeArgClose() -> bool {
  return pendingTypeArgClosers > 0U || check(TokenType::GREATER) || check(TokenType::SHIFT_RIGHT);
}

auto Parser::consumeTypeArgClose(const std::string& errorMessage) -> void {
  if (pendingTypeArgClosers > 0U) {
    pendingTypeArgClosers--;
    return;
  }
  if (check(TokenType::GREATER)) {
    advance();
    return;
  }
  if (check(TokenType::SHIFT_RIGHT)) {
    advance();
    pendingTypeArgClosers++;
    return;
  }
  error(peek(), errorMessage);
}

auto Parser::isTypeArgClose(unsigned long off, unsigned short pendingTypeArgClosers) -> bool {
  return pendingTypeArgClosers > 0U ||
         (canPeek(off) &&
          (peek(off)->type == TokenType::GREATER || peek(off)->type == TokenType::SHIFT_RIGHT));
}

auto Parser::consumeTypeArgClose(unsigned long& off, unsigned short& pendingTypeArgClosers)
    -> bool {
  if (pendingTypeArgClosers > 0U) {
    pendingTypeArgClosers--;
    return true;
  }
  if (!canPeek(off)) {
    return false;
  }
  if (peek(off)->type == TokenType::GREATER) {
    off++;
    return true;
  }
  if (peek(off)->type == TokenType::SHIFT_RIGHT) {
    off++;
    pendingTypeArgClosers++;
    return true;
  }
  return false;
}

auto Parser::consumeNewline() -> Token* {
  if (check(TokenType::NEWLINE) || peek()->type == TokenType::EOF_TOKEN) {
    return advance();
  }
  error(peek(), fmt::format("Expected: NEWLINE or EOF, found: {}", NAMEOF_ENUM(peek()->type)));
  return nullptr;
}

auto Parser::consumeNewlineOrBlockEnd() -> void {
  if (check(TokenType::NEWLINE) || peek()->type == TokenType::EOF_TOKEN) {
    advance();
    return;
  }
  if (check(TokenType::RIGHT_BRACE)) {
    return;
  }
  error(peek(), fmt::format("Expected: NEWLINE, EOF, or RIGHT_BRACE, found: {}",
                            NAMEOF_ENUM(peek()->type)));
}

auto Parser::columnOf(llvm::SMLoc loc) const -> unsigned {
  if (diagnosticSpanSrcMgr == nullptr) {
    return 0U;
  }
  return diagnosticSpanSrcMgr->getLineAndColumn(loc).second;
}

auto Parser::columnOf(const Token* token) const -> unsigned {
  return token == nullptr ? 0U : columnOf(token->getStart());
}

auto Parser::consumeIndentedContinuationNewlines(unsigned anchorColumn) -> void {
  if (diagnosticSpanSrcMgr == nullptr) {
    return;
  }
  while (check(TokenType::NEWLINE) && canPeek(1)) {
    Token* nextToken = peek(1);
    if (nextToken->type == TokenType::NEWLINE || nextToken->type == TokenType::RIGHT_BRACE ||
        nextToken->type == TokenType::EOF_TOKEN || columnOf(nextToken) <= anchorColumn) {
      break;
    }
    consume(TokenType::NEWLINE);
  }
}

auto Parser::consumeIndentedContinuationNewlines(llvm::SMLoc anchorLoc) -> void {
  consumeIndentedContinuationNewlines(columnOf(anchorLoc));
}

auto Parser::consumeOperandContinuationNewlines() -> void {
  while (check(TokenType::NEWLINE)) {
    consume(TokenType::NEWLINE);
  }
}

auto Parser::error(Token* token, const std::string& errorMessage) -> void {
  throw ParserError(token->span, "{}", errorMessage);
}

auto Parser::error(llvm::SMRange span, const std::string& errorMessage) -> void {
  throw ParserError(span, "{}", errorMessage);
}

auto Parser::synchronizeToNextLine() -> void {
  while (!isAtEnd()) {
    TokenType const t = peek()->type;
    if (t == TokenType::EOF_TOKEN) {
      return;
    }
    if (t == TokenType::NEWLINE) {
      advance();
      while (!isAtEnd()) {
        TokenType const t2 = peek()->type;
        if (t2 == TokenType::NEWLINE) {
          advance();
          continue;
        }
        if (t2 == TokenType::SEMICOLON) {
          advance();
          continue;
        }
        break;
      }
      return;
    }
    if (t == TokenType::RIGHT_BRACE) {
      return;
    }
    advance();
  }
}

auto Parser::pushParserDiagnostic(llvm::SMRange span, std::string message) -> void {
  if (diagnosticsOut == nullptr) {
    return;
  }
  diagnosticsOut->push_back(AnalysisDiagnostic{.message = std::move(message),
                                               .span = span,
                                               .severity = AnalysisDiagnosticSeverity::Error,
                                               .spanSourceMgr = diagnosticSpanSrcMgr,
                                               .spanBufferId = diagnosticSpanBufferId,
                                               .spanDisplayPath = diagnosticSpanDisplayPath});
}

auto Parser::recoverFromParserError(const ParserError& err) -> void {
  llvm::SMRange const span = err.getSpan().isValid() ? err.getSpan() : llvm::SMRange();
  pushParserDiagnostic(span, std::string(err.what()));
  synchronizeToNextLine();
}

auto Parser::parseGenericParamList() -> std::vector<GenericParamDecl> {
  std::vector<GenericParamDecl> genericParams;
  if (!check(TokenType::LESS)) {
    return genericParams;
  }
  consume(TokenType::LESS);
  while (!check(TokenType::GREATER)) {
    while (check(TokenType::NEWLINE)) {
      advance();
    }
    if (check(TokenType::GREATER)) {
      break;
    }
    auto* genericParam = consume(TokenType::IDENTIFIER);
    std::vector<std::string> bounds;
    std::vector<llvm::SMRange> boundSpans;
    if (advanceIfMatchAny<TokenType::COLON>()) {
      auto* boundId = consume(TokenType::IDENTIFIER);
      bounds.push_back(boundId->lexeme);
      boundSpans.push_back(boundId->span);
      parseIgnoredTypeArgList();
      while (advanceIfMatchAny<TokenType::AMPERSAND>()) {
        boundId = consume(TokenType::IDENTIFIER);
        bounds.push_back(boundId->lexeme);
        boundSpans.push_back(boundId->span);
        parseIgnoredTypeArgList();
      }
    }
    genericParams.push_back(GenericParamDecl{
        .name = genericParam->lexeme,
        .span = genericParam->span,
        .traitBounds = std::move(bounds),
        .traitBoundSpans = std::move(boundSpans),
    });
    while (check(TokenType::NEWLINE)) {
      advance();
    }
    if (!check(TokenType::GREATER)) {
      consume(TokenType::COMMA);
    }
  }
  consume(TokenType::GREATER);
  return genericParams;
}

auto Parser::parseAngleBracketTypeArgList() -> std::vector<std::unique_ptr<TypeExpr>> {
  std::vector<std::unique_ptr<TypeExpr>> outs;
  consume(TokenType::LESS);
  while (true) {
    while (check(TokenType::NEWLINE)) {
      advance();
    }
    if (isTypeArgClose()) {
      break;
    }
    outs.push_back(parseType());
    while (check(TokenType::NEWLINE)) {
      advance();
    }
    if (!advanceIfMatchAny<TokenType::COMMA>()) {
      break;
    }
  }
  consumeTypeArgClose("Expected '>' after type arguments");
  return outs;
}

auto Parser::parseIgnoredTypeArgList() -> void {
  if (!check(TokenType::LESS)) {
    return;
  }

  consume(TokenType::LESS);
  while (!isTypeArgClose()) {
    while (check(TokenType::NEWLINE)) {
      advance();
    }

    std::ignore = parseType();
    while (check(TokenType::NEWLINE)) {
      advance();
    }
    if (!isTypeArgClose()) {
      consume(TokenType::COMMA);
    }
  }
  consumeTypeArgClose();
}

auto Parser::parseType() -> std::unique_ptr<TypeExpr> {
  std::vector<std::unique_ptr<TypeExpr>> arms;
  arms.push_back(parseTypePrimary());
  if (arms[0] == nullptr) {
    return nullptr;
  }
  while (advanceIfMatchAny<TokenType::PIPE>()) {
    while (check(TokenType::NEWLINE)) {
      advance();
    }
    std::unique_ptr<TypeExpr> next = parseTypePrimary();
    if (next == nullptr) {
      return nullptr;
    }
    arms.push_back(std::move(next));
  }
  if (arms.size() == 1U) {
    return std::move(arms[0]);
  }
  std::string lexeme = arms[0]->getName();
  for (size_t i = 1; i < arms.size(); ++i) {
    lexeme += " | ";
    lexeme += arms[i]->getName();
  }
  // Compute the span before moving `arms`: argument evaluation order is unspecified.
  llvm::SMRange const unionSpan{arms.front()->getStart(), arms.back()->getEnd()};
  return TypeExpr::makeUnionType(unionSpan, std::move(lexeme), std::move(arms));
}

auto Parser::parseTypePrimary() -> std::unique_ptr<TypeExpr> {
  auto wrapOptionalType = [this](std::unique_ptr<TypeExpr> baseType) -> std::unique_ptr<TypeExpr> {
    while (advanceIfMatchAny<TokenType::QUESTION>()) {
      auto* question = previous();
      std::vector<std::unique_ptr<TypeExpr>> arms;
      arms.push_back(std::move(baseType));
      arms.push_back(std::make_unique<TypeExpr>(question->span, "null", TokenType::NIL));
      // Compute span and name before moving `arms`: argument evaluation order is unspecified.
      llvm::SMRange const optionalSpan{arms.front()->getStart(), question->getEnd()};
      std::string optionalName = arms.front()->getName() + "?";
      baseType = TypeExpr::makeUnionType(optionalSpan, std::move(optionalName), std::move(arms));
    }
    return baseType;
  };
  auto* type = peek();
  if (check(TokenType::LEFT_PAREN)) {
    auto* left = consume(TokenType::LEFT_PAREN);
    while (check(TokenType::NEWLINE)) {
      advance();
    }
    std::unique_ptr<TypeExpr> innerFirst = parseType();
    while (check(TokenType::NEWLINE)) {
      advance();
    }
    const bool hadTrailingComma = advanceIfMatchAny<TokenType::COMMA>();
    if (hadTrailingComma) {
      std::vector<std::unique_ptr<TypeExpr>> elems;
      elems.push_back(std::move(innerFirst));
      while (!check(TokenType::RIGHT_PAREN)) {
        while (check(TokenType::NEWLINE)) {
          advance();
        }
        if (check(TokenType::RIGHT_PAREN)) {
          break;
        }
        elems.push_back(parseType());
        while (check(TokenType::NEWLINE)) {
          advance();
        }
        if (!check(TokenType::RIGHT_PAREN)) {
          consume(TokenType::COMMA);
        }
      }
      auto* right = consume(TokenType::RIGHT_PAREN);
      std::string lexeme = "(";
      for (size_t i = 0; i < elems.size(); ++i) {
        if (i > 0) {
          lexeme += ", ";
        }
        lexeme += elems[i]->getName();
      }
      if (elems.size() == 1U) {
        lexeme += ",";
      }
      lexeme += ")";
      return wrapOptionalType(TypeExpr::makeTupleType(
          llvm::SMRange{left->getStart(), right->getEnd()}, std::move(lexeme), std::move(elems)));
    }
    std::ignore = consume(TokenType::RIGHT_PAREN);
    return wrapOptionalType(std::move(innerFirst));
  }
  if (check(TokenType::STAR)) {
    advance();
    auto elementType = parseTypePrimary();
    return wrapOptionalType(std::make_unique<TypeExpr>(
        llvm::SMRange{type->getStart(), elementType->getEnd()}, "*" + elementType->getName(),
        TokenType::PTR_TYPE, std::move(elementType)));
  }
  if (check(TokenType::POWER)) {
    // `**int` lexes as the power operator: a pointer to a pointer.
    advance();
    auto elementType = parseTypePrimary();
    llvm::SMRange const innerSpan{llvm::SMLoc::getFromPointer(type->getStart().getPointer() + 1),
                                  elementType->getEnd()};
    auto inner = std::make_unique<TypeExpr>(innerSpan, "*" + elementType->getName(),
                                            TokenType::PTR_TYPE, std::move(elementType));
    std::string name = "*" + inner->getName();
    return wrapOptionalType(
        std::make_unique<TypeExpr>(llvm::SMRange{type->getStart(), inner->getEnd()},
                                   std::move(name), TokenType::PTR_TYPE, std::move(inner)));
  }
  if (checkAny<TokenType::INT_TYPE, TokenType::FLOAT_TYPE, TokenType::STRING_TYPE,
               TokenType::BOOL_TYPE, TokenType::INT8_TYPE, TokenType::INT16_TYPE,
               TokenType::INT32_TYPE, TokenType::UINT_TYPE, TokenType::UINT8_TYPE,
               TokenType::UINT16_TYPE, TokenType::UINT32_TYPE, TokenType::FLOAT32_TYPE,
               TokenType::ANY_TYPE, TokenType::VOID_TYPE, TokenType::NIL>()) {
    advance();
    std::string displayName = type->type == TokenType::NIL ? "null" : type->lexeme;
    return wrapOptionalType(
        std::make_unique<TypeExpr>(type->span, std::move(displayName), type->type));
  }
  if (check(TokenType::FUNC)) {
    std::vector<std::unique_ptr<TypeExpr>> params;
    std::unique_ptr<TypeExpr> ret;
    std::string lexeme = type->lexeme + " (";

    advance();
    consume(TokenType::LEFT_PAREN);
    while (true) {
      while (check(TokenType::NEWLINE)) {
        advance();
      }
      if (check(TokenType::RIGHT_PAREN)) {
        break;
      }
      if (!params.empty()) {
        lexeme += ", ";
      }
      params.push_back(parseType());
      lexeme += params.back()->getName();
      while (check(TokenType::NEWLINE)) {
        advance();
      }

      if (!advanceIfMatchAny<TokenType::COMMA>()) {
        break;
      }
    }

    Token* closeParen = consume(TokenType::RIGHT_PAREN);
    lexeme += ")";

    if (advanceIfMatchAny<TokenType::ARROW>()) {
      ret = parseType();
      lexeme += " -> " + ret->getName();
    } else {
      // `func()` / `func(int)`: no `->` means void (the formatter writes void function types so).
      ret = std::make_unique<TypeExpr>(llvm::SMRange{closeParen->getEnd(), closeParen->getEnd()},
                                       "void", TokenType::VOID_TYPE);
    }

    // Function types are nominal (like classes): values are function pointers in LLVM, but the
    // type is written `func(...)` without a leading `*`. `*func(...)` is still accepted and lowers
    // to the same type.
    return wrapOptionalType(
        std::make_unique<TypeExpr>(llvm::SMRange{type->getStart(), ret->getEnd()}, lexeme,
                                   TokenType::FUNC_TYPE, std::move(params), std::move(ret)));
  }

  if (check(TokenType::IDENTIFIER)) {
    advance();
    // `module.Type`: a type exported by an imported module, named through its alias.
    std::string qualifiedName = type->lexeme;
    while (check(TokenType::DOT) && check(TokenType::IDENTIFIER, 1)) {
      advance();
      qualifiedName += "." + advance()->lexeme;
    }
    Token* const nameEnd = previous();
    if (check(TokenType::LESS)) {
      std::vector<std::unique_ptr<TypeExpr>> typeArgs = parseAngleBracketTypeArgList();
      Token* const greater = previous();
      std::string lexeme = qualifiedName + "<";
      for (size_t i = 0; i < typeArgs.size(); ++i) {
        lexeme += typeArgs[i]->getName();
        if (i + 1U < typeArgs.size()) {
          lexeme += ", ";
        }
      }
      lexeme += ">";
      return wrapOptionalType(
          std::make_unique<TypeExpr>(llvm::SMRange{type->getStart(), greater->getEnd()}, lexeme,
                                     TokenType::CUSTOM_TYPE, std::move(typeArgs)));
    }
    return wrapOptionalType(std::make_unique<TypeExpr>(
        llvm::SMRange{type->getStart(), nameEnd->getEnd()}, qualifiedName, TokenType::CUSTOM_TYPE));
  }

  error(type, fmt::format("Unknown type: {}", type->lexeme));

  return nullptr;
}

auto Parser::skipNewlinesAt(unsigned long& off) -> void {
  while (canPeek(off) && peek(off)->type == TokenType::NEWLINE) {
    off++;
  }
}

auto Parser::parseTypeAt(unsigned long& off) -> bool {
  unsigned short pendingTypeArgClosers = 0;
  return parseTypeAt(off, pendingTypeArgClosers);
}

auto Parser::parseTypeAt(unsigned long& off, unsigned short& pendingTypeArgClosers) -> bool {
  if (!parseTypePrimaryAt(off, pendingTypeArgClosers)) {
    return false;
  }
  while (canPeek(off) && peek(off)->type == TokenType::PIPE) {
    off++;
    while (canPeek(off) && peek(off)->type == TokenType::NEWLINE) {
      off++;
    }
    if (!parseTypePrimaryAt(off, pendingTypeArgClosers)) {
      return false;
    }
  }
  return true;
}

auto Parser::parseTypePrimaryAt(unsigned long& off) -> bool {
  unsigned short pendingTypeArgClosers = 0;
  return parseTypePrimaryAt(off, pendingTypeArgClosers);
}

auto Parser::parseTypePrimaryAt(unsigned long& off, unsigned short& pendingTypeArgClosers) -> bool {
  if (!canPeek(off)) {
    return false;
  }

  if (check(TokenType::STAR, off) || check(TokenType::POWER, off)) {
    off++;
    if (!parseTypePrimaryAt(off, pendingTypeArgClosers)) {
      return false;
    }
    while (canPeek(off) && peek(off)->type == TokenType::QUESTION) {
      off++;
    }
    return true;
  }

  if (check(TokenType::LEFT_PAREN, off)) {
    off++;
    skipNewlinesAt(off);
    if (!parseTypeAt(off, pendingTypeArgClosers)) {
      return false;
    }
    skipNewlinesAt(off);
    if (canPeek(off) && peek(off)->type == TokenType::COMMA) {
      off++;
      skipNewlinesAt(off);
      while (canPeek(off) && peek(off)->type != TokenType::RIGHT_PAREN) {
        if (!parseTypeAt(off, pendingTypeArgClosers)) {
          return false;
        }
        skipNewlinesAt(off);
        if (canPeek(off) && peek(off)->type == TokenType::COMMA) {
          off++;
          skipNewlinesAt(off);
        } else if (canPeek(off) && peek(off)->type != TokenType::RIGHT_PAREN) {
          return false;
        }
      }
    }
    if (!canPeek(off) || peek(off)->type != TokenType::RIGHT_PAREN) {
      return false;
    }
    off++;
    while (canPeek(off) && peek(off)->type == TokenType::QUESTION) {
      off++;
    }
    return true;
  }

  if (checkAny<TokenType::INT_TYPE, TokenType::FLOAT_TYPE, TokenType::STRING_TYPE,
               TokenType::BOOL_TYPE, TokenType::INT8_TYPE, TokenType::INT16_TYPE,
               TokenType::INT32_TYPE, TokenType::UINT_TYPE, TokenType::UINT8_TYPE,
               TokenType::UINT16_TYPE, TokenType::UINT32_TYPE, TokenType::FLOAT32_TYPE,
               TokenType::ANY_TYPE, TokenType::VOID_TYPE, TokenType::NIL>(off)) {
    off++;
    while (canPeek(off) && peek(off)->type == TokenType::QUESTION) {
      off++;
    }
    return true;
  }

  if (check(TokenType::FUNC, off)) {
    off++;

    if (!canPeek(off) || peek(off)->type != TokenType::LEFT_PAREN) {
      return false;
    }
    off++;

    if (!parseTypeAt(off, pendingTypeArgClosers)) {
      return false;
    }

    while (canPeek(off) && peek(off)->type == TokenType::COMMA) {
      off++;
      if (!parseTypeAt(off, pendingTypeArgClosers)) {
        return false;
      }
    }

    if (!canPeek(off) || peek(off)->type != TokenType::RIGHT_PAREN) {
      return false;
    }
    off++;

    if (canPeek(off) && peek(off)->type == TokenType::ARROW) {
      off++;
      if (!parseTypeAt(off, pendingTypeArgClosers)) {
        return false;
      }
      while (canPeek(off) && peek(off)->type == TokenType::QUESTION) {
        off++;
      }
      return true;
    }

    while (canPeek(off) && peek(off)->type == TokenType::QUESTION) {
      off++;
    }
    return true;
  }

  if (check(TokenType::IDENTIFIER, off) || check(TokenType::STRING_TYPE, off)) {
    bool const isIdentifier = check(TokenType::IDENTIFIER, off);
    off++;
    while (isIdentifier && check(TokenType::DOT, off) && check(TokenType::IDENTIFIER, off + 1)) {
      off += 2; // `module.Type`
    }
    if (canPeek(off) && peek(off)->type == TokenType::LESS) {
      off++;
      while (canPeek(off) && peek(off)->type == TokenType::NEWLINE) {
        off++;
      }
      if (!parseTypeAt(off, pendingTypeArgClosers)) {
        return false;
      }
      while (canPeek(off) && peek(off)->type == TokenType::NEWLINE) {
        off++;
      }
      while (canPeek(off) && peek(off)->type == TokenType::COMMA) {
        off++;
        while (canPeek(off) && peek(off)->type == TokenType::NEWLINE) {
          off++;
        }
        if (!parseTypeAt(off, pendingTypeArgClosers)) {
          return false;
        }
        while (canPeek(off) && peek(off)->type == TokenType::NEWLINE) {
          off++;
        }
      }
      if (!consumeTypeArgClose(off, pendingTypeArgClosers)) {
        return false;
      }
    }
    while (canPeek(off) && peek(off)->type == TokenType::QUESTION) {
      off++;
    }
    return true;
  }

  return false;
}

auto Parser::skipOneTypeAt(unsigned long& off) -> bool {
  unsigned short pendingTypeArgClosers = 0;
  return skipOneTypeAt(off, pendingTypeArgClosers);
}

auto Parser::skipOneTypeAt(unsigned long& off, unsigned short& pendingTypeArgClosers) -> bool {
  return parseTypeAt(off, pendingTypeArgClosers);
}

auto Parser::hasExplicitTypeArgsAndParen() -> bool {
  if (!(check(TokenType::IDENTIFIER) || check(TokenType::STRING_TYPE)) ||
      !check(TokenType::LESS, 1)) {
    return false;
  }
  unsigned long off = 2;
  unsigned short pendingTypeArgClosers = 0;
  while (canPeek(off) || pendingTypeArgClosers > 0U) {
    while (pendingTypeArgClosers == 0U && canPeek(off) && peek(off)->type == TokenType::NEWLINE) {
      off++;
    }
    if (isTypeArgClose(off, pendingTypeArgClosers)) {
      unsigned long closeOff = off;
      unsigned short closePending = pendingTypeArgClosers;
      if (!consumeTypeArgClose(closeOff, closePending)) {
        return false;
      }
      return canPeek(closeOff) && peek(closeOff)->type == TokenType::LEFT_PAREN;
    }
    if (!canPeek(off)) {
      return false;
    }
    if (!skipOneTypeAt(off, pendingTypeArgClosers)) {
      return false;
    }
    while (pendingTypeArgClosers == 0U && canPeek(off) && peek(off)->type == TokenType::NEWLINE) {
      off++;
    }
    if (pendingTypeArgClosers == 0U && canPeek(off) && peek(off)->type == TokenType::COMMA) {
      off++;
    } else if (!isTypeArgClose(off, pendingTypeArgClosers)) {
      return false;
    }
  }
  return false;
}

auto Parser::hasTypeArgsAndDot() -> bool {
  if (!(check(TokenType::IDENTIFIER) || check(TokenType::STRING_TYPE)) ||
      !check(TokenType::LESS, 1)) {
    return false;
  }
  unsigned long off = 2;
  unsigned short pendingTypeArgClosers = 0;
  while (canPeek(off) || pendingTypeArgClosers > 0U) {
    while (pendingTypeArgClosers == 0U && canPeek(off) && peek(off)->type == TokenType::NEWLINE) {
      off++;
    }
    if (isTypeArgClose(off, pendingTypeArgClosers)) {
      unsigned long closeOff = off;
      unsigned short closePending = pendingTypeArgClosers;
      if (!consumeTypeArgClose(closeOff, closePending)) {
        return false;
      }
      while (canPeek(closeOff) && peek(closeOff)->type == TokenType::NEWLINE) {
        closeOff++;
      }
      return canPeek(closeOff) && peek(closeOff)->type == TokenType::DOT;
    }
    if (!canPeek(off)) {
      return false;
    }
    if (!skipOneTypeAt(off, pendingTypeArgClosers)) {
      return false;
    }
    while (pendingTypeArgClosers == 0U && canPeek(off) && peek(off)->type == TokenType::NEWLINE) {
      off++;
    }
    if (pendingTypeArgClosers == 0U && canPeek(off) && peek(off)->type == TokenType::COMMA) {
      off++;
    } else if (!isTypeArgClose(off, pendingTypeArgClosers)) {
      return false;
    }
  }
  return false;
}

auto Parser::parseValueTypeExpr() -> std::unique_ptr<Expression> {
  auto* token = peek();
  if (token->type != TokenType::IDENTIFIER && token->type != TokenType::STRING_TYPE) {
    error(token, "Expected type name");
  }
  advance();
  std::vector<std::unique_ptr<TypeExpr>> typeArgs;
  if (check(TokenType::LESS)) {
    typeArgs = parseAngleBracketTypeArgList();
  }
  if (typeArgs.empty()) {
    return std::make_unique<TypeExpr>(token->span, token->lexeme, TokenType::CUSTOM_TYPE);
  }
  Token* const greater = previous();
  std::string lexeme = token->lexeme + "<";
  for (size_t i = 0; i < typeArgs.size(); ++i) {
    lexeme += typeArgs[i]->getName();
    if (i + 1U < typeArgs.size()) {
      lexeme += ", ";
    }
  }
  lexeme += ">";
  return std::make_unique<TypeExpr>(llvm::SMRange{token->getStart(), greater->getEnd()}, lexeme,
                                    TokenType::CUSTOM_TYPE, std::move(typeArgs));
}

// Expression
auto Parser::parseFunctionCall() -> std::unique_ptr<Expression> {
  auto* token = peek();
  if (token->type != TokenType::IDENTIFIER && token->type != TokenType::STRING_TYPE) {
    error(token, "Expected function or type name");
  }
  advance();

  std::vector<std::unique_ptr<TypeExpr>> explicitTypeArgs;
  if (check(TokenType::LESS)) {
    explicitTypeArgs = parseAngleBracketTypeArgList();
  }

  consume(TokenType::LEFT_PAREN);

  std::vector<std::unique_ptr<Expression>> params;

  while (!check(TokenType::RIGHT_PAREN)) {
    while (check(TokenType::NEWLINE)) {
      advance();
    }
    if (check(TokenType::RIGHT_PAREN)) {
      break;
    }
    auto param = parseExpression();
    while (check(TokenType::NEWLINE)) {
      advance();
    }

    if (!check(TokenType::RIGHT_PAREN)) {
      consume(TokenType::COMMA);
    }

    params.push_back(std::move(param));
  }

  auto* paren = consume(TokenType::RIGHT_PAREN);

  return std::make_unique<FuncCall>(llvm::SMRange{token->getStart(), paren->span.End},
                                    token->lexeme, std::move(explicitTypeArgs), std::move(params));
}

auto Parser::parseListLiteral() -> std::unique_ptr<Expression> {
  auto* start = consume(TokenType::LEFT_SQUARE);
  std::vector<std::unique_ptr<Expression>> elements;
  while (!check(TokenType::RIGHT_SQUARE)) {
    while (check(TokenType::NEWLINE)) {
      advance();
    }
    if (check(TokenType::RIGHT_SQUARE)) {
      break;
    }
    elements.push_back(parseExpression());
    while (check(TokenType::NEWLINE)) {
      advance();
    }
    if (!check(TokenType::RIGHT_SQUARE)) {
      consume(TokenType::COMMA);
    }
  }
  auto* end = consume(TokenType::RIGHT_SQUARE);
  return std::make_unique<ListLiteral>(llvm::SMRange{start->getStart(), end->getEnd()},
                                       std::move(elements));
}

auto Parser::parseDictLiteral() -> std::unique_ptr<Expression> {
  auto* start = consume(TokenType::LEFT_BRACE);
  std::vector<std::unique_ptr<Expression>> keyExprs;
  std::vector<std::unique_ptr<Expression>> valueExprs;
  while (!check(TokenType::RIGHT_BRACE)) {
    while (check(TokenType::NEWLINE)) {
      advance();
    }
    if (check(TokenType::RIGHT_BRACE)) {
      break;
    }
    keyExprs.push_back(parseExpression());
    consume(TokenType::COLON);
    valueExprs.push_back(parseExpression());
    while (check(TokenType::NEWLINE)) {
      advance();
    }
    if (!check(TokenType::RIGHT_BRACE)) {
      consume(TokenType::COMMA);
    }
  }
  auto* end = consume(TokenType::RIGHT_BRACE);
  return std::make_unique<DictLiteral>(llvm::SMRange{start->getStart(), end->getEnd()},
                                       std::move(keyExprs), std::move(valueExprs));
}

auto Parser::matchArmOpeningBraceBeginsDictLiteral() -> bool {
  if (!check(TokenType::LEFT_BRACE)) {
    return false;
  }
  unsigned long offset = 1;
  while (check(TokenType::NEWLINE, offset)) {
    offset++;
  }
  if (check(TokenType::RIGHT_BRACE, offset)) {
    return true;
  }
  TokenType const first = peek(offset)->type;
  if (first == TokenType::STRING || first == TokenType::INTEGER || first == TokenType::DOUBLE ||
      first == TokenType::TRUE_ || first == TokenType::FALSE_ || first == TokenType::NIL ||
      first == TokenType::IDENTIFIER) {
    unsigned long afterFirst = offset + 1;
    while (check(TokenType::NEWLINE, afterFirst)) {
      afterFirst++;
    }
    return check(TokenType::COLON, afterFirst);
  }
  return false;
}

auto Parser::parseMatchPattern() -> MatchPattern {
  MatchPattern pattern;
  if (check(TokenType::ELSE)) {
    auto* elseTok = consume(TokenType::ELSE);
    pattern.kind = MatchPatternKind::ELSE_;
    pattern.span = elseTok->span;
    return pattern;
  }
  if (check(TokenType::IDENTIFIER) && peek()->lexeme == "_") {
    auto* wildcard = consume(TokenType::IDENTIFIER);
    pattern.kind = MatchPatternKind::WILDCARD;
    pattern.span = wildcard->span;
    return pattern;
  }

  if (!check(TokenType::IDENTIFIER)) {
    pattern.kind = MatchPatternKind::VALUE;
    pattern.valueExpr = parseExpression();
    pattern.span = pattern.valueExpr->getSpan();
    return pattern;
  }

  auto* first = consume(TokenType::IDENTIFIER, "Expected enum variant pattern");
  pattern.kind = MatchPatternKind::VARIANT;
  pattern.span = first->span;
  pattern.variantName = first->lexeme;
  pattern.variantNameSpan = first->span;

  if (advanceIfMatchAny<TokenType::DOT>()) {
    auto* variant = consume(TokenType::IDENTIFIER, "Expected variant name after '.' in match arm");
    pattern.enumName = first->lexeme;
    pattern.enumNameSpan = first->span;
    pattern.variantName = variant->lexeme;
    pattern.variantNameSpan = variant->span;
    pattern.span = llvm::SMRange{first->getStart(), variant->getEnd()};
  }

  if (advanceIfMatchAny<TokenType::LEFT_PAREN>()) {
    auto* leftParen = previous();
    while (!check(TokenType::RIGHT_PAREN)) {
      auto* binding =
          consume(TokenType::IDENTIFIER, "Expected identifier or '_' in match pattern payload");
      pattern.bindings.push_back(binding->lexeme);
      pattern.bindingSpans.push_back(binding->span);
      if (!check(TokenType::RIGHT_PAREN)) {
        consume(TokenType::COMMA);
      }
    }
    auto* rightParen = consume(TokenType::RIGHT_PAREN);
    pattern.span = llvm::SMRange{pattern.span.Start, rightParen->getEnd()};
    (void) leftParen;
  }

  return pattern;
}

auto Parser::parseMatchExpr() -> std::unique_ptr<Expression> {
  auto* matchTok = consume(TokenType::MATCH);
  consumeOperandContinuationNewlines();
  auto scrutinee = parseExpression();
  consume(TokenType::LEFT_BRACE, "Expected '{' to start match arms");
  while (check(TokenType::NEWLINE)) {
    advance();
  }

  std::vector<MatchArm> arms;
  while (!check(TokenType::RIGHT_BRACE)) {
    MatchPattern pattern = parseMatchPattern();
    consume(TokenType::FAT_ARROW, "Expected '=>' after match arm pattern");
    consumeOperandContinuationNewlines();
    std::unique_ptr<Expression> body;
    if (check(TokenType::LEFT_BRACE)) {
      body = matchArmOpeningBraceBeginsDictLiteral() ? parseDictLiteral() : parseBlockExpr();
    } else {
      body = parseExpression();
    }
    llvm::SMRange armSpan{pattern.span.Start, body->getEnd()};
    (void) armSpan;
    arms.push_back(MatchArm{std::move(pattern), std::move(body), /*leadingComments=*/{},
                            /*extraBlankLinesBefore=*/0U});
    while (check(TokenType::NEWLINE)) {
      advance();
    }
    if (!check(TokenType::RIGHT_BRACE) && check(TokenType::COMMA)) {
      advance();
      while (check(TokenType::NEWLINE)) {
        advance();
      }
    }
  }
  auto* end = consume(TokenType::RIGHT_BRACE);
  return std::make_unique<MatchExpr>(llvm::SMRange{matchTok->getStart(), end->getEnd()},
                                     std::move(scrutinee), std::move(arms));
}

auto Parser::parseBlockExpr() -> std::unique_ptr<Expression> {
  while (check(TokenType::NEWLINE)) {
    consume(TokenType::NEWLINE);
  }
  auto* openBrace = consume(TokenType::LEFT_BRACE);
  std::vector<std::unique_ptr<Statement>> statements;
  std::unique_ptr<Expression> tailExpr;

  auto startsStatement = [this]() -> bool {
    return checkAny<TokenType::FUNC, TokenType::TRAIT, TokenType::IMPORT, TokenType::FROM,
                    TokenType::CLASS, TokenType::ENUM, TokenType::EXPORT, TokenType::LET,
                    TokenType::VAR, TokenType::IF, TokenType::WHILE, TokenType::FOR,
                    TokenType::BREAK, TokenType::CONTINUE, TokenType::RETURN, TokenType::DEFER>();
  };

  auto onlyBlockEndAfterExpression = [this]() -> bool {
    unsigned long offset = 0;
    while (check(TokenType::NEWLINE, offset)) {
      ++offset;
    }
    return check(TokenType::RIGHT_BRACE, offset);
  };

  while (!checkAny<TokenType::RIGHT_BRACE, TokenType::EOF_TOKEN>()) {
    while (check(TokenType::NEWLINE)) {
      consume(TokenType::NEWLINE);
    }
    if (checkAny<TokenType::RIGHT_BRACE, TokenType::EOF_TOKEN>()) {
      break;
    }
    try {
      if (startsStatement() ||
          checkAnyInLine<TokenType::EQUAL, TokenType::PLUS_EQUAL, TokenType::MINUS_EQUAL,
                         TokenType::STAR_EQUAL, TokenType::SLASH_EQUAL, TokenType::MOD_EQUAL,
                         TokenType::POWER_EQUAL, TokenType::AMPERSAND_EQUAL, TokenType::PIPE_EQUAL,
                         TokenType::XOR_EQUAL, TokenType::SHIFT_LEFT_EQUAL,
                         TokenType::SHIFT_RIGHT_EQUAL, TokenType::NULL_COALESCE_EQUAL>()) {
        std::unique_ptr<Statement> stmt = parseStatement(false);
        if (stmt != nullptr) {
          statements.push_back(std::move(stmt));
        }
        continue;
      }

      std::unique_ptr<Expression> expr = parseExpression();
      if (expr == nullptr) {
        error(peek(), "Expected expression in block expression");
      }
      if (onlyBlockEndAfterExpression()) {
        while (check(TokenType::NEWLINE)) {
          consume(TokenType::NEWLINE);
        }
        tailExpr = std::move(expr);
        break;
      }
      consumeNewlineOrBlockEnd();
      statements.push_back(std::make_unique<ExpressionStatement>(expr->getSpan(), std::move(expr)));
    } catch (const ParserError& err) {
      if (diagnosticsOut == nullptr) {
        throw;
      }
      recoverFromParserError(err);
    }
  }

  auto* closeBrace = consume(TokenType::RIGHT_BRACE);
  auto body = std::make_unique<Compound>(llvm::SMRange{openBrace->getStart(), closeBrace->getEnd()},
                                         std::move(statements));
  return std::make_unique<BlockExpr>(llvm::SMRange{openBrace->getStart(), closeBrace->getEnd()},
                                     std::move(body), std::move(tailExpr));
}

auto Parser::parseTerm() -> std::unique_ptr<Expression> {
  switch (peek()->type) {
  case TokenType::MATCH:
    return parseMatchExpr();
  case TokenType::FUNC: {
    size_t i = 1;
    while (check(TokenType::NEWLINE, i)) {
      ++i;
    }
    if (check(TokenType::LESS, i) || check(TokenType::LEFT_PAREN, i)) {
      return parseLambda();
    }
    error(peek(), "Expected 'func<' or 'func(' to start a lambda");
    return nullptr;
  }
  case TokenType::STRING_TEMPLATE_CHUNK:
    return parseStringInterpolation();
  case TokenType::STRING:
  case TokenType::INTEGER:
  case TokenType::DOUBLE:
  case TokenType::NIL: {
    auto* token = peek();
    consume(token->type);
    return std::make_unique<Literal>(token->span, token->lexeme, token->type);
  }
  case TokenType::STRING_TYPE:
  case TokenType::IDENTIFIER: {
    if (check(TokenType::LEFT_PAREN, 1) || hasExplicitTypeArgsAndParen()) {
      return parseFunctionCall();
    }
    if (hasTypeArgsAndDot()) {
      return parseValueTypeExpr();
    }

    auto* token = peek();
    consume(token->type);
    TokenType const litType =
        token->type == TokenType::STRING_TYPE ? TokenType::IDENTIFIER : token->type;
    return std::make_unique<Literal>(token->span, token->lexeme, litType);
  }
  case TokenType::LEFT_PAREN: {
    auto* left = consume(TokenType::LEFT_PAREN);
    while (check(TokenType::NEWLINE)) {
      advance();
    }
    auto first = parseExpression();
    while (check(TokenType::NEWLINE)) {
      advance();
    }
    if (advanceIfMatchAny<TokenType::COMMA>()) {
      std::vector<std::unique_ptr<Expression>> elems;
      elems.push_back(std::move(first));
      while (!check(TokenType::RIGHT_PAREN)) {
        while (check(TokenType::NEWLINE)) {
          advance();
        }
        if (check(TokenType::RIGHT_PAREN)) {
          break;
        }
        elems.push_back(parseExpression());
        while (check(TokenType::NEWLINE)) {
          advance();
        }
        if (!check(TokenType::RIGHT_PAREN)) {
          consume(TokenType::COMMA);
        }
      }
      auto* right = consume(TokenType::RIGHT_PAREN);
      return std::make_unique<TupleLiteral>(llvm::SMRange{left->getStart(), right->getEnd()},
                                            std::move(elems));
    }
    std::ignore = consume(TokenType::RIGHT_PAREN);
    return first;
  }
  case TokenType::LEFT_SQUARE:
    return parseListLiteral();
  case TokenType::LEFT_BRACE:
    return parseDictLiteral();
  case TokenType::TRUE_:
  case TokenType::FALSE_: {
    auto* token = peek();
    consume(token->type);
    return std::make_unique<Literal>(token->span, token->lexeme, TokenType::BOOL);
  }
  case TokenType::SUPER: {
    auto* token = consume(TokenType::SUPER);
    return std::make_unique<SuperExpr>(token->span);
  }
  default:
    error(peek(), fmt::format("Unknown literal: {}", peek()->lexeme));
  }

  return nullptr;
}

auto Parser::parseLambda() -> std::unique_ptr<Expression> {
  auto* start = consume(TokenType::FUNC);
  // A lambda is an ordinary function, also inside an async one: no `await` in it.
  bool const enclosingAsyncBody = inAsyncBody;
  inAsyncBody = false;
  ++functionDepth;
  llvm::scope_exit restoreAsyncContext([this, enclosingAsyncBody] {
    inAsyncBody = enclosingAsyncBody;
    --functionDepth;
  });
  std::vector<GenericParamDecl> genericParams = parseGenericParamList();
  consume(TokenType::LEFT_PAREN);
  auto paramList = parseParameterList(false);
  std::vector<std::unique_ptr<Parameter>> parameters = std::move(paramList.parameters);
  consume(TokenType::RIGHT_PAREN);

  std::unique_ptr<TypeExpr> returnType;
  if (advanceIfMatchAny<TokenType::ARROW>()) {
    returnType = parseType();
  }

  if (advanceIfMatchAny<TokenType::FAT_ARROW>()) {
    consumeOperandContinuationNewlines();
    auto bodyExpr = parseExpression();
    if (bodyExpr == nullptr) {
      error(peek(), "Expected expression after '=>'");
      return nullptr;
    }
    return std::make_unique<LambdaExpr>(llvm::SMRange{start->getStart(), bodyExpr->getEnd()},
                                        std::move(genericParams), std::move(parameters),
                                        std::move(returnType), std::move(bodyExpr), nullptr);
  }

  if (returnType == nullptr) {
    returnType = std::make_unique<TypeExpr>(start->span, "void", TokenType::VOID_TYPE);
  }
  auto block = parseBlock();
  auto lambdaEnd = block != nullptr ? block->getEnd() : returnType->getEnd();
  return std::make_unique<LambdaExpr>(llvm::SMRange{start->getStart(), lambdaEnd},
                                      std::move(genericParams), std::move(parameters),
                                      std::move(returnType), nullptr, std::move(block));
}

auto Parser::parseStringInterpolation() -> std::unique_ptr<Expression> {
  auto* chunk0 = consume(TokenType::STRING_TEMPLATE_CHUNK);
  std::vector<std::string> chunks;
  chunks.push_back(chunk0->lexeme);
  llvm::SMRange span = chunk0->span;
  std::vector<std::unique_ptr<Expression>> exprs;
  while (check(TokenType::STRING_TEMPLATE_EXPR_START)) {
    consume(TokenType::STRING_TEMPLATE_EXPR_START);
    std::unique_ptr<Expression> expr = parseExpression();
    consume(TokenType::STRING_TEMPLATE_EXPR_END);
    exprs.push_back(std::move(expr));
    auto* tail = consume(TokenType::STRING_TEMPLATE_CHUNK,
                         "Expected string text after } in interpolated string");
    chunks.push_back(tail->lexeme);
    span = llvm::SMRange{span.Start, tail->span.End};
  }
  return std::make_unique<StringInterpolation>(span, std::move(chunks), std::move(exprs));
}

auto Parser::parsePostfix() -> std::unique_ptr<Expression> {
  auto left = parseTerm();

  while (true) {
    // A line starting with `.` continues a method chain. One starting with `[` is a list
    // literal of its own, not a subscript of the line before.
    while (check(TokenType::NEWLINE) && canPeek(1) && checkAny<TokenType::DOT>(1)) {
      consume(TokenType::NEWLINE);
    }
    if (advanceIfMatchAny<TokenType::DOT>()) {
      auto* op = previous();
      auto expr = parseTerm();
      // `m.Pair<int>`: a generic type of module `m`, spelled as type annotations spell it, so
      // `m.Pair<int>.of(5)` is the static call `Pair<int>.of(5)` is (a value has no member
      // types).
      if (auto* typeArgsType = llvm::dyn_cast_if_present<TypeExpr>(expr.get());
          typeArgsType != nullptr && typeArgsType->getType() == TokenType::CUSTOM_TYPE &&
          !typeArgsType->getTypeArgs().empty()) {
        if (auto* module = llvm::dyn_cast_if_present<Literal>(left.get());
            module != nullptr && module->getType() == TokenType::IDENTIFIER) {
          llvm::SMRange const span{left->getStart(), expr->getEnd()};
          std::string qualified = module->getValue() + "." + typeArgsType->getName();
          left = std::make_unique<TypeExpr>(span, std::move(qualified), TokenType::CUSTOM_TYPE,
                                            typeArgsType->takeTypeArgs());
          continue;
        }
      }
      left = std::make_unique<DotOp>(llvm::SMRange{left->getStart(), expr->getEnd()},
                                     std::move(left), op->type, std::move(expr));
      continue;
    }
    // `(func() -> int => 1)()`, `makeAdder(1)(2)`, `handlers[0](x)`: a call of the value.
    if (check(TokenType::LEFT_PAREN)) {
      llvm::SMLoc const argsStart = peek()->getStart();
      consume(TokenType::LEFT_PAREN);
      std::vector<std::unique_ptr<Expression>> args;
      while (!check(TokenType::RIGHT_PAREN)) {
        while (check(TokenType::NEWLINE)) {
          advance();
        }
        if (check(TokenType::RIGHT_PAREN)) {
          break;
        }
        args.push_back(parseExpression());
        while (check(TokenType::NEWLINE)) {
          advance();
        }
        if (!check(TokenType::RIGHT_PAREN)) {
          consume(TokenType::COMMA);
        }
      }
      auto* paren = consume(TokenType::RIGHT_PAREN);
      auto call =
          std::make_unique<FuncCall>(llvm::SMRange{argsStart, paren->getEnd()},
                                     fmt::format("__call_expr_{}", callExpressionCount++),
                                     std::vector<std::unique_ptr<TypeExpr>>{}, std::move(args));
      llvm::SMRange const span{left->getStart(), paren->getEnd()};
      left = std::make_unique<CallExpr>(span, std::move(left), std::move(call));
      continue;
    }
    if (advanceIfMatchAny<TokenType::LEFT_SQUARE>()) {
      while (check(TokenType::NEWLINE)) {
        advance();
      }
      auto index = parseExpression();
      while (check(TokenType::NEWLINE)) {
        advance();
      }
      auto* end = consume(TokenType::RIGHT_SQUARE, "Expected ']' after subscript index");
      left = std::make_unique<SubscriptOp>(llvm::SMRange{left->getStart(), end->getEnd()},
                                           std::move(left), std::move(index));
      continue;
    }
    break;
  }

  return left;
}

auto Parser::parseDot() -> std::unique_ptr<Expression> { return parsePostfix(); }

auto Parser::parseUnary() -> std::unique_ptr<Expression> {
  // Handle unary operators recursively to allow chaining: - - x, * * ptr, etc.
  if (advanceIfMatchAny<TokenType::MINUS, TokenType::STAR, TokenType::AMPERSAND, TokenType::BANG,
                        TokenType::TILDE>()) {
    auto* op = previous();
    consumeOperandContinuationNewlines();
    auto expr = parseUnary(); // Recursive call for chained unary operators
    return std::make_unique<UnaryOp>(llvm::SMRange{op->getStart(), expr->getEnd()}, op->type,
                                     std::move(expr));
  }
  // `await task`: the task's result, once it is done.
  if (advanceIfMatchAny<TokenType::AWAIT>()) {
    auto* op = previous();
    consumeOperandContinuationNewlines();
    auto expr = parseUnary();
    if (expr == nullptr) {
      error(op, "Expected a task after `await`");
      return nullptr;
    }
    llvm::SMRange const span{op->getStart(), expr->getEnd()};
    if (keepAsyncSyntax) {
      return std::make_unique<UnaryOp>(span, TokenType::AWAIT, std::move(expr));
    }
    if (!inAsyncBody && functionDepth > 0U) {
      error(op, "`await` is only allowed in an `async func` or at the top level of a program");
      return nullptr;
    }
    // The task's class comes from the `thread` module, also when another module made the task.
    usesAsync = true;
    if (inAsyncBody) {
      // Suspends the function until the task is done; its value is the task's result.
      std::vector<std::unique_ptr<Expression>> args;
      args.push_back(std::move(expr));
      auto suspend =
          std::make_unique<FuncCall>(span, "__coro_await",
                                     std::vector<std::unique_ptr<TypeExpr>>{}, std::move(args));
      suspend->markFromAsyncSyntax();
      return suspend;
    }
    // Top-level code is not a coroutine: it waits for the task.
    auto join = std::make_unique<FuncCall>(op->span, "join",
                                           std::vector<std::unique_ptr<TypeExpr>>{},
                                           std::vector<std::unique_ptr<Expression>>{});
    join->markFromAsyncSyntax();
    return std::make_unique<DotOp>(span, std::move(expr), TokenType::DOT, std::move(join));
  }
  // `**pp` lexes as the power operator; in prefix position it is two dereferences.
  if (advanceIfMatchAny<TokenType::POWER>()) {
    auto* op = previous();
    consumeOperandContinuationNewlines();
    auto expr = parseUnary();
    llvm::SMRange const innerSpan{llvm::SMLoc::getFromPointer(op->getStart().getPointer() + 1),
                                  expr->getEnd()};
    auto inner = std::make_unique<UnaryOp>(innerSpan, TokenType::STAR, std::move(expr));
    return std::make_unique<UnaryOp>(llvm::SMRange{op->getStart(), inner->getEnd()},
                                     TokenType::STAR, std::move(inner));
  }

  return parseDot();
}

auto Parser::parseCast() -> std::unique_ptr<Expression> {
  auto left = parseUnary();
  while (true) {
    while (check(TokenType::NEWLINE) && canPeek(1) && checkAny<TokenType::AS>(1)) {
      consume(TokenType::NEWLINE);
    }
    if (!advanceIfMatchAny<TokenType::AS>()) {
      break;
    }
    consumeOperandContinuationNewlines();
    auto type = parseType();
    left = std::make_unique<CastOp>(llvm::SMRange{left->getStart(), type->getEnd()},
                                    std::move(left), std::move(type));
  }
  return left;
}

auto Parser::lineHasAssignmentOperatorAt(unsigned long pos) -> bool {
  for (unsigned long i = pos; canPeek(i) && !checkAny<TokenType::NEWLINE, TokenType::EOF_TOKEN>(i);
       ++i) {
    if (checkAny<TokenType::EQUAL, TokenType::PLUS_EQUAL, TokenType::MINUS_EQUAL,
                 TokenType::STAR_EQUAL, TokenType::SLASH_EQUAL, TokenType::MOD_EQUAL,
                 TokenType::POWER_EQUAL, TokenType::AMPERSAND_EQUAL, TokenType::PIPE_EQUAL,
                 TokenType::XOR_EQUAL, TokenType::SHIFT_LEFT_EQUAL, TokenType::SHIFT_RIGHT_EQUAL,
                 TokenType::NULL_COALESCE_EQUAL>(i)) {
      return true;
    }
  }
  return false;
}

auto Parser::parseMult() -> std::unique_ptr<Expression> {
  auto left = parsePower();
  while (true) {
    // A line starting with `*` continues the product, unless it is an assignment through a
    // pointer (`*p = v`), which starts a new statement.
    while (check(TokenType::NEWLINE) && canPeek(1) &&
           checkAny<TokenType::STAR, TokenType::SLASH, TokenType::MOD>(1) &&
           !(check(TokenType::STAR, 1) && lineHasAssignmentOperatorAt(1))) {
      consume(TokenType::NEWLINE);
    }
    if (!advanceIfMatchAny<TokenType::STAR, TokenType::SLASH, TokenType::MOD>()) {
      break;
    }
    auto op = previous()->type;
    consumeOperandContinuationNewlines();
    auto right = parsePower();
    left = std::make_unique<BinaryOp>(llvm::SMRange{left->getStart(), right->getEnd()},
                                      std::move(left), op, std::move(right));
  }
  return left;
}

auto Parser::parsePower() -> std::unique_ptr<Expression> {
  auto left = parseCast();
  while (true) {
    while (check(TokenType::NEWLINE) && canPeek(1) && checkAny<TokenType::POWER>(1) &&
           !lineHasAssignmentOperatorAt(1)) {
      consume(TokenType::NEWLINE);
    }
    if (!advanceIfMatchAny<TokenType::POWER>()) {
      break;
    }
    auto op = previous()->type;
    consumeOperandContinuationNewlines();
    auto right = parseCast();
    left = std::make_unique<BinaryOp>(llvm::SMRange{left->getStart(), right->getEnd()},
                                      std::move(left), op, std::move(right));
  }
  return left;
}

auto Parser::parseAdd() -> std::unique_ptr<Expression> {
  auto left = parseMult();
  while (true) {
    while (check(TokenType::NEWLINE) && canPeek(1) &&
           checkAny<TokenType::PLUS, TokenType::MINUS>(1)) {
      consume(TokenType::NEWLINE);
    }
    if (!advanceIfMatchAny<TokenType::PLUS, TokenType::MINUS>()) {
      break;
    }
    auto op = previous()->type;
    consumeOperandContinuationNewlines();
    auto right = parseMult();
    left = std::make_unique<BinaryOp>(llvm::SMRange{left->getStart(), right->getEnd()},
                                      std::move(left), op, std::move(right));
  }
  return left;
}

auto Parser::parseCompare() -> std::unique_ptr<Expression> {
  auto left = parseCoalesce();
  while (true) {
    while (check(TokenType::NEWLINE) && canPeek(1) &&
           checkAny<TokenType::EQUAL_EQUAL, TokenType::BANG_EQUAL, TokenType::LESS,
                    TokenType::LESS_EQUAL, TokenType::GREATER, TokenType::GREATER_EQUAL,
                    TokenType::IS, TokenType::IS_NOT>(1)) {
      consume(TokenType::NEWLINE);
    }
    if (!advanceIfMatchAny<TokenType::EQUAL_EQUAL, TokenType::BANG_EQUAL, TokenType::LESS,
                           TokenType::LESS_EQUAL, TokenType::GREATER, TokenType::GREATER_EQUAL,
                           TokenType::IS, TokenType::IS_NOT>()) {
      break;
    }
    auto op = previous()->type;
    consumeOperandContinuationNewlines();
    if (op == TokenType::IS || op == TokenType::IS_NOT) {
      auto right = parseType();
      left = std::make_unique<IsOp>(llvm::SMRange{left->getStart(), right->getEnd()},
                                    std::move(left), op, std::move(right));
    } else {
      auto right = parseCoalesce();
      left = std::make_unique<BinaryOp>(llvm::SMRange{left->getStart(), right->getEnd()},
                                        std::move(left), op, std::move(right));
    }
  }
  return left;
}

auto Parser::parseCoalesce() -> std::unique_ptr<Expression> {
  auto left = parseBitwiseOr();
  while (check(TokenType::NEWLINE) && canPeek(1) && checkAny<TokenType::NULL_COALESCE>(1)) {
    consume(TokenType::NEWLINE);
  }
  if (!advanceIfMatchAny<TokenType::NULL_COALESCE>()) {
    return left;
  }
  auto op = previous()->type;
  consumeOperandContinuationNewlines();
  auto right = parseCoalesce();
  return std::make_unique<BinaryOp>(llvm::SMRange{left->getStart(), right->getEnd()},
                                    std::move(left), op, std::move(right));
}

auto Parser::parseShift() -> std::unique_ptr<Expression> {
  auto left = parseAdd();
  while (true) {
    while (check(TokenType::NEWLINE) && canPeek(1) &&
           checkAny<TokenType::SHIFT_LEFT, TokenType::SHIFT_RIGHT>(1)) {
      consume(TokenType::NEWLINE);
    }
    if (!advanceIfMatchAny<TokenType::SHIFT_LEFT, TokenType::SHIFT_RIGHT>()) {
      break;
    }
    auto op = previous()->type;
    consumeOperandContinuationNewlines();
    auto right = parseAdd();
    left = std::make_unique<BinaryOp>(llvm::SMRange{left->getStart(), right->getEnd()},
                                      std::move(left), op, std::move(right));
  }
  return left;
}

auto Parser::parseBitwiseAnd() -> std::unique_ptr<Expression> {
  auto left = parseShift();
  while (true) {
    while (check(TokenType::NEWLINE) && canPeek(1) && checkAny<TokenType::AMPERSAND>(1)) {
      consume(TokenType::NEWLINE);
    }
    if (!advanceIfMatchAny<TokenType::AMPERSAND>()) {
      break;
    }
    auto op = previous()->type;
    consumeOperandContinuationNewlines();
    auto right = parseShift();
    left = std::make_unique<BinaryOp>(llvm::SMRange{left->getStart(), right->getEnd()},
                                      std::move(left), op, std::move(right));
  }
  return left;
}

auto Parser::parseBitwiseXor() -> std::unique_ptr<Expression> {
  auto left = parseBitwiseAnd();
  while (true) {
    while (check(TokenType::NEWLINE) && canPeek(1) && checkAny<TokenType::XOR>(1)) {
      consume(TokenType::NEWLINE);
    }
    if (!advanceIfMatchAny<TokenType::XOR>()) {
      break;
    }
    auto op = previous()->type;
    consumeOperandContinuationNewlines();
    auto right = parseBitwiseAnd();
    left = std::make_unique<BinaryOp>(llvm::SMRange{left->getStart(), right->getEnd()},
                                      std::move(left), op, std::move(right));
  }
  return left;
}

auto Parser::parseBitwiseOr() -> std::unique_ptr<Expression> {
  auto left = parseBitwiseXor();
  while (true) {
    while (check(TokenType::NEWLINE) && canPeek(1) && checkAny<TokenType::PIPE>(1)) {
      consume(TokenType::NEWLINE);
    }
    if (!advanceIfMatchAny<TokenType::PIPE>()) {
      break;
    }
    auto op = previous()->type;
    consumeOperandContinuationNewlines();
    auto right = parseBitwiseXor();
    left = std::make_unique<BinaryOp>(llvm::SMRange{left->getStart(), right->getEnd()},
                                      std::move(left), op, std::move(right));
  }
  return left;
}

auto Parser::parseNot() -> std::unique_ptr<Expression> {
  // Handle 'not' as a prefix unary operator, allowing chaining: not not x
  if (advanceIfMatchAny<TokenType::NOT>()) {
    auto* op = previous();
    // Recursively call ParseNot() to handle chained 'not' operators
    consumeOperandContinuationNewlines();
    auto expr = parseNot();
    return std::make_unique<UnaryOp>(llvm::SMRange{op->getStart(), expr->getEnd()}, TokenType::NOT,
                                     std::move(expr));
  }

  return parseCompare();
}

auto Parser::parseAnd() -> std::unique_ptr<Expression> {
  auto left = parseNot();
  while (true) {
    while (check(TokenType::NEWLINE) && canPeek(1) && checkAny<TokenType::AND>(1)) {
      consume(TokenType::NEWLINE);
    }
    if (!advanceIfMatchAny<TokenType::AND>()) {
      break;
    }
    consumeOperandContinuationNewlines();
    auto right = parseNot();
    left = std::make_unique<BinaryOp>(llvm::SMRange{left->getStart(), right->getEnd()},
                                      std::move(left), TokenType::AND, std::move(right));
  }
  return left;
}

auto Parser::parseOr() -> std::unique_ptr<Expression> {
  auto left = parseAnd();
  while (true) {
    while (check(TokenType::NEWLINE) && canPeek(1) && checkAny<TokenType::OR>(1)) {
      consume(TokenType::NEWLINE);
    }
    if (!advanceIfMatchAny<TokenType::OR>()) {
      break;
    }
    consumeOperandContinuationNewlines();
    auto right = parseAnd();
    left = std::make_unique<BinaryOp>(llvm::SMRange{left->getStart(), right->getEnd()},
                                      std::move(left), TokenType::OR, std::move(right));
  }
  return left;
}

auto Parser::parseExpression() -> std::unique_ptr<Expression> { return parseOr(); }

// Statements
auto Parser::parseVarDecl(bool fieldIsPrivate, bool fieldIsStatic) -> std::unique_ptr<Statement> {
  bool isMutable = false;
  Token const* startTok = nullptr;
  if (advanceIfMatchAny<TokenType::LET>()) {
    startTok = previous();
    isMutable = false;
  } else {
    startTok = consume(TokenType::VAR);
    isMutable = true;
  }
  std::vector<std::unique_ptr<Literal>> vars;
  auto* firstId = consume(TokenType::IDENTIFIER);
  vars.push_back(std::make_unique<Literal>(firstId->span, firstId->lexeme, firstId->type));
  while (advanceIfMatchAny<TokenType::COMMA>()) {
    while (check(TokenType::NEWLINE)) {
      advance();
    }
    auto* nextId = consume(TokenType::IDENTIFIER);
    vars.push_back(std::make_unique<Literal>(nextId->span, nextId->lexeme, nextId->type));
  }
  if (inClass && vars.size() > 1U) {
    throw ParserError(llvm::SMRange{vars[1]->getStart(), vars.back()->getEnd()},
                      "Class fields must declare a single identifier per field (comma-separated "
                      "bindings are not supported)");
  }

  std::unique_ptr<TypeExpr> type;
  if (advanceIfMatchAny<TokenType::COLON>()) {
    type = parseType();
  }

  std::unique_ptr<Expression> expr;
  if (advanceIfMatchAny<TokenType::EQUAL>()) {
    consumeOperandContinuationNewlines();
    expr = parseExpression();
  }

  Literal* nameEnd = vars.back().get();
  if (!type && !expr) {
    throw ParserError(llvm::SMRange{startTok->getStart(), nameEnd->getEnd()},
                      "Expected either a type or a value");
  }

  if (!expr && !isMutable) {
    // In a class, `let x: T` without `=` is allowed: initialized by `new` (explicit or
    // synthesized from required fields).
    if (!(inClass && type != nullptr)) {
      throw ParserError(
          llvm::SMRange{startTok->getStart(), type != nullptr ? type->getEnd() : nameEnd->getEnd()},
          "Cannot declare an immutable variable without an initial expression");
    }
  }

  consumeNewlineOrBlockEnd();
  llvm::SMLoc endLoc = nameEnd->getEnd();
  if (expr != nullptr) {
    endLoc = expr->getEnd();
  } else if (type != nullptr) {
    endLoc = type->getEnd();
  }
  return std::make_unique<VarDecl>(llvm::SMRange{startTok->getStart(), endLoc}, std::move(vars),
                                   std::move(type), std::move(expr), isMutable, isExported,
                                   fieldIsPrivate, fieldIsStatic);
}

auto Parser::parseIf() -> std::unique_ptr<Statement> {
  auto loc = peek()->span;
  consume(TokenType::IF);
  consumeOperandContinuationNewlines();

  std::vector<std::unique_ptr<Expression>> conds;
  std::vector<std::unique_ptr<Compound>> blocks;

  // Read first If cond and block
  conds.push_back(parseExpression());
  blocks.push_back(parseBlock());

  while (true) {
    while (check(TokenType::NEWLINE)) {
      advance();
    }
    if (!advanceIfMatchAny<TokenType::ELSE_IF>()) {
      break;
    }
    consumeOperandContinuationNewlines();
    conds.push_back(parseExpression());
    blocks.push_back(parseBlock());
  }
  while (check(TokenType::NEWLINE)) {
    advance();
  }
  if (advanceIfMatchAny<TokenType::ELSE>()) {
    conds.push_back(std::make_unique<Else>(peek()->span));
    blocks.push_back(parseBlock());
  }

  return std::make_unique<If>(llvm::SMRange{loc.Start, blocks.back()->getEnd()}, std::move(conds),
                              std::move(blocks));
}

auto Parser::parseWhile() -> std::unique_ptr<Statement> {
  auto loc = peek()->span;
  consume(TokenType::WHILE);
  consumeOperandContinuationNewlines();

  auto cond = parseExpression();
  auto block = parseBlock();

  return std::make_unique<While>(llvm::SMRange{loc.Start, block->getEnd()}, std::move(cond),
                                 std::move(block));
}

auto Parser::parseFor() -> std::unique_ptr<Statement> {
  auto loc = peek()->span;
  consume(TokenType::FOR);
  auto* identifier = consume(TokenType::IDENTIFIER);
  consume(TokenType::IN);
  consumeOperandContinuationNewlines();
  auto iterable = parseExpression();
  auto block = parseBlock();
  auto var = std::make_unique<Literal>(identifier->span, identifier->lexeme, identifier->type);
  return std::make_unique<ForIn>(llvm::SMRange{loc.Start, block->getEnd()}, std::move(var),
                                 std::move(iterable), std::move(block));
}

auto Parser::parseAssignment() -> std::unique_ptr<Statement> {
  // `*p = v` stores through a raw pointer: the target is a dereference.
  auto identifier = checkAny<TokenType::STAR, TokenType::POWER>() ? parseUnary() : parsePostfix();

  auto* literalPtr = llvm::dyn_cast_if_present<Literal>(identifier.get());
  auto* dotOpPtr = llvm::dyn_cast_if_present<DotOp>(identifier.get());
  auto* subscriptPtr = llvm::dyn_cast_if_present<SubscriptOp>(identifier.get());
  auto* derefPtr = llvm::dyn_cast_if_present<UnaryOp>(identifier.get());

  if ((literalPtr == nullptr || literalPtr->getType() != TokenType::IDENTIFIER) &&
      dotOpPtr == nullptr && subscriptPtr == nullptr &&
      (derefPtr == nullptr || derefPtr->getOperator() != TokenType::STAR)) {
    throw ParserError(identifier->getSpan(), "Expected identifier, field access, subscript, or "
                                             "pointer dereference for assignment");
  }

  if (advanceIfMatchAny<TokenType::EQUAL, TokenType::PLUS_EQUAL, TokenType::MINUS_EQUAL,
                        TokenType::STAR_EQUAL, TokenType::SLASH_EQUAL, TokenType::MOD_EQUAL,
                        TokenType::POWER_EQUAL, TokenType::AMPERSAND_EQUAL, TokenType::PIPE_EQUAL,
                        TokenType::XOR_EQUAL, TokenType::SHIFT_LEFT_EQUAL,
                        TokenType::SHIFT_RIGHT_EQUAL, TokenType::NULL_COALESCE_EQUAL>()) {
    auto op = previous()->type;
    consumeOperandContinuationNewlines();
    auto expr = parseExpression();

    consumeNewlineOrBlockEnd();
    return std::make_unique<Assignment>(llvm::SMRange{identifier->getStart(), expr->getEnd()},
                                        std::move(identifier), op, std::move(expr));
  }

  error(peek(), fmt::format("Unsupported assignment operator: {}", peek()->lexeme));

  return nullptr;
}

auto Parser::parseBreak() -> std::unique_ptr<Statement> {
  auto span = consume(TokenType::BREAK)->span;
  consumeNewlineOrBlockEnd();
  return std::make_unique<Break>(span);
}

auto Parser::parseContinue() -> std::unique_ptr<Statement> {
  auto span = consume(TokenType::CONTINUE)->span;
  consumeNewlineOrBlockEnd();
  return std::make_unique<Continue>(span);
}

auto Parser::parseReturn() -> std::unique_ptr<Statement> {
  auto loc = peek()->span;
  consume(TokenType::RETURN);
  consumeIndentedContinuationNewlines(previous()->getStart());
  if (check(TokenType::NEWLINE) || peek()->type == TokenType::EOF_TOKEN ||
      check(TokenType::RIGHT_BRACE)) {
    consumeNewlineOrBlockEnd();
    if (inAsyncBody && !keepAsyncSyntax) {
      if (asyncBodyReturnsValue) {
        error(loc, "This async function must return a value");
      }
      return std::make_unique<Return>(loc, asyncTaskReference(loc));
    }
    return std::make_unique<Return>(loc, nullptr);
  }
  auto val = parseExpression();
  consumeNewlineOrBlockEnd();
  llvm::SMRange const span{loc.Start, val->getEnd()};
  if (inAsyncBody && !keepAsyncSyntax) {
    // The value goes into the function's task (`__set` returns the task).
    std::vector<std::unique_ptr<Expression>> args;
    args.push_back(std::move(val));
    auto set = std::make_unique<FuncCall>(span, "__set", std::vector<std::unique_ptr<TypeExpr>>{},
                                          std::move(args));
    set->markFromAsyncSyntax();
    val = std::make_unique<DotOp>(span, asyncTaskReference(span), TokenType::DOT, std::move(set));
  }
  return std::make_unique<Return>(span, std::move(val));
}

auto Parser::parseDefer() -> std::unique_ptr<Statement> {
  auto loc = peek()->span;
  consume(TokenType::DEFER);
  auto val = parseStatement(false);

  // Don't consume newline, since statement will
  return std::make_unique<Defer>(llvm::SMRange{loc.Start, val->getEnd()}, std::move(val));
}

auto Parser::parseStatement(bool isTopLevel) -> std::unique_ptr<Statement> {
  while (check(TokenType::NEWLINE)) {
    advance();
  }

  if ((checkAny<TokenType::FUNC, TokenType::IMPORT, TokenType::CLASS, TokenType::ENUM,
                TokenType::TYPE, TokenType::TRAIT, TokenType::EXPORT>() ||
       atFunctionDeclaration()) &&
      !isTopLevel) {
    error(peek(), "Statement not allowed inside a block");
  }

  if (check(TokenType::PRIVATE) || check(TokenType::OVERLOAD)) {
    error(peek(), "`private` and `overload` are only valid on class fields and methods");
  }
  if (check(TokenType::STATIC)) {
    error(peek(), "`static` is only valid on class fields and methods");
  }
  if (atFunctionDeclaration()) {
    return parseFunctionDeclaration();
  }
  if (check(TokenType::TRAIT)) {
    return parseTrait();
  }
  if (checkAny<TokenType::IMPORT, TokenType::FROM>()) {
    return parseImport();
  }
  if (check(TokenType::TYPE)) {
    return parseTypeAlias();
  }
  if (check(TokenType::CLASS)) {
    return parseClass();
  }
  if (check(TokenType::ENUM)) {
    return parseEnum();
  }
  if (check(TokenType::EXPORT)) {
    return parseExport();
  }
  if (check(TokenType::LET) || check(TokenType::VAR)) {
    return parseVarDecl();
  }
  if (check(TokenType::IF)) {
    return parseIf();
  }
  if (check(TokenType::WHILE)) {
    return parseWhile();
  }
  if (check(TokenType::FOR)) {
    return parseFor();
  }
  if (check(TokenType::BREAK)) {
    return parseBreak();
  }
  if (check(TokenType::CONTINUE)) {
    return parseContinue();
  }
  if (check(TokenType::RETURN)) {
    return parseReturn();
  }
  if (check(TokenType::DEFER)) {
    return parseDefer();
  }
  if (checkAnyInLine<TokenType::EQUAL, TokenType::PLUS_EQUAL, TokenType::MINUS_EQUAL,
                     TokenType::STAR_EQUAL, TokenType::SLASH_EQUAL, TokenType::MOD_EQUAL,
                     TokenType::POWER_EQUAL, TokenType::AMPERSAND_EQUAL, TokenType::PIPE_EQUAL,
                     TokenType::XOR_EQUAL, TokenType::SHIFT_LEFT_EQUAL,
                     TokenType::SHIFT_RIGHT_EQUAL, TokenType::NULL_COALESCE_EQUAL>()) {
    return parseAssignment();
  }

  // Check if it's just an expression statement
  auto expr = parseExpression();
  if (expr) {
    consumeNewlineOrBlockEnd();
    return std::make_unique<ExpressionStatement>(expr->getSpan(), std::move(expr));
  }

  error(peek(), "Unknown statement");
  return nullptr;
}

auto Parser::skipBlock() -> Token* {
  while (check(TokenType::NEWLINE)) {
    consume(TokenType::NEWLINE);
  }
  consume(TokenType::LEFT_BRACE);
  // `${...}` in strings has its own token types, so braces balance.
  unsigned depth = 1;
  while (!check(TokenType::EOF_TOKEN)) {
    Token* tok = advance();
    if (tok->type == TokenType::LEFT_BRACE) {
      ++depth;
    } else if (tok->type == TokenType::RIGHT_BRACE && --depth == 0U) {
      return tok;
    }
  }
  error(peek(), "Expected '}' at the end of the function body");
  return peek();
}

auto Parser::parseBlock() -> std::unique_ptr<Compound> {
  while (check(TokenType::NEWLINE)) {
    consume(TokenType::NEWLINE);
  }
  auto* openBrace = consume(TokenType::LEFT_BRACE);
  std::vector<std::unique_ptr<Statement>> statements;

  while (!checkAny<TokenType::RIGHT_BRACE, TokenType::EOF_TOKEN>()) {
    while (peek()->type == TokenType::NEWLINE) {
      consume(TokenType::NEWLINE);
    }
    if (checkAny<TokenType::RIGHT_BRACE, TokenType::EOF_TOKEN>()) {
      break;
    }
    try {
      std::unique_ptr<Statement> stmt = parseStatement(false);
      if (stmt != nullptr) {
        statements.push_back(std::move(stmt));
      }
    } catch (const ParserError& err) {
      if (diagnosticsOut == nullptr) {
        throw;
      }
      recoverFromParserError(err);
    }
  }

  auto* closeBrace = consume(TokenType::RIGHT_BRACE);
  return std::make_unique<Compound>(llvm::SMRange{openBrace->getStart(), closeBrace->getEnd()},
                                    std::move(statements));
}

auto Parser::parseParameterList(bool allowVarargsEllipsis) -> ParameterListParseResult {
  ParameterListParseResult result;
  while (!check(TokenType::RIGHT_PAREN)) {
    while (check(TokenType::NEWLINE)) {
      advance();
    }
    if (check(TokenType::RIGHT_PAREN)) {
      break;
    }
    if (result.varargs) {
      error(peek(), "Varargs should be the last parameter");
    }

    if (allowVarargsEllipsis && check(TokenType::ELLIPSIS)) {
      consume(TokenType::ELLIPSIS);
      result.varargs = true;
    } else {
      std::unique_ptr<Expression> defaultVal;
      std::unique_ptr<TypeExpr> type;
      auto* paramIdent = consume(TokenType::IDENTIFIER);

      if (advanceIfMatchAny<TokenType::COLON>()) {
        type = parseType();
      }

      if (advanceIfMatchAny<TokenType::EQUAL>()) {
        consumeOperandContinuationNewlines();
        defaultVal = parseExpression();
      }

      if (!defaultVal && !type) {
        throw ParserError(paramIdent->span,
                          "{} should have either a type, a value or both specified",
                          paramIdent->lexeme);
      }

      result.parameters.push_back(std::make_unique<Parameter>(
          paramIdent->lexeme, paramIdent->span, std::move(type), false, std::move(defaultVal)));
    }

    while (check(TokenType::NEWLINE)) {
      advance();
    }
    if (!check(TokenType::RIGHT_PAREN)) {
      consume(TokenType::COMMA);
    }
  }
  return result;
}

auto Parser::parseFunctionDeclaration(bool methodIsPrivate, bool declaresInheritanceOverload,
                                      bool methodIsStatic) -> std::unique_ptr<Statement> {
  auto loc = isExported ? previous()->span : peek()->span;
  if (methodIsStatic && !inClass && !inEnum) {
    error(peek(), "`static func` is only allowed inside class or enum bodies");
    return nullptr;
  }
  bool const asyncFunc = advanceIfMatchAny<TokenType::ASYNC>();
  consume(TokenType::FUNC);
  // `export class` / `export func` leave isExported set; locals inside the body must not inherit
  // it.
  bool const funcExported = isExported;
  bool externFunc = false;
  std::string externLibrary;

  if (advanceIfMatchAny<TokenType::EXTERN>()) {
    externFunc = true;
    // `func extern "curl" curl_easy_init()`: the library that defines the function.
    if (check(TokenType::STRING)) {
      Token* libraryTok = consume(TokenType::STRING);
      externLibrary = libraryTok->lexeme;
      if (externLibrary.empty()) {
        error(libraryTok, "Expected a library name after `extern`");
        return nullptr;
      }
    }
  }

  if (externFunc && asyncFunc) {
    error(previous(), "An extern function cannot be `async`");
    return nullptr;
  }
  if (externFunc && (inClass || inEnum)) {
    error(previous(), "Extern functions are not allowed in class or enum definitions.");
    return nullptr;
  }

  std::string functionName;
  llvm::SMRange functionNameSpan;
  llvm::SMRange overloadGlyphSpan{};
  std::optional<TokenType> pendingOverloadOperatorToken;
  if (asyncFunc && check(TokenType::OPERATOR)) {
    error(peek(), "An operator cannot be `async`");
    return nullptr;
  }
  if (advanceIfMatchAny<TokenType::OPERATOR>()) {
    if (methodIsStatic) {
      error(previous(), "`static` cannot be used with `operator` declarations");
      return nullptr;
    }
    if (!inClass) {
      error(previous(), "Operator declarations are only allowed in class definition.");
      return nullptr;
    }
    llvm::SMLoc operatorStart = previous()->getStart();
    llvm::SMLoc operatorEnd = previous()->getEnd();
    if (advanceIfMatchAny<TokenType::LEFT_SQUARE>()) {
      llvm::SMLoc const bracketStart = previous()->getStart();
      consume(TokenType::RIGHT_SQUARE, "Expected ']' after operator '['");
      operatorEnd = previous()->getEnd();
      overloadGlyphSpan = llvm::SMRange{bracketStart, operatorEnd};
      functionName = std::string{OperatorUtils::SUBSCRIPT_GET_NAME};
      if (advanceIfMatchAny<TokenType::EQUAL>()) {
        operatorEnd = previous()->getEnd();
        overloadGlyphSpan = llvm::SMRange{bracketStart, operatorEnd};
        functionName = std::string{OperatorUtils::SUBSCRIPT_SET_NAME};
      }
    } else {
      Token* opToken = advance();
      if (!OperatorUtils::isOverloadableDeclarationToken(opToken->type)) {
        error(opToken,
              fmt::format("Unsupported operator declaration token {}", NAMEOF_ENUM(opToken->type)));
        return nullptr;
      }
      operatorEnd = opToken->getEnd();
      overloadGlyphSpan = opToken->span;
      pendingOverloadOperatorToken = opToken->type;
    }
    functionNameSpan = llvm::SMRange{operatorStart, operatorEnd};
  } else {
    Token* nameTok = nullptr;
    if (check(TokenType::IDENTIFIER)) {
      nameTok = consume(TokenType::IDENTIFIER);
    } else if (check(TokenType::STRING_TYPE)) {
      nameTok = consume(TokenType::STRING_TYPE);
    } else {
      error(peek(), "Expected function name");
      return nullptr;
    }
    functionName = nameTok->lexeme;
    functionNameSpan = nameTok->span;
  }
  std::vector<GenericParamDecl> genericParams = parseGenericParamList();

  consume(TokenType::LEFT_PAREN);
  auto paramList = parseParameterList(externFunc);
  std::vector<std::unique_ptr<Parameter>> parameters = std::move(paramList.parameters);
  bool varargs = paramList.varargs;
  consume(TokenType::RIGHT_PAREN);

  if (pendingOverloadOperatorToken.has_value()) {
    const TokenType opKind = *pendingOverloadOperatorToken;
    if (parameters.empty()) {
      auto unaryName = OperatorUtils::getUnaryOperatorName(opKind);
      if (!unaryName.has_value()) {
        error(previous(),
              fmt::format("Operator {} is not overloadable as a unary operator (no parameters)",
                          NAMEOF_ENUM(opKind)));
        return nullptr;
      }
      functionName = std::string{*unaryName};
    } else {
      auto binaryName = OperatorUtils::getBinaryOperatorName(opKind);
      if (!binaryName.has_value()) {
        error(previous(),
              fmt::format("Operator {} is not overloadable as a binary operator (with parameters)",
                          NAMEOF_ENUM(opKind)));
        return nullptr;
      }
      functionName = std::string{*binaryName};
    }
  }

  if (asyncFunc && (inClass || inEnum) && (functionName == "new" || functionName == "deinit")) {
    error(previous(), fmt::format("`{}` cannot be `async`", functionName));
    return nullptr;
  }
  std::unique_ptr<TypeExpr> returnType;
  size_t const returnTypeIndex = index;
  if (advanceIfMatchAny<TokenType::ARROW>()) {
    returnType = parseType();
  } else {
    returnType = std::make_unique<TypeExpr>(previous()->span, "void", TokenType::VOID_TYPE);
  }
  // An async function's callers get a task for its result. The declared type is parsed a
  // second time, for the task the body creates.
  bool const lowerAsync = asyncFunc && !keepAsyncSyntax && returnType != nullptr;
  bool asyncReturnsValue = false;
  std::unique_ptr<TypeExpr> asyncTaskResult;
  if (lowerAsync) {
    usesAsync = true;
    llvm::SMRange const span = returnType->getSpan();
    asyncReturnsValue = returnType->getType() != TokenType::VOID_TYPE;
    if (asyncReturnsValue) {
      size_t const resume = index;
      index = returnTypeIndex;
      consume(TokenType::ARROW);
      asyncTaskResult = parseType();
      index = resume;
    }
    returnType = asyncTaskType(asyncReturnsValue ? std::move(returnType) : nullptr, span);
  }

  if (externFunc) {
    consumeNewline();
    return std::make_unique<ExternFuncDecl>(
        llvm::SMRange{loc.Start, returnType->getEnd()}, functionName, functionNameSpan,
        std::move(genericParams), std::move(returnType), std::move(parameters), varargs,
        funcExported, std::move(externLibrary));
  }

  if (skipFunctionBodies && genericParams.empty() && !inGenericTypeBody) {
    Token* closeBrace = skipBlock();
    auto decl = std::make_unique<FuncDecl>(
        llvm::SMRange{loc.Start, closeBrace->getEnd()}, functionName, functionNameSpan,
        overloadGlyphSpan, std::move(genericParams), std::move(returnType), std::move(parameters),
        nullptr, varargs, funcExported, methodIsPrivate, declaresInheritanceOverload,
        methodIsStatic);
    decl->markBodySkipped();
    return decl;
  }

  bool const savedExported = isExported;
  isExported = false;
  // A method body is ordinary code: `let a, b = …` there is a destructuring local, not a field,
  // and class-only rules (operators, `static`) apply again only after the body.
  bool const savedInClass = inClass;
  bool const savedInEnum = inEnum;
  inClass = false;
  inEnum = false;
  llvm::scope_exit restoreMemberContext([this, savedInClass, savedInEnum] {
    inClass = savedInClass;
    inEnum = savedInEnum;
  });
  bool const enclosingAsyncBody = inAsyncBody;
  bool const enclosingAsyncReturnsValue = asyncBodyReturnsValue;
  inAsyncBody = asyncFunc;
  asyncBodyReturnsValue = asyncReturnsValue;
  ++functionDepth;
  auto body = parseBlock();
  --functionDepth;
  inAsyncBody = enclosingAsyncBody;
  asyncBodyReturnsValue = enclosingAsyncReturnsValue;
  isExported = savedExported;
  auto funcEnd = body ? body->getEnd() : returnType->getEnd();
  if (lowerAsync && body != nullptr) {
    lowerAsyncBody(*body, std::move(asyncTaskResult));
  }

  auto decl = std::make_unique<FuncDecl>(
      llvm::SMRange{loc.Start, funcEnd}, functionName, functionNameSpan, overloadGlyphSpan,
      std::move(genericParams), std::move(returnType), std::move(parameters), std::move(body),
      false, funcExported, methodIsPrivate, declaresInheritanceOverload, methodIsStatic);
  if (asyncFunc && keepAsyncSyntax) {
    decl->markAsync();
  }
  if (lowerAsync) {
    decl->markCoroutine();
  }
  return decl;
}

auto Parser::atFunctionDeclaration() -> bool {
  return check(TokenType::FUNC) || (check(TokenType::ASYNC) && check(TokenType::FUNC, 1));
}

auto Parser::asyncTaskType(std::unique_ptr<TypeExpr> resultType, llvm::SMRange span)
    -> std::unique_ptr<TypeExpr> {
  std::string const module{ASYNC_MODULE_ALIAS};
  if (resultType == nullptr) {
    resultType = std::make_unique<TypeExpr>(span, "void", TokenType::VOID_TYPE);
  }
  std::string name = module + ".Task<" + resultType->getName() + ">";
  std::vector<std::unique_ptr<TypeExpr>> typeArgs;
  typeArgs.push_back(std::move(resultType));
  return std::make_unique<TypeExpr>(span, std::move(name), TokenType::CUSTOM_TYPE,
                                    std::move(typeArgs));
}

auto Parser::asyncTaskReference(llvm::SMRange span) -> std::unique_ptr<Expression> {
  return std::make_unique<Literal>(span, std::string{ASYNC_TASK_NAME}, TokenType::IDENTIFIER);
}

auto Parser::lowerAsyncBody(Compound& body, std::unique_ptr<TypeExpr> resultType) -> void {
  llvm::SMRange const span = body.getSpan();
  llvm::SMRange const start{span.Start, span.Start};
  llvm::SMRange const end{span.End, span.End};
  bool const returnsValue = resultType != nullptr;
  // let __task = __async.Task<R>()   (or __async.VoidTask())
  std::vector<std::unique_ptr<TypeExpr>> typeArgs;
  if (returnsValue) {
    typeArgs.push_back(std::move(resultType));
  }
  auto construct =
      std::make_unique<FuncCall>(start, returnsValue ? "Task" : "VoidTask", std::move(typeArgs),
                                 std::vector<std::unique_ptr<Expression>>{});
  auto task = std::make_unique<DotOp>(
      start,
      std::make_unique<Literal>(start, std::string{ASYNC_MODULE_ALIAS}, TokenType::IDENTIFIER),
      TokenType::DOT, std::move(construct));
  std::vector<std::unique_ptr<Literal>> names;
  names.push_back(
      std::make_unique<Literal>(start, std::string{ASYNC_TASK_NAME}, TokenType::IDENTIFIER));
  body.insertChild(
      0U, std::make_unique<VarDecl>(start, std::move(names), nullptr, std::move(task), false));
  // __coro_begin(__task): the call returns the task here; the rest runs on a worker thread.
  std::vector<std::unique_ptr<Expression>> args;
  args.push_back(asyncTaskReference(start));
  auto begin = std::make_unique<FuncCall>(start, "__coro_begin",
                                          std::vector<std::unique_ptr<TypeExpr>>{},
                                          std::move(args));
  begin->markFromAsyncSyntax();
  body.insertChild(1U, std::make_unique<ExpressionStatement>(start, std::move(begin)));
  // Every `return` is `return __task` (see parseReturn); so is the end of a body without a
  // result.
  if (!returnsValue) {
    body.addChildren(std::make_unique<Return>(end, asyncTaskReference(end)));
  }
}

auto Parser::parseExport() -> std::unique_ptr<Statement> {
  consume(TokenType::EXPORT);

  if (inClass) {
    error(peek(), "Cannot export class members");
  }

  while (check(TokenType::NEWLINE)) {
    advance();
  }

  if (!checkAny<TokenType::FUNC, TokenType::CLASS, TokenType::ENUM, TokenType::TRAIT,
                TokenType::TYPE, TokenType::LET, TokenType::VAR>() &&
      !atFunctionDeclaration()) {
    error(peek(), "Can only export functions, classes, enums, traits, type aliases, and variables");
  }

  isExported = true;
  std::unique_ptr<Statement> statement;
  if (atFunctionDeclaration()) {
    statement = parseFunctionDeclaration();
  } else if (check(TokenType::LET) || check(TokenType::VAR)) {
    statement = parseVarDecl();
    if (auto* vd = llvm::dyn_cast_if_present<VarDecl>(statement.get());
        vd != nullptr && vd->getVarLiterals().size() > 1U) {
      error(vd->getSpan(), "Cannot export destructuring declarations");
    }
  } else if (check(TokenType::IMPORT)) {
    statement = parseImport();
  } else if (check(TokenType::CLASS)) {
    statement = parseClass();
  } else if (check(TokenType::TRAIT)) {
    statement = parseTrait();
  } else if (check(TokenType::TYPE)) {
    statement = parseTypeAlias();
  } else if (check(TokenType::ENUM)) {
    statement = parseEnum();
  } else {
    error(peek(), "Unexpected statement after export");
  }

  isExported = false;
  return statement;
}

auto Parser::parseImport() -> std::unique_ptr<Statement> {
  auto loc = peek()->span;
  bool selectiveImport = false;
  if (advanceIfMatchAny<TokenType::FROM>()) {
    selectiveImport = true;
  } else {
    consume(TokenType::IMPORT);
  }

  Token const* token = nullptr;
  std::string filepath;

  if (peek()->type == TokenType::STRING) {
    token = consume(TokenType::STRING);
    filepath = token->lexeme;
  } else if (peek()->type == TokenType::IDENTIFIER) {
    token = consume(TokenType::IDENTIFIER);
    filepath = Stdlib::modulePath(token->lexeme + ".les");
  } else {
    error(peek(), "Imports must be either strings for files or identifiers for "
                  "standard library");
    return nullptr;
  }

  if (!selectiveImport) {
    std::string alias = getBasename(token->lexeme);
    llvm::SMRange aliasSpan = token->type == TokenType::IDENTIFIER ? token->span : llvm::SMRange();
    if (advanceIfMatchAny<TokenType::AS>()) {
      Token const* aliasToken = consume(TokenType::IDENTIFIER);
      alias = aliasToken->lexeme;
      aliasSpan = aliasToken->span;
    }

    // The import ends at its last token: the newlines consumed after it may span comment lines,
    // which belong to the next statement (the formatter dropped them).
    auto endLoc = previous()->getEnd();
    consumeNewline();
    return std::make_unique<Import>(llvm::SMRange{loc.Start, endLoc}, filepath, alias, aliasSpan,
                                    token->type == TokenType::IDENTIFIER, true, false,
                                    std::vector<ImportedNameBinding>{});
  }

  consume(TokenType::IMPORT);

  if (advanceIfMatchAny<TokenType::STAR>()) {
    // The import ends at its last token: the newlines consumed after it may span comment lines,
    // which belong to the next statement (the formatter dropped them).
    auto endLoc = previous()->getEnd();
    consumeNewline();
    return std::make_unique<Import>(llvm::SMRange{loc.Start, endLoc}, filepath, std::string{},
                                    llvm::SMRange(), token->type == TokenType::IDENTIFIER, true,
                                    true, std::vector<ImportedNameBinding>{});
  }

  std::vector<ImportedNameBinding> importedNames;

  while (true) {
    Token const* identToken = consume(TokenType::IDENTIFIER);
    auto ident = identToken->lexeme;
    auto alias = ident;
    llvm::SMRange aliasSpan = identToken->span;
    if (advanceIfMatchAny<TokenType::AS>()) {
      Token const* aliasToken = consume(TokenType::IDENTIFIER);
      alias = aliasToken->lexeme;
      aliasSpan = aliasToken->span;
    }

    importedNames.push_back(ImportedNameBinding{
        .name = ident,
        .alias = alias,
        .nameSpan = identToken->span,
        .aliasSpan = aliasSpan,
    });

    if (!advanceIfMatchAny<TokenType::COMMA>()) {
      break;
    }
  }

  auto endLoc = previous()->getEnd();
  consumeNewline();
  return std::make_unique<Import>(llvm::SMRange{loc.Start, endLoc}, filepath, std::string{},
                                  llvm::SMRange(), token->type == TokenType::IDENTIFIER, false,
                                  true, importedNames);
}

auto Parser::parseTypeAlias() -> std::unique_ptr<Statement> {
  auto loc = isExported ? previous()->span : peek()->span;
  consume(TokenType::TYPE);
  auto* nameTok = consume(TokenType::IDENTIFIER);
  consume(TokenType::EQUAL, "Expected '=' in type alias");
  while (check(TokenType::NEWLINE)) {
    consume(TokenType::NEWLINE);
  }
  auto aliasedType = parseType();
  consumeNewlineOrBlockEnd();
  return std::make_unique<TypeAlias>(llvm::SMRange{loc.Start, aliasedType->getEnd()},
                                     nameTok->lexeme, nameTok->span, std::move(aliasedType),
                                     isExported);
}

auto Parser::parseClass() -> std::unique_ptr<Statement> {
  auto loc = peek()->span;
  consume(TokenType::CLASS);

  auto* token = consume(TokenType::IDENTIFIER);
  std::vector<GenericParamDecl> genericParams = parseGenericParamList();
  std::unique_ptr<TypeExpr> baseType;
  llvm::SMRange baseTypeSpan;
  if (advanceIfMatchAny<TokenType::COLON>()) {
    baseType = parseType();
    baseTypeSpan = baseType->getSpan();
  }
  std::vector<std::string> implTraitNames;
  std::vector<llvm::SMRange> implTraitSpans;
  std::vector<std::vector<std::unique_ptr<TypeExpr>>> implTraitTypeArgs;
  if (advanceIfMatchAny<TokenType::IMPL>()) {
    while (true) {
      while (check(TokenType::NEWLINE)) {
        advance();
      }
      auto* traitName = consume(TokenType::IDENTIFIER);
      std::vector<std::unique_ptr<TypeExpr>> traitArgs;
      if (advanceIfMatchAny<TokenType::LESS>()) {
        while (true) {
          while (check(TokenType::NEWLINE)) {
            advance();
          }
          traitArgs.push_back(parseType());
          while (check(TokenType::NEWLINE)) {
            advance();
          }
          if (!advanceIfMatchAny<TokenType::COMMA>()) {
            break;
          }
        }
        consumeTypeArgClose("Expected '>' after trait type arguments");
      }
      implTraitNames.push_back(traitName->lexeme);
      implTraitSpans.push_back(traitName->span);
      implTraitTypeArgs.push_back(std::move(traitArgs));
      if (!advanceIfMatchAny<TokenType::COMMA>()) {
        break;
      }
    }
  }
  while (check(TokenType::NEWLINE)) {
    consume(TokenType::NEWLINE);
  }
  consume(TokenType::LEFT_BRACE);

  std::vector<std::unique_ptr<VarDecl>> fields;
  std::vector<std::unique_ptr<FuncDecl>> methods;
  auto endLoc = token->getEnd();

  inClass = true;
  bool const savedInGenericTypeBody = inGenericTypeBody;
  inGenericTypeBody = !genericParams.empty();
  while (!checkAny<TokenType::RIGHT_BRACE, TokenType::EOF_TOKEN>()) {
    try {
      if (checkAny<TokenType::PRIVATE, TokenType::OVERLOAD, TokenType::STATIC, TokenType::LET,
                   TokenType::VAR, TokenType::FUNC, TokenType::ASYNC>()) {
        bool memberPrivate = false;
        bool inheritanceOverload = false;
        bool memberStatic = false;
        while (check(TokenType::PRIVATE) || check(TokenType::OVERLOAD) ||
               check(TokenType::STATIC)) {
          if (advanceIfMatchAny<TokenType::PRIVATE>()) {
            if (memberPrivate) {
              error(previous(), "Duplicate `private`");
            }
            memberPrivate = true;
          } else if (advanceIfMatchAny<TokenType::STATIC>()) {
            if (memberStatic) {
              error(previous(), "Duplicate `static`");
            }
            memberStatic = true;
          } else {
            if (inheritanceOverload) {
              error(peek(), "Duplicate `overload`");
            }
            consume(TokenType::OVERLOAD);
            inheritanceOverload = true;
          }
        }
        if (inheritanceOverload && memberStatic) {
          error(peek(), "`overload` cannot be used with `static` methods");
        }
        if (checkAny<TokenType::LET, TokenType::VAR>()) {
          if (inheritanceOverload) {
            error(peek(), "`overload` is not valid on class fields");
          }
          // Class fields reuse parseVarDecl; do not inherit `export` from `export class …`.
          bool const savedExported = isExported;
          isExported = false;
          llvm::scope_exit restoreExported([this, savedExported] { isExported = savedExported; });
          if (auto varDecl = llvm::unique_dyn_cast_or_null<VarDecl>(
                  parseVarDecl(memberPrivate, memberStatic))) {
            endLoc = varDecl->getEnd();
            fields.push_back(std::move(varDecl));
          }
        } else if (atFunctionDeclaration()) {
          // Class methods reuse parseFunctionDeclaration; do not inherit `export` from `export
          // class …`.
          bool const savedExported = isExported;
          isExported = false;
          llvm::scope_exit restoreExported([this, savedExported] { isExported = savedExported; });
          if (auto funcDecl = llvm::unique_dyn_cast_or_null<FuncDecl>(
                  parseFunctionDeclaration(memberPrivate, inheritanceOverload, memberStatic))) {
            endLoc = funcDecl->getEnd();
            methods.push_back(std::move(funcDecl));
          }
        } else {
          error(peek(), "Expected field or method after `private` / `overload` / `static`");
        }
      } else if (check(TokenType::NEWLINE)) {
        consume(TokenType::NEWLINE);
      } else if (diagnosticsOut != nullptr) {
        pushParserDiagnostic(peek()->span.isValid() ? peek()->span : llvm::SMRange(),
                             "Expected field, method, or newline in class body");
        synchronizeToNextLine();
      } else {
        error(peek(), "Expected field, method, or newline in class body");
      }
    } catch (const ParserError& err) {
      if (diagnosticsOut == nullptr) {
        throw;
      }
      recoverFromParserError(err);
    }
  }
  inClass = false;
  inGenericTypeBody = savedInGenericTypeBody;

  auto* classClose = consume(TokenType::RIGHT_BRACE);
  endLoc = classClose->getEnd();

  return std::make_unique<Class>(
      llvm::SMRange{loc.Start, endLoc}, token->lexeme, token->span, std::move(genericParams),
      std::move(implTraitNames), std::move(implTraitSpans), std::move(implTraitTypeArgs),
      std::move(baseType), baseTypeSpan, std::move(fields), std::move(methods), isExported);
}

auto Parser::parseTraitMethodDeclaration() -> std::unique_ptr<FuncDecl> {
  auto loc = peek()->span;
  bool methodStatic = false;
  if (advanceIfMatchAny<TokenType::STATIC>()) {
    methodStatic = true;
  }
  consume(TokenType::FUNC);
  if (inClass) {
    error(previous(), "Trait requirements cannot be declared inside a class");
  }
  auto* identifier = consume(TokenType::IDENTIFIER);
  std::string functionName = identifier->lexeme;
  llvm::SMRange functionNameSpan = identifier->span;
  if (check(TokenType::LESS)) {
    error(peek(), "Generic parameters are not allowed on trait requirement methods");
  }
  consume(TokenType::LEFT_PAREN);
  auto traitParamList = parseParameterList(false);
  std::vector<std::unique_ptr<Parameter>> parameters = std::move(traitParamList.parameters);
  consume(TokenType::RIGHT_PAREN);
  std::unique_ptr<TypeExpr> returnType;
  if (advanceIfMatchAny<TokenType::ARROW>()) {
    returnType = parseType();
  } else {
    returnType = std::make_unique<TypeExpr>(previous()->span, "void", TokenType::VOID_TYPE);
  }
  // Requirement: signature only, or default body `{ ... }`.
  std::unique_ptr<Compound> body;
  llvm::SMLoc funcEndLoc = returnType->getEnd();
  while (check(TokenType::NEWLINE)) {
    consume(TokenType::NEWLINE);
  }
  if (check(TokenType::LEFT_BRACE)) {
    body = parseBlock();
    funcEndLoc = body->getEnd();
  } else {
    funcEndLoc = returnType->getEnd();
  }
  return std::make_unique<FuncDecl>(
      llvm::SMRange{loc.Start, funcEndLoc}, functionName, functionNameSpan, llvm::SMRange{},
      std::vector<GenericParamDecl>{}, std::move(returnType), std::move(parameters),
      std::move(body), false, false, false, false, methodStatic);
}

auto Parser::parseTrait() -> std::unique_ptr<Statement> {
  auto loc = peek()->span;
  consume(TokenType::TRAIT);
  auto* nameTok = consume(TokenType::IDENTIFIER);
  std::vector<GenericParamDecl> genericParams = parseGenericParamList();
  while (check(TokenType::NEWLINE)) {
    consume(TokenType::NEWLINE);
  }
  consume(TokenType::LEFT_BRACE);
  std::vector<std::unique_ptr<FuncDecl>> requirements;
  auto endLoc = nameTok->getEnd();
  while (!checkAny<TokenType::RIGHT_BRACE, TokenType::EOF_TOKEN>()) {
    while (peek()->type == TokenType::NEWLINE) {
      consume(TokenType::NEWLINE);
    }
    if (checkAny<TokenType::RIGHT_BRACE, TokenType::EOF_TOKEN>()) {
      break;
    }
    try {
      if (check(TokenType::STATIC) || check(TokenType::FUNC)) {
        auto req = parseTraitMethodDeclaration();
        endLoc = req->getEnd();
        requirements.push_back(std::move(req));
      } else {
        error(peek(), "Expected 'func' or 'static func' in trait body");
      }
    } catch (const ParserError& err) {
      if (diagnosticsOut == nullptr) {
        throw;
      }
      recoverFromParserError(err);
    }
  }
  auto* traitClose = consume(TokenType::RIGHT_BRACE);
  endLoc = traitClose->getEnd();
  return std::make_unique<TraitDecl>(llvm::SMRange{loc.Start, endLoc}, nameTok->lexeme,
                                     nameTok->span, std::move(genericParams),
                                     std::move(requirements), isExported);
}

auto Parser::parseEnum() -> std::unique_ptr<Statement> {
  auto loc = peek()->span;
  consume(TokenType::ENUM);

  auto* token = consume(TokenType::IDENTIFIER);
  std::vector<GenericParamDecl> genericParams = parseGenericParamList();
  while (check(TokenType::NEWLINE)) {
    consume(TokenType::NEWLINE);
  }
  consume(TokenType::LEFT_BRACE);

  std::vector<EnumValueDecl> values;
  std::vector<std::unique_ptr<FuncDecl>> methods;
  auto endLoc = token->getEnd();

  inEnum = true;
  bool const savedInGenericTypeBody = inGenericTypeBody;
  inGenericTypeBody = !genericParams.empty();
  while (!checkAny<TokenType::RIGHT_BRACE, TokenType::EOF_TOKEN>()) {
    try {
      while (check(TokenType::NEWLINE)) {
        consume(TokenType::NEWLINE);
      }
      if (checkAny<TokenType::RIGHT_BRACE, TokenType::EOF_TOKEN>()) {
        break;
      }
      if (check(TokenType::STATIC) || check(TokenType::FUNC)) {
        bool methodStatic = false;
        if (advanceIfMatchAny<TokenType::STATIC>()) {
          methodStatic = true;
        }
        auto funcDecl = llvm::unique_dyn_cast_or_null<FuncDecl>(
            parseFunctionDeclaration(false, false, methodStatic));
        if (funcDecl == nullptr) {
          error(peek(), "Expected enum method");
          continue;
        }
        endLoc = funcDecl->getEnd();
        methods.push_back(std::move(funcDecl));
        continue;
      }
      auto* valueToken = consume(TokenType::IDENTIFIER);
      std::vector<std::unique_ptr<TypeExpr>> payloadTypes;
      llvm::SMLoc valueEnd = valueToken->getEnd();
      if (advanceIfMatchAny<TokenType::LEFT_PAREN>()) {
        while (!check(TokenType::RIGHT_PAREN)) {
          while (check(TokenType::NEWLINE)) {
            consume(TokenType::NEWLINE);
          }
          if (check(TokenType::RIGHT_PAREN)) {
            break;
          }
          payloadTypes.push_back(parseType());
          valueEnd = payloadTypes.back()->getEnd();
          while (check(TokenType::NEWLINE)) {
            consume(TokenType::NEWLINE);
          }
          if (!check(TokenType::RIGHT_PAREN)) {
            consume(TokenType::COMMA);
          }
        }
        auto* closeParen = consume(TokenType::RIGHT_PAREN);
        valueEnd = closeParen->getEnd();
      }
      values.push_back(EnumValueDecl{
          .name = valueToken->lexeme,
          .span = llvm::SMRange{valueToken->getStart(), valueEnd},
          .payloadTypes = std::move(payloadTypes),
      });
      endLoc = valueEnd;
      consumeNewlineOrBlockEnd();
    } catch (const ParserError& err) {
      if (diagnosticsOut == nullptr) {
        throw;
      }
      recoverFromParserError(err);
    }
  }
  inEnum = false;
  inGenericTypeBody = savedInGenericTypeBody;

  auto* enumClose = consume(TokenType::RIGHT_BRACE);
  endLoc = enumClose->getEnd();

  return std::make_unique<Enum>(llvm::SMRange{loc.Start, endLoc}, token->lexeme, token->span,
                                std::move(genericParams), std::move(values), std::move(methods),
                                isExported);
}

auto Parser::parseCompound() -> std::unique_ptr<Compound> {
  std::vector<std::unique_ptr<Statement>> statements;
  while (!isAtEnd()) {
    // Remove lingering newlines
    while (peek()->type == TokenType::NEWLINE) {
      consume(TokenType::NEWLINE);
    }
    if (isAtEnd()) {
      break;
    }
    try {
      std::unique_ptr<Statement> stmt = parseStatement(true);
      if (stmt != nullptr) {
        statements.push_back(std::move(stmt));
      }
    } catch (const ParserError& err) {
      if (diagnosticsOut == nullptr) {
        throw;
      }
      recoverFromParserError(err);
      if (peek()->type == TokenType::RIGHT_BRACE) {
        advance();
      }
    }
  }
  if (usesAsync) {
    // Async functions start threads through the `thread` module, under a name of its own.
    llvm::SMRange const at{statements.front()->getStart(), statements.front()->getStart()};
    statements.insert(statements.begin(),
                      std::make_unique<Import>(at, Stdlib::modulePath("thread.les"),
                                               std::string{ASYNC_MODULE_ALIAS}, llvm::SMRange(),
                                               true, true, false,
                                               std::vector<ImportedNameBinding>{}));
  }
  if (statements.empty()) {
    return std::make_unique<Compound>(peek()->span, std::move(statements));
  }
  return std::make_unique<Compound>(llvm::SMRange{statements.front()->getStart(), peek()->getEnd()},
                                    std::move(statements));
}

auto Parser::attachTrivia() -> void {
  if (diagnosticSpanSrcMgr == nullptr || tree == nullptr) {
    return;
  }
  TriviaAttacher attacher(diagnosticSpanSrcMgr.get(), tokens);
  attacher.attach(tree.get());
}

auto Parser::parse() -> void { tree = parseCompound(); }

auto Parser::parseWithTrivia() -> void {
  keepAsyncSyntax = true;
  parse();
  attachTrivia();
}
