#pragma once

#include <llvm/Support/Casting.h>

#include "liblesma/AST/AST.h"

namespace lesma::lsp_srv {

/** Calls \p fn with every direct child statement and expression of \p node, in source order (the
 * member of a dot access before its receiver). This is the one description of "what is inside
 * what" that the LSP's AST walks share. Trait requirements and lambda bodies are left out: no
 * feature resolves scopes inside them. */
template <typename Fn>
void forEachAstChild(const AST* node, Fn&& fn) {
  if (node == nullptr) {
    return;
  }
  auto one = [&](AST* child) -> void {
    if (child != nullptr) {
      fn(child);
    }
  };
  auto each = [&](const auto& children) -> void {
    for (AST* child : children) {
      one(child);
    }
  };
  switch (node->getKind()) {
  case ASTKind::Compound:
    return each(llvm::cast<Compound>(node)->getChildren());
  case ASTKind::Enum:
    return each(llvm::cast<Enum>(node)->getMethods());
  case ASTKind::Extension:
    return each(llvm::cast<Extension>(node)->getMethods());
  case ASTKind::Class:
    each(llvm::cast<Class>(node)->getFields());
    return each(llvm::cast<Class>(node)->getMethods());
  case ASTKind::FuncDecl:
    return one(llvm::cast<FuncDecl>(node)->getBody());
  case ASTKind::VarDecl:
    return one(llvm::cast<VarDecl>(node)->getValue());
  case ASTKind::If:
    each(llvm::cast<If>(node)->getConds());
    return each(llvm::cast<If>(node)->getBlocks());
  case ASTKind::While:
    one(llvm::cast<While>(node)->getCond());
    return one(llvm::cast<While>(node)->getBlock());
  case ASTKind::ForIn:
    one(llvm::cast<ForIn>(node)->getIterable());
    one(llvm::cast<ForIn>(node)->getDestructure()); // `for k, v in xs`: `let k, v = item`
    return one(llvm::cast<ForIn>(node)->getBlock());
  case ASTKind::Assignment:
    one(llvm::cast<Assignment>(node)->getLeftHandSide());
    return one(llvm::cast<Assignment>(node)->getRightHandSide());
  case ASTKind::ExpressionStatement:
    return one(llvm::cast<ExpressionStatement>(node)->getExpression());
  case ASTKind::Return:
    return one(llvm::cast<Return>(node)->getValue());
  case ASTKind::Defer:
    return one(llvm::cast<Defer>(node)->getStatement());
  case ASTKind::Throw:
    return one(llvm::cast<Throw>(node)->getValue());
  case ASTKind::TryExpr:
    one(llvm::cast<TryExpr>(node)->getOperand());
    for (const CatchClause& clause : llvm::cast<TryExpr>(node)->getClauses()) {
      one(clause.type.get());
      one(clause.body.get());
    }
    return;
  case ASTKind::StringInterpolation:
    return each(llvm::cast<StringInterpolation>(node)->getExprs());
  case ASTKind::FuncCall:
    return each(llvm::cast<FuncCall>(node)->getArguments());
  case ASTKind::CallExpr:
    one(llvm::cast<CallExpr>(node)->getCallee());
    return each(llvm::cast<CallExpr>(node)->getArguments());
  case ASTKind::BinaryOp:
    one(llvm::cast<BinaryOp>(node)->getLeft());
    return one(llvm::cast<BinaryOp>(node)->getRight());
  case ASTKind::SubscriptOp:
    one(llvm::cast<SubscriptOp>(node)->getLeft());
    return each(llvm::cast<SubscriptOp>(node)->getIndices());
  case ASTKind::IsOp:
    return one(llvm::cast<IsOp>(node)->getLeft());
  case ASTKind::CastOp:
    return one(llvm::cast<CastOp>(node)->getExpression());
  case ASTKind::UnaryOp:
    return one(llvm::cast<UnaryOp>(node)->getExpression());
  case ASTKind::MatchExpr:
    one(llvm::cast<MatchExpr>(node)->getScrutinee());
    for (const MatchArm& arm : llvm::cast<MatchExpr>(node)->getArms()) {
      if (arm.pattern.kind == MatchPatternKind::VALUE) {
        one(arm.pattern.valueExpr.get());
      }
      one(arm.body.get());
    }
    return;
  case ASTKind::BlockExpr:
    one(llvm::cast<BlockExpr>(node)->getBody());
    return one(llvm::cast<BlockExpr>(node)->getTailExpr());
  case ASTKind::ListLiteral:
    return each(llvm::cast<ListLiteral>(node)->getElements());
  case ASTKind::DictLiteral:
    each(llvm::cast<DictLiteral>(node)->getKeys());
    return each(llvm::cast<DictLiteral>(node)->getValues());
  case ASTKind::TupleLiteral:
    return each(llvm::cast<TupleLiteral>(node)->getElements());
  case ASTKind::DotOp:
    one(llvm::cast<DotOp>(node)->getRight());
    return one(llvm::cast<DotOp>(node)->getLeft());
  default:
    return;
  }
}

/** Pre-order walk of \p node and everything inside it; \p fn returns false to skip a node's
 * children. */
template <typename Fn>
void walkAst(const AST* node, Fn& fn) {
  if (node != nullptr && fn(node)) {
    forEachAstChild(node, [&](const AST* child) -> void { walkAst(child, fn); });
  }
}

} // namespace lesma::lsp_srv
