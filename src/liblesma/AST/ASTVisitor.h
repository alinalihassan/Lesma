#pragma once

#include <memory>

namespace lesma {
class Value;
class Statement;
class Compound;
class Import;
class TypeAlias;
class Enum;
class AST;
class Class;
class TraitDecl;
class VarDecl;
class If;
class While;
class ForIn;
class FuncDecl;
class ExternFuncDecl;
class Assignment;
class ExpressionStatement;
class Break;
class Continue;
class Return;
class Defer;
class UnimplementedStatement;
class ReExport;
class Expression;
class Literal;
class StringInterpolation;
class LambdaExpr;
class FuncCall;
class CallExpr;
class SuperExpr;
class BinaryOp;
class SubscriptOp;
class DotOp;
class CastOp;
class IsOp;
class MatchExpr;
class BlockExpr;
class UnaryOp;
class ListLiteral;
class DictLiteral;
class TupleLiteral;
class Else;
class TypeExpr;
class ASTVisitor {
public:
  virtual ~ASTVisitor() = default;
  ASTVisitor(const ASTVisitor&) = delete;
  auto operator=(const ASTVisitor&) -> ASTVisitor& = delete;
  ASTVisitor(ASTVisitor&&) = delete;
  auto operator=(ASTVisitor&&) -> ASTVisitor& = delete;

  virtual auto visit(const Statement* node) -> std::unique_ptr<Value> = 0;
  virtual auto visit(const Compound* node) -> std::unique_ptr<Value> = 0;
  virtual auto visit(const Import* node) -> std::unique_ptr<Value> = 0;
  virtual auto visit(const ReExport* node) -> std::unique_ptr<Value> = 0;
  virtual auto visit(const TypeAlias* node) -> std::unique_ptr<Value> = 0;
  virtual auto visit(const Enum* node) -> std::unique_ptr<Value> = 0;
  virtual auto visit(const Class* node) -> std::unique_ptr<Value> = 0;
  virtual auto visit(const TraitDecl* node) -> std::unique_ptr<Value> = 0;
  virtual auto visit(const VarDecl* node) -> std::unique_ptr<Value> = 0;
  virtual auto visit(const If* node) -> std::unique_ptr<Value> = 0;
  virtual auto visit(const While* node) -> std::unique_ptr<Value> = 0;
  virtual auto visit(const ForIn* node) -> std::unique_ptr<Value> = 0;
  virtual auto visit(const FuncDecl* node) -> std::unique_ptr<Value> = 0;
  virtual auto visit(const ExternFuncDecl* node) -> std::unique_ptr<Value> = 0;
  virtual auto visit(const Assignment* node) -> std::unique_ptr<Value> = 0;
  virtual auto visit(const ExpressionStatement* node) -> std::unique_ptr<Value> = 0;
  virtual auto visit(const Break* node) -> std::unique_ptr<Value> = 0;
  virtual auto visit(const Continue* node) -> std::unique_ptr<Value> = 0;
  virtual auto visit(const Return* node) -> std::unique_ptr<Value> = 0;
  virtual auto visit(const Defer* node) -> std::unique_ptr<Value> = 0;
  virtual auto visit(const UnimplementedStatement* node) -> std::unique_ptr<Value> = 0;

  virtual auto visit(const Expression* node) -> std::unique_ptr<Value> = 0;
  virtual auto visit(const Literal* node) -> std::unique_ptr<Value> = 0;
  virtual auto visit(const StringInterpolation* node) -> std::unique_ptr<Value> = 0;
  virtual auto visit(const LambdaExpr* node) -> std::unique_ptr<Value> = 0;
  virtual auto visit(const FuncCall* node) -> std::unique_ptr<Value> = 0;
  virtual auto visit(const CallExpr* node) -> std::unique_ptr<Value> = 0;
  virtual auto visit(const SuperExpr* node) -> std::unique_ptr<Value> = 0;
  virtual auto visit(const BinaryOp* node) -> std::unique_ptr<Value> = 0;
  virtual auto visit(const SubscriptOp* node) -> std::unique_ptr<Value> = 0;
  virtual auto visit(const DotOp* node) -> std::unique_ptr<Value> = 0;
  virtual auto visit(const CastOp* node) -> std::unique_ptr<Value> = 0;
  virtual auto visit(const IsOp* node) -> std::unique_ptr<Value> = 0;
  virtual auto visit(const MatchExpr* node) -> std::unique_ptr<Value> = 0;
  virtual auto visit(const BlockExpr* node) -> std::unique_ptr<Value> = 0;
  virtual auto visit(const UnaryOp* node) -> std::unique_ptr<Value> = 0;
  virtual auto visit(const ListLiteral* node) -> std::unique_ptr<Value> = 0;
  virtual auto visit(const DictLiteral* node) -> std::unique_ptr<Value> = 0;
  virtual auto visit(const TupleLiteral* node) -> std::unique_ptr<Value> = 0;
  virtual auto visit(const Else* node) -> std::unique_ptr<Value> = 0;

  virtual auto visit(const TypeExpr* node) -> std::unique_ptr<Value> = 0;

protected:
  ASTVisitor() = default;
};
} // namespace lesma