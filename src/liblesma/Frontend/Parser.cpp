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

template <typename ParseItem>
auto Parser::parseCommaList(TokenType close, ParseItem parseItem) -> void {
  while (!check(close)) {
    skipNewlines();
    if (check(close)) {
      break;
    }
    parseItem();
    skipNewlines();
    if (!check(close)) {
      consume(TokenType::COMMA);
    }
  }
}

auto Parser::checkBuiltinType(unsigned long pos) -> bool {
  return checkAny<TokenType::INT_TYPE, TokenType::FLOAT_TYPE, TokenType::STRING_TYPE,
                  TokenType::BOOL_TYPE, TokenType::INT8_TYPE, TokenType::INT16_TYPE,
                  TokenType::INT32_TYPE, TokenType::UINT_TYPE, TokenType::UINT8_TYPE,
                  TokenType::UINT16_TYPE, TokenType::UINT32_TYPE, TokenType::FLOAT32_TYPE,
                  TokenType::ANY_TYPE, TokenType::VOID_TYPE, TokenType::NIL>(pos);
}

auto Parser::checkAssignmentOperator(unsigned long pos) -> bool {
  return checkAny<TokenType::EQUAL, TokenType::PLUS_EQUAL, TokenType::MINUS_EQUAL,
                  TokenType::STAR_EQUAL, TokenType::SLASH_EQUAL, TokenType::MOD_EQUAL,
                  TokenType::POWER_EQUAL, TokenType::AMPERSAND_EQUAL, TokenType::PIPE_EQUAL,
                  TokenType::XOR_EQUAL, TokenType::SHIFT_LEFT_EQUAL, TokenType::SHIFT_RIGHT_EQUAL,
                  TokenType::NULL_COALESCE_EQUAL>(pos);
}

auto Parser::checkComparisonOperator(unsigned long pos) -> bool {
  return checkAny<TokenType::EQUAL_EQUAL, TokenType::BANG_EQUAL, TokenType::LESS,
                  TokenType::LESS_EQUAL, TokenType::GREATER, TokenType::GREATER_EQUAL,
                  TokenType::IS, TokenType::IS_NOT>(pos);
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
}

auto Parser::isTypeArgClose() -> bool { return isTypeArgClose(0, pendingTypeArgClosers); }

auto Parser::consumeTypeArgClose(const std::string& errorMessage) -> void {
  unsigned long consumed = 0;
  if (!consumeTypeArgClose(consumed, pendingTypeArgClosers)) {
    error(peek(), errorMessage);
  }
  if (consumed > 0U) {
    advance();
  }
}

auto Parser::isTypeArgClose(unsigned long off, unsigned short pendingTypeArgClosers) -> bool {
  return pendingTypeArgClosers > 0U || check(TokenType::GREATER, off) ||
         check(TokenType::SHIFT_RIGHT, off);
}

// `>>` closes two lists: the second close is taken from \p pendingTypeArgClosers.
auto Parser::consumeTypeArgClose(unsigned long& off, unsigned short& pendingTypeArgClosers)
    -> bool {
  if (pendingTypeArgClosers > 0U) {
    pendingTypeArgClosers--;
    return true;
  }
  if (check(TokenType::SHIFT_RIGHT, off)) {
    pendingTypeArgClosers++;
  } else if (!check(TokenType::GREATER, off)) {
    return false;
  }
  off++;
  return true;
}

auto Parser::consumeNewline() -> Token* {
  if (check(TokenType::NEWLINE) || peek()->type == TokenType::EOF_TOKEN) {
    return advance();
  }
  error(peek(), fmt::format("Expected: NEWLINE or EOF, found: {}", NAMEOF_ENUM(peek()->type)));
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

auto Parser::consumeIndentedContinuationNewlines(llvm::SMLoc anchorLoc) -> void {
  if (diagnosticSpanSrcMgr == nullptr) {
    return;
  }
  auto columnOf = [this](llvm::SMLoc loc) {
    return diagnosticSpanSrcMgr->getLineAndColumn(loc).second;
  };
  unsigned const anchorColumn = columnOf(anchorLoc);
  while (check(TokenType::NEWLINE)) {
    Token* nextToken = peek(1);
    if (nextToken->type == TokenType::NEWLINE || nextToken->type == TokenType::RIGHT_BRACE ||
        nextToken->type == TokenType::EOF_TOKEN ||
        columnOf(nextToken->getStart()) <= anchorColumn) {
      break;
    }
    advance();
  }
}

auto Parser::skipNewlines() -> void {
  while (check(TokenType::NEWLINE)) {
    advance();
  }
}

auto Parser::error(Token* token, const std::string& errorMessage) -> void {
  throw ParserError(token->span, "{}", errorMessage);
}

auto Parser::error(llvm::SMRange span, const std::string& errorMessage) -> void {
  throw ParserError(span, "{}", errorMessage);
}

auto Parser::synchronizeToNextLine() -> void {
  while (!isAtEnd() && !check(TokenType::RIGHT_BRACE)) {
    if (advance()->type == TokenType::NEWLINE) {
      while (checkAny<TokenType::NEWLINE, TokenType::SEMICOLON>()) {
        advance();
      }
      return;
    }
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
  if (diagnosticsOut == nullptr) {
    throw; // not collecting diagnostics: the error the caller caught ends the parse
  }
  llvm::SMRange const span = err.getSpan().isValid() ? err.getSpan() : llvm::SMRange();
  pushParserDiagnostic(span, std::string(err.what()));
  synchronizeToNextLine();
}

auto Parser::parseGenericParamList() -> std::vector<GenericParamDecl> {
  std::vector<GenericParamDecl> genericParams;
  if (!advanceIfMatchAny<TokenType::LESS>()) {
    return genericParams;
  }
  parseCommaList(TokenType::GREATER, [&] {
    auto* name = consume(TokenType::IDENTIFIER);
    GenericParamDecl param{
        .name = name->lexeme, .span = name->span, .traitBounds = {}, .traitBoundSpans = {}};
    if (advanceIfMatchAny<TokenType::COLON>()) {
      do {
        auto* bound = consume(TokenType::IDENTIFIER);
        param.traitBounds.push_back(bound->lexeme);
        param.traitBoundSpans.push_back(bound->span);
        parseIgnoredTypeArgList();
      } while (advanceIfMatchAny<TokenType::AMPERSAND>());
    }
    genericParams.push_back(std::move(param));
  });
  consume(TokenType::GREATER);
  return genericParams;
}

auto Parser::parseAngleBracketTypeArgList() -> std::vector<std::unique_ptr<TypeExpr>> {
  std::vector<std::unique_ptr<TypeExpr>> outs;
  consume(TokenType::LESS);
  while (true) {
    skipNewlines();
    if (isTypeArgClose()) {
      break;
    }
    outs.push_back(parseType());
    skipNewlines();
    if (!advanceIfMatchAny<TokenType::COMMA>()) {
      break;
    }
  }
  consumeTypeArgClose("Expected '>' after type arguments");
  return outs;
}

auto Parser::parseIgnoredTypeArgList() -> void {
  if (!advanceIfMatchAny<TokenType::LESS>()) {
    return;
  }
  while (!isTypeArgClose()) {
    skipNewlines();

    std::ignore = parseType();
    skipNewlines();
    if (!isTypeArgClose()) {
      consume(TokenType::COMMA);
    }
  }
  consumeTypeArgClose();
}

auto Parser::joinTypeNames(const std::vector<std::unique_ptr<TypeExpr>>& types,
                           std::string_view separator) -> std::string {
  std::string names;
  for (const auto& type : types) {
    names += (names.empty() ? "" : separator);
    names += type->getName();
  }
  return names;
}

auto Parser::makeTypeWithArgs(llvm::SMLoc start, const std::string& name,
                              std::vector<std::unique_ptr<TypeExpr>> typeArgs)
    -> std::unique_ptr<TypeExpr> {
  std::string lexeme = name + "<" + joinTypeNames(typeArgs, ", ") + ">";
  return std::make_unique<TypeExpr>(llvm::SMRange{start, previous()->getEnd()}, std::move(lexeme),
                                    TokenType::CUSTOM_TYPE, std::move(typeArgs));
}

auto Parser::parseType() -> std::unique_ptr<TypeExpr> {
  std::vector<std::unique_ptr<TypeExpr>> arms;
  arms.push_back(parseTypePrimary());
  while (advanceIfMatchAny<TokenType::PIPE>()) {
    skipNewlines();
    arms.push_back(parseTypePrimary());
  }
  if (arms.size() == 1U) {
    return std::move(arms[0]);
  }
  // Compute name and span before moving `arms`: argument evaluation order is unspecified.
  std::string lexeme = joinTypeNames(arms, " | ");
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
  auto pointerTo = [](llvm::SMLoc start, std::unique_ptr<TypeExpr> elementType) {
    llvm::SMRange const span{start, elementType->getEnd()};
    std::string name = "*" + elementType->getName();
    return std::make_unique<TypeExpr>(span, std::move(name), TokenType::PTR_TYPE,
                                      std::move(elementType));
  };
  auto* type = peek();
  if (check(TokenType::LEFT_PAREN)) {
    auto* left = consume(TokenType::LEFT_PAREN);
    skipNewlines();
    std::unique_ptr<TypeExpr> innerFirst = parseType();
    skipNewlines();
    if (!advanceIfMatchAny<TokenType::COMMA>()) {
      std::ignore = consume(TokenType::RIGHT_PAREN);
      return wrapOptionalType(std::move(innerFirst));
    }
    std::vector<std::unique_ptr<TypeExpr>> elems;
    elems.push_back(std::move(innerFirst));
    parseCommaList(TokenType::RIGHT_PAREN, [&] { elems.push_back(parseType()); });
    auto* right = consume(TokenType::RIGHT_PAREN);
    std::string lexeme = "(" + joinTypeNames(elems, ", ") + (elems.size() == 1U ? ",)" : ")");
    return wrapOptionalType(TypeExpr::makeTupleType(
        llvm::SMRange{left->getStart(), right->getEnd()}, std::move(lexeme), std::move(elems)));
  }
  if (advanceIfMatchAny<TokenType::STAR>()) {
    return wrapOptionalType(pointerTo(type->getStart(), parseTypePrimary()));
  }
  if (advanceIfMatchAny<TokenType::POWER>()) {
    // `**int` lexes as the power operator: a pointer to a pointer.
    auto inner = pointerTo(llvm::SMLoc::getFromPointer(type->getStart().getPointer() + 1),
                           parseTypePrimary());
    return wrapOptionalType(pointerTo(type->getStart(), std::move(inner)));
  }
  if (checkBuiltinType(0)) {
    advance();
    std::string displayName = type->type == TokenType::NIL ? "null" : type->lexeme;
    return wrapOptionalType(
        std::make_unique<TypeExpr>(type->span, std::move(displayName), type->type));
  }
  if (advanceIfMatchAny<TokenType::FUNC>()) {
    std::vector<std::unique_ptr<TypeExpr>> params;
    consume(TokenType::LEFT_PAREN);
    while (true) {
      skipNewlines();
      if (check(TokenType::RIGHT_PAREN)) {
        break;
      }
      params.push_back(parseType());
      skipNewlines();
      if (!advanceIfMatchAny<TokenType::COMMA>()) {
        break;
      }
    }
    Token* closeParen = consume(TokenType::RIGHT_PAREN);
    std::string lexeme = type->lexeme + " (" + joinTypeNames(params, ", ") + ")";

    std::unique_ptr<TypeExpr> ret;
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
  if (advanceIfMatchAny<TokenType::IDENTIFIER>()) {
    // `module.Type`: a type exported by an imported module, named through its alias.
    std::string qualifiedName = type->lexeme;
    while (check(TokenType::DOT) && check(TokenType::IDENTIFIER, 1)) {
      advance();
      qualifiedName += "." + advance()->lexeme;
    }
    if (check(TokenType::LESS)) {
      return wrapOptionalType(
          makeTypeWithArgs(type->getStart(), qualifiedName, parseAngleBracketTypeArgList()));
    }
    return wrapOptionalType(
        std::make_unique<TypeExpr>(llvm::SMRange{type->getStart(), previous()->getEnd()},
                                   qualifiedName, TokenType::CUSTOM_TYPE));
  }
  error(type, fmt::format("Unknown type: {}", type->lexeme));
}

auto Parser::skipNewlinesAt(unsigned long& off) -> void {
  while (check(TokenType::NEWLINE, off)) {
    off++;
  }
}

auto Parser::parseTypeAt(unsigned long& off, unsigned short& pendingTypeArgClosers) -> bool {
  if (!parseTypePrimaryAt(off, pendingTypeArgClosers)) {
    return false;
  }
  while (check(TokenType::PIPE, off)) {
    off++;
    skipNewlinesAt(off);
    if (!parseTypePrimaryAt(off, pendingTypeArgClosers)) {
      return false;
    }
  }
  return true;
}

// Offsets past the last token read as EOF (peek clamps), so no bounds checks are needed here.
auto Parser::parseTypePrimaryAt(unsigned long& off, unsigned short& pendingTypeArgClosers) -> bool {
  if (check(TokenType::STAR, off) || check(TokenType::POWER, off)) {
    off++;
    if (!parseTypePrimaryAt(off, pendingTypeArgClosers)) {
      return false;
    }
  } else if (check(TokenType::LEFT_PAREN, off)) {
    off++;
    skipNewlinesAt(off);
    if (!parseTypeAt(off, pendingTypeArgClosers)) {
      return false;
    }
    skipNewlinesAt(off);
    if (check(TokenType::COMMA, off)) {
      off++;
      skipNewlinesAt(off);
      while (!check(TokenType::RIGHT_PAREN, off)) {
        if (!parseTypeAt(off, pendingTypeArgClosers)) {
          return false;
        }
        skipNewlinesAt(off);
        if (check(TokenType::COMMA, off)) {
          off++;
          skipNewlinesAt(off);
        } else if (!check(TokenType::RIGHT_PAREN, off)) {
          return false;
        }
      }
    }
    if (!check(TokenType::RIGHT_PAREN, off)) {
      return false;
    }
    off++;
  } else if (checkBuiltinType(off)) {
    off++;
  } else if (check(TokenType::FUNC, off)) {
    off++;
    if (!check(TokenType::LEFT_PAREN, off)) {
      return false;
    }
    do {
      off++;
      if (!parseTypeAt(off, pendingTypeArgClosers)) {
        return false;
      }
    } while (check(TokenType::COMMA, off));
    if (!check(TokenType::RIGHT_PAREN, off)) {
      return false;
    }
    off++;
    if (check(TokenType::ARROW, off)) {
      off++;
      if (!parseTypeAt(off, pendingTypeArgClosers)) {
        return false;
      }
    }
  } else if (check(TokenType::IDENTIFIER, off)) {
    off++;
    while (check(TokenType::DOT, off) && check(TokenType::IDENTIFIER, off + 1)) {
      off += 2; // `module.Type`
    }
    if (check(TokenType::LESS, off)) {
      do {
        off++;
        skipNewlinesAt(off);
        if (!parseTypeAt(off, pendingTypeArgClosers)) {
          return false;
        }
        skipNewlinesAt(off);
      } while (check(TokenType::COMMA, off));
      if (!consumeTypeArgClose(off, pendingTypeArgClosers)) {
        return false;
      }
    }
  } else {
    return false;
  }
  while (check(TokenType::QUESTION, off)) {
    off++;
  }
  return true;
}

auto Parser::hasTypeArgsFollowedBy(TokenType next) -> bool {
  if (!(check(TokenType::IDENTIFIER) || check(TokenType::STRING_TYPE)) ||
      !check(TokenType::LESS, 1)) {
    return false;
  }
  unsigned long off = 2;
  unsigned short pendingTypeArgClosers = 0;
  while (true) {
    if (pendingTypeArgClosers == 0U) {
      skipNewlinesAt(off);
    }
    if (isTypeArgClose(off, pendingTypeArgClosers)) {
      if (!consumeTypeArgClose(off, pendingTypeArgClosers)) {
        return false;
      }
      // A `.` may start the next line (a method chain); a `(` may not.
      if (next == TokenType::DOT) {
        skipNewlinesAt(off);
      }
      return check(next, off);
    }
    // Fails at the end of the file, which ends the loop.
    if (!parseTypeAt(off, pendingTypeArgClosers)) {
      return false;
    }
    if (pendingTypeArgClosers == 0U) {
      skipNewlinesAt(off);
    }
    if (pendingTypeArgClosers == 0U && check(TokenType::COMMA, off)) {
      off++;
    } else if (!isTypeArgClose(off, pendingTypeArgClosers)) {
      return false;
    }
  }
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
  return makeTypeWithArgs(token->getStart(), token->lexeme, std::move(typeArgs));
}

auto Parser::parseExpressionList(TokenType close) -> std::vector<std::unique_ptr<Expression>> {
  std::vector<std::unique_ptr<Expression>> exprs;
  parseCommaList(close, [&] { exprs.push_back(parseExpression()); });
  return exprs;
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
  auto params = parseExpressionList(TokenType::RIGHT_PAREN);
  auto* paren = consume(TokenType::RIGHT_PAREN);

  return std::make_unique<FuncCall>(llvm::SMRange{token->getStart(), paren->span.End},
                                    token->lexeme, std::move(explicitTypeArgs), std::move(params));
}

auto Parser::parseListLiteral() -> std::unique_ptr<Expression> {
  auto* start = consume(TokenType::LEFT_SQUARE);
  auto elements = parseExpressionList(TokenType::RIGHT_SQUARE);
  auto* end = consume(TokenType::RIGHT_SQUARE);
  return std::make_unique<ListLiteral>(llvm::SMRange{start->getStart(), end->getEnd()},
                                       std::move(elements));
}

auto Parser::parseDictLiteral() -> std::unique_ptr<Expression> {
  auto* start = consume(TokenType::LEFT_BRACE);
  std::vector<std::unique_ptr<Expression>> keyExprs;
  std::vector<std::unique_ptr<Expression>> valueExprs;
  parseCommaList(TokenType::RIGHT_BRACE, [&] {
    keyExprs.push_back(parseExpression());
    consume(TokenType::COLON);
    valueExprs.push_back(parseExpression());
  });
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
  }

  return pattern;
}

auto Parser::parseMatchExpr() -> std::unique_ptr<Expression> {
  auto* matchTok = consume(TokenType::MATCH);
  skipNewlines();
  auto scrutinee = parseExpression();
  consume(TokenType::LEFT_BRACE, "Expected '{' to start match arms");
  skipNewlines();

  std::vector<MatchArm> arms;
  while (!check(TokenType::RIGHT_BRACE)) {
    MatchPattern pattern = parseMatchPattern();
    consume(TokenType::FAT_ARROW, "Expected '=>' after match arm pattern");
    skipNewlines();
    std::unique_ptr<Expression> body;
    if (check(TokenType::LEFT_BRACE)) {
      body = matchArmOpeningBraceBeginsDictLiteral() ? parseDictLiteral() : parseBlockExpr();
    } else {
      body = parseExpression();
    }
    arms.push_back(MatchArm{std::move(pattern), std::move(body), /*leadingComments=*/{},
                            /*extraBlankLinesBefore=*/0U});
    skipNewlines();
    if (advanceIfMatchAny<TokenType::COMMA>()) {
      skipNewlines();
    }
  }
  auto* end = consume(TokenType::RIGHT_BRACE);
  return std::make_unique<MatchExpr>(llvm::SMRange{matchTok->getStart(), end->getEnd()},
                                     std::move(scrutinee), std::move(arms));
}

auto Parser::parseBlockExpr() -> std::unique_ptr<Expression> {
  skipNewlines();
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
    skipNewlines();
    if (checkAny<TokenType::RIGHT_BRACE, TokenType::EOF_TOKEN>()) {
      break;
    }
    try {
      if (startsStatement() || lineHasAssignmentOperatorAt(0)) {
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
        skipNewlines();
        tailExpr = std::move(expr);
        break;
      }
      consumeNewlineOrBlockEnd();
      statements.push_back(std::make_unique<ExpressionStatement>(expr->getSpan(), std::move(expr)));
    } catch (const ParserError& err) {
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
  }
  case TokenType::STRING_TEMPLATE_CHUNK:
    return parseStringInterpolation();
  case TokenType::STRING:
  case TokenType::INTEGER:
  case TokenType::DOUBLE:
  case TokenType::NIL: {
    auto* token = advance();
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

    auto* token = advance();
    TokenType const litType =
        token->type == TokenType::STRING_TYPE ? TokenType::IDENTIFIER : token->type;
    return std::make_unique<Literal>(token->span, token->lexeme, litType);
  }
  case TokenType::LEFT_PAREN: {
    auto* left = consume(TokenType::LEFT_PAREN);
    skipNewlines();
    auto first = parseExpression();
    skipNewlines();
    if (advanceIfMatchAny<TokenType::COMMA>()) {
      std::vector<std::unique_ptr<Expression>> elems;
      elems.push_back(std::move(first));
      parseCommaList(TokenType::RIGHT_PAREN, [&] { elems.push_back(parseExpression()); });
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
    auto* token = advance();
    return std::make_unique<Literal>(token->span, token->lexeme, TokenType::BOOL);
  }
  case TokenType::SUPER:
    return std::make_unique<SuperExpr>(advance()->span);
  default:
    error(peek(), fmt::format("Unknown literal: {}", peek()->lexeme));
  }

  return nullptr;
}

auto Parser::parseLambda() -> std::unique_ptr<Expression> {
  auto* start = consume(TokenType::FUNC);
  std::vector<GenericParamDecl> genericParams = parseGenericParamList();
  std::vector<std::unique_ptr<Parameter>> parameters = parseParameterList(false).parameters;

  std::unique_ptr<TypeExpr> returnType;
  if (advanceIfMatchAny<TokenType::ARROW>()) {
    returnType = parseType();
  }

  if (advanceIfMatchAny<TokenType::FAT_ARROW>()) {
    skipNewlines();
    auto bodyExpr = parseExpression();
    if (bodyExpr == nullptr) {
      error(peek(), "Expected expression after '=>'");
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
    continueLineBefore<TokenType::DOT>();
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
      auto args = parseExpressionList(TokenType::RIGHT_PAREN);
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
      skipNewlines();
      auto index = parseExpression();
      skipNewlines();
      auto* end = consume(TokenType::RIGHT_SQUARE, "Expected ']' after subscript index");
      left = std::make_unique<SubscriptOp>(llvm::SMRange{left->getStart(), end->getEnd()},
                                           std::move(left), std::move(index));
      continue;
    }
    break;
  }

  return left;
}

auto Parser::parseUnary() -> std::unique_ptr<Expression> {
  // Handle unary operators recursively to allow chaining: - - x, * * ptr, etc.
  if (advanceIfMatchAny<TokenType::MINUS, TokenType::STAR, TokenType::AMPERSAND, TokenType::BANG,
                        TokenType::TILDE>()) {
    auto* op = previous();
    skipNewlines();
    auto expr = parseUnary(); // Recursive call for chained unary operators
    return std::make_unique<UnaryOp>(llvm::SMRange{op->getStart(), expr->getEnd()}, op->type,
                                     std::move(expr));
  }
  // `**pp` lexes as the power operator; in prefix position it is two dereferences.
  if (advanceIfMatchAny<TokenType::POWER>()) {
    auto* op = previous();
    skipNewlines();
    auto expr = parseUnary();
    llvm::SMRange const innerSpan{llvm::SMLoc::getFromPointer(op->getStart().getPointer() + 1),
                                  expr->getEnd()};
    auto inner = std::make_unique<UnaryOp>(innerSpan, TokenType::STAR, std::move(expr));
    return std::make_unique<UnaryOp>(llvm::SMRange{op->getStart(), inner->getEnd()},
                                     TokenType::STAR, std::move(inner));
  }

  return parsePostfix();
}

auto Parser::parseCast() -> std::unique_ptr<Expression> {
  auto left = parseUnary();
  while (true) {
    continueLineBefore<TokenType::AS>();
    if (!advanceIfMatchAny<TokenType::AS>()) {
      break;
    }
    skipNewlines();
    auto type = parseType();
    left = std::make_unique<CastOp>(llvm::SMRange{left->getStart(), type->getEnd()},
                                    std::move(left), std::move(type));
  }
  return left;
}

auto Parser::lineHasAssignmentOperatorAt(unsigned long pos) -> bool {
  for (unsigned long i = pos; !checkAny<TokenType::NEWLINE, TokenType::EOF_TOKEN>(i); ++i) {
    if (checkAssignmentOperator(i)) {
      return true;
    }
  }
  return false;
}

template <TokenType... types>
auto Parser::continueLineBefore() -> void {
  while (check(TokenType::NEWLINE) && checkAny<types...>(1)) {
    advance();
  }
}

template <auto parseOperand, TokenType... ops>
auto Parser::parseBinaryLevel() -> std::unique_ptr<Expression> {
  auto left = (this->*parseOperand)();
  while (true) {
    // A line starting with an operator continues the expression, unless it is an assignment
    // through a pointer (`*p = v`, `**pp = v`), which starts a new statement.
    while (check(TokenType::NEWLINE) && checkAny<ops...>(1) &&
           !(checkAny<TokenType::STAR, TokenType::POWER>(1) && lineHasAssignmentOperatorAt(1))) {
      advance();
    }
    if (!advanceIfMatchAny<ops...>()) {
      return left;
    }
    auto op = previous()->type;
    skipNewlines();
    auto right = (this->*parseOperand)();
    left = std::make_unique<BinaryOp>(llvm::SMRange{left->getStart(), right->getEnd()},
                                      std::move(left), op, std::move(right));
  }
}

auto Parser::parseMult() -> std::unique_ptr<Expression> {
  return parseBinaryLevel<&Parser::parsePower, TokenType::STAR, TokenType::SLASH, TokenType::MOD>();
}

auto Parser::parsePower() -> std::unique_ptr<Expression> {
  return parseBinaryLevel<&Parser::parseCast, TokenType::POWER>();
}

auto Parser::parseAdd() -> std::unique_ptr<Expression> {
  return parseBinaryLevel<&Parser::parseMult, TokenType::PLUS, TokenType::MINUS>();
}

auto Parser::parseCompare() -> std::unique_ptr<Expression> {
  auto left = parseCoalesce();
  while (true) {
    while (check(TokenType::NEWLINE) && checkComparisonOperator(1)) {
      advance();
    }
    if (!checkComparisonOperator(0)) {
      return left;
    }
    auto op = advance()->type;
    skipNewlines();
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
}

auto Parser::parseCoalesce() -> std::unique_ptr<Expression> {
  auto left = parseBitwiseOr();
  continueLineBefore<TokenType::NULL_COALESCE>();
  if (!advanceIfMatchAny<TokenType::NULL_COALESCE>()) {
    return left;
  }
  auto op = previous()->type;
  skipNewlines();
  auto right = parseCoalesce();
  return std::make_unique<BinaryOp>(llvm::SMRange{left->getStart(), right->getEnd()},
                                    std::move(left), op, std::move(right));
}

auto Parser::parseShift() -> std::unique_ptr<Expression> {
  return parseBinaryLevel<&Parser::parseAdd, TokenType::SHIFT_LEFT, TokenType::SHIFT_RIGHT>();
}

auto Parser::parseBitwiseAnd() -> std::unique_ptr<Expression> {
  return parseBinaryLevel<&Parser::parseShift, TokenType::AMPERSAND>();
}

auto Parser::parseBitwiseXor() -> std::unique_ptr<Expression> {
  return parseBinaryLevel<&Parser::parseBitwiseAnd, TokenType::XOR>();
}

auto Parser::parseBitwiseOr() -> std::unique_ptr<Expression> {
  return parseBinaryLevel<&Parser::parseBitwiseXor, TokenType::PIPE>();
}

auto Parser::parseNot() -> std::unique_ptr<Expression> {
  // `not` is a prefix operator that chains: `not not x`.
  if (advanceIfMatchAny<TokenType::NOT>()) {
    auto* op = previous();
    skipNewlines();
    auto expr = parseNot();
    return std::make_unique<UnaryOp>(llvm::SMRange{op->getStart(), expr->getEnd()}, TokenType::NOT,
                                     std::move(expr));
  }
  return parseCompare();
}

auto Parser::parseAnd() -> std::unique_ptr<Expression> {
  return parseBinaryLevel<&Parser::parseNot, TokenType::AND>();
}

auto Parser::parseOr() -> std::unique_ptr<Expression> {
  return parseBinaryLevel<&Parser::parseAnd, TokenType::OR>();
}

auto Parser::parseExpression() -> std::unique_ptr<Expression> { return parseOr(); }

// Statements
auto Parser::parseVarDecl(bool fieldIsPrivate, bool fieldIsStatic) -> std::unique_ptr<Statement> {
  bool const isMutable = !check(TokenType::LET);
  Token const* startTok = isMutable ? consume(TokenType::VAR) : advance();
  std::vector<std::unique_ptr<Literal>> vars;
  auto* firstId = consume(TokenType::IDENTIFIER);
  vars.push_back(std::make_unique<Literal>(firstId->span, firstId->lexeme, firstId->type));
  while (advanceIfMatchAny<TokenType::COMMA>()) {
    skipNewlines();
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
    skipNewlines();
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
  skipNewlines();

  std::vector<std::unique_ptr<Expression>> conds;
  std::vector<std::unique_ptr<Compound>> blocks;

  // Read first If cond and block
  conds.push_back(parseExpression());
  blocks.push_back(parseBlock());

  while (true) {
    skipNewlines();
    if (!advanceIfMatchAny<TokenType::ELSE_IF>()) {
      break;
    }
    skipNewlines();
    conds.push_back(parseExpression());
    blocks.push_back(parseBlock());
  }
  skipNewlines();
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
  skipNewlines();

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
  skipNewlines();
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

  if (checkAssignmentOperator(0)) {
    auto op = advance()->type;
    skipNewlines();
    auto expr = parseExpression();

    consumeNewlineOrBlockEnd();
    return std::make_unique<Assignment>(llvm::SMRange{identifier->getStart(), expr->getEnd()},
                                        std::move(identifier), op, std::move(expr));
  }

  error(peek(), fmt::format("Unsupported assignment operator: {}", peek()->lexeme));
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
    return std::make_unique<Return>(loc, nullptr);
  }
  auto val = parseExpression();
  consumeNewlineOrBlockEnd();
  return std::make_unique<Return>(llvm::SMRange{loc.Start, val->getEnd()}, std::move(val));
}

auto Parser::parseDefer() -> std::unique_ptr<Statement> {
  auto loc = peek()->span;
  consume(TokenType::DEFER);
  auto val = parseStatement(false);

  // Don't consume newline, since statement will
  return std::make_unique<Defer>(llvm::SMRange{loc.Start, val->getEnd()}, std::move(val));
}

auto Parser::parseStatement(bool isTopLevel) -> std::unique_ptr<Statement> {
  skipNewlines();

  if (checkAny<TokenType::FUNC, TokenType::IMPORT, TokenType::CLASS, TokenType::ENUM,
               TokenType::TYPE, TokenType::TRAIT, TokenType::EXPORT>() &&
      !isTopLevel) {
    error(peek(), "Statement not allowed inside a block");
  }

  if (check(TokenType::PRIVATE) || check(TokenType::OVERLOAD)) {
    error(peek(), "`private` and `overload` are only valid on class fields and methods");
  }
  if (check(TokenType::STATIC)) {
    error(peek(), "`static` is only valid on class fields and methods");
  }
  switch (peek()->type) {
  case TokenType::FUNC:
    return parseFunctionDeclaration();
  case TokenType::TRAIT:
    return parseTrait();
  case TokenType::IMPORT:
  case TokenType::FROM:
    return parseImport();
  case TokenType::TYPE:
    return parseTypeAlias();
  case TokenType::CLASS:
    return parseClass();
  case TokenType::ENUM:
    return parseEnum();
  case TokenType::EXPORT:
    return parseExport();
  case TokenType::LET:
  case TokenType::VAR:
    return parseVarDecl();
  case TokenType::IF:
    return parseIf();
  case TokenType::WHILE:
    return parseWhile();
  case TokenType::FOR:
    return parseFor();
  case TokenType::BREAK:
    return parseBreak();
  case TokenType::CONTINUE:
    return parseContinue();
  case TokenType::RETURN:
    return parseReturn();
  case TokenType::DEFER:
    return parseDefer();
  default:
    break;
  }
  if (lineHasAssignmentOperatorAt(0)) {
    return parseAssignment();
  }

  // Check if it's just an expression statement
  auto expr = parseExpression();
  if (expr) {
    consumeNewlineOrBlockEnd();
    return std::make_unique<ExpressionStatement>(expr->getSpan(), std::move(expr));
  }

  error(peek(), "Unknown statement");
}

auto Parser::skipBlock() -> Token* {
  skipNewlines();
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
}

auto Parser::parseBlock() -> std::unique_ptr<Compound> {
  skipNewlines();
  auto* openBrace = consume(TokenType::LEFT_BRACE);
  std::vector<std::unique_ptr<Statement>> statements;

  while (!checkAny<TokenType::RIGHT_BRACE, TokenType::EOF_TOKEN>()) {
    skipNewlines();
    if (checkAny<TokenType::RIGHT_BRACE, TokenType::EOF_TOKEN>()) {
      break;
    }
    try {
      std::unique_ptr<Statement> stmt = parseStatement(false);
      if (stmt != nullptr) {
        statements.push_back(std::move(stmt));
      }
    } catch (const ParserError& err) {
      recoverFromParserError(err);
    }
  }

  auto* closeBrace = consume(TokenType::RIGHT_BRACE);
  return std::make_unique<Compound>(llvm::SMRange{openBrace->getStart(), closeBrace->getEnd()},
                                    std::move(statements));
}

auto Parser::parseParameterList(bool allowVarargsEllipsis) -> ParameterListParseResult {
  ParameterListParseResult result;
  consume(TokenType::LEFT_PAREN);
  parseCommaList(TokenType::RIGHT_PAREN, [&] {
    if (result.varargs) {
      error(peek(), "Varargs should be the last parameter");
    }
    if (allowVarargsEllipsis && advanceIfMatchAny<TokenType::ELLIPSIS>()) {
      result.varargs = true;
      return;
    }
    std::unique_ptr<Expression> defaultVal;
    std::unique_ptr<TypeExpr> type;
    auto* paramIdent = consume(TokenType::IDENTIFIER);
    if (advanceIfMatchAny<TokenType::COLON>()) {
      type = parseType();
    }
    if (advanceIfMatchAny<TokenType::EQUAL>()) {
      skipNewlines();
      defaultVal = parseExpression();
    }
    if (!defaultVal && !type) {
      throw ParserError(paramIdent->span, "{} should have either a type, a value or both specified",
                        paramIdent->lexeme);
    }
    result.parameters.push_back(std::make_unique<Parameter>(
        paramIdent->lexeme, paramIdent->span, std::move(type), false, std::move(defaultVal)));
  });
  consume(TokenType::RIGHT_PAREN);
  return result;
}

auto Parser::parseReturnTypeOrVoid() -> std::unique_ptr<TypeExpr> {
  if (advanceIfMatchAny<TokenType::ARROW>()) {
    return parseType();
  }
  return std::make_unique<TypeExpr>(previous()->span, "void", TokenType::VOID_TYPE);
}

auto Parser::parseFunctionDeclaration(bool methodIsPrivate, bool declaresInheritanceOverload,
                                      bool methodIsStatic) -> std::unique_ptr<Statement> {
  auto loc = isExported ? previous()->span : peek()->span;
  if (methodIsStatic && !inClass && !inEnum) {
    error(peek(), "`static func` is only allowed inside class or enum bodies");
  }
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
      }
    }
  }

  if (externFunc && (inClass || inEnum)) {
    error(previous(), "Extern functions are not allowed in class or enum definitions.");
  }

  std::string functionName;
  llvm::SMRange functionNameSpan;
  llvm::SMRange overloadGlyphSpan{};
  std::optional<TokenType> pendingOverloadOperatorToken;
  if (advanceIfMatchAny<TokenType::OPERATOR>()) {
    if (methodIsStatic) {
      error(previous(), "`static` cannot be used with `operator` declarations");
    }
    if (!inClass) {
      error(previous(), "Operator declarations are only allowed in class definition.");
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
      }
      operatorEnd = opToken->getEnd();
      overloadGlyphSpan = opToken->span;
      pendingOverloadOperatorToken = opToken->type;
    }
    functionNameSpan = llvm::SMRange{operatorStart, operatorEnd};
  } else {
    if (!checkAny<TokenType::IDENTIFIER, TokenType::STRING_TYPE>()) {
      error(peek(), "Expected function name");
    }
    Token* nameTok = advance();
    functionName = nameTok->lexeme;
    functionNameSpan = nameTok->span;
  }
  std::vector<GenericParamDecl> genericParams = parseGenericParamList();

  auto [parameters, varargs] = parseParameterList(externFunc);

  if (pendingOverloadOperatorToken.has_value()) {
    const TokenType opKind = *pendingOverloadOperatorToken;
    bool const unary = parameters.empty();
    auto operatorName = unary ? OperatorUtils::getUnaryOperatorName(opKind)
                              : OperatorUtils::getBinaryOperatorName(opKind);
    if (!operatorName.has_value()) {
      error(previous(),
            fmt::format("Operator {} is not overloadable as a {} operator ({} parameters)",
                        NAMEOF_ENUM(opKind), unary ? "unary" : "binary", unary ? "no" : "with"));
    }
    functionName = std::string{*operatorName};
  }

  std::unique_ptr<TypeExpr> returnType = parseReturnTypeOrVoid();

  if (externFunc) {
    consumeNewline();
    return std::make_unique<ExternFuncDecl>(
        llvm::SMRange{loc.Start, returnType->getEnd()}, functionName, functionNameSpan,
        std::move(genericParams), std::move(returnType), std::move(parameters), varargs,
        funcExported, std::move(externLibrary));
  }

  std::unique_ptr<Compound> body;
  llvm::SMLoc funcEnd;
  bool const skipBody = skipFunctionBodies && genericParams.empty() && !inGenericTypeBody;
  if (skipBody) {
    funcEnd = skipBlock()->getEnd();
  } else {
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
    body = parseBlock();
    isExported = savedExported;
    funcEnd = body->getEnd();
  }

  auto decl = std::make_unique<FuncDecl>(
      llvm::SMRange{loc.Start, funcEnd}, functionName, functionNameSpan, overloadGlyphSpan,
      std::move(genericParams), std::move(returnType), std::move(parameters), std::move(body),
      false, funcExported, methodIsPrivate, declaresInheritanceOverload, methodIsStatic);
  if (skipBody) {
    decl->markBodySkipped();
  }
  return decl;
}

auto Parser::parseExport() -> std::unique_ptr<Statement> {
  consume(TokenType::EXPORT);

  if (inClass) {
    error(peek(), "Cannot export class members");
  }

  skipNewlines();

  if (!checkAny<TokenType::FUNC, TokenType::CLASS, TokenType::ENUM, TokenType::TRAIT,
                TokenType::TYPE, TokenType::LET, TokenType::VAR>()) {
    error(peek(), "Can only export functions, classes, enums, traits, type aliases, and variables");
  }

  isExported = true;
  std::unique_ptr<Statement> statement = parseStatement(true);
  if (auto* vd = llvm::dyn_cast<VarDecl>(statement.get());
      vd != nullptr && vd->getVarLiterals().size() > 1U) {
    error(vd->getSpan(), "Cannot export destructuring declarations");
  }
  isExported = false;
  return statement;
}

auto Parser::parseImport() -> std::unique_ptr<Statement> {
  auto loc = peek()->span;
  bool const selectiveImport = advanceIfMatchAny<TokenType::FROM>();
  if (!selectiveImport) {
    consume(TokenType::IMPORT);
  }

  Token* token = peek();
  std::string filepath;
  if (advanceIfMatchAny<TokenType::STRING>()) {
    filepath = token->lexeme;
  } else if (advanceIfMatchAny<TokenType::IDENTIFIER>()) {
    filepath = Stdlib::modulePath(token->lexeme + ".les");
  } else {
    error(token, "Imports must be either strings for files or identifiers for "
                 "standard library");
  }

  // `x` or `x as y`: the local name and where it is written.
  auto parseAlias = [this](std::string& alias, llvm::SMRange& aliasSpan) {
    if (advanceIfMatchAny<TokenType::AS>()) {
      Token const* aliasToken = consume(TokenType::IDENTIFIER);
      alias = aliasToken->lexeme;
      aliasSpan = aliasToken->span;
    }
  };
  bool const isStd = token->type == TokenType::IDENTIFIER;
  std::string alias;
  llvm::SMRange aliasSpan;
  bool importAll = true;
  std::vector<ImportedNameBinding> importedNames;
  if (!selectiveImport) {
    alias = getBasename(token->lexeme);
    aliasSpan = isStd ? token->span : llvm::SMRange();
    parseAlias(alias, aliasSpan);
  } else {
    consume(TokenType::IMPORT);
    importAll = advanceIfMatchAny<TokenType::STAR>();
    while (!importAll) {
      Token const* identToken = consume(TokenType::IDENTIFIER);
      ImportedNameBinding binding{.name = identToken->lexeme,
                                  .alias = identToken->lexeme,
                                  .nameSpan = identToken->span,
                                  .aliasSpan = identToken->span};
      parseAlias(binding.alias, binding.aliasSpan);
      importedNames.push_back(std::move(binding));
      if (!advanceIfMatchAny<TokenType::COMMA>()) {
        break;
      }
    }
  }

  // The import ends at its last token: the newlines consumed after it may span comment lines,
  // which belong to the next statement (the formatter dropped them).
  auto endLoc = previous()->getEnd();
  consumeNewline();
  return std::make_unique<Import>(llvm::SMRange{loc.Start, endLoc}, filepath, alias, aliasSpan,
                                  isStd, importAll, selectiveImport, std::move(importedNames));
}

auto Parser::parseTypeAlias() -> std::unique_ptr<Statement> {
  auto loc = isExported ? previous()->span : peek()->span;
  consume(TokenType::TYPE);
  auto* nameTok = consume(TokenType::IDENTIFIER);
  consume(TokenType::EQUAL, "Expected '=' in type alias");
  skipNewlines();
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
      skipNewlines();
      auto* traitName = consume(TokenType::IDENTIFIER);
      std::vector<std::unique_ptr<TypeExpr>> traitArgs;
      if (advanceIfMatchAny<TokenType::LESS>()) {
        while (true) {
          skipNewlines();
          traitArgs.push_back(parseType());
          skipNewlines();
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
  skipNewlines();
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
                   TokenType::VAR, TokenType::FUNC>()) {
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
        // Members reuse parseVarDecl / parseFunctionDeclaration; they do not inherit `export`
        // from `export class …`.
        bool const savedExported = isExported;
        isExported = false;
        llvm::scope_exit restoreExported([this, savedExported] { isExported = savedExported; });
        if (checkAny<TokenType::LET, TokenType::VAR>()) {
          if (inheritanceOverload) {
            error(peek(), "`overload` is not valid on class fields");
          }
          if (auto varDecl = llvm::unique_dyn_cast_or_null<VarDecl>(
                  parseVarDecl(memberPrivate, memberStatic))) {
            endLoc = varDecl->getEnd();
            fields.push_back(std::move(varDecl));
          }
        } else if (checkAny<TokenType::FUNC>()) {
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
  bool const methodStatic = advanceIfMatchAny<TokenType::STATIC>();
  consume(TokenType::FUNC);
  if (inClass) {
    error(previous(), "Trait requirements cannot be declared inside a class");
  }
  auto* identifier = consume(TokenType::IDENTIFIER);
  if (check(TokenType::LESS)) {
    error(peek(), "Generic parameters are not allowed on trait requirement methods");
  }
  std::vector<std::unique_ptr<Parameter>> parameters = parseParameterList(false).parameters;
  std::unique_ptr<TypeExpr> returnType = parseReturnTypeOrVoid();
  // Requirement: signature only, or default body `{ ... }`.
  std::unique_ptr<Compound> body;
  llvm::SMLoc funcEndLoc = returnType->getEnd();
  skipNewlines();
  if (check(TokenType::LEFT_BRACE)) {
    body = parseBlock();
    funcEndLoc = body->getEnd();
  }
  return std::make_unique<FuncDecl>(
      llvm::SMRange{loc.Start, funcEndLoc}, identifier->lexeme, identifier->span, llvm::SMRange{},
      std::vector<GenericParamDecl>{}, std::move(returnType), std::move(parameters),
      std::move(body), false, false, false, false, methodStatic);
}

auto Parser::parseTrait() -> std::unique_ptr<Statement> {
  auto loc = peek()->span;
  consume(TokenType::TRAIT);
  auto* nameTok = consume(TokenType::IDENTIFIER);
  std::vector<GenericParamDecl> genericParams = parseGenericParamList();
  skipNewlines();
  consume(TokenType::LEFT_BRACE);
  std::vector<std::unique_ptr<FuncDecl>> requirements;
  auto endLoc = nameTok->getEnd();
  while (!checkAny<TokenType::RIGHT_BRACE, TokenType::EOF_TOKEN>()) {
    skipNewlines();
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
  skipNewlines();
  consume(TokenType::LEFT_BRACE);

  std::vector<EnumValueDecl> values;
  std::vector<std::unique_ptr<FuncDecl>> methods;
  auto endLoc = token->getEnd();

  inEnum = true;
  bool const savedInGenericTypeBody = inGenericTypeBody;
  inGenericTypeBody = !genericParams.empty();
  while (!checkAny<TokenType::RIGHT_BRACE, TokenType::EOF_TOKEN>()) {
    try {
      skipNewlines();
      if (checkAny<TokenType::RIGHT_BRACE, TokenType::EOF_TOKEN>()) {
        break;
      }
      if (check(TokenType::STATIC) || check(TokenType::FUNC)) {
        bool const methodStatic = advanceIfMatchAny<TokenType::STATIC>();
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
        parseCommaList(TokenType::RIGHT_PAREN, [&] { payloadTypes.push_back(parseType()); });
        valueEnd = consume(TokenType::RIGHT_PAREN)->getEnd();
      }
      values.push_back(EnumValueDecl{
          .name = valueToken->lexeme,
          .span = llvm::SMRange{valueToken->getStart(), valueEnd},
          .payloadTypes = std::move(payloadTypes),
      });
      endLoc = valueEnd;
      consumeNewlineOrBlockEnd();
    } catch (const ParserError& err) {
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
    skipNewlines();
    if (isAtEnd()) {
      break;
    }
    try {
      std::unique_ptr<Statement> stmt = parseStatement(true);
      if (stmt != nullptr) {
        statements.push_back(std::move(stmt));
      }
    } catch (const ParserError& err) {
      recoverFromParserError(err);
      if (peek()->type == TokenType::RIGHT_BRACE) {
        advance();
      }
    }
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
  parse();
  attachTrivia();
}
