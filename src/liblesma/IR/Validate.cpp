#include "liblesma/IR/IR.h"
#include "liblesma/IR/Traverse.h"

#include <fmt/format.h>

namespace lesma::ir {

auto validateProgram(const Program& program) -> std::vector<std::string> {
  std::vector<std::string> errors;
  for (FuncId fid = 0; fid < program.functions.size(); ++fid) {
    const Function& fn = program.functions[fid];
    if (!fn.hasBody()) {
      continue;
    }
    auto err = [&](const std::string& msg) {
      errors.push_back(fmt::format("fn {} (#{}): {}", fn.mangledName, fid, msg));
    };
    if (fn.entryBlock >= fn.blocks.size()) {
      err("entryBlock out of range");
      continue;
    }
    if (fn.paramCount > fn.locals.size()) {
      err("paramCount exceeds locals.size()");
    }
    auto checkExprId = [&](ExprId eid) {
      if (eid >= fn.exprs.size()) {
        err(fmt::format("invalid ExprId {}", eid));
      }
    };
    auto checkBlockId = [&](BlockId bid) {
      if (bid >= fn.blocks.size()) {
        err(fmt::format("invalid BlockId {}", bid));
      }
    };
    auto checkLocalId = [&](ExprId eid, LocalId lid) {
      if (lid >= fn.locals.size()) {
        err(fmt::format("expr #{} references invalid LocalId {}", eid, lid));
      }
    };
    for (ExprId eid = 0; eid < fn.exprs.size(); ++eid) {
      const Expr& expr = fn.exprs[eid];
      if (expr.type == nullptr) {
        err(fmt::format("expr #{} has null type", eid));
      }
      forEachChildExpr(expr, checkExprId);
      if (const auto* local = std::get_if<LocalRef>(&expr.payload)) {
        checkLocalId(eid, local->id);
      } else if (const auto* taken = std::get_if<TakeLocal>(&expr.payload)) {
        checkLocalId(eid, taken->id);
      } else if (const auto* temporary = std::get_if<Temporary>(&expr.payload)) {
        checkLocalId(eid, temporary->slot);
      } else if (const auto* block = std::get_if<BlockExpr>(&expr.payload)) {
        checkBlockId(block->block);
      } else if (const auto* check = std::get_if<ErrorCheck>(&expr.payload)) {
        checkBlockId(check->onError);
      } else if (const auto* call = std::get_if<CallDirect>(&expr.payload)) {
        if (!program.functionByName.contains(call->callee)) {
          err(fmt::format("expr #{} calls unknown function {}", eid, call->callee));
        }
      }
    }
    for (BlockId bid = 0; bid < fn.blocks.size(); ++bid) {
      for (StmtId sid : fn.blocks[bid].stmts) {
        if (sid >= fn.stmts.size()) {
          err(fmt::format("block #{} references invalid StmtId {}", bid, sid));
          continue;
        }
        forEachStmtChild(fn.stmts[sid], checkExprId, checkBlockId);
      }
    }
  }
  return errors;
}

auto dumpProgram(const Program& program) -> std::string {
  std::string out;
  for (const Global& global : program.globals) {
    out += fmt::format("global {} : {}\n", global.mangledName,
                       global.type != nullptr ? global.type->toString() : "?");
  }
  for (const Function& fn : program.functions) {
    out += fmt::format("func {}({} params) -> {}{}\n", fn.mangledName, fn.paramCount,
                       fn.returnType != nullptr ? fn.returnType->toString() : "?",
                       fn.hasBody() ? "" : " [declared]");
  }
  return out;
}

} // namespace lesma::ir
