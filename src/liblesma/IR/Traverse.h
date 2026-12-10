#pragma once

#include <type_traits>
#include <variant>

#include "liblesma/IR/IR.h"

namespace lesma::ir {

/// Visit every child ExprId of \p expr (mutable or const).
template <typename ExprRef, typename Fn>
auto forEachChildExpr(ExprRef& expr, Fn&& fn) -> void {
  std::visit(
      [&](auto& p) {
        using T = std::decay_t<decltype(p)>;
        if constexpr (std::is_same_v<T, FieldGet> || std::is_same_v<T, AddrOfField> ||
                      std::is_same_v<T, TraitBox>) {
          fn(p.object);
        } else if constexpr (std::is_same_v<T, TupleGet>) {
          fn(p.tuple);
        } else if constexpr (std::is_same_v<T, Deref>) {
          fn(p.ptr);
        } else if constexpr (std::is_same_v<T, BinOp> || std::is_same_v<T, ShortCircuit>) {
          fn(p.lhs);
          fn(p.rhs);
        } else if constexpr (std::is_same_v<T, UnaryOp>) {
          fn(p.operand);
        } else if constexpr (std::is_same_v<T, Cast> || std::is_same_v<T, UnionWrap> ||
                             std::is_same_v<T, UnionTag> || std::is_same_v<T, UnionExtract> ||
                             std::is_same_v<T, EnumTag> || std::is_same_v<T, EnumPayload> ||
                             std::is_same_v<T, AnyBox> || std::is_same_v<T, AnyUnbox> ||
                             std::is_same_v<T, AnyIs> || std::is_same_v<T, FormatToStr> ||
                             std::is_same_v<T, Temporary> || std::is_same_v<T, Retain> ||
                             std::is_same_v<T, ErrorCheck> || std::is_same_v<T, TraitIs> ||
                             std::is_same_v<T, TraitUnbox> || std::is_same_v<T, ClassIs>) {
          fn(p.value);
        } else if constexpr (std::is_same_v<T, EnumMake>) {
          for (auto& e : p.payloads) {
            fn(e);
          }
        } else if constexpr (std::is_same_v<T, TupleMake>) {
          for (auto& e : p.elements) {
            fn(e);
          }
        } else if constexpr (std::is_same_v<T, ClosureMake>) {
          for (auto& e : p.captures) {
            fn(e);
          }
        } else if constexpr (std::is_same_v<T, CallDirect>) {
          if (p.environment != INVALID_ID) {
            fn(p.environment);
          }
          for (auto& a : p.args) {
            fn(a);
          }
        } else if constexpr (std::is_same_v<T, CallExtern> || std::is_same_v<T, CallIntrinsic>) {
          for (auto& a : p.args) {
            fn(a);
          }
        } else if constexpr (std::is_same_v<T, CallVirtual> || std::is_same_v<T, CallTrait> ||
                             std::is_same_v<T, AwaitOp>) {
          fn(p.receiver);
          for (auto& a : p.args) {
            fn(a);
          }
        } else if constexpr (std::is_same_v<T, CallClosure>) {
          fn(p.callee);
          for (auto& a : p.args) {
            fn(a);
          }
        } else if constexpr (std::is_same_v<T, BlockExpr>) {
          if (p.tail != INVALID_ID) {
            fn(p.tail);
          }
        }
      },
      expr.payload);
}

/// Visit every child ExprId and BlockId directly referenced by \p stmt.
template <typename StmtRef, typename ExprFn, typename BlockFn>
auto forEachStmtChild(StmtRef& stmt, ExprFn&& onExpr, BlockFn&& onBlock) -> void {
  std::visit(
      [&](auto& p) {
        using T = std::decay_t<decltype(p)>;
        if constexpr (std::is_same_v<T, AssignStmt>) {
          if ((p.target.kind == PlaceKind::Field || p.target.kind == PlaceKind::Deref) &&
              p.target.base != INVALID_ID) {
            onExpr(p.target.base);
          }
          onExpr(p.value);
        } else if constexpr (std::is_same_v<T, ExprStmt>) {
          onExpr(p.value);
        } else if constexpr (std::is_same_v<T, IfStmt>) {
          onExpr(p.cond);
          onBlock(p.thenBlock);
          if (p.elseBlock != INVALID_ID) {
            onBlock(p.elseBlock);
          }
        } else if constexpr (std::is_same_v<T, WhileStmt>) {
          onExpr(p.cond);
          onBlock(p.body);
        } else if constexpr (std::is_same_v<T, SwitchStmt>) {
          onExpr(p.scrutinee);
          for (auto& c : p.cases) {
            onBlock(c.body);
          }
          if (p.defaultBlock != INVALID_ID) {
            onBlock(p.defaultBlock);
          }
        } else if constexpr (std::is_same_v<T, ReturnStmt>) {
          if (p.value != INVALID_ID) {
            onExpr(p.value);
          }
        } else if constexpr (std::is_same_v<T, RetainStmt>) {
          onExpr(p.value);
        } else if constexpr (std::is_same_v<T, CoroBeginStmt>) {
          onExpr(p.task);
        } else if constexpr (std::is_same_v<T, CoroSuspendStmt>) {
          onExpr(p.registered);
        } else if constexpr (std::is_same_v<T, CoroFinishStmt>) {
          onExpr(p.wake);
        } else if constexpr (std::is_same_v<T, ProgramEndStmt>) {
          onExpr(p.exitCode);
        } else if constexpr (std::is_same_v<T, ReleaseStmt>) {
          if (p.value != INVALID_ID) {
            onExpr(p.value);
          }
        } else if constexpr (std::is_same_v<T, ThrowStmt>) {
          onExpr(p.error);
        } else if constexpr (std::is_same_v<T, TryStmt>) {
          onBlock(p.body);
          onBlock(p.handler);
        }
      },
      stmt.payload);
}

} // namespace lesma::ir
