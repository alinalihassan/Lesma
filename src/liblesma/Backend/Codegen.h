#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <stack>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <llvm/Support/MemoryBuffer.h>

#include <sysexits.h>

namespace llvm {
class DIBuilder;
class DICompileUnit;
class DIFile;
class DISubroutineType;
class DIType;
class GlobalVariable;
class Instruction;
class AllocaInst;
} // namespace llvm

#include <llvm/ADT/StringMap.h>
#include <llvm/ADT/StringSet.h>
#include <llvm/BinaryFormat/Wasm.h>
#include <llvm/ExecutionEngine/Orc/LLJIT.h>
#include <llvm/ExecutionEngine/Orc/ThreadSafeModule.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/GlobalValue.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Module.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Support/SMLoc.h>
#include <llvm/Support/SourceMgr.h>
#include <llvm/Target/TargetMachine.h>

#include "liblesma/AST/ASTVisitor.h"
#include "liblesma/Backend/MangleUtils.h"
#include "liblesma/Common/BuildProfile.h"
#include "liblesma/Common/ExportDiscovery.h"
#include "liblesma/Driver/AnalysisResult.h"
#include "liblesma/Frontend/Parser.h"
#include "liblesma/Symbol/SymbolTable.h"
#include "liblesma/Symbol/Type.h"
#include "liblesma/Symbol/TypeInterner.h"
#include "liblesma/Symbol/TypeUtils.h"
#include "liblesma/Symbol/UnionNarrowingStableKey.h"
#include "liblesma/Symbol/Value.h"

using namespace llvm;
using namespace llvm::orc;

namespace lesma {
using MainFnTy = int(int, char**);

class Class;
class Enum;
class TraitDecl;
class FuncDecl;
class FuncCall;
class LambdaExpr;
class VarDecl;
class ForIn;
class DotOp;
class PackageGraph;
class Timer;

struct ImportedSpecializationState {
  std::unordered_map<std::string, const Class*> genericClasses;
  std::unordered_map<std::string, const Enum*> genericEnums;
  std::unordered_map<std::string, lesma::Type*> specializedClassTypesByKey;
  std::unordered_map<lesma::Type*, std::unordered_map<std::string, lesma::Type*>>
      specializedClassTypeEnvs;
  std::unordered_map<lesma::Type*, lesma::Type*> specializedClassTemplateOf;
  std::unordered_map<lesma::Value*, std::unordered_map<std::string, lesma::Type*>>
      specializationEnvs;
  std::unordered_multimap<std::string, const Class*> codegenClassAstByDisplayName;
  std::unordered_map<std::string, const Enum*> codegenEnumAstByDisplayName;
  std::unordered_map<std::string, std::vector<std::string>> traitRequirementMethodOrder;
  std::unordered_map<std::string, const TraitDecl*> traitDeclByName;
  /** The module's generic functions and methods, which every importer instantiates itself (also
   *  importers after the first, which reuse this state instead of compiling the module again). */
  std::unordered_map<std::string, const FuncDecl*> genericFunctions;
  std::unordered_map<std::string, std::unordered_map<std::string, const FuncDecl*>> genericMethods;
};

enum class SyntheticEnumMethodKind : std::uint8_t { CONSTRUCTOR };

struct SyntheticEnumMethodBody {
  lesma::Value* symbol = nullptr;
  lesma::Type* enumType = nullptr;
  unsigned variantIndex = 0U;
  SyntheticEnumMethodKind kind = SyntheticEnumMethodKind::CONSTRUCTOR;
};

struct ArcTrackedSlot {
  llvm::Value* slot = nullptr;
  lesma::Type* type = nullptr;
  bool storesFuncValuePair = false;
  /** The slot holds a pointer to an ARC object, released as such: a variable's shared box (see
   *  Codegen::emitSharedVariableBox) or the object of a trait value. */
  bool arcObjectPointer = false;
};

/** What a lambda captures, in the order of its environment's slots (see visit(LambdaExpr)). */
struct LambdaCaptureLayout {
  /** The typechecker's captured symbols (each has a shadow in the lambda's body scope). */
  std::vector<lesma::Value*> outers;
  /** The symbols holding them where the lambda is created. */
  std::vector<lesma::Value*> sites;
  std::vector<lesma::Type*> types;
  /** Slots that hold a variable's shared box rather than its value. */
  std::vector<bool> boxed;
  llvm::StructType* envStructTy = nullptr;
  [[nodiscard]] auto empty() const -> bool { return outers.empty(); }
};

struct ModuleArcTrackedRoot {
  llvm::GlobalVariable* slot = nullptr;
  lesma::Type* type = nullptr;
  bool storesFuncValuePair = false;
  std::string debugName;
};

/**
 * State one program's codegen shares across modules: the main module's \c Codegen owns it, and
 * the \c Codegen of every (nested) import borrows it. Imports' codegens never outlive the main
 * one (it keeps them in \c importedCodegens), so they hold plain pointers into this.
 */
/** The `async func` being emitted (see Codegen::emitCoroutineBegin). */
struct CoroutineState {
  llvm::Value* id = nullptr;
  llvm::Value* handle = nullptr;
  /** The function's task: what the call returns, at the coroutine's first suspension. */
  llvm::Value* task = nullptr;
  /** `coro.end` and the return of the task. */
  llvm::BasicBlock* retBlock = nullptr;
  /** Frees the coroutine frame once the body has returned. */
  llvm::BasicBlock* cleanupBlock = nullptr;
};

struct CodegenProgramState {
  explicit CodegenProgramState(std::vector<std::string> imports)
      : context(std::make_unique<LLVMContext>()), importedModules(std::move(imports)) {
    // Instructions, arguments and blocks stay unnamed (as in clang's release builds): naming
    // them costs a StringMap insertion per value and nothing reads them. `-d ir` keeps them.
    context.withContextDo([](LLVMContext* ctx) -> void { ctx->setDiscardValueNames(true); });
  }
  ThreadSafeContext context;
  std::unique_ptr<llvm::TargetMachine> targetMachine;
  std::unique_ptr<LLJIT> jit;
  /// Mangled per-import init symbols. The JIT runs them from \c prepareJit; compiled executables
  /// call them at the start of the main module's \c main.
  std::vector<std::string> pendingModuleInits;
  /// Mangled per-import fini symbols; called by the main module in reverse init order.
  std::vector<std::string> pendingModuleFinis;
  std::vector<std::string> importedModules;
  /// The program's packages (null without a project): symbol names of a registry package's
  /// modules depend on it (MangleUtils::portableModulePath).
  std::shared_ptr<const PackageGraph> packageGraph;
  /// One root scope per imported module, so a nested import (B) sees its importer's (A) imports.
  std::vector<std::unique_ptr<SymbolTable>> importedScopes;
  std::vector<ImportedSpecializationState> importedSpecializationStates;
  /// Named LLVM struct types by name. Lowering a Lesma type in two modules must give one LLVM
  /// type (the modules share one LLVMContext): otherwise calls across modules pass
  /// layout-identical but distinct types, which is invalid IR once the modules are linked.
  std::unordered_map<std::string, std::vector<llvm::StructType*>> structTypes;
  /// The stdlib's objects are compiled when the compiler is built and shipped beside it (see
  /// Codegen::stdlibObjectPath). For each stdlib import module whose objects are used: their
  /// file and, unless they are being written (`lesma build-stdlib-objects`), the objects read
  /// from it (the module itself then only holds declarations). For release builds also the
  /// optimized IR the objects were compiled from (shipped beside them, read lazily): the program
  /// inlines small functions from it and learns what the others do (see
  /// importInlinableDefinitions).
  struct StdlibObject {
    std::string path;
    std::vector<std::unique_ptr<llvm::MemoryBuffer>> objects;
    std::unique_ptr<llvm::Module> optimizedIr;
    bool hasOptimizedIr = false;
  };
  std::unordered_map<const llvm::Module*, StdlibObject> stdlibObjects;
  /// Directory of the stdlib's objects, empty when they are not used: set by the main module's
  /// Codegen for programs built without debug info or ARC diagnostics; `-d ir` clears it.
  std::string stdlibObjectDir;
  /// Compile the stdlib modules missing from \c stdlibObjectDir and write them there.
  bool writeStdlibObjects = false;
  /// The program's build profile (imports' own Codegens are created as debug ones); the stdlib
  /// objects it uses were built for it.
  BuildProfile programProfile = BuildProfile::Debug;
  /// Specialized generic class methods some module could not compile (see
  /// Codegen::UncompilableSpecialization), by LLVM function name: a module that calls one fails.
  struct UncompilableMethod {
    llvm::SMRange span;
    std::string message;
    std::string method;
  };
  std::unordered_map<std::string, UncompilableMethod> uncompilableMethods;
  /// C libraries named by `func extern "lib"` declarations in any module, in first-use order:
  /// loaded into the JIT as they are declared, linked into compiled executables.
  std::vector<std::string> externLibraries;
  /// The C names each of those libraries' declarations name (macOS links a stub listing them).
  std::unordered_map<std::string, std::vector<std::string>> externLibrarySymbols;
};

class Codegen final : public ASTVisitor {
  enum class BuiltinIntrinsicKind : std::uint8_t;

  /// See useBaselineTargetCpu.
  static inline bool baselineTargetCpu = false;

public:
  /** What programs are compiled for: the machine the compiler runs on, or WebAssembly with a
   *  64-bit memory (`wasm64-unknown-emscripten`, linked against Emscripten's standalone libc, so
   *  the module imports only WASI functions). A compiler that itself runs as WebAssembly (the
   *  playground's) only has the second. */
  enum class TargetPlatform : std::uint8_t { Host, Wasm };
  /** Select the target; call before any Codegen exists (the triple is resolved once). */
  static auto useTargetPlatform(TargetPlatform platform) -> void { targetPlatform = platform; }
  [[nodiscard]] static auto targetIsWasm() -> bool {
    return targetPlatform == TargetPlatform::Wasm;
  }
  /** `--target` names: `wasm`; none for anything else. */
  [[nodiscard]] static auto targetPlatformNamed(std::string_view name)
      -> std::optional<TargetPlatform>;
  /** Whether this compiler was built with LLVM's WebAssembly backend and LLD's wasm linker. */
  [[nodiscard]] static auto supportsWasmTarget() -> bool;
  static constexpr const char* WASM_TARGET_TRIPLE = "wasm64-unknown-emscripten";

private:
#ifdef __EMSCRIPTEN__
  static inline TargetPlatform targetPlatform = TargetPlatform::Wasm;
#else
  static inline TargetPlatform targetPlatform = TargetPlatform::Host;
#endif

public:
  /// Directory of the stdlib's objects beside the compiler (see prebuiltStdlibObjectDir).
  static constexpr std::string_view STDLIB_OBJECT_DIR = "stdlib-objects";

private:
  [[nodiscard]] static auto classifyBuiltinIntrinsic(std::string_view name)
      -> std::optional<BuiltinIntrinsicKind>;

  [[nodiscard]] static auto llvmErrorToString(Error err) -> std::string;

  [[nodiscard]] static auto makeCallableSignatureKey(const std::string& name,
                                                     const std::vector<lesma::Type*>& types)
      -> std::string;

  [[nodiscard]] static auto makeResolvedCallableKey(const lesma::Value* symbol) -> std::string;
  /** In a specialization, the non-generic overload of \p functionName that takes exactly
   *  \p argTypes, if any: it is called instead of the generic one the template's call was
   *  checked against. */
  [[nodiscard]] auto findExactNonGenericOverload(const std::string& functionName,
                                                 const std::vector<lesma::Type*>& argTypes)
      -> Value*;

  /** Vtable initializers must reference Function* in the emitting module; imported codegen may
   * still hold pointers into a module that was already moved to the JIT. */
  [[nodiscard]] static auto materializeVtableFunctionPointer(llvm::Module* mod, lesma::Value* rs)
      -> llvm::Constant*;
  /** \p fn, or a hidden external declaration of it in \p mod when another module defines it. */
  [[nodiscard]] static auto declareFunctionIn(llvm::Module* mod, llvm::Function* fn)
      -> llvm::Function*;

  /** A function, extern, class or enum: what a top-level statement above it may need declared. */
  [[nodiscard]] static auto isHoistableTopLevelDeclaration(const Statement* stmt) -> bool;
  [[nodiscard]] static auto typeContainsUnboundGenericImpl(lesma::Type* type,
                                                           std::unordered_set<lesma::Type*>& active)
      -> bool;

  [[nodiscard]] static auto typeContainsUnboundGeneric(lesma::Type* type) -> bool;
  /** \p sub is \p base or one of its subclasses. */
  [[nodiscard]] static auto classDerivesFrom(lesma::Type* sub, lesma::Type* base) -> bool;

  [[nodiscard]] static auto isStrBoxLesmaType(lesma::Type* t) -> bool;

  /// Pointers we may free after copying in \c emitCstrConcatValues: results of \c emitMalloc
  /// (format helpers, prior concat buffers). Excludes literals (\c llvm::Constant / globals), loads
  /// (e.g. \c str.cstr() storage), and any non-malloc calls.
  [[nodiscard]] static auto stripPtrValue(llvm::Value* v) -> llvm::Value*;

  [[nodiscard]] static auto isOwnedMallocCstrBuffer(llvm::Value* v) -> bool;

  /// Set for the main module; imports borrow the main module's (see CodegenProgramState). Declared
  /// first so the LLVM context and JIT outlive everything below that refers to them.
  std::unique_ptr<CodegenProgramState> ownedProgramState;
  CodegenProgramState* programState = nullptr;
  ThreadSafeContext* theContext = nullptr;
  std::unique_ptr<Module> theModule;
  std::unique_ptr<IRBuilder<>> builder;

  LLJIT* theJit = nullptr;
  std::vector<std::string>* pendingModuleInits = nullptr;
  std::vector<std::string>* pendingModuleFinis = nullptr;
  llvm::TargetMachine* targetMachine = nullptr;
  std::unique_ptr<Parser> parser;
  std::shared_ptr<SourceMgr> sourceManager;
  Timer* performanceTimer = nullptr;
  // deque so push_back never invalidates Type* pointers stored in scope (from
  // typecheck). Declared before \c rootScope so symbols are destroyed before the
  // type cache.
  std::deque<std::unique_ptr<lesma::Type>> typeCache;
  /** Shared primitive/pointer types, owned by \c typeCache (see TypeInterner). */
  TypeInterner types{[this](std::unique_ptr<lesma::Type> type) -> lesma::Type* {
    return cacheType(std::move(type));
  }};
  std::unique_ptr<SymbolTable> rootScope; // Owns the root scope
  SymbolTable* scope{};                   // Non-owning navigation pointer
  std::string filename;
  std::string alias;

  std::stack<llvm::BasicBlock*> breakBlocks;
  std::stack<llvm::BasicBlock*> continueBlocks;
  std::vector<std::vector<Statement*>> deferStack;
  /** \c deferStack.size() after \c deferStack.emplace() for the current module/callable unit. */
  std::stack<size_t> deferBaselineStack;
  lesma::Value* currentFunction = nullptr;
  /** Set by callNamedFunction: the function it called (the constructor for a class call). */
  lesma::Value* lastCalledFunctionSymbol = nullptr;
  /** Sets \p ref to \p value and restores the previous value when it goes out of scope. */
  struct ScopeRestore {
    SymbolTable*& ref;
    SymbolTable* saved;
    ScopeRestore(SymbolTable*& target, SymbolTable* value) : ref(target), saved(target) {
      ref = value;
    }
    ~ScopeRestore() { ref = saved; }
    ScopeRestore(const ScopeRestore&) = delete;
    auto operator=(const ScopeRestore&) -> ScopeRestore& = delete;
    ScopeRestore(ScopeRestore&&) = delete;
    auto operator=(ScopeRestore&&) -> ScopeRestore& = delete;
  };
  /** Makes \p env the generic bindings (\c currentGenericTypes) while a specialization is
   *  lowered; restores the previous bindings and \c selfSymbol when it goes out of scope. */
  struct SpecializationScope {
    Codegen& cg;
    std::unordered_map<std::string, lesma::Type*> savedGenerics;
    lesma::Value* savedSelf;
    // \p env may be the current bindings themselves: copy first, then swap the copy in.
    SpecializationScope(Codegen& codegen, const std::unordered_map<std::string, lesma::Type*>& env)
        : cg(codegen), savedGenerics(env), savedSelf(codegen.selfSymbol) {
      std::swap(savedGenerics, cg.currentGenericTypes);
    }
    ~SpecializationScope() {
      cg.currentGenericTypes = std::move(savedGenerics);
      cg.selfSymbol = savedSelf;
    }
    SpecializationScope(const SpecializationScope&) = delete;
    auto operator=(const SpecializationScope&) -> SpecializationScope& = delete;
    SpecializationScope(SpecializationScope&&) = delete;
    auto operator=(SpecializationScope&&) -> SpecializationScope& = delete;
  };
  /** Per defineFunction: the scope a specialized template was declared in (null otherwise). */
  std::vector<SymbolTable*> specializationHomeScopes;

  std::vector<std::string> objectFiles;
  /// macOS: the libSystem stub the executable links against (darwinSystemStub), removed after.
  std::string systemStubFile;
  /// macOS: stubs for the C libraries `func extern "lib"` names (darwinLibraryStub), removed after.
  std::vector<std::string> libraryStubFiles;
  /// IR of every imported module, dependencies first. Each becomes its own object (cached on its
  /// own, see buildObjects); the main module references their symbols.
  std::vector<std::unique_ptr<llvm::Module>> linkedImports;
  std::vector<std::string>* importedModules = nullptr;
  std::vector<std::unique_ptr<SymbolTable>>* importedScopes = nullptr;
  std::vector<ImportedSpecializationState>* importedSpecializationStates = nullptr;
  /** Keeps imported-module typecheck analyses alive while lowering imported ASTs. */
  std::unordered_map<std::string, std::shared_ptr<ImportedModuleAnalysis>> importedModuleAnalyses;
  std::vector<std::unique_ptr<Codegen>> importedCodegens; // Keep imported module codegens alive so
                                                          // Class* in symbols stay valid
  /** Maps `import "m"` alias -> absolute path of `m` (for resolving exported globals). */
  std::unordered_map<std::string, std::string> importAliasToModulePath;
  std::unordered_map<std::string, llvm::StructType*> listStructTypes;
  /// `*Class` argument type per class, for call lowering (appendCallableArgument).
  std::unordered_map<lesma::Type*, lesma::Type*> pointerTypeForClass;
  std::unordered_map<std::string, std::vector<llvm::StructType*>>* sharedStructTypes = nullptr;
  std::vector<std::tuple<lesma::Value*, const FuncDecl*, Value*>> prototypes;
  /** Class AST + constructor symbol for default `new` bodies (no FuncDecl). */
  std::vector<std::pair<lesma::Value*, const Class*>> syntheticConstructorBodies;
  std::vector<SyntheticEnumMethodBody> syntheticEnumMethodBodies;
  std::unordered_map<std::string, const FuncDecl*> genericFunctions;
  /** Whether a specialization of generic \p node takes `self`: a method being compiled in a
   *  method, not a free generic function called from one (`twice(self.v)` in `Box<T>.pair`). */
  [[nodiscard]] auto specializationTakesSelf(const FuncDecl* node) const -> bool;
  /** A generic lambda's captures as laid out by its latest creation (the variable holding it
   *  holds that environment), and each specialization's. */
  std::unordered_map<const lesma::Value*, LambdaCaptureLayout> genericLambdaCaptures;
  std::unordered_map<const lesma::Value*, LambdaCaptureLayout> specializedLambdaCaptures;
  std::vector<std::pair<lesma::Value*, const LambdaExpr*>> lambdaPrototypes;
  llvm::StructType* funcValuePairLlvmType = nullptr;
  std::unordered_map<std::string, std::unordered_map<std::string, const FuncDecl*>> genericMethods;
  std::unordered_map<std::string, const Class*> genericClasses;
  std::unordered_map<std::string, const Enum*> genericEnums;
  std::unordered_map<std::string, lesma::Type*> currentGenericTypes;
  /** Stack of call-site binding maps for `getOrCreateLlvmType` when `currentGenericTypes` is empty
   * (e.g. `Cell.of(7)` nested inside `main`). */
  std::vector<const std::unordered_map<std::string, lesma::Type*>*> genericTypeFallbackStack;
  std::unordered_map<std::string, lesma::Value*> specializedFunctions;
  std::unordered_map<std::string, lesma::Value*> specializedClasses;
  std::unordered_map<lesma::Type*, lesma::Value*> specializedClassSymbolsByType;
  /** A specialized class's own `deinit()` (the template's FuncDecl resolves to the template). */
  std::unordered_map<lesma::Type*, lesma::Value*> specializedClassDeinits;
  std::unordered_map<lesma::Value*, std::unordered_map<std::string, lesma::Type*>>
      specializationEnvs;
  /** While emitting a specialized generic function, maps template \c SymbolTable* from typecheck to
   *  this emission's cloned tables (see \c defineFunction). */
  std::unordered_map<lesma::SymbolTable*, lesma::SymbolTable*> codegenTemplateBodyScopeRemap;
  std::unordered_map<lesma::Type*, std::unordered_map<std::string, lesma::Type*>>
      specializedClassTypeEnvs;
  /** From typecheck: specialized class → template (for lowering `Base<T>` field/super types). */
  std::unordered_map<lesma::Type*, lesma::Type*> specializedClassTemplateOf;
  /** From typecheck: stable specialization key -> canonical specialized class type. */
  std::unordered_map<std::string, lesma::Type*> specializedClassTypesByKey;
  std::unordered_map<std::string, std::vector<std::string>> traitRequirementMethodOrder;
  std::unordered_map<std::string, const TraitDecl*> traitDeclByName;
  std::unordered_map<std::string, llvm::GlobalVariable*> witnessGlobalCache;
  std::unordered_map<std::string, llvm::GlobalVariable*> anyTypeInfoGlobals;
  std::unordered_map<lesma::Type*, llvm::GlobalVariable*> classVtableGlobals;
  std::unordered_map<std::string, llvm::Function*> arcDestroyFns;
  std::unordered_map<std::string, llvm::Function*> arcPayloadDestroyFns;
  std::unordered_map<std::string, llvm::Function*> arcStorageRetainFns;
  std::unordered_map<std::string, llvm::Function*> arcStorageReleaseFns;
  std::unordered_map<std::string, llvm::Function*> arcClosureDestroyFns;
  std::unordered_map<lesma::Type*, const Class*> codegenClassAstByType;
  std::unordered_multimap<std::string, const Class*> codegenClassAstByDisplayName;
  std::unordered_map<lesma::Type*, const Enum*> codegenEnumAstByType;
  std::unordered_map<std::string, const Enum*> codegenEnumAstByDisplayName;
  std::unordered_map<std::string, llvm::Function*> traitThunkCache;
  // deque so push_back never invalidates pointers to existing elements (used in
  // prototypes)
  std::deque<std::unique_ptr<lesma::Value>> methodSelfSymbols;
  llvm::Function* topLevelFunc;
  MainFnTy* mainFuncAddress = nullptr;
  Value* selfSymbol = nullptr;
  llvm::StructType* arcHeaderLlvmType = nullptr;
  llvm::MDNode* tbaaListHeaderTag = nullptr;
  llvm::MDNode* tbaaListElemTag = nullptr;
  llvm::MDNode* tbaaListStorageTag = nullptr;
  llvm::MDNode* tbaaArcHeaderTag = nullptr;
  llvm::Function* arcDebugDeltaFn = nullptr;
  llvm::Function* arcDebugReportFn = nullptr;
  llvm::Function* arcDebugCleanupBeginFn = nullptr;
  llvm::Function* arcDebugCleanupStepFn = nullptr;
  llvm::Function* moduleCleanupFn = nullptr;
  std::vector<std::vector<ArcTrackedSlot>> arcOwnedSlotFrames;
  /** Per function (pushed with arcOwnedSlotFrames): the slots of the owned temporaries the
   *  current statements deferred (deferOwnedTemporary), released at each statement's end. */
  struct StatementTemporary {
    llvm::AllocaInst* slot;
    lesma::Type* type;
  };
  struct StatementTemporaryFrame {
    /** The function whose statements these are: known from its first statement or temporary. A
     *  helper emitted in the middle of a statement (without a frame of its own) keeps its
     *  temporaries alive instead. */
    llvm::Function* function = nullptr;
    std::vector<StatementTemporary> pending;
  };
  std::vector<StatementTemporaryFrame> statementTemporaryFrames;
  /** What the assignments of the current statement stored a value into that may point into a
   *  temporary's raw storage (see finishStatementTemporaries). */
  enum class BorrowedStore : uint8_t { None, LocalVariable, Escaping };
  BorrowedStore statementBorrowedStore = BorrowedStore::None;
  /** A generic class method whose body does not compile for one specialization (`list<T>`'s
   *  `contains` uses `==`, which `list<Foo>` lacks when Foo defines none): its function became a
   *  stub, and the error is reported only if the program calls it (see
   *  reportUsedUncompilableSpecializations). */
  struct UncompilableSpecialization {
    llvm::Function* fn;
    llvm::SMRange span;
    std::string message;
    std::string method; ///< e.g. `list<Foo>.contains`
  };
  std::vector<UncompilableSpecialization> uncompilableSpecializations;
  /** A variable re-declared in a block (see visit(VarDecl)): what its symbol meant before. */
  struct BlockRebinding {
    lesma::Value* symbol;
    llvm::Value* storage;
    lesma::Type* type;
    bool isMutable;
    bool storedInBox;
    bool storesPair;
    bool closureUsesEnvParameter;
  };
  std::vector<BlockRebinding> blockRebindings;
  /** Specialized generic class methods whose bodies compiled: unused ones that call an
   *  uncompilable specialization are dropped with it. */
  std::unordered_set<llvm::Function*> compiledSpecializedMethods;
  /** Per frame: where an exit (a `return` before the function's end) released the frame's slots,
   *  and how many slots existed then. A slot registered later in codegen order (`let x` in a
   *  block after an early `return` in a loop body) still holds the previous iteration's value
   *  there, so popArcOwnedSlotFrame adds its release at each such exit. */
  struct ArcSlotFrameExit {
    llvm::BasicBlock* block;
    llvm::Instruction* after; // last instruction emitted at the exit, or null for an empty block
    size_t releasedSlots;
  };
  std::vector<std::vector<ArcSlotFrameExit>> arcOwnedSlotFrameExits;
  std::vector<ModuleArcTrackedRoot> moduleArcTrackedRoots;
  bool isBreak = false;
  bool isReturn = false;
  bool isAssignment = false;
  bool isJit = false;
  bool isMain = true;
  /** `main`'s slot for the exit code the `@main` function returned (null without one). */
  llvm::AllocaInst* programExitCode = nullptr;
  bool emitDebugInfo = false;
  /// An import whose objects come from the stdlib object cache: emit declarations (and the
  /// metadata importers need) but no function bodies.
  /** Scope of the module a `m.f(...)` call names, for the next call (see genFuncCall). */
  SymbolTable* moduleQualifiedCallScope = nullptr;
  bool declarationsOnly = false;
  bool emitArcDebug = false;
  bool emitArcTrace = false;
  std::size_t lambdaCounter = 0U;
  BuildProfile profile = BuildProfile::Release;
  /** `if x is T` / else: maps parameter/local symbol → union variant index for narrowed loads. */
  std::vector<std::unordered_map<UnionNarrowingStableKey, unsigned, UnionNarrowingStableKeyHash,
                                 UnionNarrowingStableKeyEq>>
      unionNarrowVariantStack;

  /** Pushes a non-empty narrow map onto \c unionNarrowVariantStack in the ctor and pops in the
   * dtor so the stack stays balanced if nested codegen throws (e.g. \c CodegenError). */
  struct UnionNarrowingScope {
    using MapTy = std::unordered_map<UnionNarrowingStableKey, unsigned, UnionNarrowingStableKeyHash,
                                     UnionNarrowingStableKeyEq>;
    UnionNarrowingScope(std::vector<MapTy>& stackRef, MapTy&& map)
        : stack(stackRef), pushed(!map.empty()) {
      if (pushed) {
        stack.push_back(std::move(map));
      }
    }
    ~UnionNarrowingScope() {
      if (pushed) {
        stack.pop_back();
      }
    }
    UnionNarrowingScope(const UnionNarrowingScope&) = delete;
    auto operator=(const UnionNarrowingScope&) -> UnionNarrowingScope& = delete;
    UnionNarrowingScope(UnionNarrowingScope&&) = delete;
    auto operator=(UnionNarrowingScope&&) -> UnionNarrowingScope& = delete;

  private:
    std::vector<MapTy>& stack;
    bool pushed;
  };

  std::unique_ptr<llvm::DIBuilder> diBuilder;
  llvm::DICompileUnit* diCompileUnit = nullptr;
  llvm::DIFile* moduleDiFile = nullptr;
  llvm::DISubroutineType* emptyDiSubroutineType = nullptr;
  std::unordered_map<unsigned, llvm::DIFile*> diFileByBufferId;

public:
  /** Called when a program run by the JIT calls `exit` (which ends the process without returning
   *  to the Driver), before its output is flushed; null: nothing. */
  static auto setJitExitHook(void (*hook)()) -> void { jitExitHook = hook; }
  /** Codegen lowers a module using the semantic scope and type cache produced
   * by the typechecker. */
  /** \p program is null for the main module (which then owns the program state, with \p imports
   *  as its import list) and the main module's state for an import. */
  Codegen(std::unique_ptr<Parser> parser, std::shared_ptr<SourceMgr> srcMgr,
          const std::string& filename, std::vector<std::string> imports, bool jit, bool main,
          std::string alias = "", CodegenProgramState* program = nullptr,
          std::unique_ptr<SymbolTable> preScope = nullptr,
          std::vector<std::unique_ptr<lesma::Type>> preTypeCache = {},
          std::unordered_map<lesma::Type*, std::unordered_map<std::string, lesma::Type*>>
              preSpecializedClassTypeEnvs = {},
          std::unordered_map<lesma::Type*, lesma::Type*> preSpecializedClassTemplateOf = {},
          std::unordered_map<std::string, lesma::Type*> preSpecializedClassTypesByKey = {},
          std::unordered_map<std::string, std::shared_ptr<ImportedModuleAnalysis>>
              preImportedModuleAnalyses = {},
          Timer* performanceTimer = nullptr, bool emitDebug = false, bool emitArcDebug = false,
          bool emitArcTrace = false, BuildProfile profileArg = BuildProfile::Release);
  ~Codegen() override;
  /** Generate every module's IR in full (`-d ir`): the stdlib's prebuilt objects are not used. */
  auto disableStdlibObjectReuse() -> void { programState->stdlibObjectDir.clear(); }
  /** The program's packages (null without a project); call before run(). */
  auto setPackageGraph(std::shared_ptr<const PackageGraph> graph) -> void {
    programState->packageGraph = std::move(graph);
  }
  /** Keep the names of instructions, arguments and blocks (for `-d ir`); call before run(). */
  auto keepValueNames() -> void {
    theContext->withContextDo([](LLVMContext* ctx) -> void { ctx->setDiscardValueNames(false); });
  }
  /** `lesma build-stdlib-objects`: compile the stdlib modules this program imports and write
   *  their objects to \p dir, where Codegen::prebuiltStdlibObjectDir finds them. */
  auto writeStdlibObjectsTo(const std::string& dir) -> void {
    programState->stdlibObjectDir = dir;
    programState->writeStdlibObjects = true;
  }
  /** Generate code for the target's baseline CPU instead of the host's (call before any
   *  Codegen): the stdlib objects shipped with the compiler run on any CPU of the target. */
  static auto useBaselineTargetCpu() -> void { baselineTargetCpu = true; }

  Codegen(const Codegen&) = delete;
  auto operator=(const Codegen&) -> Codegen& = delete;
  Codegen(Codegen&&) = delete;
  auto operator=(Codegen&&) -> Codegen& = delete;

  [[nodiscard]] auto moduleToString() const -> std::string;
  auto run() -> void;
  /** Object code for the program module: reused from the object cache when this exact IR was
   *  compiled before with the same settings, otherwise built for \p profile and code-generated
   *  (in parallel for large modules). \p dumpIr prints the optimized IR and bypasses the cache. */
  auto buildObjects(BuildProfile profile, bool dumpIr)
      -> std::vector<std::unique_ptr<llvm::MemoryBuffer>>;
  auto prepareJit(std::vector<std::unique_ptr<llvm::MemoryBuffer>> objects) -> void;
  /** Run the JIT'd program's `main` with \p args as its argv (argv[0] first). */
  auto executeJit(const std::vector<std::string>& args = {}) -> int;
  /** Write \p objects next to \p output and link them into the executable \p output. */
  auto writeAndLinkExecutable(const std::string& output,
                              std::vector<std::unique_ptr<llvm::MemoryBuffer>> objects) -> void;
  auto optimize(BuildProfile profile) -> void;

  /** Debug builds (LESMA_VERIFY_IR): verify \p fn, throwing "<what>" and the verifier's report
   *  at \p span. Release builds verify each module once, in buildObjects. */
  static auto verifyFunctionOrThrow(llvm::Function& fn, llvm::SMRange span, const std::string& what)
      -> void;
  /** Verify the current module's IR; throws CodegenError with the verifier's report. */
  auto verifyIrModuleOrThrow(const std::string& contextLabel) const -> void;

protected:
  [[nodiscard]] static auto codegenOptLevelFor(BuildProfile profile, bool arcDebug)
      -> llvm::CodeGenOptLevel;
  /** The oldest macOS that executables run on: $MACOSX_DEPLOYMENT_TARGET (as clang and rustc
   *  read it), else the compiler's own (LESMA_MACOS_DEPLOYMENT_TARGET). */
  [[nodiscard]] static auto macosDeploymentTarget() -> const std::string&;
  /** The triple programs are compiled for (see TargetPlatform); for macOS with the deployment
   *  target as its OS version, so objects and executables agree on it. */
  [[nodiscard]] static auto targetTriple() -> const llvm::Triple&;
  [[nodiscard]] static auto hostTargetCpuAndFeatures()
      -> const std::pair<std::string, std::string>&;
  [[nodiscard]] static auto createHostTargetMachine(llvm::CodeGenOptLevel level)
      -> std::unique_ptr<llvm::TargetMachine>;
  /** `$LESMA_CACHE_DIR`, else `~/.lesma/cache`; none when `$LESMA_NO_CACHE` is set. */
  [[nodiscard]] static auto objectCacheDir() -> std::optional<std::string>;
  /** Identifies the compiler build (cached and shipped objects are only valid for the build that
   *  made them): the executable's linker-generated UUID / GNU build ID. */
  [[nodiscard]] static auto compilerBuildIdentity() -> const std::string&;
  /** The UUID (Mach-O) or GNU build ID (ELF) of the running executable, as hex; empty if none. */
  [[nodiscard]] static auto executableBuildId() -> std::string;
  /** The stdlib's objects shipped with the compiler: `stdlib-objects/` beside the executable
   *  (build tree) or `../lib/lesma/stdlib-objects/` (install); empty if there are none. */
  [[nodiscard]] static auto prebuiltStdlibObjectDir() -> const std::string&;
  /** Runtime libraries shipped with the compiler (Linux: compiler-rt's builtins; WebAssembly:
   *  Emscripten's libc in `wasm/`): `lesma-runtime/` beside the executable or
   *  `../lib/lesma/runtime/`; empty if there are none. */
  [[nodiscard]] static auto runtimeLibraryDir() -> const std::string&;
  /** \p besideExecutable in the compiler's directory, else `../lib/`\p installed (an install). */
  [[nodiscard]] static auto directoryBesideCompiler(const std::filesystem::path& besideExecutable,
                                                    const std::filesystem::path& installed)
      -> std::string;
  /** XXH3-128 of \p data as 32 hex digits. */
  [[nodiscard]] static auto hash128Hex(llvm::StringRef data) -> std::string;
  /** Run \p task(0 .. count-1) on a thread pool; the message of each task's LesmaError, if any. */
  static auto runInParallel(size_t count, const char* threadName,
                            llvm::function_ref<void(size_t)> task) -> std::vector<std::string>;

public:
  /** Whether a program built with these settings uses the stdlib's shipped objects (without
   *  debug info or ARC diagnostics, when the compiler has them). */
  [[nodiscard]] static auto usesStdlibObjects(bool emitDebug, bool emitArcDebug) -> bool;

protected:
  [[nodiscard]] auto objectCacheKey(llvm::ArrayRef<char> bitcode, BuildProfile profile) const
      -> std::string;
  /** The optimized IR shipped beside the stdlib's release objects at \p objectPath. */
  [[nodiscard]] static auto stdlibIrPath(const std::string& objectPath) -> std::string;
  /** Read the optimized IR shipped with the stdlib objects at \p objectPath into the program's
   *  context, function bodies on demand; null if it is missing or unreadable. */
  [[nodiscard]] auto readStdlibIr(const std::string& objectPath) -> std::unique_ptr<llvm::Module>;
  [[nodiscard]] static auto readCachedObjects(const std::string& path)
      -> std::optional<std::vector<std::unique_ptr<llvm::MemoryBuffer>>>;
  /** Write \p objects to \p path atomically (creating its directory); false on failure. */
  static auto writeCachedObjects(const std::string& path,
                                 const std::vector<std::unique_ptr<llvm::MemoryBuffer>>& objects)
      -> bool;
  static auto pruneObjectCache(const std::string& dir) -> void;
  [[nodiscard]] static auto emitObjectBuffer(llvm::Module& mod, llvm::TargetMachine& tm)
      -> std::unique_ptr<llvm::MemoryBuffer>;
  /** Code-generate the (optimized) \p mod, split across threads when it is large and
   *  \p allowSplit (the IR verified). */
  [[nodiscard]] static auto codegenModule(llvm::Module& mod, llvm::CodeGenOptLevel level,
                                          bool allowSplit, const std::string& moduleTag,
                                          llvm::TargetMachine* reuseTm = nullptr)
      -> std::vector<std::unique_ptr<llvm::MemoryBuffer>>;
  /** How a module is code-generated as several objects, each on its own thread: the partition
   *  that defines each function (by name). */
  struct CodegenPartitionPlan {
    unsigned count = 1;
    llvm::StringMap<unsigned> owners;
  };
  /** Decide whether \p mod is worth code-generating on several threads and, if so, prepare it:
   *  local symbols the partitions share become hidden externals (named after \p moduleTag) and
   *  every function definition gets a partition, balanced by size. */
  [[nodiscard]] static auto planCodegenPartitions(llvm::Module& mod, const std::string& moduleTag)
      -> CodegenPartitionPlan;
  /** A local constant every partition that uses it keeps its own copy of. */
  [[nodiscard]] static auto isSharedCodegenConstant(const llvm::GlobalObject& gv) -> bool;
  /** Partition \p partition of the module in \p bitcode (written after planCodegenPartitions):
   *  only the bodies of the functions it owns are read. */
  [[nodiscard]] static auto
  readCodegenPartition(llvm::ArrayRef<char> bitcode, llvm::LLVMContext& ctx,
                       const CodegenPartitionPlan& plan, unsigned partition)
      -> std::unique_ptr<llvm::Module>;
  /** Code-generate every partition of the module in \p bitcode, one object each. */
  [[nodiscard]] static auto codegenPartitions(llvm::ArrayRef<char> bitcode,
                                              const CodegenPartitionPlan& plan,
                                              llvm::CodeGenOptLevel level)
      -> std::vector<std::unique_ptr<llvm::MemoryBuffer>>;
  /** Optimize and code-generate a module given as bitcode, in its own LLVMContext. */
  [[nodiscard]] static auto optimizeAndCodegenBitcode(llvm::ArrayRef<char> bitcode,
                                                      BuildProfile profile,
                                                      llvm::CodeGenOptLevel level,
                                                      const std::string& moduleTag, bool allowSplit)
      -> std::vector<std::unique_ptr<llvm::MemoryBuffer>>;
  /** Whether a debug build must still run LLVM's pipeline over \p mod: coroutines are split in
   *  it, which adds functions, so such a module is not partitioned for code generation first. */
  [[nodiscard]] static auto moduleHasCoroutines(const llvm::Module& mod) -> bool;
  static auto runOptimizationPipeline(llvm::Module& mod, llvm::TargetMachine& tm,
                                      BuildProfile profile) -> void;

  auto initializeTargetMachine() -> std::unique_ptr<llvm::TargetMachine>;
  auto initializeModule() -> std::unique_ptr<Module>;
  auto initializeJit() -> std::unique_ptr<LLJIT>;
  /** JITLink plugin: an object's symbols outside the interface it was added with (see
   *  prepareJit) become local before pruning, so code no other object references is dropped
   *  instead of linked. */
  class JitUnreferencedSymbolPruner;
  /** JIT definition generator for the C libraries `func extern "lib"` names: a library is loaded
   *  the first time the JIT looks up one of its functions, so importing a module that could call
   *  it (`requests` and libcurl) costs nothing unless the program does. */
  class ExternLibraryGenerator;
  /** `exit` for JIT-ed programs: run jitExitHook, flush stdio and _Exit, skipping the compiler's
   *  destructors. */
  [[noreturn]] static auto exitFromJitProgram(int64_t code) -> void;
  static inline void (*jitExitHook)() = nullptr;
  /** File of the objects of stdlib module \p canonicalPath imported under \p alias (symbols are
   *  mangled with it) in \c stdlibObjectDir, or nullopt when the stdlib's objects are not used.
   *  Named after the sources it is built from (the module, the prelude and the modules it
   *  imports, \p imports, directly or not), the module, the compiler build, target and -O level
   *  (not the IR, so a hit is known before any IR is generated). */
  [[nodiscard]] auto stdlibObjectPath(
      const std::string& canonicalPath, const std::string& alias,
      const std::unordered_map<std::string, std::shared_ptr<ImportedModuleAnalysis>>& imports) const
      -> std::optional<std::string>;
  static auto keepDebuggableSymbols(llvm::Module& mod) -> void;
  auto initializeTopLevel() -> llvm::Function*;

  auto initializeDebugMetadata() -> void;
  auto finalizeDebugMetadata() -> void;
  auto getOrCreateDiFileForBuffer(unsigned bufferId) -> llvm::DIFile*;
  auto getDiTypeForLlvmType(llvm::Type* t) -> llvm::DIType*;
  /** Debug-info file and line of \p span (the module's file, line 1, without one). */
  auto debugFileAndLine(llvm::SMRange span) -> std::pair<llvm::DIFile*, unsigned>;
  auto attachFunctionDebugInfo(llvm::Function* f, llvm::StringRef displayName,
                               llvm::StringRef linkageName, llvm::SMRange declSpan,
                               llvm::GlobalValue::LinkageTypes linkage, bool isMainSubprogram)
      -> void;
  auto emitParameterDebugDeclare(llvm::Function* fn, llvm::Value* storage, llvm::StringRef name,
                                 unsigned dwArgNo, llvm::DIFile* file, unsigned line,
                                 llvm::Type* paramLlvmTy, llvm::Instruction* insertBefore) -> void;
  /** \p boxedValueType: the alloca holds a pointer to the variable's shared box, which holds a
   *  value of this type. */
  auto emitAutoVarDebugDeclare(llvm::AllocaInst* allocaInst, llvm::StringRef name,
                               llvm::SMRange span, llvm::Instruction* insertBefore,
                               llvm::Type* boxedValueType = nullptr) -> void;
  auto setDebugLoc(llvm::SMRange span) -> void;
  /** Alloca in \p fn's entry block (after PHIs) so LLVM mem2reg can promote loop/stack slots. */
  auto createAllocaInEntry(llvm::Function* fn, llvm::Type* elemTy, const std::string& name)
      -> llvm::AllocaInst*;
  auto emitEntryNullInit(llvm::AllocaInst* slot, llvm::Type* storageTy) -> void;

  [[nodiscard]] auto lookupUnionNarrowVariant(lesma::Value* sym) const -> std::optional<unsigned>;
  auto fillCodegenUnionNarrowVariantMap(
      const If* node, unsigned blockIndex,
      std::unordered_map<UnionNarrowingStableKey, unsigned, UnionNarrowingStableKeyHash,
                         UnionNarrowingStableKeyEq>& out) -> void;
  auto emitUnionWrapValue(llvm::SMRange span, lesma::Value* val, lesma::Type* unionTy,
                          unsigned variantIndex) -> std::unique_ptr<lesma::Value>;
  /** Wrap \p val into \p unionTy at \p variantIndex using existing alloca \p destSlot (union
   * struct). */
  auto emitUnionWrapValueToSlot(llvm::SMRange span, lesma::Value* val, lesma::Type* unionTy,
                                unsigned variantIndex, llvm::Value* destSlot,
                                bool retainBorrowedPayload = true) -> std::unique_ptr<lesma::Value>;
  [[nodiscard]] auto unionVariantIndexOf(lesma::Type* unionTy, lesma::Type* memberTy) const
      -> std::optional<unsigned>;
  /** Index of the `null` member of union \p unionTy, if it has one. */
  [[nodiscard]] static auto unionNullMemberIndex(lesma::Type* unionTy) -> std::optional<unsigned>;
  /** \p value if it is already an address, else an entry-block slot of \p type holding it. */
  auto spillToSlot(llvm::Value* value, llvm::Type* type, const std::string& name) -> llvm::Value*;
  /** The non-null member of a union stored as a nullable pointer (`T?` with T an object, a
   *  `str` or a list: `{ptr}`, null meaning `null`), else null. See "Value layout" in AGENTS.md. */
  [[nodiscard]] auto nullablePointerUnionMember(lesma::Type* type) -> lesma::Type*;
  /** Whether values of \p type are pointers that are never null (objects, lists). */
  [[nodiscard]] static auto isNonNullPointerRepresentation(lesma::Type* type) -> bool;
  /** `{ptr}`: the LLVM type of every nullable-pointer union. */
  [[nodiscard]] auto getNullablePointerUnionLlvmType() -> llvm::StructType*;
  /** `{tag, payload}` for \p unionTy, computed from its members as they lower now. */
  [[nodiscard]] auto taggedUnionLlvmType(lesma::Type* unionTy) -> llvm::StructType*;
  /** The member index of the nullable-pointer union \p unionTy that \p pointer stands for. */
  auto emitNullablePointerUnionTag(lesma::Type* unionTy, llvm::Value* pointer,
                                   const llvm::Twine& name) -> llvm::Value*;
  /** The member index (tag) of the union value \p aggregate, in either layout. */
  auto emitUnionTagFromValue(lesma::Type* unionTy, llvm::Value* aggregate, const llvm::Twine& name)
      -> llvm::Value*;
  /** The tag of the union or enum stored at \p slot, named \p name (its address `name.ptr`). */
  auto emitTagLoad(lesma::Type* taggedTy, llvm::Value* slot, const llvm::Twine& name)
      -> llvm::Value*;
  /** \p value as \p storedTy (int/float conversion, or a same-size bitcast); null if neither
   *  applies. Instructions are named `name.ic` / `.fc` / `.cast`. */
  auto coerceToStorageType(llvm::Value* value, llvm::Type* storedTy, bool isSigned,
                           const llvm::Twine& name) -> llvm::Value*;
  /** A new block named \p name, appended to \p parent when given. */
  auto createBlock(const llvm::Twine& name, llvm::Function* parent = nullptr) -> llvm::BasicBlock*;
  auto emitUnionPayloadLoadFromSlot(llvm::Value* unionAllocaPtr, lesma::Type* unionTy,
                                    lesma::Type* memberTy) -> llvm::Value*;
  [[nodiscard]] auto getOrCreateEnumTagLlvmType(lesma::Type* enumTy) -> llvm::Type*;
  /** Tag and payload types of a tagged union with \p memberCount members: the payload is an
   *  array of i64 that holds the largest of \p payloadTypes. */
  auto taggedUnionLayout(std::size_t memberCount, llvm::ArrayRef<llvm::Type*> payloadTypes)
      -> std::pair<llvm::Type*, llvm::Type*>;
  auto setEnumStructBody(lesma::Type* enumTy, llvm::StructType* st) -> void;
  [[nodiscard]] auto getEnumVariantAggregatePayloadType(lesma::Type* enumTy, unsigned variantIndex)
      -> lesma::Type*;
  auto emitEnumPayloadLoadFromSlot(llvm::Value* enumAllocaPtr, lesma::Type* enumTy,
                                   unsigned variantIndex) -> llvm::Value*;
  /// Enum types whose equality is being expanded (see emitEnumEquality).
  std::vector<lesma::Type*> enumEqualityInProgress;
  /** Whether two values of \p type are equal, as `==` decides it (an `i1`): numbers and pointers
   *  by value, a class through its `==` operator when it has one (so `str` by content) and by
   *  identity otherwise, an enum through emitEnumEquality. Null for a type this cannot compare
   *  (tuples, unions, functions). */
  auto emitValuesEqual(std::unique_ptr<lesma::Value>& result, llvm::SMRange span, lesma::Type* type,
                       llvm::Value* left, llvm::Value* right) -> llvm::Value*;
  /** Whether two values of the enum \p enumTy are the same variant holding equal payloads (an
   *  `i1`). Payloads emitValuesEqual cannot compare count as equal. */
  auto emitEnumEquality(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                        lesma::Type* enumTy, llvm::Value* left, llvm::Value* right) -> llvm::Value*;
  auto emitEnumConstructValue(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                              lesma::Type* enumTy, unsigned variantIndex,
                              const std::vector<lesma::Value*>& payloadValues)
      -> std::unique_ptr<lesma::Value>;
  /** A variant of \p enumTy without a payload, as a constant: comparisons with it fold, so a
   *  condition on a constant (`platform.os == OS.Linux`) is known while compiling. */
  auto enumVariantConstant(lesma::Type* enumTy, unsigned variantIndex) -> llvm::Constant*;
  [[nodiscard]] auto getOptionalPayloadType(lesma::Type* type) const -> lesma::Type*;
  auto materializeNarrowedUnionValue(lesma::Value* value, lesma::Type* narrowedType,
                                     const std::string& tempName) -> std::unique_ptr<lesma::Value>;
  auto getOrCreateAnyTypeInfoGlobal(lesma::Type* type) -> llvm::GlobalVariable*;
  auto emitAnyTypeInfoPtr(lesma::Type* type) -> llvm::Value*;
  /** The lowered builtin `str` class visible from this module (its own or an import's). */
  auto resolveBuiltinStrClass() -> lesma::Type*;
  /** Fill \p failBlock: report a failed cast from `any` and exit. */
  auto emitAnyCastFailure(llvm::BasicBlock* failBlock) -> void;
  auto emitAnyTypeInfoMatches(llvm::Value* typeInfo, lesma::Type* candidate,
                              const llvm::Twine& name = "any.type.match") -> llvm::Value*;
  auto emitBoxToAny(llvm::SMRange span, lesma::Value* value, lesma::Type* anyType)
      -> std::unique_ptr<lesma::Value>;
  auto emitUnboxFromAny(llvm::SMRange span, lesma::Value* value, lesma::Type* targetType)
      -> std::unique_ptr<lesma::Value>;
  auto emitAnyIsCheck(llvm::SMRange span, lesma::Value* value, lesma::Type* testType, bool negate)
      -> std::unique_ptr<lesma::Value>;

  auto linkObjectFileWithLld(const std::string& objFilename) -> void;
  /** Link \p objects into the WebAssembly module \p output with LLD's wasm linker, against the
   *  Emscripten libc shipped in wasmRuntimeDir(): a standalone module whose only imports are
   *  WASI's (and `env.emscripten_notify_memory_growth`), run by `tools/wasm/run.mjs`. */
  auto linkWasmExecutable(const std::string& output,
                          const std::vector<std::unique_ptr<llvm::MemoryBuffer>>& objects) -> void;
  /** `wasm/` in runtimeLibraryDir(): crt1.o and Emscripten's libc, allocator and builtins. */
  [[nodiscard]] static auto wasmRuntimeDir() -> std::string;
  /** WebAssembly checks a call's signature against the function's, and Lesma's `int` is 64 bits
   *  where C's is 32: `func extern rand() -> int` or `exit(code: int)` would not link. For every
   *  C function \p mod declares and calls, read the signature its definition has in the runtime
   *  libraries (wasmLibrarySignature) and, where only widths differ, call it through a wrapper
   *  that converts the arguments and the result (a variadic function: at each call). */
  static auto adaptExternsToWasmLibraries(llvm::Module& mod) -> void;
  /** Turns calls of C's `fma` (`math.fma`) into LLVM's fused multiply-add intrinsic. */
  static auto useFusedMultiplyAddInstruction(llvm::Module& mod) -> void;
  /** The wasm parameter and result types of the function \p name as the runtime libraries
   *  (wasmRuntimeDir) define it; null when they do not. Results are kept for the process. */
  [[nodiscard]] static auto wasmLibrarySignature(llvm::StringRef name)
      -> const llvm::wasm::WasmSignature*;
  class WasmRuntimeLibraries;
  /** Register LLVM's backend for the target platform (and the host's, for the JIT). */
  static auto initializeLlvmTargets() -> void;
  /** `&x` for a variable \p expr of plain data: its storage, so C can write through it. Null
   *  for anything else (which gets the address of a copy). */
  auto addressOfScalarVariable(const Expression* expr) -> std::unique_ptr<lesma::Value>;
  /** The operator of \p node applied to operands that are already lowered. */
  /** `lhs op rhs` of \p node: the whole assignment, or one target of `a, b = b, a`. */
  auto emitAssignment(const Assignment* node, const Expression* lhsTarget, const Expression* rhs)
      -> std::unique_ptr<lesma::Value>;
  /** `a, b = b, a`: every value first, then each target. */
  auto emitParallelAssignment(const Assignment* node) -> std::unique_ptr<lesma::Value>;
  auto emitBinaryOpOnValues(const BinaryOp* node, std::unique_ptr<lesma::Value> left,
                            std::unique_ptr<lesma::Value> right) -> std::unique_ptr<lesma::Value>;
  /** `==` / `!=` where an operand is an optional `T?` (and neither is `null`): null equals only
   *  null, otherwise the payloads are compared. Null when this does not apply. */
  /** Whether \p classTy (or its generic template) declares the method \p operatorName. */
  auto classDeclaresOperator(lesma::Type* classTy, const std::string& operatorName) -> bool;
  /** Whether an operator method taking \p paramTypes exists in this module's scope or an
   *  imported module's (a class can reach a module that never imported its own). */
  auto declaresOperatorFor(const std::string& operatorName,
                           const std::vector<lesma::Type*>& paramTypes) -> bool;
  /** `a == b` / `!=` on two values of one union type (same member type, equal values). */
  auto emitUnionEquality(const BinaryOp* node, lesma::Value* left, lesma::Value* right)
      -> std::unique_ptr<lesma::Value>;
  auto emitOptionalEquality(const BinaryOp* node, lesma::Value* left, lesma::Value* right)
      -> std::unique_ptr<lesma::Value>;
  /** `a == b` / `!=` on two tuples: element by element, each as its own `==` / `!=`, stopping at
   *  the first that decides. Null when the operands are not both tuples. */
  auto emitTupleEquality(const BinaryOp* node, lesma::Value* left, lesma::Value* right)
      -> std::unique_ptr<lesma::Value>;
  /** The i1 "is null" test of an optional value (a tagged union with a null arm). */
  auto emitOptionalIsNull(lesma::Value* optional) -> llvm::Value*;
  /** The constant the typechecker computed for an expression of integer literals used as a
   *  sized integer (Expression::getConstantIntegerType), else null. */
  auto constantIntegerExpression(const Expression* node) -> std::unique_ptr<lesma::Value>;
  /** `and` / `or` after \p left is lowered: branch to the right operand only when needed. */
  auto emitShortCircuitLogical(const BinaryOp* node, lesma::Value* left)
      -> std::unique_ptr<lesma::Value>;
  /** Define the body of prototypes[\p index] (a function or method declared earlier). */
  auto defineMethodPrototype(std::unique_ptr<lesma::Value>& result, size_t index) -> void;
  /** A generic class method of a specialization that nothing calls (yet). */
  auto isUnusedSpecializedMethod(lesma::Value* fn) -> bool;
  /** The class a `*Class` receiver type points to; null for other types. */
  static auto receiverClassType(lesma::Type* receiverType) -> lesma::Type*;
  /** receiverClassType of \p fn's first parameter (a method's `self`). */
  static auto firstParameterClassType(lesma::Value* fn) -> lesma::Type*;
  /** Define a specialized generic class method; if its body does not compile for these type
   *  arguments, leave a trapping stub and remember the error (see UncompilableSpecialization). */
  auto defineSpecializedMethodOrStub(std::unique_ptr<lesma::Value>& result, lesma::Value* value,
                                     const FuncDecl* node) -> void;
  /** Replace \p fn's body with one that reports \p message and exits, keeping its linkage.
   *  Reached only through objects compiled without the error check (the shipped stdlib's). */
  auto replaceBodyWithRuntimeError(llvm::Function* fn, const std::string& message) -> void;
  /** Throw the error of the first uncompilable specialization the module calls. */
  auto reportUsedUncompilableSpecializations() -> void;
  /** In the program's `main` \p mainFn: save argc/argv and define the functions that return
   *  them (codegen::runtime::PROGRAM_ARGC / PROGRAM_ARGV). */
  auto emitProgramArgumentAccessors(llvm::Function* mainFn) -> void;
  /** Record that the program calls into the C library \p library (`func extern "lib"`); a JIT
   *  run loads it now, so its symbols resolve when the program's objects are linked. */
  auto useExternLibrary(llvm::SMRange span, const std::string& library) -> void;
  /** The file that provides C library \p library on this host: a path (it contains '/') as is;
   *  on macOS the leaf name `lib<name>.dylib`, which dlopen finds in the dyld shared cache; on
   *  Linux `lib<name>.so` or its versioned soname (`libcurl.so.4`) from the system library
   *  directories, so the development package is not needed. Empty if there is none. */
  [[nodiscard]] static auto findExternLibrary(const std::string& library) -> std::string;
  /** Remove import objects (and \p mainObject) after linking, unless kept for DWARF debug maps. */
  auto removeIntermediateObjects(const std::string& mainObject) -> void;
  /** A text stub (TBD) of libSystem exporting exactly the symbols \p objects leave undefined:
   *  macOS executables link only libSystem, so the linker needs no SDK. dyld binds them in
   *  libSystem.B.dylib and its re-exported libraries, and a name it lacks fails at launch, as it
   *  does under `lesma run`. */
  [[nodiscard]] static auto
  darwinSystemStub(const std::vector<std::unique_ptr<llvm::MemoryBuffer>>& objects,
                   const llvm::Triple& triple, const llvm::StringSet<>& otherLibrarySymbols)
      -> std::string;
  /** A text stub (.tbd) for C library \p library exporting \p symbols (C names), installed at
   *  the path its dylib is loaded from (the dyld shared cache for system libraries), so a macOS
   *  executable links it without an SDK. */
  /** The stubs (libraryStubFiles) of C libraries the linked \p executable imports nothing from. */
  [[nodiscard]] auto darwinUnusedLibraryStubs(const std::string& executable)
      -> std::vector<std::string>;
  [[nodiscard]] static auto darwinLibraryStub(const std::string& library,
                                              const std::vector<std::string>& symbols,
                                              const llvm::Triple& triple) -> std::string;
  /** A TBD stub for the dylib \p installName exporting \p symbols (as linked: `_name`). */
  [[nodiscard]] static auto darwinTbdStub(const llvm::Triple& triple,
                                          const std::string& installName, int version,
                                          const std::vector<std::string>& symbols) -> std::string;
  /** Call \p fn with every symbol's name and whether it is undefined in \p object. */
  static auto forEachObjectSymbol(const llvm::object::ObjectFile& object,
                                  llvm::function_ref<void(llvm::StringRef, bool)> fn) -> void;
  static auto writeFile(const std::string& path, llvm::StringRef contents) -> void;
  /** Write \p contents to a new temporary file and return its path. */
  static auto writeTemporaryFile(const llvm::Twine& prefix, llvm::StringRef suffix,
                                 const char* what, llvm::StringRef contents) -> std::string;
  /** What a Linux (glibc) executable links besides the program's objects, without the C
   *  development files or GCC a C compiler driver would use: before the objects, the dynamic
   *  loader the compiler itself runs with; after them, the libc.so.6 and libm.so.6 the compiler
   *  has loaded (their symbol versions are what the executable records) and compiler-rt's
   *  builtins in place of libgcc. The startup code is elfStartObject. */
  struct ElfStartupLinkArgs {
    std::vector<std::string> before;
    std::vector<std::string> after;
  };
  [[nodiscard]] static auto elfStartupLinkArgs(const llvm::Triple& triple) -> ElfStartupLinkArgs;
  /** `_start` (what glibc's crt1.o provides: hands main, argc and argv to __libc_start_main)
   *  and the initializer it passes along, which runs .init_array (glibc before 2.34 leaves that
   *  to it; later ones ignore it and run .init_array themselves). */
  [[nodiscard]] static auto elfStartObject(const llvm::Triple& triple)
      -> std::unique_ptr<llvm::MemoryBuffer>;
  /** The loaded shared library \p soname's path, or empty. */
  [[nodiscard]] static auto loadedLibraryPath(const char* soname) -> std::string;
  /** The program interpreter (PT_INTERP) of the running compiler, or empty. */
  [[nodiscard]] static auto ownProgramInterpreter() -> std::string;
  /** Run LLD with \p args (argv[0] picks the flavor); returns its exit code. */
  /** Release \p value if it is an owned (+1) temporary, and mark it released. */
  auto releaseOwnedTemporary(lesma::Value* value) -> void;
  /** releaseOwnedTemporary, unless \p resultMayBorrow (the result of the call it was passed to
   *  may point into its raw storage, TypeUtils::mayBorrowRawStorage): then deferOwnedTemporary. */
  auto releaseOrDeferOwnedTemporary(lesma::Value* value, bool resultMayBorrow) -> void;
  /** Keeps the owned temporary \p value alive until the end of the full statement (as C++ and
   *  Swift do), in a slot of the function's that every exit releases too. */
  auto deferOwnedTemporary(lesma::Value* value) -> void;
  /** Where the statement starting now records its deferred temporaries (see visit(Compound)). */
  [[nodiscard]] auto statementTemporaryMark() -> size_t;
  /** The end of statement \p stmt: releases the temporaries it deferred since \p mark, or keeps
   *  them while a variable it declares or assigns may point into one of them. */
  auto finishStatementTemporaries(size_t mark, const Statement* stmt) -> void;
  /** Releases the temporaries deferred since \p mark and empties their slots. */
  auto releaseStatementTemporaries(size_t mark) -> void;
  /** Gives up the temporaries deferred since \p mark without releasing them (a value that may
   *  point into one outlives the function): empties their slots so no exit releases them. */
  auto abandonStatementTemporaries(size_t mark) -> void;
  /** Before a `return` of a \p returnType value: releases the temporaries the returned
   *  expression deferred since \p mark, or gives them up if the result may point into one. */
  auto finishReturnTemporaries(size_t mark, lesma::Type* returnType) -> void;
  /** Stops tracking the temporaries deferred since \p mark: their slots hold them until the
   *  statement runs again or the function returns. */
  auto keepStatementTemporaries(size_t mark) -> void;
  /** `==` / `!=` on these class operands (without an operator) compares identity: they are typed
   *  `C` or `*C` (a list element is typed by the class) but both held by pointer. Not used in a
   *  specialized generic body, where `==` on a T without the operator is an error
   *  (`list<T>.contains`). */
  [[nodiscard]] static auto comparesByReference(lesma::Type* finalType, lesma::Value* left,
                                                lesma::Value* right) -> bool;
  /** Comparison on a class value through its operator method, or nullptr when it has none. */
  auto callClassComparisonOverload(std::unique_ptr<lesma::Value>& result, const BinaryOp* node,
                                   lesma::Value* left, lesma::Value* right)
      -> std::unique_ptr<lesma::Value>;
  /** Release the owned result of a call used as a statement (`f()`, `obj.m()`). */
  /** The `@main` function's result (an `int`, or none) becomes the program's exit code. */
  auto storeProgramExitCode(const lesma::Value* value) -> void;
  auto releaseDiscardedCallResult(std::unique_ptr<lesma::Value>& result,
                                  const Expression* expression) -> void;
  /** Before a declaration inside a loop stores into its slot, release the previous iteration's
   *  value. */
  auto releaseLoopSlotBeforeReinit(llvm::Value* slot, lesma::Type* type, bool storesFuncValuePair)
      -> void;
  /** How `__hash` hashes a value of a type (None: not hashable, `__hashable` is false). */
  enum class HashKeyKind : std::uint8_t { None, Integer, Float, String };
  [[nodiscard]] static auto hashKeyKind(lesma::Type* type) -> HashKeyKind;
  /** 64-bit hash of \p value consistent with `==` (see hashKeyKind). */
  auto emitHashValue(lesma::Type* type, llvm::Value* value) -> llvm::Value*;
  auto getOrCreateStrHashFunction() -> llvm::Function*;
  /** The LLVM struct for a class/enum declaration, shared by every Type object that views it
   *  (\p reused: an existing one was returned, its body is set or being set elsewhere). */
  auto getOrCreateDeclaredStruct(lesma::Type* type, bool& reused) -> llvm::StructType*;
  /** A struct named \p name with exactly \p elements, shared across the program's modules. */
  auto getOrCreateSharedStruct(llvm::StringRef name, llvm::ArrayRef<llvm::Type*> elements)
      -> llvm::StructType*;
  /** \p fresh (named \p name, body already set) or an identical struct another module made
   *  under the same name; registers \p fresh when it is the first. */
  auto unifySharedStruct(const std::string& name, llvm::StructType* fresh) -> llvm::StructType*;
  /** Give compiler-generated ODR definitions (generic instantiations, ARC helpers, vtables)
   *  weak_odr linkage so identical copies from several modules merge when linked. */
  static auto markOdrDefinitions(llvm::Module& mod) -> void;
  /** Ready the program for code generation: release builds with the object cache keep imports as
   *  separate modules (ODR linkage, small callees imported for inlining); otherwise link them
   *  into the program module. Then internalize all but `main` and drop dead code. */
  auto prepareProgramModules() -> void;
  /** Turn the program's copies of ODR functions an import also defines into declarations. */
  auto dropDefinitionsImportsProvide() -> void;
  /** The modules the program's calls into imports resolve to, in import order: each import's
   *  IR, or for stdlib imports compiled with the compiler, the optimized IR shipped with them. */
  [[nodiscard]] auto importDefinitionSources() const -> std::vector<llvm::Module*>;
  /** Copy small import functions the program calls into it as available_externally. */
  auto importInlinableDefinitions(llvm::Module& dest) -> void;
  /** The same for every import compiled with the program (not taken from a shipped object). */
  auto importInlinableDefinitionsIntoImports() -> void;
  /** Give the program's declarations of shipped stdlib functions the attributes LLVM inferred
   *  for their definitions (memory effects, nounwind, ...), so calls it does not inline still
   *  optimize like calls within one module. */
  auto annotateShippedDeclarations() -> void;
  /** Clone \p srcFn's body into the declaration \p destFn (another module); false if it uses
   *  something another module cannot reference. */
  static auto importDefinitionInto(llvm::Function& srcFn, llvm::Function& destFn) -> bool;
  static auto collectReferencedGlobals(const llvm::Function& fn,
                                       llvm::SmallPtrSetImpl<const llvm::GlobalValue*>& out)
      -> void;
  [[nodiscard]] static auto runLld(const std::vector<const char*>& args) -> int;

  /** Compiles (or reuses) the module \p filepath (absolute, or relative to this module's file),
   *  and binds what the import names. */
  auto compileModule(llvm::SMRange span, const std::string& filepath, const std::string& alias,
                     bool importAll, bool importToScope,
                     const std::vector<ImportedNameBinding>& importedNames) -> void;
  /** The program's packages; null without a project. */
  [[nodiscard]] auto packageGraph() const -> const PackageGraph* {
    return programState->packageGraph.get();
  }
  /** \p fn, timed as \p phase of \p file with -t (CodegenImport.cpp). */
  template <typename F>
  auto timedFile(const char* phase, const std::string& file, F&& fn) -> decltype(auto);
  /** The binding of \p importName in a `from m import ...` list; null if it is not named. */
  [[nodiscard]] static auto findImportedName(const std::vector<ImportedNameBinding>& importedNames,
                                             const std::string& importName)
      -> const ImportedNameBinding*;
  auto insertImportAlias(const std::string& moduleAlias, bool importToScope,
                         const std::string& importedModuleAbsolutePath) -> void;
  auto exposeImportedSymbols(llvm::SMRange span, SymbolTable* importedScope, bool importAll,
                             bool importToScope,
                             const std::vector<ImportedNameBinding>& importedNames) -> void;

  auto visit(const Statement* node) -> std::unique_ptr<lesma::Value> override;
  auto visit(const Compound* node) -> std::unique_ptr<lesma::Value> override;
  auto visit(const VarDecl* node) -> std::unique_ptr<lesma::Value> override;
  auto visit(const If* node) -> std::unique_ptr<lesma::Value> override;
  auto visit(const While* node) -> std::unique_ptr<lesma::Value> override;
  auto visit(const ForIn* node) -> std::unique_ptr<lesma::Value> override;
  auto visit(const Import* node) -> std::unique_ptr<lesma::Value> override;
  auto visit(const ReExport* node) -> std::unique_ptr<lesma::Value> override;
  /** The class a method's mangled name names (`m=>Param::new...` -> `Param`); empty if none. */
  [[nodiscard]] static auto methodClassName(const std::string& mangledMethod) -> std::string;
  auto visit(const TypeAlias* node) -> std::unique_ptr<lesma::Value> override;
  auto visit(const Enum* node) -> std::unique_ptr<lesma::Value> override;
  auto visit(const Class* node) -> std::unique_ptr<lesma::Value> override;
  auto visit(const TraitDecl* node) -> std::unique_ptr<lesma::Value> override;
  auto visit(const FuncDecl* node) -> std::unique_ptr<lesma::Value> override;
  auto visit(const ExternFuncDecl* node) -> std::unique_ptr<lesma::Value> override;
  auto visit(const Assignment* node) -> std::unique_ptr<lesma::Value> override;
  auto visit(const Break* node) -> std::unique_ptr<lesma::Value> override;
  auto visit(const Continue* node) -> std::unique_ptr<lesma::Value> override;
  auto visit(const Return* node) -> std::unique_ptr<lesma::Value> override;
  auto visit(const Defer* node) -> std::unique_ptr<lesma::Value> override;
  /** Emit deferred statements in LIFO order (last \c defer registered runs first). */
  auto runDeferredStatements(std::vector<Statement*> const& stmts) -> void;
  /** Call after \c deferStack.emplace() for module / function / lambda / ctor bodies. */
  auto pushDeferBaseline() -> void;
  /** Run defers for all active loop frames, then this callable's defer list (for \c return). */
  auto flushDeferredFramesForReturn() -> void;
  /** Run every defer frame from the innermost down to \p lowestFrame (inclusive), keeping them. */
  auto runDeferredFramesDownTo(size_t lowestFrame) -> void;
  /** Defers, then ARC-owned locals: everything a callable runs before \c ret. */
  auto emitReturnExitCleanups() -> void;
  /** End of loop iteration / \c break / \c continue: run the innermost loop defer frame if any. */
  auto finishLoopDeferFrameIfAny() -> void;
  /** End of a loop body: unless it already left, jump to \p next. */
  auto finishLoopBody(llvm::BasicBlock* next) -> void;
  /** The loop body about to be visited: visit(Compound) runs the loop's defers at its end. */
  const Compound* loopBodyStarting = nullptr;
  /** `break` / `continue`: run the loop's defers and jump to the innermost of \p targets. */
  auto emitLoopJump(llvm::SMRange span, const std::stack<llvm::BasicBlock*>& targets,
                    const char* outsideLoopMessage) -> void;
  /** The value of an expression of type `void`. */
  auto makeVoidValue() -> std::unique_ptr<lesma::Value>;
  auto visit(const UnimplementedStatement* node) -> std::unique_ptr<lesma::Value> override;
  auto visit(const ExpressionStatement* node) -> std::unique_ptr<lesma::Value> override;

  auto visit(const Expression* node) -> std::unique_ptr<lesma::Value> override;
  auto visit(const FuncCall* node) -> std::unique_ptr<lesma::Value> override;
  auto visit(const CallExpr* node) -> std::unique_ptr<lesma::Value> override;
  auto visit(const LambdaExpr* node) -> std::unique_ptr<lesma::Value> override;
  auto visit(const BinaryOp* node) -> std::unique_ptr<lesma::Value> override;
  auto visit(const SubscriptOp* node) -> std::unique_ptr<lesma::Value> override;
  auto visit(const DotOp* node) -> std::unique_ptr<lesma::Value> override;
  void lowerDotOpSuperMethodCall(std::unique_ptr<lesma::Value>& result, const DotOp* node);
  auto visit(const CastOp* node) -> std::unique_ptr<lesma::Value> override;
  auto visit(const IsOp* node) -> std::unique_ptr<lesma::Value> override;
  auto visit(const MatchExpr* node) -> std::unique_ptr<lesma::Value> override;
  auto visit(const BlockExpr* node) -> std::unique_ptr<lesma::Value> override;
  auto visit(const UnaryOp* node) -> std::unique_ptr<lesma::Value> override;
  auto visit(const Literal* node) -> std::unique_ptr<lesma::Value> override;
  auto visit(const SuperExpr* node) -> std::unique_ptr<lesma::Value> override;
  auto visit(const StringInterpolation* node) -> std::unique_ptr<lesma::Value> override;
  auto visit(const ListLiteral* node) -> std::unique_ptr<lesma::Value> override;
  auto visit(const DictLiteral* node) -> std::unique_ptr<lesma::Value> override;
  auto visit(const TupleLiteral* node) -> std::unique_ptr<lesma::Value> override;
  auto visit(const Else* node) -> std::unique_ptr<lesma::Value> override;

  auto visit(const TypeExpr* node) -> std::unique_ptr<lesma::Value> override;

  auto cast(std::unique_ptr<lesma::Value>& result, llvm::SMRange span, lesma::Value* val,
            lesma::Type* type) -> std::unique_ptr<lesma::Value>;
  /** \p val wrapped into (or widened to) union \p type; null when no member takes it. */
  auto castToUnion(std::unique_ptr<lesma::Value>& result, llvm::SMRange span, lesma::Value* val,
                   lesma::Type* type) -> std::unique_ptr<lesma::Value>;
  /** Whether a value of type \p from can be stored as union member \p to as is (same handle). */
  auto unionArmAccepts(std::unique_ptr<lesma::Value>& result, lesma::Type* from, lesma::Type* to)
      -> bool;

  auto getMangledName(llvm::SMRange span, std::string funcName,
                      const std::vector<lesma::Type*>& paramTypes, bool isMethod = false,
                      std::string alias = "") -> std::string;

  auto genFuncCall(std::unique_ptr<lesma::Value>& result, const FuncCall* node,
                   const std::vector<lesma::Value*>& extraParams) -> std::unique_ptr<lesma::Value>;
  /** A call to a C function (`func extern`): a function argument is passed as its code pointer,
   *  which is what C calls, instead of the pointer to a closure pair that Lesma functions take
   *  (C then called into the pair's bytes). A closure with captured variables has nowhere to
   *  put them: passing one stops the program with a message. */
  auto passFunctionPointersToC(lesma::Value* callee, std::vector<llvm::Value*>& args) -> void;
  /** An argument in a C variadic function's `...`: a `str` as its C string, then C's default
   *  argument promotions (`float32` to `double`, integers narrower than `int` to `int`). */
  auto emitCVariadicArgument(llvm::SMRange span, lesma::Type* type, llvm::Value* value)
      -> llvm::Value*;
  auto appendCallableArgument(lesma::Value* arg, std::vector<lesma::Type*>& paramTypes,
                              std::vector<llvm::Value*>& paramsLLVM) -> void;
  /** Visit positional args; \p storage owns values, \p argsOut holds raw pointers into it. */
  /** Retains an argument read from a place the callee could assign (see the definition). */
  auto holdArgumentReadFromSharedStorage(lesma::Value* value) -> void;
  /** Releases the arguments held since \p mark (the size of heldArguments when a call began). */
  auto releaseArgumentsHeldSince(size_t mark) -> void;
  struct HeldArgument {
    lesma::Type* type;
    llvm::Value* value;
    bool isPair;
  };
  /// Arguments and receivers retained for the calls being lowered, innermost call last.
  std::vector<HeldArgument> heldArguments;
  /// While converting a call's argument to its parameter type (see
  /// convertArgumentForBorrowingParameter): a value wrapped into a union shares the argument's
  /// references instead of retaining them.
  bool borrowUnionWrapPayloads = false;
  /// Stack slots that hold a reference of their own, released when their frame ends
  /// (registerArcOwnedSlot).
  llvm::SmallPtrSet<llvm::AllocaInst*, 32> arcOwnedSlotSet;
  /** \p arg converted to \p paramType for a parameter, which borrows it. A plain value wrapped
   *  into a union parameter (`Node(left, right)` with `left: Node?` fields) is the same reference
   *  retagged: the argument keeps it alive for the call (an owned one is released after it), so
   *  the union needs no reference of its own, and retaining it only to release it after the call
   *  cost two count updates per argument. Other conversions are unchanged. */
  auto convertArgumentForBorrowingParameter(std::unique_ptr<lesma::Value>& result,
                                            llvm::SMRange span, lesma::Value* arg,
                                            lesma::Type* paramType)
      -> std::unique_ptr<lesma::Value>;
  auto evaluateCallArgValues(std::unique_ptr<lesma::Value>& result, const FuncCall* call,
                             std::vector<std::unique_ptr<lesma::Value>>& storage,
                             std::vector<lesma::Value*>& argsOut) -> void;
  auto evaluateCallExplicitTypeArgs(std::unique_ptr<lesma::Value>& result, const FuncCall* call,
                                    std::vector<lesma::Type*>& typesOut) -> void;
  /** A call's evaluated arguments (\c values point into \c storage) and explicit type args. */
  struct EvaluatedCallArgs {
    std::vector<std::unique_ptr<lesma::Value>> storage;
    std::vector<lesma::Value*> values;
    std::vector<lesma::Type*> explicitTypes;
  };
  auto evaluateCallArgs(std::unique_ptr<lesma::Value>& result, const FuncCall* call)
      -> EvaluatedCallArgs;
  /** What `a.b` / `a.b()` names: an identifier or a call (the other is null). Throws for anything
   *  else, naming what it found when \p describeFound. */
  [[nodiscard]] auto dotMember(const DotOp* node, bool describeFound) const
      -> std::pair<const Literal*, const FuncCall*>;
  auto emitPayloadlessEnumVariant(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                                  lesma::Type* enumType, const std::string& name)
      -> std::unique_ptr<lesma::Value>;
  /** Narrows a union-typed \p result to \p flowType (the typechecker's flow-sensitive type). */
  auto applyFlowNarrowing(std::unique_ptr<lesma::Value>& result, lesma::Type* flowType,
                          const char* name) -> void;
  /** Power, bitwise or arithmetic \p op on operands promoted to \p finalType; null if it does not
   *  apply to that type. */
  [[nodiscard]] auto emitPromotedBinary(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                                        TokenType op, std::unique_ptr<lesma::Value>& left,
                                        std::unique_ptr<lesma::Value>& right,
                                        lesma::Type* finalType) -> std::unique_ptr<lesma::Value>;
  [[nodiscard]] static auto comparisonPredicate(TokenType op, lesma::Type* type)
      -> llvm::CmpInst::Predicate;
  /** The type both operands of binary \p op are converted to (null when there is none). */
  [[nodiscard]] static auto binaryOperandType(TokenType op, lesma::Type* left, lesma::Type* right)
      -> lesma::Type*;
  /** Call `llvm.trap` and end the block. */
  auto emitTrap() -> void;
  /** `+` for `+=` and so on; \c NULL_TOKEN for a token that is not a compound assignment. */
  [[nodiscard]] static auto compoundAssignBinaryOperator(TokenType compoundOp) -> TokenType;
  /** A new ARC object of class \p classType with its vtable pointer set. */
  auto emitClassObjectAlloc(lesma::Type* classType, const llvm::Twine& name) -> llvm::Value*;
  /** Pieces of a list/dict literal: the buffer's header, its element storage (null when empty),
   *  one evaluated element stored (retained unless owned) at \p index, and the header's fields. */
  auto emitBufferHeaderAlloc(lesma::Type* bufferType, const llvm::Twine& name) -> llvm::Value*;
  auto emitBufferLiteralData(llvm::Type* storedType, size_t count, const llvm::Twine& name)
      -> llvm::Value*;
  auto emitStoreLiteralElement(const Expression* element, llvm::SMRange literalSpan,
                               llvm::SMRange elementSpan, lesma::Type* elementType,
                               llvm::Type* storedType, llvm::Value* dataPtr, size_t index,
                               const char* slotName) -> void;
  auto emitInitBufferHeader(lesma::Type* bufferType, llvm::Value* header, llvm::Value* dataPtr,
                            size_t count) -> void;
  auto callNamedFunction(
      std::unique_ptr<lesma::Value>& result, llvm::SMRange span, const std::string& functionName,
      const std::vector<lesma::Type*>& paramTypes, const std::vector<llvm::Value*>& paramsLLVM,
      const std::vector<lesma::Type*>& explicitTypeArgs = {},
      Value* typecheckCalleeFallback = nullptr, lesma::Type* allocatedClassMonomorph = nullptr,
      const std::vector<std::pair<std::string, lesma::Type*>>* genericBindingHint = nullptr)
      -> std::unique_ptr<lesma::Value>;
  auto callListMethodByName(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                            lesma::Value* receiver, const std::string& methodName,
                            const std::vector<lesma::Value*>& args = {})
      -> std::unique_ptr<lesma::Value>;
  /** \p value as a buffer element of \p elementType, retained unless it is already owned. */
  auto emitStoredElementValue(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                              lesma::Value* value, lesma::Type* elementType) -> llvm::Value*;
  [[nodiscard]] auto findEnumTemplateAst(lesma::Type* templateType) const -> const Enum*;
  /** \p type with the current specialization's bindings substituted (as is outside one). */
  auto substituteCurrentGenerics(lesma::Type* type) -> lesma::Type*;
  /** A call's +1 result of \p returnType (a function result is a closure pair). */
  auto makeCallResult(lesma::Type* returnType, llvm::Value* value) -> std::unique_ptr<lesma::Value>;
  /** Call \p call through \p binding, a function value bound under its name in a child scope. */
  auto callThroughBinding(std::unique_ptr<lesma::Value>& result, const FuncCall* call,
                          std::unique_ptr<lesma::Value> binding) -> std::unique_ptr<lesma::Value>;
  /** True for methods lowered via buffer unwrapping (list-like class layout). */
  [[nodiscard]] auto isBuiltinListBuiltinMethodName(const std::string& methodName) const -> bool;
  /** True when class layout matches stdlib list (single __buffer field; not dict keys+vals). */
  [[nodiscard]] auto classHasSingleBufferStorageField(lesma::Type* classTy) const -> bool;
  /** `unionValue.method(...)` when every union member is a class with a compatible method. */
  auto emitUnionClassMethodDispatch(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                                    lesma::Value* unionValue, const std::string& methodName,
                                    const std::vector<lesma::Value*>& args,
                                    const std::vector<lesma::Type*>& explicitTypeArgs)
      -> std::unique_ptr<lesma::Value>;
  /** `unionValue.field` (an assignment's target too) when every member is a class with it. */
  auto emitUnionClassFieldAccess(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                                 lesma::Value* unionValue, const std::string& fieldName,
                                 llvm::SMRange fieldSpan) -> std::unique_ptr<lesma::Value>;
  /** Switches on the union's tag, runs \p emitForMember on each member's object and merges the
   *  results (void when the members' results are). */
  auto emitUnionClassMemberDispatch(
      llvm::SMRange span, lesma::Value* unionValue, const char* blockPrefix,
      const std::function<std::unique_ptr<lesma::Value>(lesma::Value*)>& emitForMember)
      -> std::unique_ptr<lesma::Value>;
  auto callMethodByName(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                        lesma::Value* receiver, const std::string& methodName,
                        const std::vector<lesma::Value*>& args = {},
                        const std::vector<lesma::Type*>& explicitTypeArgs = {},
                        lesma::Value* resolvedCallee = nullptr,
                        const FuncCall* callSiteForGenericEnv = nullptr)
      -> std::unique_ptr<lesma::Value>;
  /** Lower a static class field (TYPE_SYMBOL receiver); uses \c isAssignment. */
  auto emitClassStaticFieldValue(Type* classTy, const std::string& field,
                                 llvm::SMRange unknownFieldSpan, llvm::SMRange storageDiagSpan)
      -> std::unique_ptr<lesma::Value>;
  /** Instance data field GEP; \p classStructSym from \c lookupClassStructSymbol. */
  auto emitClassInstanceDataField(Value* classStructSym, llvm::Value* objectBase,
                                  const std::string& field, llvm::SMRange span,
                                  bool baseMayBeNonPointer) -> std::unique_ptr<lesma::Value>;
  void emitClassStaticMethodCall(std::unique_ptr<lesma::Value>& result, const DotOp* node,
                                 Type* classTy, const FuncCall* method);
  void emitClassInstanceMethodCall(std::unique_ptr<lesma::Value>& result, const DotOp* node,
                                   lesma::Value* receiver, const FuncCall* method);
  /** `receiver.method(...)`: evaluate the arguments, call, release the owned ones. */
  void emitMethodCall(std::unique_ptr<lesma::Value>& result, const DotOp* node,
                      lesma::Value* receiver, const FuncCall* method);
  /** `obj.f(x)` where field `f` holds a function (FuncCall::getCallsFieldValue). */
  void emitFunctionFieldCall(std::unique_ptr<lesma::Value>& result, const DotOp* node,
                             lesma::Value* receiver, const FuncCall* call);
  auto emitClassStaticFieldGlobals(std::unique_ptr<lesma::Value>& result, lesma::Type* classTy,
                                   const Class* astNode) -> void;
  /** LLVM global for a static field; uses the class template symbol when \p classTy is specialized.
   */
  [[nodiscard]] auto llvmGlobalForClassStaticField(lesma::Type* classTy,
                                                   const std::string& fieldName) -> llvm::Value*;
  /** The first symbol of the current scope named \p name (not a method, nor an import's when
   *  \p skipImports). */
  auto findScopeSymbol(const std::string& name, bool skipImports) -> Value*;
  /** Start emitting \p f, the body of \p value: defer and ARC frames, an entry block. */
  auto beginFunctionBody(lesma::Value* value, llvm::Function* f) -> void;
  /** Close the frames of \p beginFunctionBody and resume emitting in \p resumeBlock. */
  auto endFunctionBody(llvm::BasicBlock* resumeBlock) -> void;
  /** Name, spill and bind \p f's arguments; \p params name those from \p firstParamArg on.
   *  \p retypeExisting gives a typecheck symbol the lowered parameter type. \p leadingArgs:
   *  arguments before the first field's (a closure environment). */
  /** `args: A...` in a lambda of a specialization: its trailing parameters \p packArgs, gathered
   *  into the tuple the pack is bound to, which the body knows as `args`. */
  auto bindLambdaPackParameter(llvm::Function* f, llvm::SMRange span, const Field* packField,
                               const std::vector<llvm::Argument*>& packArgs) -> void;
  auto bindFunctionParameters(llvm::Function* f, lesma::Value* value, llvm::SMRange declSpan,
                              const std::vector<Parameter*>& params, unsigned firstParamArg,
                              bool retypeExisting, unsigned leadingArgs = 0U) -> void;
  /** The captures of \p lambda where it is being created; \p specializing: in a specialization
   *  of a generic function or class. */
  auto lambdaCaptureLayout(lesma::Value* lambda, bool specializing, llvm::SMRange span)
      -> LambdaCaptureLayout;
  /** In lambda \p f (environment in its first argument), point each capture's shadow in \p body
   *  at its environment slot. */
  auto bindLambdaCaptureShadows(llvm::Function* f, SymbolTable* body,
                                const LambdaCaptureLayout& layout, bool retypeShadows,
                                llvm::SMRange span) -> void;
  /** A new environment holding what \p layout captures, at the lambda's creation. */
  auto emitLambdaEnvironment(const LambdaCaptureLayout& layout, const std::string& destroyKey,
                             const std::string& lambdaName) -> llvm::Value*;
  /** Inside \p f, the lambda's own name (LambdaExpr::getSelfName) means \p f with the
   *  environment it was called with. */
  auto bindLambdaSelfName(const LambdaExpr* node, SymbolTable* body, llvm::Function* f,
                          lesma::Type* fnType, bool takesEnvironment) -> void;
  /** A lambda's expression or block body, returning; \p noValueMessage when it yields nothing. */
  auto emitLambdaBody(std::unique_ptr<lesma::Value>& result, const LambdaExpr* node,
                      lesma::Type* retType, const char* noValueMessage) -> void;
  /** How parameter fields accept argument types: exactly, or only through an `any` parameter
   *  (when \p allowAny). A class value and a pointer to it match alike. */
  enum class SignatureMatch : std::uint8_t { NONE, EXACT, VIA_ANY };
  [[nodiscard]] static auto matchSignature(const std::vector<Field*>& formals,
                                           const std::vector<lesma::Type*>& actuals, bool allowAny)
      -> SignatureMatch;
  struct LoweredSignature {
    std::vector<std::unique_ptr<Field>> fields;
    std::vector<lesma::Type*> paramTypes;
    std::vector<llvm::Type*> paramLlvmTypes;
  };
  auto lowerParameters(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                       const std::vector<Parameter*>& params, LoweredSignature& signature) -> void;
  auto cacheLoweredFunctionType(llvm::FunctionType* llvmType,
                                std::vector<std::unique_ptr<Field>> fields, lesma::Type* returnType,
                                const std::vector<GenericParamDecl>& genericParams, bool varArgs)
      -> lesma::Type*;
  /** How a function returns \p returnType: a closure pair, a pointer, or the type itself. */
  auto llvmReturnTypeFor(lesma::Type* returnType) -> llvm::Type*;
  /** Whether the optional \p value (or the optional at that address) holds `null`. */
  auto emitOptionalIsNullTag(llvm::SMRange span, lesma::Type* optionalType, llvm::Value* value,
                             const char* loadName, const char* tagName,
                             const char* noNullArmMessage) -> llvm::Value*;
  /** `lhs = value` for an ARC-managed \p storeType: retain the new value unless owned, release the
   *  old one (loaded as \p oldName). */
  auto emitReplaceStoredValue(lesma::Value* lhs, lesma::Type* storeType, lesma::Value* value,
                              const char* oldName) -> void;
  auto emitStoreFuncValuePair(llvm::Value* pairSlot, llvm::Value* code, llvm::Value* env,
                              bool usesEnv) -> void;
  auto defineFunction(std::unique_ptr<lesma::Value>& result, lesma::Value* value,
                      const FuncDecl* node) -> void;
  auto declareSynthesizedClassConstructor(const Class* astNode, lesma::Type* classType,
                                          lesma::Value* classStructSym) -> lesma::Value*;
  auto defineSynthesizedClassConstructor(std::unique_ptr<lesma::Value>& result,
                                         lesma::Value* ctorSym, const Class* astNode) -> void;
  auto emitFieldDefaultStore(std::unique_ptr<lesma::Value>& result, const VarDecl* field,
                             lesma::Type* storageTy, llvm::Value* slotPtr) -> void;
  auto emitExplicitConstructorFieldDefaults(std::unique_ptr<lesma::Value>& result,
                                            lesma::Value* ctorSym, const FuncDecl* node) -> void;
  /** Calls \p callback with each non-static field of \p classNode that has a default value, its
   *  storage type and its address in the object at \p selfPtr. */
  auto forEachDefaultedClassField(
      lesma::Type* classType, const Class* classNode, llvm::Value* selfPtr,
      llvm::function_ref<void(const VarDecl*, lesma::Type*, llvm::Value*)> callback) -> void;
  /** For `self.new(...)` in a constructor: the ARC-managed field defaults this constructor
   *  stored, which the called constructor overwrites, to release after the call. */
  auto loadFieldDefaultsBeforeDelegation(const DotOp* node, const FuncCall* method)
      -> std::vector<std::pair<lesma::Type*, llvm::Value*>>;
  auto releaseSubscriptedTemporary(std::unique_ptr<lesma::Value>& result, lesma::Value* container)
      -> void;
  auto getOrEmitClassVtableGlobal(lesma::Type* classTy, const Class* astNode)
      -> llvm::GlobalVariable*;
  auto emitInitClassVtablePointer(lesma::Type* classTy, llvm::Value* objectPtr) -> void;
  auto computeGenericFunctionBindingEnv(std::unique_ptr<lesma::Value>& result, const FuncDecl* node,
                                        const std::vector<lesma::Type*>& paramTypes,
                                        const std::vector<std::string>& genericNames,
                                        const std::vector<lesma::Type*>& explicitTypeArgs)
      -> std::unordered_map<std::string, lesma::Type*>;
  /** Generic bindings for a call: the explicit type arguments, then what the declared types of
   *  \p parameters bind against \p paramTypes (which start at \p offset: after `self`). */
  auto bindingEnvFromParameters(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                                const std::vector<Parameter*>& parameters, size_t offset,
                                const std::vector<lesma::Type*>& paramTypes,
                                const std::vector<std::string>& genericNames,
                                const std::vector<lesma::Type*>& explicitTypeArgs)
      -> std::unordered_map<std::string, lesma::Type*>;
  /** Lower every non-null type of \p typesToLower. */
  auto lowerLlvmTypes(const std::vector<lesma::Type*>& typesToLower) -> void;
  /** The symbol and LLVM function of a specialization named \p mangledName taking \p fields
   *  (after a closure environment, when \p takesEnvironment). */
  auto makeSpecializedFunctionSymbol(const std::string& name, const std::string& mangledName,
                                     std::vector<std::unique_ptr<Field>> fields,
                                     lesma::Type* returnType, bool varArgs,
                                     llvm::GlobalValue::LinkageTypes linkage,
                                     bool takesEnvironment = false)
      -> std::unique_ptr<lesma::Value>;
  /** Bind generic class \p node's type parameters in \p env from the types of the arguments its
   *  constructor is called with. */
  auto inferClassTypeArguments(std::unique_ptr<lesma::Value>& result, const Class* node,
                               const std::vector<std::string>& genericNames,
                               const std::vector<lesma::Type*>& constructorArgTypes,
                               std::unordered_map<std::string, lesma::Type*>& env) -> void;
  /** Methods, constructor and vtable of specialized class \p classType (named \p concreteName). */
  auto emitSpecializedClassMembers(std::unique_ptr<lesma::Value>& result, const Class* node,
                                   lesma::Type* classType, lesma::Value* structSymbol,
                                   const std::string& concreteName) -> void;
  auto appendGenericBindingSuffix(llvm::SMRange span, std::string& base,
                                  const std::vector<std::string>& genericNames,
                                  const std::unordered_map<std::string, lesma::Type*>& env) -> void;
  auto
  specializeFunction(std::unique_ptr<lesma::Value>& result, const FuncDecl* node,
                     const std::vector<lesma::Type*>& paramTypes,
                     const std::vector<std::string>& genericNames,
                     const std::vector<lesma::Type*>& explicitTypeArgs = {},
                     const std::unordered_map<std::string, lesma::Type*>* bindingEnvHint = nullptr)
      -> lesma::Value*;
  auto
  specializeLambda(std::unique_ptr<lesma::Value>& result, const LambdaExpr* node,
                   const std::vector<lesma::Type*>& paramTypes,
                   const std::vector<std::string>& genericNames,
                   const std::vector<lesma::Type*>& explicitTypeArgs = {},
                   const std::unordered_map<std::string, lesma::Type*>* bindingEnvHint = nullptr)
      -> lesma::Value*;
  auto defineLambdaFunction(std::unique_ptr<lesma::Value>& result, lesma::Value* value,
                            const LambdaExpr* node) -> void;
  [[nodiscard]] auto getFuncValuePairLlvmType() -> llvm::StructType*;
  auto
  specializeClass(std::unique_ptr<lesma::Value>& result, const Class* node,
                  const std::vector<lesma::Type*>& constructorArgTypes,
                  const std::vector<lesma::Type*>& explicitTypeArgs = {},
                  const std::unordered_map<std::string, lesma::Type*>* prebuiltClassEnv = nullptr)
      -> lesma::Value*;
  auto emitClassMonomorph(std::unique_ptr<lesma::Value>& result, lesma::Type* specialized,
                          const Class* templateAst) -> lesma::Value*;
  auto emitEnumMonomorph(lesma::Type* specialized, const Enum* templateAst) -> lesma::Value*;
  /** Lower enum \p type and declare its methods and variant constructors, with a `self` symbol
   *  named \p selfName (left as \c selfSymbol). */
  auto emitEnumMembers(lesma::Type* type, const Enum* node, const std::string& selfName) -> void;
  /** `*C` for a class type `C` (how class values are passed and stored); other types as is. */
  auto classAsPointerType(lesma::Type* type) -> lesma::Type*;
  /** Make a new `self` symbol of \p type the current \c selfSymbol. */
  auto pushMethodSelfSymbol(const std::string& name, lesma::Type* type, bool exported) -> void;
  auto declareOrDefineSyntheticEnumMethod(lesma::Type* enumType, const Enum* astNode,
                                          EnumVariant* variant, unsigned variantIndex,
                                          SyntheticEnumMethodKind kind) -> lesma::Value*;
  auto defineSyntheticEnumMethod(std::unique_ptr<lesma::Value>& result,
                                 const SyntheticEnumMethodBody& body) -> void;
  [[nodiscard]] auto specializedNominalEnvFor(std::unique_ptr<lesma::Value>& result,
                                              lesma::Type* nominalTy)
      -> const std::unordered_map<std::string, lesma::Type*>*;
  [[nodiscard]] auto wrapNominalReturnAsPointer(Type* t) -> Type*;
  /** Match `super` callee receiver type (mirrors Typechecker::superMethodReceiverMatchesFormal). */
  [[nodiscard]] auto superMethodReceiverMatchesFormalCodegen(lesma::Type* formalReceiverClass,
                                                             lesma::Type* staticSuperType) const
      -> bool;

  auto emitCompoundAssign(std::unique_ptr<lesma::Value>& result, llvm::SMRange span, TokenType op,
                          lesma::Value* lhs, lesma::Value* value) -> void;
  auto emitCompoundAssignArithmetic(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                                    TokenType compoundOp, lesma::Value* loaded, lesma::Value* rhs)
      -> std::unique_ptr<lesma::Value>;
  auto emitCompoundSubscriptNewValue(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                                     TokenType compoundOp, lesma::Value* currentElem,
                                     lesma::Value* rhs) -> std::unique_ptr<lesma::Value>;
  auto getOrCreateListStructType(lesma::Type* listType) -> llvm::StructType*;
  auto getListStoredElementType(lesma::Type* listType) -> llvm::Type*;
  /** Bytes a list allocates per element of LLVM type \p storedType (at least 1). */
  auto getListElementAllocSize(llvm::Type* storedType) -> uint64_t;
  /** \p value converted to a buffer element. \p ownsResult is set when the element already
   *  carries its own reference (an owned value, or a conversion that retained a borrowed one),
   *  so the caller must not retain it again. */
  auto getListStoredElementValue(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                                 lesma::Value* value, lesma::Type* elementType, bool& ownsResult)
      -> llvm::Value*;
  auto emitMalloc(llvm::Value* size, const llvm::Twine& name = "malloc.tmp") -> llvm::Value*;
  auto getOrCreateArcHeaderType() -> llvm::StructType*;
  auto emitArcAlloc(llvm::Value* payloadSize, llvm::Function* destroyFn, const llvm::Twine& name)
      -> llvm::Value*;
  /** Closure value (stored pair, pair value or named function) as a `lesma.funcval` pair. */
  auto emitClosurePairValue(llvm::Value* closure) -> llvm::Value*;
  /** \p value, or a declaration in this module when it is a function defined in another one. */
  auto localizeFunctionValue(llvm::Value* value) -> llvm::Value*;
  /** Shared null-safe `__lesma_arc_retain` / `__lesma_arc_release` for this module. */
  auto getOrCreateArcRefcountHelper(bool release) -> llvm::Function*;
  /** Null-safe retain or release of an ARC payload: a call of the shared helper, or inline with
   *  --arc-debug/--arc-trace. */
  auto emitArcRefcount(llvm::Value* payloadPtr, bool release) -> void;
  auto emitArcRefcountInline(llvm::Value* payloadPtr, bool release) -> void;
  /** Retain or release everything a loaded value of \p type holds. */
  auto emitArcLoadedValue(lesma::Type* type, llvm::Value* value, bool release) -> void;
  /** Call \p type's storage release function on \p slot; false if it has none. */
  auto emitArcStorageReleaseCall(lesma::Type* type, llvm::Value* slot) -> bool;
  auto arcHeaderSize() -> llvm::ConstantInt*;
  /** The ARC header (and allocation start) in front of \p payloadPtr. */
  auto emitArcHeaderPtr(llvm::Value* payloadPtr, const llvm::Twine& name) -> llvm::Value*;
  /** `void(ptr)`, the type of every ARC helper function. */
  auto voidPtrFnTy() -> llvm::FunctionType*;
  /** Declaration of the C function \p name in this module. */
  auto runtimeFunction(std::string_view name, llvm::Type* returnType,
                       llvm::ArrayRef<llvm::Type*> params) -> llvm::FunctionCallee;
  auto memcpyFunction() -> llvm::FunctionCallee;
  auto emitFreeUnlessNull(llvm::Value* ptr, const char* freeBlockName, const char* doneBlockName)
      -> void;
  auto emitPrintf(std::initializer_list<llvm::Value*> formatAndArgs) -> void;
  /** Emit \p fn's body (from a new entry block) with \p body, keeping the insert point. */
  auto emitHelperBody(llvm::Function* fn, bool clearDebugLoc, llvm::function_ref<void()> body)
      -> llvm::Function*;
  /** A private `void(ptr)` ARC helper named \p namePrefix + \p key, made once per \p cache. */
  auto getOrCreateArcFunction(std::unordered_map<std::string, llvm::Function*>& cache,
                              const char* namePrefix, const std::string& key,
                              llvm::function_ref<void(llvm::Function*)> body) -> llvm::Function*;
  /** getOrCreateArcFunction keyed by \p type's mangled name; null if it cannot be mangled yet. */
  auto getOrCreateArcTypeFunction(std::unordered_map<std::string, llvm::Function*>& cache,
                                  const char* namePrefix, lesma::Type* type,
                                  llvm::function_ref<void(llvm::Function*)> body)
      -> llvm::Function*;
  auto getOrCreateArcStorageFunction(lesma::Type* type, bool release) -> llvm::Function*;
  auto emitReleaseListElements(lesma::Type* listType, llvm::Value* listHandle,
                               const std::string& stem, const char* doneSuffix,
                               const char* elementName) -> void;
  auto getOrCreateArcDebugCounter(std::string_view name) -> llvm::GlobalVariable*;
  auto getOrCreateArcDebugFunction(llvm::Function*& cached, std::string_view name,
                                   llvm::FunctionType* fnTy, bool noInline,
                                   llvm::function_ref<void(llvm::Function*)> body)
      -> llvm::Function*;
  auto emitArcReleaseNullable(llvm::Value* payloadPtr) -> void;
  auto emitArcFreePayload(llvm::Value* payloadPtr) -> void;
  auto emitRetainLoadedValue(lesma::Type* type, llvm::Value* value,
                             bool storesFuncValuePair = false) -> void;
  auto emitReleaseLoadedValue(lesma::Type* type, llvm::Value* value,
                              bool storesFuncValuePair = false) -> void;
  auto emitReleaseTrackedSlot(const ArcTrackedSlot& tracked) -> void;
  auto pushArcOwnedSlotFrame() -> void;
  auto popArcOwnedSlotFrame(bool emitCleanup) -> void;
  auto registerArcOwnedSlot(llvm::Value* slot, lesma::Type* type, bool storesFuncValuePair = false)
      -> void;
  /** Tracks \p slot, an entry-block slot holding a pointer to an ARC object (null when empty),
   *  as registerArcOwnedSlot does a value's slot. */
  auto registerArcObjectPointerSlot(llvm::AllocaInst* slot) -> void;
  auto emitReleaseCurrentArcOwnedSlots() -> void;
  auto registerModuleArcRoot(llvm::GlobalVariable* slot, lesma::Type* type,
                             const std::string& debugName, bool storesFuncValuePair = false)
      -> void;
  auto emitReleaseRegisteredModuleArcRoots() -> void;
  auto getOrCreateArcStorageRetainFunction(lesma::Type* type) -> llvm::Function*;
  auto getOrCreateArcStorageReleaseFunction(lesma::Type* type) -> llvm::Function*;
  auto getOrCreateArcPayloadDestroyFunction(lesma::Type* type) -> llvm::Function*;
  auto getOrCreateArcDestroyFunction(lesma::Type* type) -> llvm::Function*;
  /** \p boxedCaptures: which environment slots hold a variable's shared box (released as one). */
  auto getOrCreateArcClosureDestroyFunction(const std::string& key, llvm::StructType* envStructTy,
                                            const std::vector<lesma::Type*>& captureTypes,
                                            const std::vector<bool>& boxedCaptures = {})
      -> llvm::Function*;
  /** Destroys a shared variable box: releases the value it holds, then frees it. */
  auto getOrCreateArcBoxDestroyFunction(lesma::Type* storedType, bool storesFuncValuePair)
      -> llvm::Function*;
  /** Storage for a variable lambdas capture and someone assigns (Value::needsSharedBox): a
   *  zeroed ARC box holding the value, which the function and every closure capturing the
   *  variable share. The function's reference lives in an entry-block slot, released like any
   *  local's (and before a loop re-declares it, so each iteration gets its own box). Returns the
   *  box, which is also the address of the value. */
  auto emitSharedVariableBox(llvm::Type* storageTy, lesma::Type* storedType,
                             bool storesFuncValuePair, const std::string& name, llvm::SMRange span)
      -> llvm::Value*;
  /** Whether the variable \p node declares (\p symbol in codegen) lives in a shared box. */
  [[nodiscard]] static auto declaresSharedBoxVariable(const VarDecl* node, size_t index,
                                                      const lesma::Value* symbol) -> bool;
  auto emitCstrConcatValues(llvm::Value* a, llvm::Value* b) -> llvm::Value*;
  /** A new 80-byte C string holding \p value printed with \p format. */
  auto emitSnprintfToCstr(const char* format, llvm::Value* value, const llvm::Twine& bufName)
      -> llvm::Value*;
  /** `__lesma_float_text(out, x)`: writes into the 32-byte buffer `out` the shortest decimal
   *  text that reads back as the double `x` (as JavaScript, Python and Swift print floats).
   *  With \p single, `__lesma_float32_text`: the shortest text that reads back as the `float32`
   *  that `x` (widened exactly) holds, so `0.1 as float32` prints as 0.1. Defined by the
   *  prelude's module only; other modules declare it. */
  auto getOrCreateFloatTextFunction(bool single) -> llvm::Function*;
  /** Bytes `__lesma_float_text` may write ("-1.2345678901234567e-308" and its NUL fit). */
  static constexpr uint64_t FLOAT_TEXT_BUFFER_SIZE = 32U;
  /** The text of the `float` or `float32` \p value (`__lesma_float_text`) in a malloc'd buffer. */
  auto emitFloatTextToCstr(llvm::Value* value, const llvm::Twine& bufName) -> llvm::Value*;
  /** Text for an optional: \p some of its payload, or \p none when it is null, met in a phi. */
  auto emitOptionalText(lesma::Value* optional, lesma::Type* payloadTy,
                        llvm::function_ref<llvm::Value*(std::unique_ptr<lesma::Value>)> some,
                        llvm::function_ref<llvm::Value*()> none) -> llvm::PHINode*;
  auto emitBoxedStrLiteralText(llvm::SMRange span, const std::string& text, lesma::Type* strClass)
      -> std::unique_ptr<lesma::Value>;
  /** `__caller_location()`: a new `str` (+1), "path:line:column" of \p span. */
  auto emitSourceLocationText(llvm::SMRange span) -> std::unique_ptr<lesma::Value>;
  /** `__describe(value)`: a new `str` (+1), the value as an element of a list is written (a
   *  string quoted), or `<Type>` for a type without text, such as a class without `str()`: what
   *  the `test` module shows of any value. */
  auto emitDescribedText(llvm::SMRange span, std::unique_ptr<lesma::Value> value)
      -> std::unique_ptr<lesma::Value>;
  /** Whether a value of the concrete type \p type can be written as text (the typechecker's
   *  rule for string interpolation, on a specialization's types). */
  auto typeHasText(lesma::Type* type) -> bool;
  /** `ptr __lesma_str_literal(ptr bytes, i64 length)`: a new `str` (+1) holding a copy of a
   *  literal's bytes. One call per literal, instead of the allocations and stores inline: string
   *  literals are everywhere, and each made ~16 instructions for LLVM to compile. */
  auto getOrCreateStrLiteralFunction(llvm::SMRange span, lesma::Type* strClass) -> llvm::Function*;
  /** A new `str` holding the bytes at \p nulTerminatedPtr: \p knownLength of them, else up to
   *  its first 0 byte. A buffer this code just malloc'd is adopted, anything else copied. */
  auto emitBoxedStrWithCstrField(llvm::SMRange span, llvm::Value* nulTerminatedPtr,
                                 lesma::Type* strClass, llvm::Value* knownLength = nullptr)
      -> std::unique_ptr<lesma::Value>;
  /** The text of an interpolated value as a boxed `str` the caller owns (+1). \p quoteStrings
   *  writes a string quoted, as an element of a tuple or an enum's payload. */
  auto emitInterpolationValueToBoxedStr(llvm::SMRange span, std::unique_ptr<lesma::Value> value,
                                        lesma::Type* valueTy, lesma::Type* strClass,
                                        bool quoteStrings = false) -> std::unique_ptr<lesma::Value>;
  /** Whether \p type is written by the compiler: a tuple, a union, or an enum without its own
   *  `str()`. */
  auto hasStructuralText(lesma::Type* type) -> bool;
  /** The text of a tuple (`(1, "a")`), a union (its member's) or an enum (`Red`, `Circle(1.5)`)
   *  value, owned (+1). */
  auto emitStructuralText(llvm::SMRange span, lesma::Value* value, lesma::Type* type)
      -> std::unique_ptr<lesma::Value>;
  /** The text of the member the union \p aggregate holds, owned (+1); with \p quoteStrings a
   *  `str` member is quoted, as a tuple's or list's elements are. */
  auto emitUnionText(llvm::SMRange span, llvm::Value* aggregate, lesma::Type* unionTy,
                     lesma::Type* strClass, bool quoteStrings) -> std::unique_ptr<lesma::Value>;
  /** `name(part, part)`: \p parts written as tuple elements are. */
  auto emitParenthesizedText(llvm::SMRange span, const std::string& name,
                             const std::vector<lesma::Type*>& partTypes,
                             const std::vector<llvm::Value*>& parts, lesma::Type* strClass)
      -> std::unique_ptr<lesma::Value>;
  /** `text + tail`, both owned boxed strings. */
  auto emitTextConcat(llvm::SMRange span, std::unique_ptr<lesma::Value> text,
                      std::unique_ptr<lesma::Value> tail) -> std::unique_ptr<lesma::Value>;
  /** The text of an interpolated value as a NUL-terminated C string. */
  auto emitInterpolationValueToCstr(llvm::SMRange span, lesma::Value* value, lesma::Type* valueTy)
      -> llvm::Value*;
  /** `value.str()` for a value whose type implements Display. */
  /** \p exprTy of an interpolated expression, with the current specialization's bindings. */
  auto specializeInterpolatedType(lesma::Type* exprTy) -> lesma::Type*;
  auto emitDisplayStrCall(llvm::SMRange span, lesma::Value* value) -> std::unique_ptr<lesma::Value>;
  auto emitRealloc(llvm::Value* ptr, llvm::Value* size, const llvm::Twine& name = "realloc.tmp")
      -> llvm::Value*;
  auto emitFree(llvm::Value* ptr) -> void;
  /** Set while an `async func` is emitted; empty in the lambdas inside it. */
  std::optional<CoroutineState> coroutine;
  /** `__coro_begin(task)`: the function becomes an LLVM coroutine whose frame is on the heap. It
   *  hands itself to the task (`__start`, which queues it for a worker thread) and suspends, which
   *  returns the task to the caller; the rest of the body runs when a worker resumes it. */
  auto emitCoroutineBegin(llvm::SMRange span, lesma::Value* task, llvm::Value* taskPtr) -> void;
  /** `__coro_await(task)`: registers this coroutine with the task (`__addWaiter`) and suspends
   *  unless the task is already done; the value is the task's `__result()`. */
  auto emitCoroutineAwait(llvm::SMRange span, lesma::Value* task, llvm::Value* taskPtr)
      -> std::unique_ptr<lesma::Value>;
  /** `await recv.op(args)` on an awaitable operation (a channel's `send`/`recv`, and `next` for
   *  `for v in ch`), in an async function: `recv.__await_<op>(handle, word, args...)` starts the
   *  operation and says whether to suspend; whoever completes it sets the word (a slot in the
   *  coroutine's frame) and resumes the coroutine; `recv.__await_<op>_result(word)` is the
   *  value. No allocation per operation, unlike awaiting a task. */
  auto emitAwaitOperation(llvm::SMRange span, lesma::Value* receiver, const std::string& operation,
                          const std::vector<lesma::Value*>& args) -> std::unique_ptr<lesma::Value>;
  /** `recv.op(args)` marked `isAwaitedOperation` (FuncCall), in an async function. */
  void emitAwaitedMethodCall(std::unique_ptr<lesma::Value>& result, const DotOp* node,
                             lesma::Value* receiver, const FuncCall* method);
  /** `coro.suspend` after \p save: execution continues in a new block when a worker resumes. */
  auto emitCoroutineSuspend(llvm::Value* save) -> void;
  /** A `return` of the task \p taskPtr (typed as \p task) in an `async func`, after the
   *  function's cleanups: marks the task done (`__wake`) and frees the frame. */
  auto emitCoroutineReturn(llvm::SMRange span, lesma::Value* task, llvm::Value* taskPtr) -> void;
  /** The blocks every suspension and return of a coroutine ends in. */
  auto finishCoroutine() -> void;
  /** An `async func` outlives its call: it takes its own references to its parameters. */
  auto ownCoroutineParameter(llvm::Function* fn, lesma::Value* symbol) -> void;
  /** The coroutine's handle as the `int` the scheduler queues. */
  auto coroutineHandleValue() -> std::unique_ptr<lesma::Value>;
  /** `void* (void*)` pthread start routine: calls the boxed closure, releases it, frees the box. */
  auto getOrCreateThreadEntryFunction() -> llvm::Function*;
  /** Start a thread running \p closure; returns its pthread handle as i64. */
  auto emitThreadSpawn(llvm::Value* closure) -> llvm::Value*;
  auto emitThreadJoinOrDetach(llvm::Value* handle, bool join) -> void;
  /** `__atomic_load/store/add/cas` on an 8-byte cell (sequentially consistent). */
  auto emitAtomicCellOp(const std::string& op, const std::vector<llvm::Value*>& args)
      -> llvm::Value*;
  /** Processors online (at least 1). */
  auto emitCpuCount() -> llvm::Value*;
  /** The value of the stdlib `platform` module's variable \p name for the target (`os`, `arch`,
   *  `isUnix`; see src/stdlib/platform.les), or null when \p declarationFile is not that module or
   *  \p name not one of them. Every read of them is this constant, so `if platform.os == ...`
   *  and `match platform.os` compile only the branch for the target. */
  auto targetPlatformValue(const std::string& declarationFile, const std::string& name,
                           lesma::Type* type) -> llvm::Constant*;
  /** Call the `deinit()` methods of \p classTy and its bases on \p object (in its destroy fn). */
  auto emitClassDeinitCalls(lesma::Type* classTy, llvm::Value* object) -> void;
  /** The `deinit()` \p cls itself declares (its specialization's for a generic class), or null. */
  /** The class declaration \p ast found by name (`codegenClassAstByDisplayName`) is \p cls's:
   *  two modules may declare classes of one name (`left.Node`, `right.Node`). */
  static auto classAstDeclares(const Class* ast, lesma::Type* cls) -> bool;
  /** \p cls's declaration among the classes of its name (`codegenClassAstByDisplayName`). */
  auto findClassAstByDisplayName(lesma::Type* cls) const -> const Class*;
  auto classDeinitSymbol(lesma::Type* cls) -> lesma::Value*;
  /** After the deinits ran: stop with an error if one stored `self` somewhere. */
  auto emitDeinitEscapeCheck(lesma::Type* classTy, llvm::Value* object) -> void;
  /** Process-wide flag set once a second thread may exist; switches refcounting to atomics. */
  auto getOrCreateArcThreadsActiveFlag() -> llvm::GlobalVariable*;
  /** The program's main module defines the flag (constant 0 when no thread can start). */
  auto defineArcThreadsActiveFlag() -> void;
  /** Whether the program imports the stdlib's `thread` module. */
  [[nodiscard]] auto programMayStartThreads() const -> bool;
  /** The process-wide closure `__thread_at_exit` registers (THREAD_EXIT_HOOK), declared here. */
  auto getOrCreateThreadExitHook() -> llvm::GlobalVariable*;
  /** `__thread_at_exit(f)`: \p closure (a `func() -> bool`) runs when the program ends. */
  auto emitSetThreadExitHook(llvm::Value* closure) -> void;
  /** At the end of `main`: calls the registered hook, if any. i1: whether no task runs any more,
   *  so module variables may be released (true without a hook). */
  auto emitThreadExitHookCall() -> llvm::Value*;
  /** i1: whether refcount updates must be atomic (see getOrCreateArcThreadsActiveFlag). */
  auto emitArcThreadsActive() -> llvm::Value*;
  /** Address of ARC header field \p field (0 = refcount, 1 = destroy fn) of \p payloadPtr. */
  auto emitArcRefSlot(llvm::Value* payloadPtr, unsigned field, const llvm::Twine& name)
      -> llvm::Value*;
  auto emitRuntimeStderrMessage(std::string_view message) -> void;
  auto emitExit(int code) -> void;
  auto getOrCreateArcDebugDeltaFunction() -> llvm::Function*;
  auto getOrCreateArcDebugReportFunction() -> llvm::Function*;
  auto getOrCreateArcDebugCleanupBeginFunction() -> llvm::Function*;
  auto getOrCreateArcDebugCleanupStepFunction() -> llvm::Function*;
  auto emitArcDebugDelta(std::int64_t delta, llvm::Value* payloadPtr,
                         std::string_view traceMessagePrefix) -> void;
  auto emitArcDebugTraceCounts(std::string_view traceMessagePrefix, llvm::Value* payloadPtr,
                               llvm::Value* before, llvm::Value* after) -> void;
  auto emitArcDebugValidateRefcount(llvm::Value* refCount, std::string_view message) -> void;
  auto emitArcDebugTraceModuleRoot(const ModuleArcTrackedRoot& tracked) -> void;
  auto getOrCreateModuleCleanupFunction() -> llvm::Function*;
  auto emitCallPendingModuleFinis() -> void;
  /** AOT: call every imported module initializer at the top of the main module's \c main. */
  auto emitCallPendingModuleInits() -> void;
  auto emitListLength(lesma::Type* listType, llvm::Value* listHandle) -> llvm::Value*;
  auto emitListCapacity(lesma::Type* listType, llvm::Value* listHandle) -> llvm::Value*;
  auto emitListDataPtr(lesma::Type* listType, llvm::Value* listHandle) -> llvm::Value*;
  auto emitStoreListDataPtr(lesma::Type* listType, llvm::Value* listHandle, llvm::Value* dataValue)
      -> void;
  auto emitStoreListLength(lesma::Type* listType, llvm::Value* listHandle, llvm::Value* length)
      -> void;
  auto emitStoreListCapacity(lesma::Type* listType, llvm::Value* listHandle, llvm::Value* capacity)
      -> void;
  /** `clear()`: release the elements, free the storage and leave \p listHandle empty. */
  auto emitListClear(lesma::Type* listType, llvm::Value* listHandle) -> void;
  /** Empty \p listHandle: no data, length and capacity 0. */
  auto emitResetList(lesma::Type* listType, llvm::Value* listHandle) -> void;
  auto emitListElementPointer(llvm::SMRange span, lesma::Type* listType, llvm::Value* listHandle,
                              llvm::Value* index) -> llvm::Value*;
  auto emitListElementPointerUnchecked(lesma::Type* listType, llvm::Value* listHandle,
                                       llvm::Value* index) -> llvm::Value*;
  auto getTbaaScalarTag(llvm::MDNode*& cache, llvm::StringRef typeName) -> llvm::MDNode*;
  auto getTbaaListHeaderTag() -> llvm::MDNode*;
  auto getTbaaListElemTag() -> llvm::MDNode*;
  auto getTbaaListStorageTag() -> llvm::MDNode*;
  auto getTbaaArcHeaderTag() -> llvm::MDNode*;
  /** Bytes of a `__buffer<T>` header: data pointer, length, capacity. */
  static constexpr uint64_t LIST_HEADER_BYTES = 24U;
  /** Load the `__buffer<T>` header out of a `list<T>`-like object (see the definition). */
  auto emitLoadListStorage(lesma::Type* listClassType, llvm::Value* listObject) -> llvm::Value*;
  auto getOrCreateListGrowHelper() -> llvm::Function*;
  auto getRuntimeStrDestroyArg(lesma::Type* strClass) -> llvm::Value*;
  auto emitListEnsureCapacity(lesma::Type* listType, llvm::Value* listHandle,
                              llvm::Value* minCapacity) -> void;
  auto emitListDeepCopy(std::unique_ptr<lesma::Value>& result, lesma::Type* listType,
                        llvm::Value* listHandle) -> llvm::Value*;
  [[nodiscard]] auto isListIntrinsicName(const std::string& functionName) const -> bool;
  /// \p argValues are the arguments \p paramsLLVM were lowered from (one each), so a stored value
  /// can take over an owned temporary's reference.
  auto genListIntrinsicCall(std::unique_ptr<lesma::Value>& result, const FuncCall* node,
                            const std::vector<lesma::Type*>& paramTypes,
                            const std::vector<llvm::Value*>& paramsLLVM,
                            const std::vector<lesma::Value*>& argValues)
      -> std::unique_ptr<lesma::Value>;
  auto symbolUsesDirectLlvmValue(const lesma::Value* symbol) const -> bool;
  auto materializeSymbolValue(lesma::Value* symbol) -> std::unique_ptr<lesma::Value>;
  /** True if class type lists `impl Iterable` (used for buffer-backed for-in lowering). */
  [[nodiscard]] auto classTypeDeclaresIterable(lesma::Type* classTy) const -> bool;

  // Cache a type to keep it alive - returns raw pointer to the cached type
  /** The parameter types a function takes for a pack bound to \p tuple (objects as `*C`). */
  auto packParameterTypes(lesma::Type* tuple) -> std::vector<lesma::Type*> {
    return TypeUtils::packParameterTypes(
        tuple, [this](lesma::Type* cls) { return types.pointerTo(cls, builder->getPtrTy()); });
  }
  auto cacheType(std::unique_ptr<lesma::Type> type) -> lesma::Type* {
    typeCache.push_back(std::move(type));
    return typeCache.back().get();
  }

  /** Ensure \p type has an LLVM type (fill in when from typechecker). */
  auto getOrCreateLlvmType(lesma::Type* type) -> llvm::Type*;
  auto pushGenericTypeFallback(const std::unordered_map<std::string, lesma::Type*>* env) -> void;
  auto popGenericTypeFallback() -> void;
  [[nodiscard]] auto lookupGenericTypeFallback(const std::string& name) const -> lesma::Type*;
  /** LLVM integer tag type for \c TY_UNION (first struct field); requires \p unionTy to be a union.
   */
  [[nodiscard]] auto getOrCreateUnionTagLlvmType(lesma::Type* unionTy) -> llvm::Type*;
  /** LLVM storage type for aggregate fields/slots (class fields, list and dict elements, tuple
   *  members) after ABI lowering; function values are stored as the full closure pair. */
  [[nodiscard]] auto getStoredAggregateFieldLlvmType(lesma::Type* fieldType) -> llvm::Type*;
  /** LLVM type of a value of \p type held in a parameter or local: `void`, a type argument like
   *  any other (`Box<void>`, `Task<void>`), is an empty struct there, as Swift's `()` and Rust's
   *  unit. A function without a result still returns LLVM `void`. */
  [[nodiscard]] auto getValueLlvmType(lesma::Type* type) -> llvm::Type*;
  /** The empty struct a `void` value is stored as, and that value. */
  [[nodiscard]] auto getVoidValueLlvmType() -> llvm::StructType*;
  [[nodiscard]] auto voidValueConstant() -> llvm::Constant*;
  /** Function value (pair aggregate, pointer to a pair, or null) as a pair aggregate. */
  auto emitFuncValuePairAggregate(llvm::Value* fnValue, const llvm::Twine& name) -> llvm::Value*;
  /** Function parameters take a pointer to the closure pair; spill pair aggregates (e.g. a call
   *  that returns a closure, passed straight through) into temporaries to match \p calleeTy. */
  /** Callees borrow their parameters, so the caller releases arguments that were owned temporaries
   *  (e.g. `f(makeClosure())`) once the call returns. With \p conversionsBorrow (function and
   *  `super` calls convert each argument from a borrowed view, releasing any temporary the
   *  conversion made) every owned argument is released. Otherwise only arguments passed without
   *  conversion to \p callee's parameter type are: converting an owned value (union, optional,
   *  `any`, trait boxing) for a builtin like `list.push` moves its ownership into the stored value.
   */
  auto emitReleaseOwnedCallArgs(const std::vector<lesma::Value*>& args, lesma::Value* callee,
                                bool conversionsBorrow = false) -> void;
  auto spillFuncValuePairArgs(llvm::FunctionType* calleeTy, std::vector<llvm::Value*>& args)
      -> void;
  /** Load an aggregate field/slot value using the ABI-lowered storage type. */
  auto loadStoredAggregateFieldValue(llvm::Value* slotPtr, lesma::Type* fieldType,
                                     const llvm::Twine& name = "") -> llvm::Value*;

  /** Resolve the class template symbol for codegen; prefers Type display name (imported classes may
   * not have a named LLVM struct yet). */
  auto lookupClassStructSymbol(std::unique_ptr<lesma::Value>& result, lesma::Type* classTy)
      -> Value*;
  [[nodiscard]] auto specializedClassEnvFor(std::unique_ptr<lesma::Value>& result,
                                            lesma::Type* classTy)
      -> const std::unordered_map<std::string, lesma::Type*>*;
  [[nodiscard]] auto specializedTraitExistentialEnvFor(lesma::Type* existentialTy)
      -> const std::unordered_map<std::string, lesma::Type*>*;
  /** The existential of generic trait \p traitTemplate with \p typeArgs (`Iterator<int>`). */
  auto specializedTraitExistentialType(lesma::Type* traitTemplate,
                                       const std::vector<lesma::Type*>& typeArgs) -> lesma::Type*;
  [[nodiscard]] auto lookupClassVtableGlobal(std::unique_ptr<lesma::Value>& result,
                                             lesma::Type* classTy) -> llvm::GlobalVariable*;

  auto collectTraitMetadataFromAst() -> void;
  auto mergeImportedTraitMetadata(ImportedSpecializationState const& imported) -> void;
  [[nodiscard]] auto captureImportedSpecializationState() const -> ImportedSpecializationState;
  auto mergeImportedSpecializationState(ImportedSpecializationState const& imported) -> void;
  /** What a builtin type keyword names (`int16`: a signed 16-bit TY_INT); none for other tokens
   *  and for `void` / `null`. */
  struct BuiltinTypeSpec {
    BaseType base;
    std::uint16_t intWidth = 0U;
    bool isSigned = false;
  };
  [[nodiscard]] static auto builtinTypeSpec(TokenType token) -> std::optional<BuiltinTypeSpec>;
  /** The witness-table entry of \p classType's method for \p req of \p existentialType (the
   *  trait, with its arguments): the method, called with the object as `self`, and its result
   *  made the trait value the requirement returns when the method returns an object. */
  auto emitErasedThunkForTraitMethod(lesma::Type* classType, lesma::Type* existentialType,
                                     const FuncDecl* req) -> llvm::Function*;
  auto getOrEmitWitnessTable(lesma::Type* classType, lesma::Type* existentialType)
      -> llvm::GlobalVariable*;
  auto emitBoxClassToExistential(lesma::Type* existentialType, lesma::Type* classPtrLesmaType,
                                 llvm::Value* classPtrVal) -> llvm::Value*;
  auto callExistentialMethod(llvm::SMRange span, lesma::Value* receiver,
                             const std::string& methodName, const std::vector<lesma::Value*>& args,
                             const std::vector<lesma::Type*>& explicitTypeArgs)
      -> std::unique_ptr<lesma::Value>;
  [[nodiscard]] auto findTraitRequirement(const TraitDecl* trait,
                                          const std::string& methodName) const -> const FuncDecl*;

  /** Populate \p env by structurally matching declared (TypeExpr) vs actual
   * (lesma::Type), binding generic names from \p genericNameSet. If \p bindingConflict
   * is non-null, a conflicting second binding for the same generic is reported there. */
  auto bindGenericsFromTypePair(std::unique_ptr<lesma::Value>& result, const TypeExpr* declared,
                                lesma::Type* actual,
                                const std::unordered_set<std::string>& genericNameSet,
                                std::unordered_map<std::string, lesma::Type*>& env,
                                bool* bindingConflict = nullptr) -> void;

  /** Whether \p variable, declared in the top-level code, is used by a function: then it lives
   *  in a module global, as an exported variable does. */
  [[nodiscard]] auto needsModuleStorage(const Value* variable) const -> bool;
  /** Makes (or finds) the module global for \p name of \p node (external when exported) and
   *  binds \p variable to it. */
  auto bindModuleVariableStorage(Value* variable, const VarDecl* node, const std::string& name,
                                 llvm::Type* storageLlvmTy) -> llvm::GlobalVariable*;
  /** Lowers a declared parameter's type (a class becomes a pointer to it) and its default. A
   *  default whose type holds ARC-managed values (`str`, a class) allocates: it is recorded as
   *  \c Field::defaultExpression and evaluated at each call site. Others (numbers, enum members)
   *  are constants made here. */
  auto lowerParameterField(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                           const Parameter* param) -> std::unique_ptr<Field>;
  /** The argument for a parameter the call left out: its default, converted to the parameter's
   *  type. Owned temporaries go to \p ownedTemps, to release after the call. */
  /** A literal or enum member: a default built once, where the function is declared. */
  [[nodiscard]] static auto isConstantDefaultValue(const Expression* value) -> bool;
  auto emitDefaultArgument(std::unique_ptr<lesma::Value>& result, llvm::SMRange span, Field* field,
                           const std::string& calleeName,
                           std::vector<std::unique_ptr<Value>>& ownedTemps) -> llvm::Value*;
  /** Self + parameter types for class method overload resolution; must match \c visit(FuncDecl). */
  auto buildClassMethodParamTypesForLookup(std::unique_ptr<lesma::Value>& result,
                                           const FuncDecl* node) -> std::vector<lesma::Type*>;

  [[nodiscard]] auto findGenericClassAstForTemplateType(lesma::Type* classTemplateTy) const
      -> const Class*;
  /** The generic template \p type is a specialization of, or \p type itself. */
  [[nodiscard]] auto templateOfSpecialization(lesma::Type* type) const -> lesma::Type*;
  [[nodiscard]] auto isTypeFullyConcrete(lesma::Type* t) const -> bool;
  /** Substitute generic parameters (and nested specialized classes) for lowering a template field
   * or superclass type. */
  auto substituteTypeForSpecializationEnv(lesma::Type* t,
                                          const std::unordered_map<std::string, lesma::Type*>& env)
      -> lesma::Type*;
  /** Peel singleton TY_UNION chains and rebuild ptr/array when the element changes (types from
   *  Typechecker::substituteInType before singleton collapse, or imports) so emitClassMonomorph
   *  matches substituteTypeForSpecializationEnv lowering. */
  auto typeWithSingletonUnionsCollapsed(lesma::Type* t) -> lesma::Type*;

private:
  /** A new specialization of generic enum \p templateType for \p env, registered under
   *  \p registryKey, with its fields and payload types substituted. */
  auto instantiateGenericEnumType(lesma::Type* templateType,
                                  const std::unordered_map<std::string, lesma::Type*>& env,
                                  const std::string& registryKey, const std::string& displayName,
                                  std::set<lesma::Type const*>& active) -> lesma::Type*;
  auto substituteTypeForSpecializationEnv(lesma::Type* t,
                                          const std::unordered_map<std::string, lesma::Type*>& env,
                                          std::set<lesma::Type const*>& active) -> lesma::Type*;
  /** The generic template of nominal \p t (itself when \p t is not a specialization) and its
   *  type arguments with \p env substituted into them. A specialization keeps its own arguments
   *  (`dict<K, int>` in `class L<K, V>` does not take L's V); only the template itself takes
   *  \p env by parameter name. */
  auto substitutedNominalArguments(lesma::Type* t,
                                   const std::unordered_map<std::string, lesma::Type*>& env,
                                   std::set<lesma::Type const*>& active)
      -> std::pair<lesma::Type*, std::unordered_map<std::string, lesma::Type*>>;
  auto
  tryReuseActiveSpecializedNominalType(lesma::Type* t,
                                       const std::unordered_map<std::string, lesma::Type*>& env,
                                       std::set<lesma::Type const*>& active) -> lesma::Type*;
  /** True when \p type can be passed to \c MangleUtils::getTypeMangledName for ARC storage helpers.
   */
  [[nodiscard]] static auto isLesmaTypeReadyForArcTypeMangling(lesma::Type* type) -> bool;
  [[nodiscard]] static auto isLesmaPtrToClass(lesma::Type* t) -> bool;
  /** A class type argument as the class (`list<str>`), as the typechecker writes it: a generic
   *  function's `T` is bound to the reference it receives (`*str`), and `list<T>` there must be
   *  the caller's `list<str>`, not a second specialization `list<*str>`. */
  [[nodiscard]] static auto classTypeArgument(lesma::Type* arg) -> lesma::Type*;
  /** What pointer type \p t points to; any other type as is. */
  [[nodiscard]] static auto pointeeOrSelf(lesma::Type* t) -> lesma::Type*;
  [[nodiscard]] auto genericMethodMapForSelf(
      std::unordered_map<std::string, std::unordered_map<std::string, const FuncDecl*>>&
          genericMethods,
      lesma::Value* selfSymbol) -> std::unordered_map<std::string, const FuncDecl*>*;
  /** Map a typecheck body-scope pointer to this specialized emission's clone when active. */
  [[nodiscard]] auto remapCodegenTemplateBodyScope(lesma::SymbolTable* t) const
      -> lesma::SymbolTable*;
  /** Stack/global slot LLVM type for a local or exported variable (class-as-ptr ABI, func pair). */
  [[nodiscard]] auto llvmStorageTypeForVarSlot(lesma::Type* storedType, lesma::Value* existing)
      -> llvm::Type*;
  /** \p value converted for a slot of \p storedType (a class pointer as is); \p ownsValue tells
   *  whether the result already carries its own reference. */
  auto castForStore(std::unique_ptr<lesma::Value>& result, llvm::SMRange span, lesma::Value* value,
                    lesma::Type* storedType, bool& ownsValue) -> llvm::Value*;
  /** Store, then retain through the type's storage-retain helper; null when it has none. */
  auto emitStoreRetainedByStorage(llvm::Value* storedValue, llvm::Value* destPtr,
                                  lesma::Type* storedType) -> llvm::Instruction*;
  /** Ptr-to-class direct store vs cast-then-store (shared by globals and simple locals). */
  auto emitSimpleClassPtrOrCastStore(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                                     llvm::Value* destPtr,
                                     std::unique_ptr<lesma::Value>& valueResult,
                                     lesma::Type* storedType, bool releasePrevious = false,
                                     bool destStoresFuncValuePair = false) -> llvm::Instruction*;
  /** Initial store when reusing a typecheck symbol (generic func pair, ptr-to-class, etc.). */
  auto emitExistingVarSlotInitializerStore(std::unique_ptr<lesma::Value>& result,
                                           const VarDecl* node, llvm::Value* destPtr,
                                           std::unique_ptr<lesma::Value>& valueResult,
                                           lesma::Type* storedType, const std::string& dbgName,
                                           bool destStoresFuncValuePair = false)
      -> llvm::Instruction*;
  /** Run \p callback on the payload of the enum variant or union member \p tagVal selects,
   *  for those holding ARC-managed values. */
  auto emitForEachArcPayloadWithTagDispatch(
      lesma::Type* type, llvm::Value* slot, llvm::Value* tagVal, const std::string& blockStem,
      llvm::function_ref<void(lesma::Type*, llvm::Value*)> callback) -> void;
  [[nodiscard]] auto makeBoolCompareResult(llvm::Value* cmpVal) -> std::unique_ptr<lesma::Value>;
  [[nodiscard]] auto
  emitPromotedArithmetic(std::unique_ptr<lesma::Value>& result, llvm::SMRange span, TokenType op,
                         std::unique_ptr<lesma::Value>& left, std::unique_ptr<lesma::Value>& right,
                         lesma::Type* finalType) -> std::unique_ptr<lesma::Value>;
  [[nodiscard]] auto emitPromotedBitwise(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                                         TokenType op, std::unique_ptr<lesma::Value>& left,
                                         std::unique_ptr<lesma::Value>& right,
                                         lesma::Type* finalType) -> std::unique_ptr<lesma::Value>;
  [[nodiscard]] auto emitPowerOperation(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                                        std::unique_ptr<lesma::Value>& left,
                                        std::unique_ptr<lesma::Value>& right,
                                        lesma::Type* finalType) -> std::unique_ptr<lesma::Value>;
  void emitForInLoopIteration(llvm::Function* parentFct, const ForIn* node, SymbolTable* outerScope,
                              SymbolTable* loopBodyScope, llvm::BasicBlock* bLoop,
                              llvm::BasicBlock* bInc,
                              const std::function<void()>& loadElementIntoLoopVar);

  [[nodiscard]] auto traitExistentialBaseName(const std::string& displayName) const -> std::string;

  /** Minimum tag bits: ceil(log2(memberCount)), at least 1 (memberCount must be > 0). */
  [[nodiscard]] static auto unionDiscriminantMinBits(std::size_t memberCount) -> unsigned;
  /** Round up to a whole number of bytes (8, 16, 32, 64); 0 if \p minBits > 64. */
  [[nodiscard]] static auto roundUnionTagToSupportedBitWidth(unsigned minBits) -> unsigned;

  [[nodiscard]] auto cgUnionTryGetIsOpVarSymbol(const IsOp* is, SymbolTable* scope)
      -> lesma::Value*;
  [[nodiscard]] auto cgUnionComplementMemberIndex(lesma::Type* unionTy, lesma::Type* excluded)
      -> std::optional<unsigned>;

  /** Merge per-arm \c Value metadata into the PHI result of a \c match (ARC, function pair,
   * closure).
   */
  static auto mergeMatchPhiArmMetadataIntoResult(std::vector<std::unique_ptr<lesma::Value>> sources,
                                                 lesma::Value* out) -> void;
};
} // namespace lesma