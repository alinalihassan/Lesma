#include "liblesma/IR/Effects.h"

#include <algorithm>
#include <vector>

#include "liblesma/IR/ArcLower.h"
#include "liblesma/IR/Traverse.h"
#include "liblesma/Symbol/TypeUtils.h"

namespace lesma::ir {

namespace {

/// Puts the body of an accessor (`list[i]`, `list.len()`: one `return` of a field, an element or
/// a length read through its parameters) in place of each call of it. ARC lowering then sees what
/// the value is read from, and borrows it as it borrows a field's; a call's result it must take
/// as a reference of its own, counted up and down again.
class AccessorInliner {
public:
  explicit AccessorInliner(Program& program) : program(program) {}

  auto run() -> void {
    for (Function& fn : program.functions) {
      for (ExprId id = 0; id < fn.exprs.size(); ++id) {
        inlineCall(fn, id);
      }
    }
  }

private:
  Program& program;

  /// What an accessor returns, or \c INVALID_ID when \p fn is not one.
  static auto accessorResult(const Function& fn) -> ExprId {
    if (!fn.hasBody() || fn.isCoroutine || fn.takesClosureEnv || fn.isVarArgs) {
      return INVALID_ID;
    }
    const Block& body = fn.blocks[fn.entryBlock];
    if (body.stmts.size() != 1U) {
      return INVALID_ID;
    }
    const auto* result = std::get_if<ReturnStmt>(&fn.stmts[body.stmts.front()].payload);
    if (result == nullptr || result->value == INVALID_ID) {
      return INVALID_ID;
    }
    std::vector<unsigned> uses(fn.locals.size(), 0U);
    if (!readsThroughParameters(fn, result->value, uses)) {
      return INVALID_ID;
    }
    // An argument is evaluated once: a parameter read twice, or never, would change that.
    for (LocalId param = 0; param < fn.paramCount; ++param) {
      if (uses[param] != 1U) {
        return INVALID_ID;
      }
    }
    return result->value;
  }

  static auto readsThroughParameters(const Function& fn, ExprId id, std::vector<unsigned>& uses)
      -> bool {
    const Expr& expr = fn.exprs[id];
    if (const auto* local = std::get_if<LocalRef>(&expr.payload)) {
      const Local& read = fn.locals[local->id];
      ++uses[local->id];
      return read.isParam && !read.isBoxed;
    }
    if (const auto* call = std::get_if<CallIntrinsic>(&expr.payload)) {
      if (call->id != IntrinsicId::BufferGet && call->id != IntrinsicId::BufferGetUnchecked &&
          call->id != IntrinsicId::BufferLen) {
        return false;
      }
    } else if (!std::holds_alternative<FieldGet>(expr.payload)) {
      return false;
    }
    bool ok = true;
    forEachChildExpr(expr, [&](ExprId child) {
      ok = ok && readsThroughParameters(fn, child, uses);
    });
    return ok;
  }

  /// Whether evaluating \p id changes nothing, so that it may run after a field was read.
  static auto isInert(const Function& fn, ExprId id) -> bool {
    const Expr& expr = fn.exprs[id];
    if (const auto* call = std::get_if<CallIntrinsic>(&expr.payload)) {
      if (call->id != IntrinsicId::BufferGet && call->id != IntrinsicId::BufferGetUnchecked &&
          call->id != IntrinsicId::BufferLen) {
        return false;
      }
    } else if (!(std::holds_alternative<LocalRef>(expr.payload) ||
                 std::holds_alternative<GlobalRef>(expr.payload) ||
                 std::holds_alternative<ConstInt>(expr.payload) ||
                 std::holds_alternative<ConstBool>(expr.payload) ||
                 std::holds_alternative<FieldGet>(expr.payload) ||
                 std::holds_alternative<BinOp>(expr.payload) ||
                 std::holds_alternative<UnaryOp>(expr.payload) ||
                 std::holds_alternative<Cast>(expr.payload))) {
      return false;
    }
    bool ok = true;
    forEachChildExpr(expr, [&](ExprId child) { ok = ok && isInert(fn, child); });
    return ok;
  }

  auto inlineCall(Function& fn, ExprId id) -> void {
    const auto* call = std::get_if<CallDirect>(&fn.exprs[id].payload);
    if (call == nullptr || call->environment != INVALID_ID) {
      return;
    }
    auto const found = program.functionByName.find(call->callee);
    if (found == program.functionByName.end()) {
      return;
    }
    const Function& accessor = program.functions[found->second];
    if (&accessor == &fn || call->args.size() != accessor.paramCount) {
      return;
    }
    ExprId const result = accessorResult(accessor);
    if (result == INVALID_ID || fn.exprs[id].type == nullptr ||
        !fn.exprs[id].type->isEqual(accessor.exprs[result].type)) {
      return;
    }
    for (std::size_t i = 0; i < call->args.size(); ++i) {
      if (!fn.exprs[call->args[i]].type->isEqual(accessor.locals[i].type)) {
        return;
      }
      // The receiver is evaluated first either way.
      if (i > 0U && !inlineArgument(fn, call->args[i])) {
        return;
      }
      call = std::get_if<CallDirect>(&fn.exprs[id].payload);
    }
    CallDirect const inlined = *call;
    llvm::SMRange const span = fn.exprs[id].span;
    fn.exprs[id].payload =
        fn.exprs[copyExpr(accessor, result, inlined, fn, span)].payload;
  }

  /// Inlines the accessors \p id calls (`xs[ys.len() - 1]`); then whether it is inert.
  auto inlineArgument(Function& fn, ExprId id) -> bool {
    std::vector<ExprId> children;
    forEachChildExpr(fn.exprs[id], [&](ExprId child) { children.push_back(child); });
    for (ExprId child : children) {
      inlineArgument(fn, child);
    }
    inlineCall(fn, id);
    return isInert(fn, id);
  }

  static auto copyExpr(const Function& from, ExprId id, const CallDirect& call, Function& to,
                       llvm::SMRange span) -> ExprId {
    if (const auto* param = std::get_if<LocalRef>(&from.exprs[id].payload)) {
      return call.args[param->id];
    }
    Expr copy = from.exprs[id];
    copy.span = span;
    if (auto* field = std::get_if<FieldGet>(&copy.payload)) {
      field->object = copyExpr(from, field->object, call, to, span);
    } else if (auto* intrinsic = std::get_if<CallIntrinsic>(&copy.payload)) {
      for (ExprId& arg : intrinsic->args) {
        arg = copyExpr(from, arg, call, to, span);
      }
    }
    return to.addExpr(std::move(copy));
  }
};

/// Finds a program's quiet functions: those that fail no rule themselves, and call only quiet
/// functions. Every function starts quiet; one that breaks a rule takes its callers with it.
class QuietFunctionFinder {
public:
  QuietFunctionFinder(Program& program, const ShippedFacts& shipped)
      : program(program), shipped(shipped) {}

  auto run() -> void {
    // Nothing outside a program creates objects of classes it has not seen. A module's own
    // object is linked into programs it has never seen, whose classes may run any `deinit`.
    bool const isClosedWorld = program.functionByName.contains("main");
    std::vector<std::vector<FuncId>> callers(program.functions.size());
    std::vector<FuncId> noisy;
    std::vector<bool> mayRelease(program.functions.size(), false);
    std::vector<FuncId> releaseWorklist;
    for (FuncId id = 0; id < program.functions.size(); ++id) {
      Function& fn = program.functions[id];
      fn.isQuiet = fn.hasBody() ? isQuietAlone(fn, isClosedWorld)
                                : shipped.quietFunctions.contains(fn.mangledName);
      if (!fn.isQuiet) {
        noisy.push_back(id);
      }
      if (fn.hasBody() ? mayReleaseAlone(fn) : !shipped.quietFunctions.contains(fn.mangledName)) {
        mayRelease[id] = true;
        releaseWorklist.push_back(id);
      }
      for (const Expr& expr : fn.exprs) {
        if (const auto* call = std::get_if<CallDirect>(&expr.payload)) {
          if (auto callee = program.functionByName.find(call->callee);
              callee != program.functionByName.end()) {
            callers[callee->second].push_back(id);
          }
        } else if (const auto* vcall = std::get_if<CallVirtual>(&expr.payload)) {
          llvm::SmallVector<FuncId, 4> targets;
          if (virtualTargets(program, fn, *vcall, targets)) {
            for (FuncId target : targets) {
              callers[target].push_back(id);
            }
          }
        }
      }
    }
    auto propagateNoisy = [&] {
      while (!noisy.empty()) {
        FuncId const id = noisy.back();
        noisy.pop_back();
        for (FuncId caller : callers[id]) {
          if (program.functions[caller].isQuiet) {
            program.functions[caller].isQuiet = false;
            noisy.push_back(caller);
          }
        }
      }
    };
    propagateNoisy();
    while (!releaseWorklist.empty()) {
      FuncId const id = releaseWorklist.back();
      releaseWorklist.pop_back();
      for (FuncId caller : callers[id]) {
        if (!mayRelease[caller]) {
          mayRelease[caller] = true;
          releaseWorklist.push_back(caller);
        }
      }
    }
    // Any release may destroy an object, which runs its class's `deinit`s: if any `deinit` is
    // noisy, only functions that can actually trigger a release (directly or transitively) lose
    // quietness; pure / read-only functions stay quiet.
    program.deinitsAreQuiet = shipped.deinitsAreQuiet;
    for (const auto& [name, info] : program.classes) {
      for (const std::string& deinit : info.deinits) {
        auto found = program.functionByName.find(deinit);
        program.deinitsAreQuiet = program.deinitsAreQuiet && found != program.functionByName.end() &&
                                  program.functions[found->second].isQuiet;
      }
    }
    if (!program.deinitsAreQuiet) {
      for (FuncId id = 0; id < program.functions.size(); ++id) {
        if (mayRelease[id] && program.functions[id].isQuiet) {
          program.functions[id].isQuiet = false;
          noisy.push_back(id);
        }
      }
      propagateNoisy();
    }
  }

  /// Each module holds its own copy of a class it imports, so classes are compared by what they
  /// are, not by address.
  static auto isSubclassOrSame(const Type* derived, const Type* base) -> bool {
    for (const Type* walk = derived; walk != nullptr; walk = walk->getClassSuperclass()) {
      if (walk == base || walk->isEqual(const_cast<Type*>(base))) {
        return true;
      }
    }
    return false;
  }

  /// Every function \p call can reach, in a program (which creates every object of its classes):
  /// the method in the call's slot of each class the program creates that is the receiver's class
  /// or one of its subclasses. False when a class this object never sees could be the receiver's.
  static auto virtualTargets(const Program& program, const Function& fn, const CallVirtual& call,
                             llvm::SmallVectorImpl<FuncId>& out) -> bool {
    if (!program.functionByName.contains("main") || call.receiver == INVALID_ID) {
      return false;
    }
    const Type* const recvClass = TypeUtils::classPointeeOrSelf(fn.exprs[call.receiver].type);
    if (recvClass == nullptr || !recvClass->is(BaseType::TY_CLASS)) {
      return false;
    }
    // A class of a module another object supplies may have subclasses only that object creates.
    if (program.prebuiltModules.contains(recvClass->getDeclarationFilePath())) {
      return false;
    }
    for (const auto& [name, info] : program.classes) {
      if (!isSubclassOrSame(info.type, recvClass)) {
        continue;
      }
      if (call.vtableSlot >= info.vtable.size()) {
        return false;
      }
      auto found = program.functionByName.find(info.vtable[call.vtableSlot]);
      if (found == program.functionByName.end()) {
        return false;
      }
      out.push_back(found->second);
    }
    return !out.empty();
  }

  /// Makes a virtual call direct when every class it can reach has the same method in its slot
  /// (a method no subclass overrides): LLVM can inline it, and the rules here see its callee.
  static auto devirtualize(Program& program) -> void {
    if (!program.functionByName.contains("main")) {
      return;
    }
    for (Function& fn : program.functions) {
      if (!fn.hasBody()) {
        continue;
      }
      std::size_t const exprCount = fn.exprs.size();
      for (ExprId eid = 0; eid < exprCount; ++eid) {
        const auto* vcallPtr = std::get_if<CallVirtual>(&fn.exprs[eid].payload);
        if (vcallPtr == nullptr) {
          continue;
        }
        llvm::SmallVector<FuncId, 4> targets;
        if (!virtualTargets(program, fn, *vcallPtr, targets)) {
          continue;
        }
        FuncId const uniqueTarget = targets.front();
        bool const monomorphic = std::ranges::all_of(
            targets, [uniqueTarget](FuncId t) { return t == uniqueTarget; });
        if (!monomorphic) {
          continue;
        }
        const Function& targetFn = program.functions[uniqueTarget];
        if (targetFn.takesClosureEnv || targetFn.isVarArgs ||
            targetFn.paramCount != 1U + vcallPtr->args.size()) {
          continue;
        }
        CallVirtual const vcall = *vcallPtr;
        ExprId receiver = vcall.receiver;
        if (targetFn.locals[0].type != nullptr &&
            fn.exprs[receiver].type != targetFn.locals[0].type) {
          llvm::SMRange const span = fn.exprs[receiver].span;
          receiver = fn.addExpr(Expr{.type = targetFn.locals[0].type,
                                     .span = span,
                                     .ownership = fn.exprs[receiver].ownership,
                                     .payload = Cast{.kind = CastKind::PtrToPtr, .value = receiver}});
        }
        CallDirect direct;
        direct.callee = targetFn.mangledName;
        direct.calleeType = vcall.calleeType;
        direct.args.push_back(receiver);
        direct.args.append(vcall.args.begin(), vcall.args.end());
        fn.exprs[eid].payload = std::move(direct);
      }
    }
  }

private:
  Program& program;
  const ShippedFacts& shipped;

  /// Whether \p fn can trigger a release of any ARC-managed value in its own body.
  static auto mayReleaseAlone(const Function& fn) -> bool {
    for (const Local& local : fn.locals) {
      if (!local.isParam && (local.isBoxed || isArcManagedType(local.type))) {
        return true;
      }
    }
    for (const Stmt& stmt : fn.stmts) {
      if (const auto* assign = std::get_if<AssignStmt>(&stmt.payload)) {
        if (!assign->isInit && isArcManagedType(assign->target.type)) {
          return true;
        }
      }
    }
    for (const Expr& expr : fn.exprs) {
      if (makesCountedValue(expr)) {
        return true;
      }
    }
    return false;
  }

  /// Whether \p fn breaks no rule in its own code (the functions it calls aside).
  auto isQuietAlone(const Function& fn, bool isClosedWorld) const -> bool {
    // An async function's body runs later, beside its caller.
    if (fn.isCoroutine || fn.mangledName == "main") {
      return false;
    }
    for (const Stmt& stmt : fn.stmts) {
      if (const auto* assign = std::get_if<AssignStmt>(&stmt.payload)) {
        // Storing over a counted value drops it, unless the place is the function's own.
        bool const isOwnLocal = assign->target.kind == PlaceKind::Local &&
                                !fn.locals[assign->target.local].isBoxed;
        if (!assign->isInit && !isOwnLocal && isArcManagedType(assign->target.type)) {
          return false;
        }
      } else if (std::holds_alternative<CoroBeginStmt>(stmt.payload) ||
                 std::holds_alternative<CoroSuspendStmt>(stmt.payload) ||
                 std::holds_alternative<CoroFinishStmt>(stmt.payload) ||
                 std::holds_alternative<ProgramEndStmt>(stmt.payload)) {
        return false;
      }
    }
    for (ExprId id = 0; id < fn.exprs.size(); ++id) {
      const Expr& expr = fn.exprs[id];
      // Direct calls and closed-world virtual calls are resolved once every function has an answer.
      if (std::holds_alternative<CallDirect>(expr.payload)) {
        // Checked through caller edges.
      } else if (const auto* vcall = std::get_if<CallVirtual>(&expr.payload)) {
        llvm::SmallVector<FuncId, 4> targets;
        if (!virtualTargets(program, fn, *vcall, targets)) {
          return false;
        }
      } else if (!isQuietOperation(program, fn, id)) {
        return false;
      }
      if (!isClosedWorld && makesCountedValue(expr)) {
        return false;
      }
    }
    return true;
  }

  /// Whether \p expr makes a counted value the function then owns, and so may destroy.
  static auto makesCountedValue(const Expr& expr) -> bool {
    if (!isArcManagedType(expr.type)) {
      return false;
    }
    if (const auto* intrinsic = std::get_if<CallIntrinsic>(&expr.payload)) {
      return intrinsic->id != IntrinsicId::BufferGet &&
             intrinsic->id != IntrinsicId::BufferGetUnchecked &&
             intrinsic->id != IntrinsicId::StrOfByte;
    }
    return std::visit(
        [](const auto& p) -> bool {
          using T = std::decay_t<decltype(p)>;
          // Reading a value, or seeing it as another type, makes nothing.
          return !(std::is_same_v<T, LocalRef> || std::is_same_v<T, GlobalRef> ||
                   std::is_same_v<T, FieldGet> || std::is_same_v<T, TupleGet> ||
                   std::is_same_v<T, Deref> || std::is_same_v<T, Cast> ||
                   std::is_same_v<T, UnionWrap> || std::is_same_v<T, UnionExtract> ||
                   std::is_same_v<T, EnumPayload> || std::is_same_v<T, AnyUnbox> ||
                   std::is_same_v<T, TraitBox> || std::is_same_v<T, ConstNull> ||
                   std::is_same_v<T, ConstStr> || std::is_same_v<T, FuncRef> ||
                   std::is_same_v<T, SelfClosure> || std::is_same_v<T, BlockExpr> ||
                   std::is_same_v<T, ErrorCheck> || std::is_same_v<T, TraitUnbox>);
        },
        expr.payload);
  }
};

} // namespace

auto isQuietOperation(const Program& program, const Function& fn, ExprId id) -> bool {
  const Expr& expr = fn.exprs[id];
  if (const auto* call = std::get_if<CallDirect>(&expr.payload)) {
    auto callee = program.functionByName.find(call->callee);
    return callee != program.functionByName.end() && program.functions[callee->second].isQuiet;
  }
  if (const auto* call = std::get_if<CallExtern>(&expr.payload)) {
    // C code reaches Lesma's only through a function it is handed. One of the C library's own
    // calls what it is given, then; a library of its own (`func extern "curl"`) may keep it.
    if (call->callee == INVALID_ID || !program.externs[call->callee].library.empty()) {
      return false;
    }
    return std::ranges::none_of(call->args, [&fn](ExprId arg) {
      return std::holds_alternative<FuncAddress>(fn.exprs[arg].payload) ||
             (fn.exprs[arg].type != nullptr && fn.exprs[arg].type->is(BaseType::TY_FUNCTION));
    });
  }
  if (const auto* call = std::get_if<CallIntrinsic>(&expr.payload)) {
    switch (call->id) {
    // Each takes a counted element out of a buffer, or stores over one.
    case IntrinsicId::BufferSetLen:
    case IntrinsicId::BufferTakeUnchecked:
    case IntrinsicId::BufferMoveUnchecked:
    case IntrinsicId::BufferSetUnchecked:
    case IntrinsicId::BufferSet:
    case IntrinsicId::BufferPop:
    case IntrinsicId::BufferClear: {
      Type* const buffer = call->args.empty() ? nullptr : fn.exprs[call->args[0]].type;
      return buffer != nullptr && !isArcManagedType(buffer->getElementType());
    }
    // Each runs, or hands on, code of the program's.
    case IntrinsicId::Describe:
    case IntrinsicId::ThreadSpawn:
    case IntrinsicId::ThreadAtExit:
    case IntrinsicId::CoroResume:
    case IntrinsicId::CoroBegin:
    case IntrinsicId::CoroAwait:
    // Destroys an object, which releases what its fields hold.
    case IntrinsicId::DestroyUnbuilt:
      return false;
    default:
      return true;
    }
  }
  if (const auto* vcall = std::get_if<CallVirtual>(&expr.payload)) {
    llvm::SmallVector<FuncId, 4> targets;
    if (!QuietFunctionFinder::virtualTargets(program, fn, *vcall, targets)) {
      return false;
    }
    return std::ranges::all_of(targets, [&](FuncId target) {
      return program.functions[target].isQuiet;
    });
  }
  return !(std::holds_alternative<CallTrait>(expr.payload) ||
           std::holds_alternative<CallClosure>(expr.payload) ||
           std::holds_alternative<AwaitOp>(expr.payload));
}

auto isQuietExpression(const Program& program, const Function& fn, ExprId id) -> bool {
  // The statements of a block are not looked into: it is taken to do anything.
  if (std::holds_alternative<BlockExpr>(fn.exprs[id].payload) ||
      !isQuietOperation(program, fn, id)) {
    return false;
  }
  bool quiet = true;
  forEachChildExpr(fn.exprs[id], [&](ExprId child) {
    quiet = quiet && isQuietExpression(program, fn, child);
  });
  return quiet;
}

auto findQuietFunctions(Program& program, const ShippedFacts& shipped) -> void {
  QuietFunctionFinder::devirtualize(program);
  AccessorInliner(program).run();
  QuietFunctionFinder(program, shipped).run();
}

auto shippedFactsOf(const Program& program) -> ShippedFacts {
  ShippedFacts effects;
  effects.deinitsAreQuiet = program.deinitsAreQuiet;
  for (const Function& fn : program.functions) {
    if (fn.isQuiet && fn.hasBody() && fn.linkage != Linkage::Internal) {
      effects.quietFunctions.insert(fn.mangledName);
    }
  }
  return effects;
}

auto ShippedFacts::str() const -> std::string {
  // Sorted: the same file every build.
  auto sorted = [](const std::unordered_set<std::string>& names) {
    std::vector<std::string_view> out(names.begin(), names.end());
    std::ranges::sort(out);
    return out;
  };
  std::string text = deinitsAreQuiet ? "" : "noisy deinit\n";
  for (std::string_view name : sorted(quietFunctions)) {
    text += "quiet ";
    text += name;
    text += '\n';
  }
  for (std::string_view name : sorted(instantiations)) {
    text += "has ";
    text += name;
    text += '\n';
  }
  return text;
}

auto ShippedFacts::parse(std::string_view text) -> void {
  constexpr std::string_view QUIET = "quiet ";
  constexpr std::string_view HAS = "has ";
  while (!text.empty()) {
    std::size_t const end = text.find('\n');
    std::string_view const line = text.substr(0, end);
    text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1U);
    if (line.starts_with(QUIET)) {
      quietFunctions.emplace(line.substr(QUIET.size()));
    } else if (line.starts_with(HAS)) {
      instantiations.emplace(line.substr(HAS.size()));
    } else if (line == "noisy deinit") {
      deinitsAreQuiet = false;
    }
  }
}

} // namespace lesma::ir
