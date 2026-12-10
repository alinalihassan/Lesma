#include "liblesma/Frontend/Parser.h"

#include <algorithm>
#include <optional>
#include <utility>
#include <vector>

#include <llvm/Support/Casting.h>

#include "liblesma/AST/AST.h"
#include "liblesma/Token/Token.h"

using namespace lesma;

struct Parser::LeadingTriviaBlock {
  unsigned extraBlankLinesBefore = 0;
  std::vector<CommentTrivia> comments;
  unsigned extraBlankLinesAfterComments = 0;
};

class Parser::TriviaAttacher {
public:
  TriviaAttacher(llvm::SourceMgr* srcMgr, const std::vector<Token>& commentTokens)
      : srcMgr(srcMgr) {
    comments.reserve(commentTokens.size());
    for (const Token& token : commentTokens) {
      comments.push_back(CommentLines{.token = &token,
                                      .startLine = lineOf(srcMgr, token.span),
                                      .endLine = lineOf(srcMgr, token.span, true)});
    }
  }

  auto attach(Compound* root) -> void { attachCompound(root, 0U); }

private:
  struct CommentLines {
    const Token* token = nullptr;
    unsigned startLine = 0;
    unsigned endLine = 0;
  };

  llvm::SourceMgr* srcMgr = nullptr;
  std::vector<CommentLines> comments;

  [[nodiscard]] auto firstCommentAfterLine(unsigned line) const
      -> std::vector<CommentLines>::const_iterator {
    return std::ranges::upper_bound(comments, line, {}, &CommentLines::startLine);
  }

  [[nodiscard]] auto collectLeadingTrivia(unsigned previousEndLine, unsigned currentStartLine) const
      -> LeadingTriviaBlock {
    LeadingTriviaBlock block;
    if (currentStartLine <= previousEndLine + 1U) {
      return block;
    }
    unsigned previousCommentEndLine = previousEndLine;
    for (auto it = firstCommentAfterLine(previousEndLine);
         it != comments.end() && it->startLine < currentStartLine; ++it) {
      if (it->endLine >= currentStartLine) {
        continue;
      }
      unsigned const blankLinesBefore = it->startLine > previousCommentEndLine + 1U ? 1U : 0U;
      if (block.comments.empty()) {
        block.extraBlankLinesBefore = blankLinesBefore;
      }
      block.comments.push_back(CommentTrivia{
          .text = it->token->str(),
          .span = it->token->span,
          .blankLinesBefore = block.comments.empty() ? 0U : blankLinesBefore,
      });
      previousCommentEndLine = it->endLine;
    }
    if (block.comments.empty()) {
      block.extraBlankLinesBefore = 1U;
    } else if (currentStartLine > previousCommentEndLine + 1U) {
      block.extraBlankLinesAfterComments = 1U;
    }
    return block;
  }

  [[nodiscard]] auto findTrailingComment(llvm::SMLoc endLoc) const -> std::optional<CommentTrivia> {
    unsigned const targetLine = lineOf(srcMgr, endLoc);
    const char* const endPtr = endLoc.getPointer();
    for (auto it = firstCommentAfterLine(targetLine - 1U);
         it != comments.end() && it->startLine == targetLine; ++it) {
      if (it->token->getStart().getPointer() > endPtr) {
        return CommentTrivia{
            .text = it->token->str(), .span = it->token->span, .blankLinesBefore = 0U};
      }
    }
    return std::nullopt;
  }

  [[nodiscard]] static auto asDecorated(const Statement* statement) -> const Decorated* {
    if (const auto* f = llvm::dyn_cast<FuncDecl>(statement)) {
      return f;
    }
    if (const auto* c = llvm::dyn_cast<Class>(statement)) {
      return c;
    }
    return llvm::dyn_cast<Enum>(statement);
  }

  auto attachCompound(Compound* node, unsigned baselineLine) -> void {
    attachStatementList(node->getChildren(), node, baselineLine);
  }
  auto attachBlock(Compound* block) -> void {
    attachCompound(block, lineOf(srcMgr, block->getStart()));
  }
  [[nodiscard]] auto startLine(const AST* node) const -> unsigned {
    return lineOf(srcMgr, node->getStart());
  }
  [[nodiscard]] auto endLine(const AST* node) const -> unsigned {
    return lineOf(srcMgr, node->getEnd());
  }

  template <typename Node>
  auto attachTrailingDetached(Node* node, unsigned previousEndLine) -> void {
    LeadingTriviaBlock tail = collectLeadingTrivia(previousEndLine, endLine(node));
    node->setExtraBlankLinesBeforeTrailingDetachedComments(tail.extraBlankLinesBefore);
    node->setTrailingDetachedComments(std::move(tail.comments));
  }

  static auto sortBySourceOrder(std::vector<Statement*>& members) -> void {
    std::ranges::sort(members, {},
                      [](const Statement* member) { return member->getStart().getPointer(); });
  }

  auto attachEnum(Enum* node) -> void {
    unsigned previousEndLine = startLine(node);
    const std::vector<EnumValueDecl>& values = node->getValueDecls();
    for (size_t i = 0; i < values.size(); ++i) {
      LeadingTriviaBlock block =
          collectLeadingTrivia(previousEndLine, lineOf(srcMgr, values[i].span.Start));
      node->setValueTrivia(i, block.extraBlankLinesBefore, std::move(block.comments),
                           findTrailingComment(values[i].span.End));
      previousEndLine = lineOf(srcMgr, values[i].span.End);
    }
    std::vector<Statement*> methods(node->getMethods().begin(), node->getMethods().end());
    sortBySourceOrder(methods);
    if (!methods.empty()) {
      attachStatementList(methods, nullptr, previousEndLine);
      previousEndLine = endLine(methods.back());
    }
    attachTrailingDetached(node, previousEndLine);
  }

  auto attachMatchExpr(MatchExpr* node) -> void {
    attachExpression(node->getScrutinee());
    if (node->getArms().empty()) {
      return;
    }
    unsigned previousEndLine = endLine(node->getScrutinee());
    for (size_t i = 0; i < node->getArms().size(); ++i) {
      const MatchArm& arm = node->getArms()[i];
      LeadingTriviaBlock block =
          collectLeadingTrivia(previousEndLine, lineOf(srcMgr, arm.pattern.span.Start));
      node->setArmTrivia(i, block.extraBlankLinesBefore, std::move(block.comments));
      attachExpression(arm.body.get());
      previousEndLine = endLine(arm.body.get());
    }
    LeadingTriviaBlock tail = collectLeadingTrivia(previousEndLine, endLine(node));
    node->setTrailingDetachedTrivia(tail.extraBlankLinesBefore, std::move(tail.comments));
  }

  auto attachIf(If* node) -> void {
    auto conds = node->getConds();
    auto blocks = node->getBlocks();
    for (size_t i = 0; i < conds.size(); ++i) {
      attachExpression(conds[i]);
      attachBlock(blocks[i]);
      if (i > 0) {
        LeadingTriviaBlock block =
            collectLeadingTrivia(endLine(blocks[i - 1]), startLine(conds[i]));
        node->setBranchTrivia(i, block.extraBlankLinesBefore, std::move(block.comments));
      }
    }
  }

  template <typename Statements>
  auto attachStatementList(const Statements& statements, Statement* container,
                           unsigned baselineLine) -> void {
    unsigned previousEndLine = baselineLine;
    for (Statement* statement : statements) {
      LeadingTriviaBlock block = collectLeadingTrivia(previousEndLine, startLine(statement));
      if (const Decorated* decorated = asDecorated(statement);
          decorated != nullptr && !decorated->getDecorators().empty()) {
        LeadingTriviaBlock among = collectLeadingTrivia(
            startLine(statement), lineOf(srcMgr, decorated->getDeclarationStart()));
        for (CommentTrivia& comment : among.comments) {
          comment.blankLinesBefore = 0U;
          block.comments.push_back(std::move(comment));
        }
      }
      statement->setExtraBlankLinesBefore(block.extraBlankLinesBefore);
      statement->setLeadingComments(std::move(block.comments));
      statement->setExtraBlankLinesAfterLeadingComments(block.extraBlankLinesAfterComments);
      statement->setTrailingComment(findTrailingComment(statement->getEnd()));
      attachNested(statement);
      previousEndLine = endLine(statement);
    }
    if (container != nullptr) {
      attachTrailingDetached(container, previousEndLine);
    }
  }

  template <typename Exprs>
  auto attachExpressions(const Exprs& expressions) -> void {
    for (Expression* expression : expressions) {
      attachExpression(expression);
    }
  }

  auto attachExpression(Expression* expression) -> void {
    if (expression == nullptr) {
      return;
    }
    switch (expression->getKind()) {
    case ASTKind::LambdaExpr: {
      auto* lambda = llvm::cast<LambdaExpr>(expression);
      if (lambda->isExpressionBody()) {
        attachExpression(lambda->getExpressionBody());
      } else {
        attachBlock(lambda->getBlockBody());
      }
      break;
    }
    case ASTKind::BinaryOp:
      attachExpression(llvm::cast<BinaryOp>(expression)->getLeft());
      attachExpression(llvm::cast<BinaryOp>(expression)->getRight());
      break;
    case ASTKind::UnaryOp:
      attachExpression(llvm::cast<UnaryOp>(expression)->getExpression());
      break;
    case ASTKind::CastOp:
      attachExpression(llvm::cast<CastOp>(expression)->getExpression());
      break;
    case ASTKind::IsOp:
      attachExpression(llvm::cast<IsOp>(expression)->getLeft());
      break;
    case ASTKind::DotOp:
      attachExpression(llvm::cast<DotOp>(expression)->getLeft());
      attachExpression(llvm::cast<DotOp>(expression)->getRight());
      break;
    case ASTKind::SubscriptOp:
      attachExpression(llvm::cast<SubscriptOp>(expression)->getLeft());
      for (Expression* index : llvm::cast<SubscriptOp>(expression)->getIndices()) {
        attachExpression(index);
      }
      break;
    case ASTKind::FuncCall:
      attachExpressions(llvm::cast<FuncCall>(expression)->getArguments());
      break;
    case ASTKind::CallExpr:
      attachExpression(llvm::cast<CallExpr>(expression)->getCallee());
      attachExpressions(llvm::cast<CallExpr>(expression)->getArguments());
      break;
    case ASTKind::StringInterpolation:
      attachExpressions(llvm::cast<StringInterpolation>(expression)->getExprs());
      break;
    case ASTKind::ListLiteral:
      attachExpressions(llvm::cast<ListLiteral>(expression)->getElements());
      break;
    case ASTKind::DictLiteral:
      attachExpressions(llvm::cast<DictLiteral>(expression)->getKeys());
      attachExpressions(llvm::cast<DictLiteral>(expression)->getValues());
      break;
    case ASTKind::TupleLiteral:
      attachExpressions(llvm::cast<TupleLiteral>(expression)->getElements());
      break;
    case ASTKind::BlockExpr:
      attachBlock(llvm::cast<BlockExpr>(expression)->getBody());
      attachExpression(llvm::cast<BlockExpr>(expression)->getTailExpr());
      break;
    case ASTKind::MatchExpr:
      attachMatchExpr(llvm::cast<MatchExpr>(expression));
      break;
    case ASTKind::TryExpr:
      attachExpression(llvm::cast<TryExpr>(expression)->getOperand());
      for (const CatchClause& clause : llvm::cast<TryExpr>(expression)->getClauses()) {
        attachExpression(clause.body.get());
      }
      break;
    default:
      break;
    }
  }

  auto attachNested(Statement* statement) -> void {
    switch (statement->getKind()) {
    case ASTKind::If:
      attachIf(llvm::cast<If>(statement));
      break;
    case ASTKind::While:
      attachExpression(llvm::cast<While>(statement)->getCond());
      attachBlock(llvm::cast<While>(statement)->getBlock());
      break;
    case ASTKind::ForIn:
      attachExpression(llvm::cast<ForIn>(statement)->getIterable());
      attachBlock(llvm::cast<ForIn>(statement)->getBlock());
      break;
    case ASTKind::FuncDecl: {
      auto* funcDecl = llvm::cast<FuncDecl>(statement);
      for (Parameter* parameter : funcDecl->getParameters()) {
        attachExpression(parameter->defaultVal.get());
      }
      if (funcDecl->getBody() != nullptr) {
        attachBlock(funcDecl->getBody());
      }
      break;
    }
    case ASTKind::TraitDecl: {
      auto* traitDecl = llvm::cast<TraitDecl>(statement);
      attachStatementList(traitDecl->getRequirements(), traitDecl, startLine(traitDecl));
      break;
    }
    case ASTKind::Class: {
      auto* classDecl = llvm::cast<Class>(statement);
      std::vector<Statement*> members(classDecl->getFields().begin(), classDecl->getFields().end());
      members.insert(members.end(), classDecl->getMethods().begin(), classDecl->getMethods().end());
      sortBySourceOrder(members);
      attachStatementList(members, classDecl, startLine(classDecl));
      break;
    }
    case ASTKind::Enum:
      attachEnum(llvm::cast<Enum>(statement));
      break;
    case ASTKind::Extension: {
      auto* extension = llvm::cast<Extension>(statement);
      std::vector<Statement*> methods(extension->getMethods().begin(),
                                      extension->getMethods().end());
      sortBySourceOrder(methods);
      attachStatementList(methods, extension, startLine(extension));
      break;
    }
    case ASTKind::VarDecl:
      attachExpression(llvm::cast<VarDecl>(statement)->getValue());
      break;
    case ASTKind::Assignment:
      attachExpression(llvm::cast<Assignment>(statement)->getLeftHandSide());
      attachExpression(llvm::cast<Assignment>(statement)->getRightHandSide());
      break;
    case ASTKind::ExpressionStatement:
      attachExpression(llvm::cast<ExpressionStatement>(statement)->getExpression());
      break;
    case ASTKind::Return:
      attachExpression(llvm::cast<Return>(statement)->getValue());
      break;
    case ASTKind::Throw:
      attachExpression(llvm::cast<Throw>(statement)->getValue());
      break;
    case ASTKind::Defer:
      attachNested(llvm::cast<Defer>(statement)->getStatement());
      break;
    default:
      break;
    }
  }
};

auto Parser::parseWithTrivia() -> void {
  keepSourceSyntax = true;
  parse();
  if (diagnosticSpanSrcMgr != nullptr) {
    TriviaAttacher(diagnosticSpanSrcMgr.get(), comments).attach(tree.get());
  }
}
