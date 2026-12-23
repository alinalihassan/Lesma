#include "liblesma/IR/ArcLower.h"

#include <algorithm>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <llvm/ADT/BitVector.h>
#include <llvm/ADT/ScopeExit.h>
#include <llvm/Support/SaveAndRestore.h>

#include "liblesma/IR/Effects.h"
#include "liblesma/IR/Traverse.h"
#include "liblesma/Symbol/TypeUtils.h"

namespace lesma::ir {

namespace {

/// Makes one function's reference counting explicit.
///
/// A value of a counted type is *owned* (the expression holds a count: a call's result, a new
/// object) or *borrowed* (it reads a count something else holds: a variable, a field). What uses
/// a value either *takes* it (a store, a `return`, an element of a tuple: an owned value moves
/// in, a borrowed one is retained first) or *borrows* it (an argument, an operand, a discarded
/// result: a borrowed value is used as it is, an owned one is kept in a temporary slot that is
/// released when the statement ends). The slot is null whenever its statement did not make the
/// value, so a temporary inside the right side of `and` costs nothing when that side does not
/// run, and nothing is evaluated out of order.
class FunctionArcLowerer {
public:
  FunctionArcLowerer(const Program& program, Function& fn)
      : program(program), fn(fn), globals(program.globals) {}

  auto run() -> void {
    if (!fn.hasBody()) {
      return;
    }
    findReassignedParameters();
    findBorrowedLocals();
    findLastUseMoves();
    lowerBlock(fn.entryBlock, false, /*isFunctionBody=*/true);
  }

private:
  enum class Use : std::uint8_t {
    Take,     // the value is stored or returned
    Borrow,   // the value is read, then not needed
    Argument, // read by a call, which may run code that drops what the value was read from
  };

  struct Scope {
    std::vector<LocalId> locals;
    bool isLoopBody = false;
    /// The body of a `TryStmt`: a throw inside leaves the scopes up to this one.
    bool isTryBody = false;
  };

  const Program& program;
  Function& fn;
  const std::vector<Global>& globals;
  std::vector<Scope> scopes;
  /// The temporaries of the statement being lowered.
  std::vector<LocalId>* temporaries = nullptr;
  /// The temporaries of every statement (and condition) around the one being lowered, outermost
  /// first: those already made when control leaves in the middle of them (a `return` in a
  /// `match` arm, an error) are released there.
  std::vector<std::vector<LocalId>*> temporaryLevels;
  /// For each `TryStmt` whose body is being lowered: how many of \c temporaryLevels are outside
  /// it.
  std::vector<std::size_t> tryLevels;
  /// While the body of a `TryStmt` is analyzed for moves: what is live where its handler starts,
  /// which every throw in the body may go to.
  const llvm::BitVector* throwLive = nullptr;
  std::unordered_set<LocalId> reassignedParameters;
  /// Immutable locals proven to safely borrow an existing reference for their entire lifetime
  /// (no retain on init, no release on scope exit).
  std::unordered_set<LocalId> borrowedLocals;
  /// Locals a borrowed one reads from: they keep their value until their scope ends.
  std::unordered_set<LocalId> lentLocals;
  /// `LocalRef` expressions proven to be the last read of a movable managed local (single read
  /// in their statement, dead on all paths afterward), eligible to become `TakeLocal` at a
  /// `Use::Take` site.
  std::unordered_set<ExprId> lastUseRefs;
  std::uint32_t slotCount = 0;

  /// A string that is part of the program or of the runtime, not made: nothing holds it.
  static auto isStaticString(const ExprPayload& payload) -> bool {
    const auto* intrinsic = std::get_if<CallIntrinsic>(&payload);
    return std::holds_alternative<ConstStr>(payload) ||
           (intrinsic != nullptr && intrinsic->id == IntrinsicId::StrOfByte);
  }

  auto isManaged(LocalId id) const -> bool {
    return (fn.locals[id].isBoxed || isArcManagedType(fn.locals[id].type)) &&
           !borrowedLocals.contains(id);
  }

  /// A parameter borrows its argument, unless the function assigns it: then it is a variable
  /// that starts as a copy of the argument.
  auto findReassignedParameters() -> void {
    if (fn.isCoroutine) {
      // An async function outlives the call that started it: it keeps what it was given.
      for (LocalId param = 0; param < fn.paramCount; ++param) {
        if (!fn.locals[param].isBoxed && isArcManagedType(fn.locals[param].type)) {
          reassignedParameters.insert(param);
        }
      }
    }
    for (const Stmt& stmt : fn.stmts) {
      const auto* assign = std::get_if<AssignStmt>(&stmt.payload);
      if (assign != nullptr && assign->target.kind == PlaceKind::Local && !assign->isInit &&
          fn.locals[assign->target.local].isParam && !fn.locals[assign->target.local].isBoxed &&
          isArcManagedType(fn.locals[assign->target.local].type)) {
        reassignedParameters.insert(assign->target.local);
      }
    }
  }

  /// For each local, the block that declares it (INVALID_ID for a parameter), and for each block
  /// the one around it: what \c outlives asks.
  std::vector<BlockId> declaringBlock;
  std::vector<BlockId> blockAround;

  auto findScopes() -> void {
    declaringBlock.assign(fn.locals.size(), INVALID_ID);
    blockAround.assign(fn.blocks.size(), INVALID_ID);
    auto visitBlock = [&](auto&& self, BlockId block, BlockId around) -> void {
      blockAround[block] = around;
      for (LocalId local : fn.blocks[block].declaredLocals) {
        declaringBlock[local] = block;
      }
      auto visitExpr = [&](auto&& selfExpr, ExprId id) -> void {
        if (id == INVALID_ID) {
          return;
        }
        if (const auto* inner = std::get_if<BlockExpr>(&fn.exprs[id].payload)) {
          self(self, inner->block, block);
        } else if (const auto* check = std::get_if<ErrorCheck>(&fn.exprs[id].payload)) {
          self(self, check->onError, block);
        }
        forEachChildExpr(fn.exprs[id], [&](ExprId child) { selfExpr(selfExpr, child); });
      };
      for (StmtId sid : fn.blocks[block].stmts) {
        forEachStmtChild(
            fn.stmts[sid], [&](ExprId child) { visitExpr(visitExpr, child); },
            [&](BlockId child) {
              if (child != INVALID_ID) {
                self(self, child, block);
              }
            });
      }
    };
    visitBlock(visitBlock, fn.entryBlock, INVALID_ID);
  }

  /// Whether \p holder is released no earlier than \p borrower's scope ends: its block is the
  /// borrower's or around it.
  auto outlives(LocalId holder, LocalId borrower) const -> bool {
    if (fn.locals[holder].isParam) {
      return true;
    }
    BlockId const declared = declaringBlock[holder];
    if (declared == INVALID_ID) {
      return false;
    }
    for (BlockId at = declaringBlock[borrower]; at != INVALID_ID; at = blockAround[at]) {
      if (at == declared) {
        return true;
      }
    }
    return false;
  }

  /// Find locals initialized once from a borrowed expression whose source storage cannot be
  /// modified or dropped while the local is live: they need neither retain on init nor release on
  /// scope exit (e.g. `let l = self.left` in quiet traversals, what a `match` arm binds, or
  /// `__awaited = channelParam` in coroutines whose parameters are retained for the frame's
  /// lifetime and never reassigned). The source is a parameter or another local that holds one
  /// value for its whole life, which then is not moved out of (\c lentLocals).
  auto findBorrowedLocals() -> void {
    findScopes();
    std::vector<bool> mutated(fn.locals.size(), false);
    std::vector<std::uint32_t> initCount(fn.locals.size(), 0U);
    std::vector<ExprId> initExpr(fn.locals.size(), INVALID_ID);
    for (const Stmt& stmt : fn.stmts) {
      if (const auto* assign = std::get_if<AssignStmt>(&stmt.payload)) {
        if (assign->target.kind == PlaceKind::Local) {
          LocalId const lid = assign->target.local;
          if (assign->isInit) {
            ++initCount[lid];
            initExpr[lid] = assign->value;
          } else {
            mutated[lid] = true;
          }
        }
      }
    }
    for (const Expr& expr : fn.exprs) {
      if (const auto* addr = std::get_if<AddrOfLocal>(&expr.payload)) {
        mutated[addr->id] = true;
      } else if (const auto* take = std::get_if<TakeLocal>(&expr.payload)) {
        mutated[take->id] = true;
      }
    }
    // Check if expr is a pure borrow chain rooted at a non-reassigned, non-boxed param or local
    // (or, inside a quiet function, through FieldGet/BufferGet from one or from a global). `root`
    // is the local it ends at, if that one holds the value itself.
    LocalId borrower = INVALID_ID;
    LocalId root = INVALID_ID;
    auto isBorrowedChain = [&](auto&& self, ExprId id) -> bool {
      if (id == INVALID_ID) {
        return false;
      }
      const ExprPayload& p = fn.exprs[id].payload;
      if (isStaticString(p)) {
        return true;
      }
      if (const auto* local = std::get_if<LocalRef>(&p)) {
        const Local& loc = fn.locals[local->id];
        if (loc.isBoxed || loc.isOwnedParam || loc.isCaptureEnvSlot || mutated[local->id] ||
            !outlives(local->id, borrower)) {
          return false;
        }
        if (!loc.isParam && !borrowedLocals.contains(local->id)) {
          if (initCount[local->id] != 1U) {
            return false;
          }
          root = local->id;
        }
        return true;
      }
      if (std::holds_alternative<GlobalRef>(p)) {
        return fn.isQuiet;
      }
      if (const auto* cast = std::get_if<Cast>(&p)) {
        return self(self, cast->value);
      }
      if (const auto* uext = std::get_if<UnionExtract>(&p)) {
        return self(self, uext->value);
      }
      if (const auto* uwrap = std::get_if<UnionWrap>(&p)) {
        return self(self, uwrap->value);
      }
      // Parts of the value itself, not of storage something could write.
      if (const auto* payload = std::get_if<EnumPayload>(&p)) {
        return self(self, payload->value);
      }
      if (const auto* tg = std::get_if<TupleGet>(&p)) {
        return self(self, tg->tuple);
      }
      if (!fn.isQuiet) {
        return false;
      }
      if (const auto* fg = std::get_if<FieldGet>(&p)) {
        return self(self, fg->object);
      }
      if (const auto* ci = std::get_if<CallIntrinsic>(&p)) {
        if ((ci->id == IntrinsicId::BufferGet || ci->id == IntrinsicId::BufferGetUnchecked) &&
            !ci->args.empty()) {
          return self(self, ci->args[0]);
        }
      }
      return false;
    };

    bool changed = true;
    while (changed) {
      changed = false;
      for (LocalId lid = fn.paramCount; lid < fn.locals.size(); ++lid) {
        if (borrowedLocals.contains(lid)) {
          continue;
        }
        const Local& loc = fn.locals[lid];
        if (loc.isBoxed || loc.isCaptureEnvSlot || !isArcManagedType(loc.type)) {
          continue;
        }
        if (mutated[lid] || initCount[lid] != 1U) {
          continue;
        }
        borrower = lid;
        root = INVALID_ID;
        if (!lentLocals.contains(lid) && isBorrowedChain(isBorrowedChain, initExpr[lid])) {
          borrowedLocals.insert(lid);
          if (root != INVALID_ID) {
            lentLocals.insert(root);
          }
          changed = true;
        }
      }
    }
  }

  /// Backward liveness over the structured IR to mark single-use dead-after `LocalRef`s of
  /// movable non-parameter locals so `use(..., Use::Take)` moves them instead of retaining.
  auto findLastUseMoves() -> void {
    std::size_t const numLocals = fn.locals.size();
    if (numLocals <= fn.paramCount) {
      return;
    }
    std::vector<bool> movable(numLocals, false);
    bool anyMovable = false;
    for (LocalId id = fn.paramCount; id < numLocals; ++id) {
      const Local& loc = fn.locals[id];
      if (!loc.isBoxed && !loc.isCaptureEnvSlot && isArcManagedType(loc.type) &&
          !borrowedLocals.contains(id) && !lentLocals.contains(id)) {
        movable[id] = true;
        anyMovable = true;
      }
    }
    if (!anyMovable) {
      return;
    }
    for (const Expr& expr : fn.exprs) {
      if (const auto* addr = std::get_if<AddrOfLocal>(&expr.payload)) {
        movable[addr->id] = false;
      }
    }

    auto hasBlockExpr = [&](auto&& self, ExprId eid) -> bool {
      if (eid == INVALID_ID) {
        return false;
      }
      if (std::holds_alternative<BlockExpr>(fn.exprs[eid].payload) ||
          std::holds_alternative<ErrorCheck>(fn.exprs[eid].payload)) {
        return true;
      }
      bool found = false;
      forEachChildExpr(fn.exprs[eid], [&](ExprId child) {
        if (!found && self(self, child)) {
          found = true;
        }
      });
      return found;
    };

    auto countReads = [&](auto&& self, ExprId eid,
                          std::unordered_map<LocalId, std::uint32_t>& counts) -> void {
      if (eid == INVALID_ID) {
        return;
      }
      const ExprPayload& p = fn.exprs[eid].payload;
      if (const auto* ref = std::get_if<LocalRef>(&p)) {
        ++counts[ref->id];
        return;
      }
      if (const auto* take = std::get_if<TakeLocal>(&p)) {
        ++counts[take->id];
        return;
      }
      if (const auto* be = std::get_if<BlockExpr>(&p)) {
        auto walkBlock = [&](auto&& selfBlk, BlockId bid) -> void {
          if (bid == INVALID_ID) {
            return;
          }
          for (StmtId sid : fn.blocks[bid].stmts) {
            std::visit(
                [&](const auto& sp) {
                  using T = std::decay_t<decltype(sp)>;
                  if constexpr (std::is_same_v<T, AssignStmt>) {
                    self(self, sp.target.base, counts);
                    self(self, sp.value, counts);
                  } else if constexpr (std::is_same_v<T, ExprStmt>) {
                    self(self, sp.value, counts);
                  } else if constexpr (std::is_same_v<T, ReturnStmt>) {
                    self(self, sp.value, counts);
                  } else if constexpr (std::is_same_v<T, IfStmt>) {
                    self(self, sp.cond, counts);
                    selfBlk(selfBlk, sp.thenBlock);
                    selfBlk(selfBlk, sp.elseBlock);
                  } else if constexpr (std::is_same_v<T, WhileStmt>) {
                    self(self, sp.cond, counts);
                    selfBlk(selfBlk, sp.body);
                  } else if constexpr (std::is_same_v<T, SwitchStmt>) {
                    self(self, sp.scrutinee, counts);
                    for (const SwitchCase& arm : sp.cases) {
                      selfBlk(selfBlk, arm.body);
                    }
                    selfBlk(selfBlk, sp.defaultBlock);
                  } else if constexpr (std::is_same_v<T, CoroBeginStmt>) {
                    self(self, sp.task, counts);
                  } else if constexpr (std::is_same_v<T, CoroSuspendStmt>) {
                    self(self, sp.registered, counts);
                  } else if constexpr (std::is_same_v<T, CoroFinishStmt>) {
                    self(self, sp.wake, counts);
                  } else if constexpr (std::is_same_v<T, ThrowStmt>) {
                    self(self, sp.error, counts);
                  } else if constexpr (std::is_same_v<T, TryStmt>) {
                    selfBlk(selfBlk, sp.body);
                    selfBlk(selfBlk, sp.handler);
                  }
                },
                fn.stmts[sid].payload);
          }
        };
        walkBlock(walkBlock, be->block);
        self(self, be->tail, counts);
        return;
      }
      forEachChildExpr(fn.exprs[eid], [&](ExprId child) { self(self, child, counts); });
    };

    auto recordExpr = [&](auto&& self, ExprId eid, const llvm::BitVector& liveAfter,
                          const std::unordered_map<LocalId, std::uint32_t>& counts) -> void {
      if (eid == INVALID_ID) {
        return;
      }
      const ExprPayload& p = fn.exprs[eid].payload;
      if (std::holds_alternative<BlockExpr>(p)) {
        return; // Nested block statements are handled when analyzeBlock visits them.
      }
      if (const auto* ref = std::get_if<LocalRef>(&p)) {
        if (movable[ref->id] && !liveAfter.test(ref->id)) {
          if (auto it = counts.find(ref->id); it != counts.end() && it->second == 1U) {
            lastUseRefs.insert(eid);
          }
        }
        return;
      }
      forEachChildExpr(fn.exprs[eid], [&](ExprId child) { self(self, child, liveAfter, counts); });
    };

    auto analyzeExpr = [&](auto&& selfExpr, auto&& selfBlk, ExprId eid, llvm::BitVector& live,
                           const llvm::BitVector& breakLive, const llvm::BitVector& continueLive,
                           bool record) -> void {
      if (eid == INVALID_ID) {
        return;
      }
      const ExprPayload& p = fn.exprs[eid].payload;
      if (const auto* ref = std::get_if<LocalRef>(&p)) {
        live.set(ref->id);
        return;
      }
      if (const auto* take = std::get_if<TakeLocal>(&p)) {
        live.set(take->id);
        return;
      }
      if (const auto* check = std::get_if<ErrorCheck>(&p)) {
        // After the call, control may go to the handler instead: what it reads is live here.
        if (throwLive != nullptr) {
          live |= *throwLive;
        }
        selfExpr(selfExpr, selfBlk, check->value, live, breakLive, continueLive, record);
        return;
      }
      if (const auto* sc = std::get_if<ShortCircuit>(&p)) {
        llvm::BitVector rhsLive = live;
        selfExpr(selfExpr, selfBlk, sc->rhs, rhsLive, breakLive, continueLive, record);
        live |= rhsLive;
        selfExpr(selfExpr, selfBlk, sc->lhs, live, breakLive, continueLive, record);
        return;
      }
      if (const auto* be = std::get_if<BlockExpr>(&p)) {
        selfExpr(selfExpr, selfBlk, be->tail, live, breakLive, continueLive, record);
        selfBlk(selfBlk, selfExpr, be->block, live, breakLive, continueLive, record);
        return;
      }
      llvm::SmallVector<ExprId, 8> children;
      forEachChildExpr(fn.exprs[eid], [&](ExprId child) { children.push_back(child); });
      // Any sibling without a BlockExpr may produce a borrowed value held across a sibling
      // BlockExpr in the same expression (e.g. `f(x, [x])`), so pin its reads before walking
      // BlockExpr children; then walk children in reverse evaluation order.
      bool anyBlockChild = false;
      for (ExprId child : children) {
        if (hasBlockExpr(hasBlockExpr, child)) {
          anyBlockChild = true;
          break;
        }
      }
      if (anyBlockChild) {
        for (ExprId child : children) {
          if (!hasBlockExpr(hasBlockExpr, child)) {
            selfExpr(selfExpr, selfBlk, child, live, breakLive, continueLive, /*record=*/false);
          }
        }
      }
      for (std::size_t i = children.size(); i-- > 0U;) {
        selfExpr(selfExpr, selfBlk, children[i], live, breakLive, continueLive, record);
      }
    };

    auto analyzeBlock = [&](auto&& selfBlk, auto&& selfExpr, BlockId bid, llvm::BitVector& live,
                            const llvm::BitVector& breakLive, const llvm::BitVector& continueLive,
                            bool record) -> void {
      if (bid == INVALID_ID) {
        return;
      }
      const auto& stmts = fn.blocks[bid].stmts;
      for (std::size_t i = stmts.size(); i-- > 0U;) {
        const StmtPayload& sp = fn.stmts[stmts[i]].payload;
        if (const auto* assign = std::get_if<AssignStmt>(&sp)) {
          if (assign->target.kind == PlaceKind::Local && assign->target.base == INVALID_ID &&
              !hasBlockExpr(hasBlockExpr, assign->value)) {
            live.reset(assign->target.local);
          }
          if (record) {
            std::unordered_map<LocalId, std::uint32_t> counts;
            countReads(countReads, assign->target.base, counts);
            countReads(countReads, assign->value, counts);
            recordExpr(recordExpr, assign->value, live, counts);
          }
          if (assign->target.base != INVALID_ID && !hasBlockExpr(hasBlockExpr, assign->target.base) &&
              hasBlockExpr(hasBlockExpr, assign->value)) {
            selfExpr(selfExpr, selfBlk, assign->target.base, live, breakLive, continueLive,
                     /*record=*/false);
          }
          selfExpr(selfExpr, selfBlk, assign->value, live, breakLive, continueLive, record);
          selfExpr(selfExpr, selfBlk, assign->target.base, live, breakLive, continueLive, record);
        } else if (const auto* expr = std::get_if<ExprStmt>(&sp)) {
          if (record) {
            std::unordered_map<LocalId, std::uint32_t> counts;
            countReads(countReads, expr->value, counts);
            recordExpr(recordExpr, expr->value, live, counts);
          }
          selfExpr(selfExpr, selfBlk, expr->value, live, breakLive, continueLive, record);
        } else if (const auto* ret = std::get_if<ReturnStmt>(&sp)) {
          live.reset();
          if (ret->value != INVALID_ID) {
            if (record) {
              std::unordered_map<LocalId, std::uint32_t> counts;
              countReads(countReads, ret->value, counts);
              recordExpr(recordExpr, ret->value, live, counts);
            }
            selfExpr(selfExpr, selfBlk, ret->value, live, breakLive, continueLive, record);
          }
        } else if (std::holds_alternative<TrapStmt>(sp) ||
                   std::holds_alternative<ProgramEndStmt>(sp)) {
          live.reset();
        } else if (const auto* thrown = std::get_if<ThrowStmt>(&sp)) {
          if (throwLive != nullptr) {
            live = *throwLive;
          } else {
            live.reset();
          }
          if (record) {
            std::unordered_map<LocalId, std::uint32_t> counts;
            countReads(countReads, thrown->error, counts);
            recordExpr(recordExpr, thrown->error, live, counts);
          }
          selfExpr(selfExpr, selfBlk, thrown->error, live, breakLive, continueLive, record);
        } else if (const auto* attempt = std::get_if<TryStmt>(&sp)) {
          llvm::BitVector handlerLive = live;
          selfBlk(selfBlk, selfExpr, attempt->handler, handlerLive, breakLive, continueLive,
                  record);
          llvm::BitVector bodyLive = live;
          {
            llvm::SaveAndRestore<const llvm::BitVector*> const toHandler(throwLive, &handlerLive);
            selfBlk(selfBlk, selfExpr, attempt->body, bodyLive, breakLive, continueLive, record);
          }
          live = std::move(bodyLive);
          live |= handlerLive;
        } else if (const auto* finish = std::get_if<CoroFinishStmt>(&sp)) {
          live.reset();
          selfExpr(selfExpr, selfBlk, finish->wake, live, breakLive, continueLive, record);
        } else if (const auto* begin = std::get_if<CoroBeginStmt>(&sp)) {
          if (record) {
            std::unordered_map<LocalId, std::uint32_t> counts;
            countReads(countReads, begin->task, counts);
            recordExpr(recordExpr, begin->task, live, counts);
          }
          selfExpr(selfExpr, selfBlk, begin->task, live, breakLive, continueLive, record);
        } else if (const auto* suspend = std::get_if<CoroSuspendStmt>(&sp)) {
          selfExpr(selfExpr, selfBlk, suspend->registered, live, breakLive, continueLive, record);
        } else if (std::holds_alternative<BreakStmt>(sp)) {
          live = breakLive;
        } else if (std::holds_alternative<ContinueStmt>(sp)) {
          live = continueLive;
        } else if (const auto* branch = std::get_if<IfStmt>(&sp)) {
          llvm::BitVector thenLive = live;
          selfBlk(selfBlk, selfExpr, branch->thenBlock, thenLive, breakLive, continueLive, record);
          llvm::BitVector elseLive = live;
          if (branch->elseBlock != INVALID_ID) {
            selfBlk(selfBlk, selfExpr, branch->elseBlock, elseLive, breakLive, continueLive,
                    record);
          }
          live = std::move(thenLive);
          live |= elseLive;
          selfExpr(selfExpr, selfBlk, branch->cond, live, breakLive, continueLive, record);
        } else if (const auto* sw = std::get_if<SwitchStmt>(&sp)) {
          llvm::BitVector merged(numLocals, false);
          for (const SwitchCase& arm : sw->cases) {
            llvm::BitVector armLive = live;
            selfBlk(selfBlk, selfExpr, arm.body, armLive, breakLive, continueLive, record);
            merged |= armLive;
          }
          if (sw->defaultBlock != INVALID_ID) {
            llvm::BitVector defLive = live;
            selfBlk(selfBlk, selfExpr, sw->defaultBlock, defLive, breakLive, continueLive, record);
            merged |= defLive;
          } else {
            merged |= live;
          }
          live = std::move(merged);
          selfExpr(selfExpr, selfBlk, sw->scrutinee, live, breakLive, continueLive, record);
        } else if (const auto* loop = std::get_if<WhileStmt>(&sp)) {
          llvm::BitVector const afterLoop = live;
          llvm::BitVector beforeCond = afterLoop;
          for (;;) {
            llvm::BitVector bodyIn = beforeCond;
            selfBlk(selfBlk, selfExpr, loop->body, bodyIn, afterLoop, beforeCond, /*record=*/false);
            llvm::BitVector nextBeforeCond = bodyIn;
            nextBeforeCond |= afterLoop;
            selfExpr(selfExpr, selfBlk, loop->cond, nextBeforeCond, afterLoop, beforeCond,
                     /*record=*/false);
            if (nextBeforeCond == beforeCond) {
              break;
            }
            beforeCond = std::move(nextBeforeCond);
          }
          if (record) {
            llvm::BitVector bodyIn = beforeCond;
            selfBlk(selfBlk, selfExpr, loop->body, bodyIn, afterLoop, beforeCond, /*record=*/true);
            llvm::BitVector condIn = bodyIn;
            condIn |= afterLoop;
            selfExpr(selfExpr, selfBlk, loop->cond, condIn, afterLoop, beforeCond, /*record=*/true);
          }
          live = std::move(beforeCond);
        }
      }
    };

    llvm::BitVector empty(numLocals, false);
    llvm::BitVector live(numLocals, false);
    analyzeBlock(analyzeBlock, analyzeExpr, fn.entryBlock, live, empty, empty, /*record=*/true);
  }

  auto addStmt(std::vector<StmtId>& out, llvm::SMRange span, StmtPayload payload) -> void {
    out.push_back(fn.addStmt(Stmt{.span = span, .payload = std::move(payload)}));
  }

  auto addExpr(Type* type, llvm::SMRange span, Ownership ownership, ExprPayload payload) -> ExprId {
    return fn.addExpr(
        Expr{.type = type, .span = span, .ownership = ownership, .payload = std::move(payload)});
  }

  auto releaseLocal(std::vector<StmtId>& out, LocalId id, llvm::SMRange span,
                    bool clearSlot = true) -> void {
    addStmt(out, span,
            ReleaseStmt{.local = id, .value = INVALID_ID, .type = fn.locals[id].type,
                        .clearSlot = clearSlot});
  }

  auto releaseScope(std::vector<StmtId>& out, const Scope& scope, llvm::SMRange span) -> void {
    for (auto it = scope.locals.rbegin(); it != scope.locals.rend(); ++it) {
      releaseLocal(out, *it, span);
    }
  }

  auto newSlot(Type* type, llvm::SMRange span, const char* purpose) -> LocalId {
    return fn.addLocal(Local{
        .name = std::string("__arc_") + purpose + std::to_string(slotCount++),
        .type = type,
        .span = span,
        .isMutable = true,
        .isClosurePair = type != nullptr && type->is(BaseType::TY_FUNCTION),
    });
  }

  // ── Expressions ────────────────────────────────────────────────────────────

  /// A borrowed value that stays valid whatever a call does: a plain local or parameter (only
  /// this function assigns it), a temporary, or a zero-cost view over one.
  auto isStableBorrow(ExprId id) const -> bool {
    const ExprPayload& payload = fn.exprs[id].payload;
    if (const auto* local = std::get_if<LocalRef>(&payload)) {
      return !fn.locals[local->id].isBoxed;
    }
    if (const auto* cast = std::get_if<Cast>(&payload)) {
      return isStableBorrow(cast->value);
    }
    if (const auto* uwrap = std::get_if<UnionWrap>(&payload)) {
      return isStableBorrow(uwrap->value);
    }
    if (const auto* uext = std::get_if<UnionExtract>(&payload)) {
      return isStableBorrow(uext->value);
    }
    if (const auto* tb = std::get_if<TraitBox>(&payload)) {
      return isStableBorrow(tb->object);
    }
    // The closure being run is held by whoever called it.
    return std::holds_alternative<Temporary>(payload) ||
           std::holds_alternative<SelfClosure>(payload);
  }

  /// If \p id (possibly through pure type views) is a `LocalRef` marked as a last-use move,
  /// convert it into `TakeLocal` so the value moves instead of being retained and later released.
  auto tryConvertLastUseMove(ExprId id) -> void {
    ExprId cur = id;
    while (cur != INVALID_ID && isArcManagedType(fn.exprs[cur].type)) {
      ExprPayload& payload = fn.exprs[cur].payload;
      if (const auto* local = std::get_if<LocalRef>(&payload)) {
        if (lastUseRefs.contains(cur) && isScopeLocal(local->id) && !fn.locals[local->id].isBoxed) {
          payload = TakeLocal{local->id};
        }
        return;
      }
      if (const auto* cast = std::get_if<Cast>(&payload)) {
        cur = cast->value;
      } else if (const auto* uwrap = std::get_if<UnionWrap>(&payload)) {
        cur = uwrap->value;
      } else if (const auto* uext = std::get_if<UnionExtract>(&payload)) {
        cur = uext->value;
      } else if (const auto* tb = std::get_if<TraitBox>(&payload)) {
        cur = tb->object;
      } else {
        return;
      }
    }
  }

  /// Lowers the expression \p id for a use of kind \p how; returns the expression to use.
  auto use(ExprId id, Use how) -> ExprId {
    if (how == Use::Take) {
      tryConvertLastUseMove(id);
    }
    Ownership const ownership = lower(id);
    if (ownership == Ownership::None) {
      return id;
    }
    Type* const type = fn.exprs[id].type;
    llvm::SMRange const span = fn.exprs[id].span;
    if (how == Use::Take) {
      return ownership == Ownership::Borrowed
                 ? addExpr(type, span, Ownership::Owned, Retain{id})
                 : id;
    }
    bool const hold = how == Use::Argument && ownership == Ownership::Borrowed && !isStableBorrow(id);
    if (ownership == Ownership::Owned || hold) {
      LocalId const slot = newSlot(type, span, "tmp");
      temporaries->push_back(slot);
      return addExpr(type, span, Ownership::Borrowed,
                     Temporary{.slot = slot, .value = id, .retain = hold});
    }
    return id;
  }

  static auto intrinsicResultIsOwned(IntrinsicId id) -> bool {
    switch (id) {
    case IntrinsicId::BufferNew:
    case IntrinsicId::BufferZeroed:
    case IntrinsicId::BufferCopy:
    case IntrinsicId::BufferTakeUnchecked:
    case IntrinsicId::StrRtJoin:
    case IntrinsicId::StrRtConcat:
    case IntrinsicId::StrRtNew:
    case IntrinsicId::StrRtToLower:
    case IntrinsicId::StrRtToUpper:
    case IntrinsicId::RegexRtReplace:
    case IntrinsicId::ErrorTake:
      return true;
    default:
      return false;
    }
  }

  /// The argument of a buffer intrinsic that the buffer keeps.
  static auto intrinsicStoresArgument(IntrinsicId id) -> std::optional<std::size_t> {
    switch (id) {
    case IntrinsicId::DestroyUnbuilt:
      return 0U;
    case IntrinsicId::BufferPush:
      return 1U;
    case IntrinsicId::BufferSet:
    case IntrinsicId::BufferSetUnchecked:
    case IntrinsicId::BufferInitUnchecked:
      return 2U;
    default:
      return std::nullopt;
    }
  }

  /// Lowers the operands of \p id and says how the expression holds its value.
  auto lower(ExprId id) -> Ownership {
    // The payload is copied: lowering operands adds expressions, which moves the others.
    ExprPayload payload = fn.exprs[id].payload;
    bool const managed = isArcManagedType(fn.exprs[id].type);
    Ownership ownership = managed ? Ownership::Borrowed : Ownership::None;
    auto owned = [&] { ownership = managed ? Ownership::Owned : Ownership::None; };
    std::visit(
        [&](auto& p) {
          using T = std::decay_t<decltype(p)>;
          if constexpr (std::is_same_v<T, AllocClass> || std::is_same_v<T, TakeLocal> ||
                        std::is_same_v<T, Retain>) {
            owned();
          } else if constexpr (std::is_same_v<T, LocalRef>) {
            if (fn.locals[p.id].isOwnedParam) {
              owned();
            }
          } else if constexpr (std::is_same_v<T, FuncRef> || std::is_same_v<T, ConstNull> ||
                               std::is_same_v<T, ConstStr>) {
            // No environment, no object, or a static one (a literal): nothing to count.
            ownership = Ownership::None;
          } else if constexpr (std::is_same_v<T, FieldGet> || std::is_same_v<T, AddrOfField>) {
            p.object = use(p.object, Use::Borrow);
          } else if constexpr (std::is_same_v<T, TupleGet>) {
            p.tuple = use(p.tuple, Use::Borrow);
          } else if constexpr (std::is_same_v<T, Deref>) {
            p.ptr = use(p.ptr, Use::Borrow);
          } else if constexpr (std::is_same_v<T, BinOp>) {
            p.lhs = use(p.lhs, Use::Borrow);
            p.rhs = use(p.rhs, Use::Borrow);
          } else if constexpr (std::is_same_v<T, ShortCircuit>) {
            // Release each side's temporaries immediately before branching or merging:
            // ShortCircuit always produces a scalar `bool`, so lhs temporaries never need to
            // stay live across rhs, and rhs temporaries never leak into the outer statement.
            p.lhs = lowerScopedBool(p.lhs);
            p.rhs = lowerScopedBool(p.rhs);
          } else if constexpr (std::is_same_v<T, UnaryOp>) {
            p.operand = use(p.operand, Use::Borrow);
          } else if constexpr (std::is_same_v<T, UnionTag> || std::is_same_v<T, EnumTag> ||
                               std::is_same_v<T, EnumPayload> || std::is_same_v<T, AnyIs> ||
                               std::is_same_v<T, AnyUnbox>) {
            p.value = use(p.value, Use::Borrow);
          } else if constexpr (std::is_same_v<T, AnyBox>) {
            // The value moves into a box of its own.
            p.value = use(p.value, Use::Take);
            owned();
          } else if constexpr (std::is_same_v<T, ErrorCheck>) {
            // Held as the call's result is; an error leaves through the block instead.
            Ownership const inner = lower(p.value);
            ownership = managed ? inner : Ownership::None;
            if (!managed && inner == Ownership::Owned) {
              p.value = holdTemporary(p.value);
            }
            lowerBlock(p.onError, false, false);
          } else if constexpr (std::is_same_v<T, TraitIs> || std::is_same_v<T, ClassIs>) {
            p.value = use(p.value, Use::Borrow);
          } else if constexpr (std::is_same_v<T, Cast> || std::is_same_v<T, UnionWrap> ||
                               std::is_same_v<T, UnionExtract> || std::is_same_v<T, TraitUnbox>) {
            // The same reference seen as another type: it is held the way the operand is.
            Ownership const inner = lower(p.value);
            ownership = managed ? (inner == Ownership::None ? Ownership::Borrowed : inner)
                                : Ownership::None;
            if (!managed && inner == Ownership::Owned) {
              p.value = holdTemporary(p.value);
            }
          } else if constexpr (std::is_same_v<T, TraitBox>) {
            Ownership const inner = lower(p.object);
            ownership = managed ? (inner == Ownership::None ? Ownership::Borrowed : inner)
                                : Ownership::None;
          } else if constexpr (std::is_same_v<T, EnumMake>) {
            if (takeEach(p.payloads)) {
              owned();
            }
          } else if constexpr (std::is_same_v<T, TupleMake>) {
            if (takeEach(p.elements)) {
              owned();
            }
          } else if constexpr (std::is_same_v<T, ClosureMake>) {
            for (ExprId& capture : p.captures) {
              // A shared variable is captured as its box, which the emitter retains.
              const auto* local = std::get_if<LocalRef>(&fn.exprs[capture].payload);
              if (local == nullptr || !fn.locals[local->id].isBoxed) {
                capture = use(capture, Use::Take);
              }
            }
            owned();
          } else if constexpr (std::is_same_v<T, CallDirect>) {
            const Function* calleeFn = nullptr;
            if (auto it = program.functionByName.find(p.callee);
                it != program.functionByName.end()) {
              calleeFn = &program.functions[it->second];
            }
            bool const quietCall = isQuietOperation(program, fn, id);
            // An argument can skip the Argument retain/release hold only when the call itself AND
            // every argument evaluated AFTER it are quiet (cannot mutate/drop what it reads).
            bool suffixQuiet = quietCall;
            llvm::SmallVector<bool, 8> argCanBorrow(p.args.size(), false);
            for (std::size_t i = p.args.size(); i-- > 0U;) {
              argCanBorrow[i] = suffixQuiet;
              suffixQuiet = suffixQuiet && isQuietExpression(program, fn, p.args[i]);
            }
            if (p.environment != INVALID_ID) {
              p.environment = use(p.environment, suffixQuiet ? Use::Borrow : Use::Argument);
            }
            for (std::size_t i = 0; i < p.args.size(); ++i) {
              bool const takesOwnership =
                  calleeFn != nullptr && i < calleeFn->paramCount &&
                  calleeFn->locals[i].isOwnedParam;
              p.args[i] = use(p.args[i], takesOwnership  ? Use::Take
                                         : argCanBorrow[i] ? Use::Borrow
                                                           : Use::Argument);
            }
            owned();
          } else if constexpr (std::is_same_v<T, CallExtern>) {
            bool suffixQuiet = isQuietOperation(program, fn, id);
            llvm::SmallVector<bool, 8> argCanBorrow(p.args.size(), false);
            for (std::size_t i = p.args.size(); i-- > 0U;) {
              argCanBorrow[i] = suffixQuiet;
              suffixQuiet = suffixQuiet && isQuietExpression(program, fn, p.args[i]);
            }
            for (std::size_t i = 0; i < p.args.size(); ++i) {
              p.args[i] = use(p.args[i], argCanBorrow[i] ? Use::Borrow : Use::Argument);
            }
            owned();
          } else if constexpr (std::is_same_v<T, CallVirtual>) {
            bool suffixQuiet = isQuietOperation(program, fn, id);
            llvm::SmallVector<bool, 8> argCanBorrow(p.args.size(), false);
            for (std::size_t i = p.args.size(); i-- > 0U;) {
              argCanBorrow[i] = suffixQuiet;
              suffixQuiet = suffixQuiet && isQuietExpression(program, fn, p.args[i]);
            }
            p.receiver = use(p.receiver, suffixQuiet ? Use::Borrow : Use::Argument);
            for (std::size_t i = 0; i < p.args.size(); ++i) {
              p.args[i] = use(p.args[i], argCanBorrow[i] ? Use::Borrow : Use::Argument);
            }
            owned();
          } else if constexpr (std::is_same_v<T, CallTrait> || std::is_same_v<T, AwaitOp>) {
            p.receiver = use(p.receiver, Use::Argument);
            for (ExprId& arg : p.args) {
              arg = use(arg, Use::Argument);
            }
            owned();
          } else if constexpr (std::is_same_v<T, CallClosure>) {
            p.callee = use(p.callee, Use::Argument);
            for (ExprId& arg : p.args) {
              arg = use(arg, Use::Argument);
            }
            owned();
          } else if constexpr (std::is_same_v<T, CallIntrinsic>) {
            auto const stored = intrinsicStoresArgument(p.id);
            for (std::size_t i = 0; i < p.args.size(); ++i) {
              p.args[i] = use(p.args[i], stored == i ? Use::Take : Use::Borrow);
            }
            if (intrinsicResultIsOwned(p.id)) {
              owned();
            } else if (p.id == IntrinsicId::StrOfByte) {
              ownership = Ownership::None; // a static object
            }
          } else if constexpr (std::is_same_v<T, FormatToStr>) {
            p.value = use(p.value, Use::Borrow);
            owned();
          } else if constexpr (std::is_same_v<T, BlockExpr>) {
            lowerBlock(p.block, false, false);
            if (p.tail != INVALID_ID) {
              Ownership const tail = lower(p.tail);
              ownership = managed ? tail : Ownership::None;
            }
          } else if constexpr (std::is_same_v<T, Temporary>) {
            // Already lowered.
          }
        },
        payload);
    fn.exprs[id].payload = std::move(payload);
    fn.exprs[id].ownership = ownership;
    return ownership;
  }

  /// Whether evaluating \p id may end in an error leaving it (a call that can throw, a `throw`).
  auto mayThrowOut(ExprId id) const -> bool {
    if (id == INVALID_ID) {
      return false;
    }
    const ExprPayload& payload = fn.exprs[id].payload;
    if (std::holds_alternative<ErrorCheck>(payload)) {
      return true;
    }
    bool found = false;
    if (const auto* block = std::get_if<BlockExpr>(&payload)) {
      found = blockMayThrowOut(block->block);
    }
    forEachChildExpr(fn.exprs[id], [&](ExprId child) { found = found || mayThrowOut(child); });
    return found;
  }

  auto blockMayThrowOut(BlockId block) const -> bool {
    for (StmtId sid : fn.blocks[block].stmts) {
      bool found = std::holds_alternative<ThrowStmt>(fn.stmts[sid].payload);
      forEachStmtChild(
          fn.stmts[sid], [&](ExprId child) { found = found || mayThrowOut(child); },
          [&](BlockId child) { found = found || blockMayThrowOut(child); });
      if (found) {
        return true;
      }
    }
    return false;
  }

  /// The elements an aggregate takes; false when it holds them borrowed instead. When an element
  /// after the first may throw, each is a temporary (which an error releases) and the aggregate
  /// is borrowed: what takes it retains it whole, once every element is there.
  auto takeEach(llvm::SmallVectorImpl<ExprId>& elements) -> bool {
    bool const laterMayThrow =
        std::any_of(elements.begin() + (elements.empty() ? 0 : 1), elements.end(),
                    [this](ExprId element) { return mayThrowOut(element); });
    for (ExprId& element : elements) {
      element = use(element, laterMayThrow ? Use::Argument : Use::Take);
    }
    return !laterMayThrow;
  }

  /// \p id, an owned value read through a view that is not itself counted (a number read out of
  /// a union that could also hold an object): kept until the statement ends.
  auto holdTemporary(ExprId id) -> ExprId {
    Type* const type = fn.exprs[id].type;
    LocalId const slot = newSlot(type, fn.exprs[id].span, "tmp");
    temporaries->push_back(slot);
    return addExpr(type, fn.exprs[id].span, Ownership::Borrowed,
                   Temporary{.slot = slot, .value = id, .retain = false});
  }

  // ── Statements ─────────────────────────────────────────────────────────────

  /// Lowers a scalar operand (e.g. one side of `and`/`or`) with its own temporary scope so
  /// temporaries are released immediately instead of spanning across short-circuit branches.
  auto lowerScopedBool(ExprId id) -> ExprId {
    std::vector<StmtId> stmts;
    ExprId const val = lowerCondition(id, stmts);
    if (stmts.empty()) {
      return val;
    }
    BlockId const block = fn.addBlock();
    fn.blocks[block].stmts = std::move(stmts);
    return addExpr(fn.exprs[val].type, fn.exprs[val].span, Ownership::None,
                   BlockExpr{.block = block, .tail = val});
  }

  /// Lowers the expression \p id as a statement of its own would (a condition): the value, with
  /// its temporaries released before anything else runs. \p out receives the statements when the
  /// value has to be computed first.
  auto lowerCondition(ExprId id, std::vector<StmtId>& out) -> ExprId {
    std::vector<LocalId> used;
    std::vector<LocalId>* const outer = temporaries;
    temporaries = &used;
    temporaryLevels.push_back(&used);
    ExprId const value = use(id, Use::Borrow);
    temporaryLevels.pop_back();
    temporaries = outer;
    if (used.empty()) {
      return value;
    }
    Type* const type = fn.exprs[value].type;
    llvm::SMRange const span = fn.exprs[value].span;
    LocalId const held = newSlot(type, span, "cond");
    addStmt(out, span,
            AssignStmt{.target = Place{.kind = PlaceKind::Local, .local = held, .type = type},
                       .value = value,
                       .isInit = true});
    for (LocalId slot : used) {
      releaseLocal(out, slot, span, /*clearSlot=*/false);
    }
    return addExpr(type, span, Ownership::None, LocalRef{held});
  }

  auto lowerBlock(BlockId block, bool isLoopBody, bool isFunctionBody, bool isTryBody = false)
      -> void {
    Scope scope;
    scope.isLoopBody = isLoopBody;
    scope.isTryBody = isTryBody;
    for (LocalId local : fn.blocks[block].declaredLocals) {
      if (isManaged(local)) {
        scope.locals.push_back(local);
      }
    }
    std::vector<StmtId> out;
    if (isFunctionBody) {
      for (LocalId param = 0; param < fn.paramCount; ++param) {
        if (reassignedParameters.contains(param)) {
          addStmt(out, fn.span,
                  RetainStmt{.value = addExpr(fn.locals[param].type, fn.span, Ownership::Borrowed,
                                              LocalRef{param}),
                             .type = fn.locals[param].type});
          scope.locals.push_back(param);
        } else if (fn.locals[param].isBoxed) {
          scope.locals.push_back(param);
        }
      }
    }
    scopes.push_back(std::move(scope));

    std::vector<StmtId> const statements = fn.blocks[block].stmts;
    bool exits = false;
    for (StmtId id : statements) {
      if (exits) {
        break; // unreachable
      }
      exits = lowerStatement(id, out);
    }
    if (!exits) {
      releaseScope(out, scopes.back(), fn.span);
    }
    fn.blocks[block].stmts = std::move(out);
    scopes.pop_back();
  }

  /// Lowers the statement \p id into \p out; true when control never passes it.
  auto lowerStatement(StmtId id, std::vector<StmtId>& out) -> bool {
    llvm::SMRange const span = fn.stmts[id].span;
    std::vector<LocalId> used;
    // A statement inside an expression of another (a `match` arm) has temporaries of its own.
    llvm::SaveAndRestore<std::vector<LocalId>*> const inStatement(temporaries, &used);
    temporaryLevels.push_back(&used);
    llvm::scope_exit const leaveLevel([this] { temporaryLevels.pop_back(); });
    auto releaseTemporaries = [&] {
      for (LocalId slot : used) {
        releaseLocal(out, slot, span, /*clearSlot=*/false);
      }
      used.clear();
    };
    // The payload is copied: lowering adds statements, which moves the others.
    StmtPayload payload = fn.stmts[id].payload;

    if (auto* assign = std::get_if<AssignStmt>(&payload)) {
      if (assign->target.base != INVALID_ID) {
        assign->target.base = use(assign->target.base, Use::Borrow);
      }
      bool const isBorrowedInit = assign->isInit && assign->target.kind == PlaceKind::Local &&
                                  borrowedLocals.contains(assign->target.local);
      bool const managed = isArcManagedType(assign->target.type) && !isBorrowedInit;
      assign->value = use(assign->value, managed ? Use::Take : Use::Borrow);
      assign->releasesOld = managed && !assign->isInit;
      // A local that may point into something the statement made (`let p = "${n}".cstr()`)
      // keeps the statement's temporaries for as long as it holds that value.
      bool const borrows = assign->target.kind == PlaceKind::Local &&
                           TypeUtils::mayBorrowRawStorage(assign->target.type);
      fn.stmts[id].payload = std::move(payload);
      out.push_back(id);
      if (borrows) {
        keepTemporaries(used, out, span);
      }
      releaseTemporaries();
      return false;
    }
    if (auto* expr = std::get_if<ExprStmt>(&payload)) {
      expr->value = use(expr->value, Use::Borrow);
      fn.stmts[id].payload = std::move(payload);
      out.push_back(id);
      releaseTemporaries();
      return false;
    }
    if (auto* branch = std::get_if<IfStmt>(&payload)) {
      branch->cond = lowerCondition(branch->cond, out);
      lowerBlock(branch->thenBlock, false, false);
      if (branch->elseBlock != INVALID_ID) {
        lowerBlock(branch->elseBlock, false, false);
      }
      fn.stmts[id].payload = std::move(payload);
      out.push_back(id);
      return false;
    }
    if (auto* loop = std::get_if<WhileStmt>(&payload)) {
      // The condition runs on every pass: what it needs first is a block of its own.
      std::vector<StmtId> before;
      ExprId const cond = lowerCondition(loop->cond, before);
      if (before.empty()) {
        loop->cond = cond;
      } else {
        BlockId const block = fn.addBlock();
        fn.blocks[block].stmts = std::move(before);
        loop->cond = addExpr(fn.exprs[cond].type, span, Ownership::None,
                             BlockExpr{.block = block, .tail = cond});
      }
      lowerBlock(loop->body, true, false);
      fn.stmts[id].payload = std::move(payload);
      out.push_back(id);
      return false;
    }
    if (auto* dispatch = std::get_if<SwitchStmt>(&payload)) {
      dispatch->scrutinee = lowerCondition(dispatch->scrutinee, out);
      for (SwitchCase& arm : dispatch->cases) {
        lowerBlock(arm.body, false, false);
      }
      if (dispatch->defaultBlock != INVALID_ID) {
        lowerBlock(dispatch->defaultBlock, false, false);
      }
      fn.stmts[id].payload = std::move(payload);
      out.push_back(id);
      return false;
    }
    if (auto* ret = std::get_if<ReturnStmt>(&payload)) {
      if (ret->value != INVALID_ID) {
        Type* const type = fn.exprs[ret->value].type;
        bool const hasValue = type != nullptr && !type->is(BaseType::TY_VOID) &&
                              fn.returnType != nullptr && !fn.returnType->is(BaseType::TY_VOID);
        // A local of this function that is returned moves out instead of being copied.
        if (auto* local = std::get_if<LocalRef>(&fn.exprs[ret->value].payload);
            local != nullptr && isScopeLocal(local->id) && !fn.locals[local->id].isBoxed) {
          fn.exprs[ret->value].payload = TakeLocal{local->id};
        }
        ExprId const value = use(ret->value, hasValue ? Use::Take : Use::Borrow);
        bool const needsCleanup = !used.empty() || std::ranges::any_of(scopes, [](const Scope& s) {
                                    return !s.locals.empty();
                                  });
        if (hasValue && needsCleanup) {
          // The value is computed before anything is released: it may read the locals.
          LocalId const held = newSlot(type, span, "ret");
          addStmt(out, span,
                  AssignStmt{.target = Place{.kind = PlaceKind::Local, .local = held, .type = type},
                             .value = value,
                             .isInit = true});
          ret->value = addExpr(type, span, Ownership::Owned, LocalRef{held});
        } else if (hasValue) {
          ret->value = value;
        } else {
          addStmt(out, span, ExprStmt{.value = value});
          ret->value = INVALID_ID;
        }
      }
      releaseTemporaries();
      // A `return` inside an expression (a `match` arm): what the statements around it made.
      releaseOuterTemporaries(out, 0U, span);
      for (auto it = scopes.rbegin(); it != scopes.rend(); ++it) {
        releaseScope(out, *it, span);
      }
      fn.stmts[id].payload = std::move(payload);
      out.push_back(id);
      return true;
    }
    if (auto* thrown = std::get_if<ThrowStmt>(&payload)) {
      // The error is held while what the code it leaves made is released: a `deinit` that runs
      // then may itself throw and catch.
      Type* const type = fn.exprs[thrown->error].type;
      ExprId const value = use(thrown->error, Use::Take);
      LocalId const held = newSlot(type, span, "thrown");
      addStmt(out, span,
              AssignStmt{.target = Place{.kind = PlaceKind::Local, .local = held, .type = type},
                         .value = value,
                         .isInit = true});
      releaseTemporaries();
      releaseOuterTemporaries(out, tryLevels.empty() ? 0U : tryLevels.back(), span);
      for (auto it = scopes.rbegin(); it != scopes.rend(); ++it) {
        releaseScope(out, *it, span);
        if (it->isTryBody) {
          break;
        }
      }
      thrown->error = addExpr(type, span, Ownership::Owned, LocalRef{held});
      fn.stmts[id].payload = std::move(payload);
      out.push_back(id);
      return true;
    }
    if (auto* attempt = std::get_if<TryStmt>(&payload)) {
      tryLevels.push_back(temporaryLevels.size());
      lowerBlock(attempt->body, false, false, /*isTryBody=*/true);
      tryLevels.pop_back();
      lowerBlock(attempt->handler, false, false);
      fn.stmts[id].payload = std::move(payload);
      out.push_back(id);
      return false;
    }
    if (std::holds_alternative<BreakStmt>(payload) ||
        std::holds_alternative<ContinueStmt>(payload)) {
      for (auto it = scopes.rbegin(); it != scopes.rend(); ++it) {
        releaseScope(out, *it, span);
        if (it->isLoopBody) {
          break;
        }
      }
      out.push_back(id);
      return true;
    }
    if (auto* begin = std::get_if<CoroBeginStmt>(&payload)) {
      begin->task = use(begin->task, Use::Take); // the reference the caller is handed
      fn.stmts[id].payload = std::move(payload);
      out.push_back(id);
      releaseTemporaries();
      return false;
    }
    if (auto* suspend = std::get_if<CoroSuspendStmt>(&payload)) {
      suspend->registered = lowerCondition(suspend->registered, out);
      fn.stmts[id].payload = std::move(payload);
      out.push_back(id);
      return false;
    }
    if (auto* end = std::get_if<ProgramEndStmt>(&payload)) {
      // What the program still holds when it ends: `main`'s own variables, innermost first, then
      // the modules' variables, the last made first.
      for (auto it = scopes.rbegin(); it != scopes.rend(); ++it) {
        end->locals.insert(end->locals.end(), it->locals.rbegin(), it->locals.rend());
      }
      for (GlobalId global = static_cast<GlobalId>(globals.size()); global-- > 0U;) {
        if (isArcManagedType(globals[global].type)) {
          end->globals.push_back(global);
        }
      }
      fn.stmts[id].payload = std::move(payload);
      out.push_back(id);
      return true;
    }
    if (auto* finish = std::get_if<CoroFinishStmt>(&payload)) {
      for (auto it = scopes.rbegin(); it != scopes.rend(); ++it) {
        releaseScope(out, *it, span);
      }
      finish->wake = use(finish->wake, Use::Borrow);
      fn.stmts[id].payload = std::move(payload);
      out.push_back(id);
      return true;
    }
    out.push_back(id);
    return std::holds_alternative<TrapStmt>(payload);
  }

  /// Releases the temporaries the statements around the current one made so far, from level
  /// \p first of \c temporaryLevels on (the current statement's own are not among them).
  auto releaseOuterTemporaries(std::vector<StmtId>& out, std::size_t first, llvm::SMRange span)
      -> void {
    if (temporaryLevels.size() < 2U) {
      return;
    }
    for (std::size_t level = temporaryLevels.size() - 1U; level-- > first;) {
      const std::vector<LocalId>& made = *temporaryLevels[level];
      for (auto it = made.rbegin(); it != made.rend(); ++it) {
        releaseLocal(out, *it, span, /*clearSlot=*/false);
      }
    }
  }

  /// The temporaries \p used of a statement whose variable may point into them: each moves into
  /// a slot of the function that holds it until the statement runs again (the value the
  /// variable had then is gone) or the function returns.
  auto keepTemporaries(std::vector<LocalId>& used, std::vector<StmtId>& out, llvm::SMRange span)
      -> void {
    for (LocalId slot : used) {
      Type* const type = fn.locals[slot].type;
      LocalId const kept = newSlot(type, span, "kept");
      releaseLocal(out, kept, span);
      addStmt(out, span,
              AssignStmt{.target = Place{.kind = PlaceKind::Local, .local = kept, .type = type},
                         .value = addExpr(type, span, Ownership::Owned, TakeLocal{slot}),
                         .isInit = true});
      scopes.front().locals.push_back(kept);
    }
    used.clear();
  }

  /// Whether the local \p id is released by one of the scopes around the current statement.
  auto isScopeLocal(LocalId id) const -> bool {
    for (const Scope& scope : scopes) {
      for (LocalId local : scope.locals) {
        if (local == id) {
          return !fn.locals[id].isParam || reassignedParameters.contains(id);
        }
      }
    }
    return false;
  }
  /// Finds parameters of internal, non-address-taken functions that are unconditionally consumed
  /// exactly once at a top-level owned sink in `entryBlock` (e.g. constructors `self.f = arg` or
  /// `list::push(value)` -> `__buffer_push`), promoting them to owned parameters so callers move
  /// freshly-created objects in with zero retain/release traffic.
public:
  static auto findOwnedParams(Program& program) -> void {
    std::unordered_set<std::string> addressTaken;
    for (const auto& [key, cls] : program.classes) {
      for (const std::string& name : cls.vtable) {
        addressTaken.insert(name);
      }
      for (const std::string& name : cls.deinits) {
        addressTaken.insert(name);
      }
    }
    for (const auto& [key, methods] : program.witnessTables) {
      for (const std::string& name : methods) {
        addressTaken.insert(name);
      }
    }
    for (const Function& fn : program.functions) {
      for (const Expr& expr : fn.exprs) {
        if (const auto* fr = std::get_if<FuncRef>(&expr.payload)) {
          addressTaken.insert(fr->callee);
        } else if (const auto* fa = std::get_if<FuncAddress>(&expr.payload)) {
          addressTaken.insert(fa->callee);
        } else if (const auto* cm = std::get_if<ClosureMake>(&expr.payload)) {
          addressTaken.insert(cm->callee);
        }
      }
    }

    auto hasBlockExpr = [](const Function& fn, ExprId root) -> bool {
      auto walk = [&](auto&& self, ExprId eid) -> bool {
        if (eid == INVALID_ID) {
          return false;
        }
        // An error may leave there, before the parameter is stored.
        if (std::holds_alternative<BlockExpr>(fn.exprs[eid].payload) ||
            std::holds_alternative<ErrorCheck>(fn.exprs[eid].payload)) {
          return true;
        }
        bool found = false;
        forEachChildExpr(fn.exprs[eid], [&](ExprId child) {
          if (!found && self(self, child)) {
            found = true;
          }
        });
        return found;
      };
      return walk(walk, root);
    };

    for (Function& fn : program.functions) {
      if (!fn.hasBody() || fn.isCoroutine || fn.takesClosureEnv ||
          fn.linkage != Linkage::Internal || fn.isExported || fn.isDestructor ||
          fn.mangledName == "main" || fn.paramCount == 0U ||
          addressTaken.contains(fn.mangledName)) {
        continue;
      }
      std::vector<bool> bad(fn.paramCount, false);
      std::vector<std::uint32_t> useCount(fn.paramCount, 0U);
      for (std::uint32_t p = 0; p < fn.paramCount; ++p) {
        if (fn.locals[p].isBoxed || !isArcManagedType(fn.locals[p].type)) {
          bad[p] = true;
        }
      }
      for (const Stmt& stmt : fn.stmts) {
        if (const auto* assign = std::get_if<AssignStmt>(&stmt.payload)) {
          if (assign->target.kind == PlaceKind::Local && assign->target.local < fn.paramCount) {
            bad[assign->target.local] = true;
          }
        }
      }
      for (const Expr& expr : fn.exprs) {
        if (const auto* lr = std::get_if<LocalRef>(&expr.payload)) {
          if (lr->id < fn.paramCount) {
            ++useCount[lr->id];
          }
        } else if (const auto* al = std::get_if<AddrOfLocal>(&expr.payload)) {
          if (al->id < fn.paramCount) {
            bad[al->id] = true;
          }
        } else if (const auto* tl = std::get_if<TakeLocal>(&expr.payload)) {
          if (tl->id < fn.paramCount) {
            bad[tl->id] = true;
          }
        }
      }

      auto unwrapSinkParam = [&](auto&& self, ExprId eid) -> std::optional<LocalId> {
        if (eid == INVALID_ID || !isArcManagedType(fn.exprs[eid].type)) {
          return std::nullopt;
        }
        const ExprPayload& ep = fn.exprs[eid].payload;
        if (const auto* lr = std::get_if<LocalRef>(&ep)) {
          if (lr->id < fn.paramCount && !bad[lr->id] && useCount[lr->id] == 1U) {
            return lr->id;
          }
          return std::nullopt;
        }
        if (const auto* cast = std::get_if<Cast>(&ep)) {
          return self(self, cast->value);
        }
        if (const auto* uwrap = std::get_if<UnionWrap>(&ep)) {
          return self(self, uwrap->value);
        }
        if (const auto* uext = std::get_if<UnionExtract>(&ep)) {
          return self(self, uext->value);
        }
        if (const auto* tb = std::get_if<TraitBox>(&ep)) {
          return self(self, tb->object);
        }
        return std::nullopt;
      };

      for (StmtId sid : fn.blocks[fn.entryBlock].stmts) {
        const StmtPayload& sp = fn.stmts[sid].payload;
        if (const auto* assign = std::get_if<AssignStmt>(&sp)) {
          if (assign->target.base != INVALID_ID && hasBlockExpr(fn, assign->target.base)) {
            break;
          }
          if (hasBlockExpr(fn, assign->value)) {
            break;
          }
          if (assign->target.kind != PlaceKind::Local && isArcManagedType(assign->target.type)) {
            if (auto pid = unwrapSinkParam(unwrapSinkParam, assign->value)) {
              fn.locals[*pid].isOwnedParam = true;
            }
          }
        } else if (const auto* exprStmt = std::get_if<ExprStmt>(&sp)) {
          if (hasBlockExpr(fn, exprStmt->value)) {
            break;
          }
          if (const auto* ci = std::get_if<CallIntrinsic>(&fn.exprs[exprStmt->value].payload)) {
            if (auto storedIdx = intrinsicStoresArgument(ci->id);
                storedIdx && *storedIdx < ci->args.size()) {
              if (auto pid = unwrapSinkParam(unwrapSinkParam, ci->args[*storedIdx])) {
                fn.locals[*pid].isOwnedParam = true;
              }
            }
          }
        } else if (const auto* ret = std::get_if<ReturnStmt>(&sp)) {
          if (ret->value != INVALID_ID && !hasBlockExpr(fn, ret->value) &&
              isArcManagedType(fn.returnType)) {
            if (auto pid = unwrapSinkParam(unwrapSinkParam, ret->value)) {
              fn.locals[*pid].isOwnedParam = true;
            }
          }
          break;
        } else {
          // Control flow (if, while, switch, trap, coro): stop before any path could exit early.
          break;
        }
      }
    }
  }
};

auto isArcManagedTypeImpl(const Type* t, std::unordered_set<const Type*>& seen) -> bool {
  if (t == nullptr || !seen.insert(t).second) {
    return false;
  }
  switch (t->getBaseType()) {
  case BaseType::TY_CLASS:
  case BaseType::TY_ARRAY:
  case BaseType::TY_ANY:
  case BaseType::TY_TRAIT_EXISTENTIAL:
  case BaseType::TY_FUNCTION:
    return true;
  case BaseType::TY_PTR:
    // A reference to an object is counted; a raw pointer is not.
    return !t->isRawPointer() && t->getElementType() != nullptr &&
           t->getElementType()->is(BaseType::TY_CLASS);
  case BaseType::TY_UNION:
    for (const Type* member : t->getUnionMembers()) {
      if (isArcManagedTypeImpl(member, seen)) {
        return true;
      }
    }
    return false;
  case BaseType::TY_ENUM:
    for (const EnumVariant* variant : t->getEnumVariants()) {
      for (const Type* payload : variant->payloadTypes) {
        if (isArcManagedTypeImpl(payload, seen)) {
          return true;
        }
      }
    }
    return false;
  case BaseType::TY_TUPLE:
    for (const Field* field : t->getFields()) {
      if (isArcManagedTypeImpl(field->type, seen)) {
        return true;
      }
    }
    return false;
  default:
    return false;
  }
}

} // namespace

auto isArcManagedType(const Type* t) -> bool {
  std::unordered_set<const Type*> seen;
  return isArcManagedTypeImpl(t, seen);
}

auto lowerArcProgram(Program& program) -> void {
  FunctionArcLowerer::findOwnedParams(program);
  for (Function& fn : program.functions) {
    FunctionArcLowerer(program, fn).run();
  }
}

} // namespace lesma::ir
