#pragma once

#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <variant>
#include <vector>

#include <llvm/ADT/SmallVector.h>
#include <llvm/Support/SMLoc.h>

#include "liblesma/Common/DeclarationAttributes.h"
#include "liblesma/Common/Intrinsics.h"
#include "liblesma/Symbol/Type.h"

namespace lesma::ir {

// LesmaIR: what the typechecker's answers look like once written down. A program is functions of
// typed expression trees and structured statements. Everything is concrete (generic code was
// checked per instantiation before it was lowered: see IR/Lower.cpp), every call names its callee,
// and after IR/ArcLower.cpp every retain and release is a node of its own. The emitter
// (Backend/LlvmEmitter.cpp) maps each node to LLVM without deciding anything.

using ExprId = std::uint32_t;
using StmtId = std::uint32_t;
using BlockId = std::uint32_t;
using LocalId = std::uint32_t;
using FuncId = std::uint32_t;
using GlobalId = std::uint32_t;
using ExternId = std::uint32_t;

inline constexpr std::uint32_t INVALID_ID = std::numeric_limits<std::uint32_t>::max();

enum class BinOpKind : std::uint8_t {
  Add, Sub, Mul, Div, Mod, Pow,
  BitAnd, BitOr, BitXor, Shl, Shr,
  Eq, Ne, Lt, Le, Gt, Ge,
};

enum class UnaryOpKind : std::uint8_t { Neg, Not, BitNot };

enum class CastKind : std::uint8_t {
  Noop,
  IntToInt,
  IntToFloat,
  FloatToInt,
  FloatToFloat,
  PtrToPtr,
  PtrToInt,
  IntToPtr,
  ClassUpcast,
  ClassDowncast,
};

enum class Ownership : std::uint8_t {
  None,     // non-ARC type (primitives, raw pointers)
  Borrowed, // +0 reference (local/param/field load)
  Owned,    // +1 reference (fresh alloc, call result, literal)
};

// ── Expressions ────────────────────────────────────────────────────────────────

struct ConstInt { std::uint64_t bits = 0; };
struct ConstFloat { double value = 0.0; };
struct ConstBool { bool value = false; };
struct ConstNull {};
struct ConstVoid {};
struct ConstStr { std::string value; };  // boxed stdlib `str`
struct ConstCstr { std::string value; }; // raw NUL-terminated `cstr`
struct LocalRef { LocalId id = INVALID_ID; };
struct GlobalRef { GlobalId id = INVALID_ID; };
/// A named function as a value (a closure pair without an environment).
struct FuncRef { std::string callee; };
/// The address of a named function itself, as a raw pointer: what a C function calls back.
struct FuncAddress { std::string callee; };
struct FieldGet {
  ExprId object = INVALID_ID;
  std::uint32_t fieldIndex = 0;
};
struct TupleGet {
  ExprId tuple = INVALID_ID;
  std::uint32_t index = 0;
};
struct AddrOfLocal { LocalId id = INVALID_ID; };
struct AddrOfGlobal { GlobalId id = INVALID_ID; };
struct AddrOfField {
  ExprId object = INVALID_ID;
  std::uint32_t fieldIndex = 0;
};
struct Deref { ExprId ptr = INVALID_ID; };

struct BinOp {
  BinOpKind op = BinOpKind::Add;
  ExprId lhs = INVALID_ID;
  ExprId rhs = INVALID_ID;
};

struct UnaryOp {
  UnaryOpKind op = UnaryOpKind::Neg;
  ExprId operand = INVALID_ID;
};

struct Cast {
  CastKind kind = CastKind::Noop;
  ExprId value = INVALID_ID;
};

struct UnionWrap {
  ExprId value = INVALID_ID;
  std::uint32_t variantIndex = 0;
};
struct UnionTag { ExprId value = INVALID_ID; };
struct UnionExtract {
  ExprId value = INVALID_ID;
  std::uint32_t variantIndex = 0;
};

struct EnumMake {
  std::uint32_t variantIndex = 0;
  llvm::SmallVector<ExprId, 4> payloads;
};
struct EnumTag { ExprId value = INVALID_ID; };
struct EnumPayload {
  ExprId value = INVALID_ID;
  std::uint32_t variantIndex = 0;
  std::uint32_t fieldIndex = 0;
};

struct AnyBox { ExprId value = INVALID_ID; };
/// What an `any` holds, read as the expression's type. \c checked for a cast the program wrote
/// (`value as T`), which stops the program when the `any` holds another type; unchecked where
/// the typechecker narrowed it.
struct AnyUnbox {
  ExprId value = INVALID_ID;
  bool checked = false;
};
struct AnyIs {
  ExprId value = INVALID_ID;
  Type* testType = nullptr;
  bool negate = false;
};

/// An object as a value of a trait it implements: the object and its class's witness table for
/// the trait (\c Program::witnessTables).
struct TraitBox {
  ExprId object = INVALID_ID;
  Type* concreteClass = nullptr;
  std::string witnessTable;
};

struct TupleMake { llvm::SmallVector<ExprId, 4> elements; };
struct AllocClass { Type* classType = nullptr; };
/// A closure: the function \c callee (which takes the environment first) and an environment
/// holding \c captures in order. A capture is a value (copied in), or, for a variable the
/// closure shares with its function (`Local::isBoxed`), the variable's box. A generic lambda
/// has no \c callee: its value is the environment its instantiations are called with
/// (`CallDirect::environment`).
struct ClosureMake {
  std::string callee;
  llvm::SmallVector<ExprId, 4> captures;
};

/// A call of the function named \c callee, whose signature is \c calleeType. For a function
/// that takes an environment (an instantiation of a generic lambda), \c environment is the
/// closure value whose environment it is called with.
struct CallDirect {
  std::string callee;
  Type* calleeType = nullptr;
  llvm::SmallVector<ExprId, 4> args;
  ExprId environment = INVALID_ID;
};

/// A call of the method in slot \c vtableSlot of the receiver's class, whatever that class is
/// at run time; \c receiver is passed first, and \c calleeType is the method's signature as the
/// receiver's static type declares it.
struct CallVirtual {
  ExprId receiver = INVALID_ID;
  std::uint32_t vtableSlot = 0;
  Type* calleeType = nullptr;
  llvm::SmallVector<ExprId, 4> args;
};

/// A call of the requirement in slot \c witnessSlot of a trait value's witness table, on the
/// object it holds. \c calleeType is the requirement's signature (`self` first).
struct CallTrait {
  ExprId receiver = INVALID_ID;
  std::uint32_t witnessSlot = 0;
  Type* calleeType = nullptr;
  llvm::SmallVector<ExprId, 4> args;
};

struct CallClosure {
  ExprId callee = INVALID_ID;
  llvm::SmallVector<ExprId, 4> args;
};

/// A call of a C function with the signature the `func extern` the call names declares for it
/// (two modules may declare one C function with different integer widths).
struct CallExtern {
  ExternId callee = INVALID_ID;
  std::string cName;
  Type* calleeType = nullptr;
  bool isVarArgs = false;
  llvm::SmallVector<ExprId, 4> args;
};

struct CallIntrinsic {
  IntrinsicId id = IntrinsicId::BufferNew;
  llvm::SmallVector<Type*, 2> typeArgs;
  llvm::SmallVector<ExprId, 4> args;
};

/// The text of a number, a bool or a C string, as a `str`. With \c prefix non-empty (and a
/// signed/narrow integer \c value), fused into one `__lesma_rt_str_lit_i64` allocation.
struct FormatToStr {
  ExprId value = INVALID_ID;
  std::string prefix;
};

struct AwaitOp {
  ExprId receiver = INVALID_ID;
  std::string operation;
  llvm::SmallVector<ExprId, 4> args;
};

struct BlockExpr {
  BlockId block = INVALID_ID;
  ExprId tail = INVALID_ID; // INVALID_ID for void blocks
};

struct ShortCircuit {
  bool isAnd = true;
  ExprId lhs = INVALID_ID;
  ExprId rhs = INVALID_ID;
};

/// The value of the local \c id, which gives it up: the slot is null afterwards, so the release
/// where its scope ends does nothing. How a value built over several statements (a constructed
/// object, the result of a `match`) leaves the block that built it.
struct TakeLocal { LocalId id = INVALID_ID; };

/// Added by ArcLower: \c value, an owned reference nothing takes (an argument, a receiver, a
/// discarded result), kept in the temporary \c slot until its statement ends; with \c retain, a
/// borrowed reference that must outlive what it was read from for that long.
struct Temporary {
  LocalId slot = INVALID_ID;
  ExprId value = INVALID_ID;
  bool retain = false;
};

/// In an async function: the handle with which the scheduler resumes it, as an integer.
struct CoroHandle {};

/// In a lambda: the closure being run (its own code and environment), which is how a lambda
/// calls itself by the name of the variable it is stored in.
struct SelfClosure {};

/// Added by ArcLower: the borrowed reference \c value with one more count, for what takes it (a
/// store, a `return`, an element of a tuple).
struct Retain { ExprId value = INVALID_ID; };

/// \c value, a call of a function that can throw, then a look at the thread's error slot: when
/// the call left an error there, \c onError runs instead of what follows (it ends in a
/// `ThrowStmt`). Held as \c value is.
struct ErrorCheck {
  ExprId value = INVALID_ID;
  BlockId onError = INVALID_ID;
};

/// Whether the object a trait value holds is of a class whose ancestry (`|C|B|`, the first entry
/// of every witness table) names \c needle (`|C|`): `e is C` on an `Error`.
struct TraitIs {
  ExprId value = INVALID_ID;
  std::string needle;
};

/// The object a trait value holds, as the class the expression's type names (a value narrowed
/// by `is`). Held as \c value is.
struct TraitUnbox {
  ExprId value = INVALID_ID;
};

/// Whether the object \c value (of a class in a hierarchy) is of the class \c needle names
/// (`|C|`), or a subclass of it: its vtable's first entry lists its classes. An object without a
/// vtable is of its static class, whose classes are \c staticAncestry.
struct ClassIs {
  ExprId value = INVALID_ID;
  std::string needle;
  std::string staticAncestry;
};

using ExprPayload =
    std::variant<ConstInt, ConstFloat, ConstBool, ConstNull, ConstVoid, ConstStr, ConstCstr,
                 LocalRef, GlobalRef, FuncRef, FuncAddress, FieldGet, TupleGet, AddrOfLocal,
                 AddrOfGlobal, AddrOfField, Deref, BinOp, UnaryOp, Cast, UnionWrap, UnionTag,
                 UnionExtract, EnumMake, EnumTag, EnumPayload, AnyBox, AnyUnbox, AnyIs, TraitBox,
                 TupleMake, AllocClass, ClosureMake, CallDirect, CallVirtual, CallTrait,
                 CallClosure, CallExtern, CallIntrinsic, FormatToStr, AwaitOp, BlockExpr,
                 ShortCircuit, TakeLocal, Temporary, Retain, CoroHandle, SelfClosure, ErrorCheck,
                 TraitIs, TraitUnbox, ClassIs>;

struct Expr {
  Type* type = nullptr;
  llvm::SMRange span{};
  Ownership ownership = Ownership::None;
  ExprPayload payload = ConstVoid{};
};

// ── Places & Statements ────────────────────────────────────────────────────────

enum class PlaceKind : std::uint8_t { Local, Global, Field, Deref };

struct Place {
  PlaceKind kind = PlaceKind::Local;
  LocalId local = INVALID_ID;
  GlobalId global = INVALID_ID;
  ExprId base = INVALID_ID; // object for Field, pointer for Deref
  std::uint32_t fieldIndex = 0;
  Type* type = nullptr;
};

struct AssignStmt {
  Place target;
  ExprId value = INVALID_ID;
  bool isInit = false; // the place holds nothing yet
  /// Set by ArcLower: the place holds a reference, released once the new value is stored.
  bool releasesOld = false;
};

/// The start of an async function: it becomes a coroutine with a frame of its own, takes the
/// caller's reference to \c task (which every return path hands back), and from here on
/// returns to its caller at each suspension.
struct CoroBeginStmt { ExprId task = INVALID_ID; };

/// A suspension point: \c registered runs (it hands the coroutine's handle to whatever will
/// resume it); then the coroutine suspends, unless \c conditional and it answered false (what
/// it waits for is ready).
struct CoroSuspendStmt {
  ExprId registered = INVALID_ID;
  bool conditional = false;
};

/// The end of an async function: \c wake runs (it tells the task's waiters, and returns the
/// scheduler's lock, held), the function's reference to the task in \c task goes, the lock is
/// released and the frame is freed.
struct CoroFinishStmt {
  ExprId wake = INVALID_ID;
  LocalId task = INVALID_ID;
};

/// A variable its function shares with closures (`Local::isBoxed`) gets its box: where the
/// declaration runs, so each pass of a loop has a variable of its own.
struct BoxStmt { LocalId local = INVALID_ID; };

struct ExprStmt {
  ExprId value = INVALID_ID;
  bool isProgramResult = false;
};

struct IfStmt {
  ExprId cond = INVALID_ID;
  BlockId thenBlock = INVALID_ID;
  BlockId elseBlock = INVALID_ID; // INVALID_ID if no else
};

struct WhileStmt {
  ExprId cond = INVALID_ID;
  BlockId body = INVALID_ID;
};

struct SwitchCase {
  std::uint64_t tagValue = 0;
  BlockId body = INVALID_ID;
};

struct SwitchStmt {
  ExprId scrutinee = INVALID_ID;
  llvm::SmallVector<SwitchCase, 8> cases;
  BlockId defaultBlock = INVALID_ID;
};

/// The end of `main`: the scheduler's exit hook runs (it stops the idle workers and says whether
/// a task still runs); unless one does, the program's variables are released (\c locals of
/// `main`, then \c globals, both filled by ArcLower) and `--arc-debug` reports what is left;
/// then `main` returns \c exitCode.
struct ProgramEndStmt {
  ExprId exitCode = INVALID_ID;
  std::vector<LocalId> locals;
  std::vector<GlobalId> globals;
};

struct BreakStmt {};
struct ContinueStmt {};
struct ReturnStmt { ExprId value = INVALID_ID; }; // INVALID_ID for void return

// Explicit ARC operations inserted by ArcLower
struct RetainStmt {
  ExprId value = INVALID_ID;
  Type* type = nullptr;
};
struct ReleaseStmt {
  LocalId local = INVALID_ID; // release local slot (and null it if requested)
  ExprId value = INVALID_ID;  // or release an SSA value directly
  Type* type = nullptr;
  bool clearSlot = false;
};
struct TrapStmt { std::string message; };

/// `throw`, and an error a call left: \c error (an owned `Error` trait value) goes to the handler
/// of the innermost `TryStmt` whose body this is in, or, outside any, leaves the function (in the
/// thread's error slot; the function returns a zero result). The trace records \c location
/// ("path:line:column"; empty: nothing).
struct ThrowStmt {
  ExprId error = INVALID_ID;
  std::string location;
};

/// Runs \c body; an error thrown in it (not in a function it calls, which hands the error back
/// through a call's `ErrorCheck`) is stored in \c error and \c handler runs. Control goes on after
/// the statement when either falls through.
struct TryStmt {
  BlockId body = INVALID_ID;
  LocalId error = INVALID_ID;
  BlockId handler = INVALID_ID;
};

using StmtPayload =
    std::variant<AssignStmt, ExprStmt, IfStmt, WhileStmt, SwitchStmt, BreakStmt, ContinueStmt,
                 ReturnStmt, RetainStmt, ReleaseStmt, TrapStmt, BoxStmt, CoroBeginStmt,
                 CoroSuspendStmt, CoroFinishStmt, ProgramEndStmt, ThrowStmt, TryStmt>;

struct Stmt {
  llvm::SMRange span{};
  StmtPayload payload = BreakStmt{};
};

struct Block {
  std::vector<StmtId> stmts;
  llvm::SmallVector<LocalId, 8> declaredLocals; // locals scoped to this block
};

// ── Function & Module ──────────────────────────────────────────────────────────

struct Local {
  std::string name;
  Type* type = nullptr;
  llvm::SMRange span{};
  bool isParam = false;
  bool isMutable = false;
  bool isBoxed = false;          // shared ARC heap box for reassigned captures
  bool isClosurePair = false;    // stored as {code*, env*}
  bool isCaptureEnvSlot = false; // loaded from env param slot `captureIndex`
  /// A parameter declared as an object (not a `*C`, not a `T?`), a `let` that holds one, or the
  /// copy a lambda captured of either: never null.
  bool isNonNull = false;
  /// A parameter of an internal function that takes ownership from its caller (caller passes an
  /// owned reference; callee consumes it directly without retaining).
  bool isOwnedParam = false;
  std::uint32_t captureIndex = 0;
};

enum class Linkage : std::uint8_t {
  Internal, // only this object names it (a lambda, anything of the object with `main`)
  External, // `main`, and what a module's own object defines for the others
  LinkOnce, // an instantiation: every object that uses it holds a copy, all the same
};

struct Function {
  std::string name;
  std::string mangledName;
  /// The file that declares it (an instantiation: the file whose code asked for it).
  std::string home;
  Linkage linkage = Linkage::Internal;
  llvm::SMRange span{};
  Type* returnType = nullptr;
  Type* ownerNominal = nullptr; // owning class or enum type for methods
  std::uint32_t paramCount = 0;
  bool isExported = false;
  bool isMethod = false;
  bool isStaticMethod = false;
  bool isConstructor = false;
  bool isDestructor = false;
  bool isCoroutine = false;
  bool takesClosureEnv = false;  // first LLVM param is ptr env
  bool isVarArgs = false;
  /// The result is declared as an object: never null.
  bool returnsNonNull = false;
  /// Running it drops no reference that storage outside it holds: it stores over no counted
  /// field, element, module variable or shared variable, and runs no code that might. What a
  /// caller reads from such storage stays alive through the call without being held
  /// (`findQuietFunctions` in IR/Effects.h decides; false until it has run).
  bool isQuiet = false;
  std::shared_ptr<const DeclarationAttributes> attributes;

  /// False for a function another object defines.
  [[nodiscard]] auto hasBody() const -> bool { return entryBlock != INVALID_ID; }

  // Function-local flat arenas (trivially copyable for monomorphization!)
  std::vector<Local> locals;
  std::vector<Expr> exprs;
  std::vector<Stmt> stmts;
  std::vector<Block> blocks;
  BlockId entryBlock = INVALID_ID;

  auto addLocal(Local local) -> LocalId {
    auto id = static_cast<LocalId>(locals.size());
    locals.push_back(std::move(local));
    return id;
  }
  auto addExpr(Expr expr) -> ExprId {
    auto id = static_cast<ExprId>(exprs.size());
    exprs.push_back(std::move(expr));
    return id;
  }
  auto addStmt(Stmt stmt) -> StmtId {
    auto id = static_cast<StmtId>(stmts.size());
    stmts.push_back(std::move(stmt));
    return id;
  }
  auto addBlock() -> BlockId {
    auto id = static_cast<BlockId>(blocks.size());
    blocks.emplace_back();
    return id;
  }
};

struct Global {
  std::string name;
  std::string mangledName;
  /// The file that declares it.
  std::string home;
  Type* type = nullptr;
  llvm::SMRange span{};
  bool isMutable = false;
  bool isClosurePair = false;
  /// False for a variable another object defines.
  bool isDefined = true;
  Linkage linkage = Linkage::Internal;
};

/// A C function (`func extern`): called by its own name.
struct ExternDecl {
  std::string name;
  std::string library;
  Type* type = nullptr;
  bool isVarArgs = false;
};

/// What the objects of a class the program creates need beside their fields.
struct ClassInfo {
  Type* type = nullptr;
  /// The functions of its vtable, by slot; empty for a class outside any hierarchy, whose
  /// methods are always called directly.
  std::vector<std::string> vtable;
  /// The `deinit` functions an object runs when it is destroyed: its class's, then each
  /// superclass's.
  std::vector<std::string> deinits;
  /// For a class in a hierarchy: its name and its superclasses' (`|C|Base|`), the first entry of
  /// its vtable, which `is` reads.
  std::string ancestry;
};

/// A whole program: every function that can run, found from `main` (see IR/Lower.cpp). Each
/// function and global records the file it belongs to (\c home), which is what a build that keeps
/// modules as separate objects splits by.
struct Program {
  std::vector<Function> functions;
  std::vector<Global> globals;
  std::vector<ExternDecl> externs;
  std::unordered_map<std::string, FuncId> functionByName;
  std::unordered_map<std::string, GlobalId> globalByName;
  std::unordered_map<std::string, ExternId> externByName;
  /// The classes whose objects the program creates, by mangled type name.
  std::unordered_map<std::string, ClassInfo> classes;
  /// For each class used as a value of a trait: the functions that meet the trait's
  /// requirements, in the trait's order.
  std::unordered_map<std::string, std::vector<std::string>> witnessTables;
  /// For each witness table: the class's name and its superclasses' (`|m.C|m.Base|`), which a
  /// table holds before its functions so `is` can ask a trait value for its object's class.
  std::unordered_map<std::string, std::string> witnessAncestry;
  /// Types lowering made (none exist yet for what the typechecker never spelled).
  std::vector<std::unique_ptr<Type>> extraTypes;
  /// The C libraries (`func extern "lib"`) the program's objects may call into, each with the
  /// functions declared from it: those this object calls, and those the modules whose objects
  /// are linked with it declare.
  std::map<std::string, std::vector<std::string>> libraries;
  /// Some code that can run starts a thread (`__thread_spawn`). A program that never does
  /// counts references without atomics, which also lets short-lived objects be optimized away.
  bool startsThreads = false;
  /// Nothing outside this program names what it defines (no other object is linked with it but
  /// the runtime): everything but `main` can be private to it.
  bool isWhole = true;
  /// The modules whose code other objects supply (`LowerOptions::isPrebuilt`), by file.
  std::unordered_set<std::string> prebuiltModules;
  /// Destroying an object runs only quiet code (`Function::isQuiet`): every `deinit` is.
  bool deinitsAreQuiet = false;

  auto addFunction(Function fn) -> FuncId {
    auto id = static_cast<FuncId>(functions.size());
    functionByName[fn.mangledName] = id;
    functions.push_back(std::move(fn));
    return id;
  }
  auto addGlobal(Global global) -> GlobalId {
    auto id = static_cast<GlobalId>(globals.size());
    globalByName[global.mangledName] = id;
    globals.push_back(std::move(global));
    return id;
  }
  auto addExtern(ExternDecl decl) -> ExternId {
    auto id = static_cast<ExternId>(externs.size());
    externByName[decl.name] = id;
    externs.push_back(std::move(decl));
    return id;
  }
};

/// Structural invariants of \p program that every pass must keep; the messages of those broken.
[[nodiscard]] auto validateProgram(const Program& program) -> std::vector<std::string>;

/// \p program as text, for debugging and tests.
[[nodiscard]] auto dumpProgram(const Program& program) -> std::string;

} // namespace lesma::ir
