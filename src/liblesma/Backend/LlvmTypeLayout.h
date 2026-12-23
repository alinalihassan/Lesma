#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <unordered_map>

#include <llvm/ADT/ArrayRef.h>
#include <llvm/ADT/Twine.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Module.h>

#include "liblesma/Symbol/Type.h"

namespace lesma::backend {

/// Stateless Lesma Type* -> LLVM type layout, ARC runtime helpers, vtables, and type infos.
/// Holds zero AST or SymbolTable state.
class LlvmTypeLayout {
public:
  LlvmTypeLayout(llvm::Module& mod, llvm::IRBuilder<>& builder, bool arcDebug = false,
                 bool arcTrace = false, bool singleThreaded = false, bool isProgramModule = false);

  [[nodiscard]] auto getContext() -> llvm::LLVMContext& { return mod.getContext(); }
  [[nodiscard]] auto getModule() -> llvm::Module& { return mod; }
  [[nodiscard]] auto getBuilder() -> llvm::IRBuilder<>& { return builder; }

  /// LLVM type of a Lesma type as an SSA value (classes & arrays are `ptr`, closures `{ptr, ptr}`).
  [[nodiscard]] auto getValueType(Type* type) -> llvm::Type*;
  /// LLVM type stored inside a struct/tuple/list/local slot (functions stored as `{ptr, ptr}`).
  [[nodiscard]] auto getStoredType(Type* type) -> llvm::Type*;
  /// LLVM struct type for a `TY_CLASS` or `TY_ENUM` payload.
  [[nodiscard]] auto getNominalStructType(Type* type) -> llvm::StructType*;
  /// LLVM struct type for `__buffer<T>` (`{ ptr data, i64 len, i64 cap }`).
  [[nodiscard]] auto getBufferStructType(Type* arrayType) -> llvm::StructType*;
  /// Closure pair struct `{ ptr code, ptr env }`.
  [[nodiscard]] auto getClosurePairType() -> llvm::StructType*;
  /// `lesma.any` struct `{ ptr typeInfo, ptr payload }`.
  [[nodiscard]] auto getAnyStructType() -> llvm::StructType*;
  /// Trait existential struct `{ ptr obj, ptr witnessTable }`.
  [[nodiscard]] auto getTraitExistentialType() -> llvm::StructType*;
  /// ARC header `{ i64 refCount, ptr destroyFn }`.
  [[nodiscard]] auto getArcHeaderType() -> llvm::StructType*;
  /// Nullable-pointer optional representation (`ptr`) if `unionTy` is `T?` for a pointer/class `T`.
  [[nodiscard]] auto nullablePointerUnionMember(Type* unionTy) const -> Type*;
  [[nodiscard]] auto getUnionTagType(Type* unionTy) -> llvm::Type*;
  [[nodiscard]] auto getEnumTagType(Type* enumTy) -> llvm::Type*;
  [[nodiscard]] auto typeAllocSize(llvm::Type* ty) const -> std::uint64_t;

  /// Declare or fetch a C / runtime function with automatic `LesmaRuntime` attributes.
  [[nodiscard]] auto runtimeFunc(llvm::StringRef name, llvm::Type* retTy,
                                 llvm::ArrayRef<llvm::Type*> paramTys, bool varArgs = false)
      -> llvm::FunctionCallee;
  /// Attaches known runtime attributes (`NoUnwind`, memory effects, `NoReturn`/`Cold`) to \p fn.
  auto applyRuntimeAttrs(llvm::Function* fn) -> void;

  /// Memory for objects and buffers: the runtime's small-block allocator, or the C library's on
  /// WebAssembly. A block from either goes back through emitHeapFree (null too).
  [[nodiscard]] auto emitHeapAlloc(llvm::Value* bytes, const llvm::Twine& name = "")
      -> llvm::Value*;
  [[nodiscard]] auto emitHeapRealloc(llvm::Value* block, llvm::Value* bytes) -> llvm::Value*;
  auto emitHeapFree(llvm::Value* block) -> void;

  /// The whole program starts no thread.
  [[nodiscard]] auto isSingleThreaded() const -> bool { return singleThreaded; }

  // ARC operations
  [[nodiscard]] auto emitArcAlloc(llvm::Value* payloadBytes, llvm::Function* destroyFn,
                                  const llvm::Twine& name = "arc") -> llvm::Value*;
  auto emitArcRetainValue(llvm::Value* val, Type* type) -> void;
  auto emitArcReleaseValue(llvm::Value* val, Type* type) -> void;
  /** How the values a variant holds are stored together in its enum's payload: the one value,
   *  or a struct of them. */
  [[nodiscard]] auto getVariantPayloadType(const EnumVariant* variant) -> llvm::Type*;
  auto emitArcRetainPtr(llvm::Value* payloadPtr) -> void;
  auto emitArcReleasePtr(llvm::Value* payloadPtr) -> void;
  /// With \p neverBuilt, for an object whose constructor threw: its fields go (those it never
  /// assigned are still zero), and no `deinit` runs.
  [[nodiscard]] auto getOrCreateDestroyFn(Type* type, bool neverBuilt = false) -> llvm::Function*;
  /// `__lesma_str_literal(bytes, length)`: a new `str` holding a copy of the bytes.
  /** The function a string literal calls: `(bytes, length)` to a new \p strClass. */
  [[nodiscard]] auto getOrCreateStrLiteralFn(Type* strClass) -> llvm::Function*;
  /** The object a string literal is: static, with a count nothing brings near zero (nor to one,
   *  so it is never changed in place). One per text in a module. */
  [[nodiscard]] auto getOrCreateStaticStr(const std::string& text, Type* strClass)
      -> llvm::Constant*;
  /** The one-byte string for \p byte (an integer from 0 to 255), from the runtime's table. */
  [[nodiscard]] auto emitStrOfByte(llvm::Value* byte, Type* strClass) -> llvm::Value*;
  /** The count of a static object. Threads leave a count above \c STATIC_COUNT_FLOOR alone:
   *  they would only take its cache line from each other. */
  static constexpr std::uint64_t STATIC_COUNT = 1ULL << 62U;
  static constexpr std::uint64_t STATIC_COUNT_FLOOR = 1ULL << 61U;
  /** What those objects' variables are called, by which `ShippedIr` knows them. */
  static constexpr const char* STATIC_STR_NAME = "str.lit";
  /** What the runtime is given as the destroy function of a string it builds: none, so it uses
   *  its own one-block layout (and its slab for short strings); under `--arc-debug` the class's,
   *  which counts. */
  [[nodiscard]] auto runtimeStrDestroyArg(Type* strClass) -> llvm::Value*;
  /** Stops the program: \p message on stderr, exit code 1. What a failed check does; the
   *  block it ends is cold, which is how the optimizer and the loop-bounds pass know it. */
  auto emitRuntimeFailure(llvm::StringRef message) -> void;
  /** A conditional branch that almost always goes to \p likely. */
  auto emitLikelyBranch(llvm::Value* condition, llvm::BasicBlock* likely,
                        llvm::BasicBlock* unlikely) -> void;
  /** Under `--arc-debug`: \p delta more objects are alive (the runtime made them). */
  auto emitArcDebugCount(llvm::Value* delta) -> void;
  /** Under `--arc-debug`, at the end of the program: how many objects are still alive, or
   *  (not \p counted) that tasks were still running, so nothing was released. */
  auto emitArcDebugReport(bool counted) -> void;
  /// Frees the counted block whose payload is \p payloadPtr (after its contents are released).
  auto emitArcFree(llvm::Value* payloadPtr) -> void { emitArcFreePayload(payloadPtr); }
  [[nodiscard]] auto getOrCreateArcThreadsActiveFlag(bool defineHere = false)
      -> llvm::GlobalVariable*;
  [[nodiscard]] auto getOrCreateTypeInfoGlobal(Type* type) -> llvm::GlobalVariable*;
  [[nodiscard]] auto getOrCreateVtableGlobal(Type* classTy) -> llvm::GlobalVariable*;

  /// How the layout learns the `deinit` functions an object of a class runs when it is
  /// destroyed (its class's first, then each superclass's).
  auto setDeinitsOf(std::function<std::vector<llvm::Function*>(Type*)> lookup) -> void {
    deinitsOf = std::move(lookup);
  }

  /** A stack slot of the function being emitted, made in its entry block wherever the code that
   *  needs it is: a slot made where it is used is made again on every pass of a loop, and the
   *  stack only shrinks when the function returns. */
  [[nodiscard]] auto entryAlloca(llvm::Type* type) -> llvm::AllocaInst*;

  // TBAA metadata helpers
  auto attachListHeaderTbaa(llvm::Instruction* inst) -> void;
  auto attachListElemTbaa(llvm::Instruction* inst) -> void;
  /** Marks a load or store of an object's field: fields, buffer headers and buffer elements are
   *  separate memory, so a store of one kind never changes what a load of another reads (which
   *  lets a loop's buffer header be read once, outside it). An access through a raw pointer
   *  carries no mark and may be any of them. */
  auto attachFieldTbaa(llvm::Instruction* inst, Type* fieldType) -> void;
  /** How many bytes can always be read through a value declared as \p type: an object's
   *  (never null: the language has `T?` for that), 0 for any other type. */
  [[nodiscard]] auto dereferenceableBytes(Type* type) -> std::uint64_t;
  /** Marks \p load, of field \p index of an object of class \p cls, as never null and all
   *  there when the field is an object, or the buffer of a class that is only its buffer (a
   *  list, whose every constructor makes it; other buffers may be unset). */
  auto attachNonNullFacts(llvm::LoadInst* load, Type* cls, unsigned index) -> void;
  /** Marks \p load as a pointer that is never null and has \p bytes bytes behind it (0: nothing
   *  is known). */
  auto attachObjectFacts(llvm::LoadInst* load, std::uint64_t bytes) -> void;

private:
  llvm::Module& mod;
  llvm::IRBuilder<>& builder;
  bool arcDebug = false;
  bool arcTrace = false;
  bool singleThreaded = false;
  bool isProgramModule = false;

  std::unordered_map<const Type*, llvm::Type*> llvmTypeCache;
  std::unordered_map<std::string, llvm::StructType*> namedStructs;
  llvm::StructType* arcHeaderTy = nullptr;
  llvm::StructType* closurePairTy = nullptr;
  llvm::StructType* anyStructTy = nullptr;
  llvm::StructType* traitExistentialTy = nullptr;

  /// \c getOrCreateStaticStr's objects by text.
  std::unordered_map<std::string, llvm::Constant*> staticStrings;

  std::function<std::vector<llvm::Function*>(Type*)> deinitsOf;
  llvm::MDNode* tbaaRoot = nullptr;
  llvm::MDNode* tbaaListHeader = nullptr;
  llvm::MDNode* tbaaListElem = nullptr;
  llvm::MDNode* tbaaField = nullptr;
  /// A field that holds a buffer: what `LesmaLoopBoundsPass` hoists out of loops.
  llvm::MDNode* tbaaStorage = nullptr;
  /// ARC reference-count slot (`payload - 16`): disjoint from object fields and buffer storage.
  llvm::MDNode* tbaaArcHeader = nullptr;

  auto initTbaa() -> void;
  [[nodiscard]] auto getOrCreateSharedStruct(const std::string& name,
                                             llvm::ArrayRef<llvm::Type*> fields)
      -> llvm::StructType*;
  [[nodiscard]] auto taggedUnionLayout(std::size_t variantCount,
                                       llvm::ArrayRef<llvm::Type*> memberTypes)
      -> std::pair<llvm::Type*, llvm::Type*>;
  [[nodiscard]] auto getOrCreateArcRefcountHelper(bool release) -> llvm::Function*;
  auto emitArcRefcountInline(llvm::Value* payloadPtr, bool release) -> void;
  /** The function that retains (or releases) what a value of the tagged union or enum \p type
   *  holds: by its tag, the member's or variant's counted values. */
  auto getOrCreateTaggedArcFn(Type* type, bool release) -> llvm::Function*;
  auto emitArcFreePayload(llvm::Value* payloadPtr) -> void;
  /** Under `--arc-trace`: prints `[arc] <what> <address>` for the object at \p payloadPtr. */
  auto emitArcTrace(llvm::StringRef what, llvm::Value* payloadPtr) -> void;
  /** The count of live objects `--arc-debug` keeps. */
  [[nodiscard]] auto arcDebugLiveCount() -> llvm::GlobalVariable*;
};

} // namespace lesma::backend
