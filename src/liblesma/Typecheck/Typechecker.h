#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Support/SMLoc.h"
#include "llvm/Support/SourceMgr.h"

#include <llvm/Support/SaveAndRestore.h>

#include "liblesma/AST/AST.h"
#include "liblesma/Common/ExportDiscovery.h"
#include "liblesma/Driver/AnalysisResult.h"
#include "liblesma/Symbol/SymbolTable.h"
#include "liblesma/Symbol/Type.h"
#include "liblesma/Symbol/TypeInterner.h"
#include "liblesma/Symbol/UnionNarrowingStableKey.h"
#include "liblesma/Symbol/Value.h"
#include "liblesma/Token/TokenType.h"

namespace lesma {

class Class;
class TraitDecl;
class Timer;
class TypeAlias;
class TypeCheckError;

class PackageGraph;

/** Callback to resolve import *: (absolute path of the module) -> exported names or failure. */
using GetExportsFn = std::function<ExportDiscoveryResult(const std::string&)>;

/** Concrete return type plus callee and substitution map for generic trait bound checks. */
struct ResolvedMethodCallInfo {
  Type* returnType = nullptr;
  Value* method = nullptr;
  std::unordered_map<std::string, Type*> traitBoundSubs;
};

/**
 * Semantic typecheck pass. Runs after parsing, before codegen.
 * Resolves types (without LLVM), builds symbol table, and checks:
 * - Type existence and resolution
 * - Variable declarations (init type matches declared type)
 * - Assignments (mutability, type compatibility)
 * - Return types vs function signature
 * - Binary/unary op operand types
 * - Function call argument counts and types
 * When getExports is provided, import * adds exported names from the imported
 * file.
 */
class Typechecker final {
  /** Stack-allocated typing result of an expression (replaces heap-allocated `Value` returns). */
  struct ExprResult {
    Type* type = nullptr;
    ValueCategory category = ValueCategory::DIRECT_VALUE;
    std::string name;

    [[nodiscard]] auto valid() const -> bool { return type != nullptr; }
    [[nodiscard]] static auto of(Type* type, ValueCategory category = ValueCategory::DIRECT_VALUE,
                                 std::string name = {}) -> ExprResult {
      return ExprResult{.type = type, .category = category, .name = std::move(name)};
    }
    [[nodiscard]] static auto fromSymbol(const Value* sym, Type* overrideType = nullptr)
        -> ExprResult {
      if (sym == nullptr) {
        return {};
      }
      return ExprResult{
          .type = overrideType != nullptr ? overrideType : sym->getType(),
          .category = sym->getCategory(),
          .name = sym->getName(),
      };
    }
  };

  /** A symbol declared at \p span of the unit being checked. */
  [[nodiscard]] auto makeSymbol(std::string name, Type* type, ValueCategory category,
                                ValueDeclarationKind kind, llvm::SMRange span) const
      -> std::unique_ptr<Value>;
  /** Enter a child scope of the current one that declares \p genericParams (added to
   *  \c currentGenericTypes too) and return it. */
  auto enterGenericScope(const std::vector<GenericParamDecl>& genericParams) -> SymbolTable*;
  static auto makeGenericDisplaySuffix(const std::vector<std::string>& genericParamNames)
      -> std::string;

  static auto makeSpecializedDisplayName(Type* classTemplate,
                                         const std::vector<std::string>& genericParamNames,
                                         const std::unordered_map<std::string, Type*>& env)
      -> std::string;

  static void insertGenericParamSymbols(SymbolTable* genericsScope,
                                        const std::vector<lesma::GenericParamDecl>& genericParams,
                                        const std::unordered_map<std::string, Type*>& genericTypes,
                                        const std::string& mainFilePath);

  [[nodiscard]] static auto isControlFlowTerminator(const Statement* stmt) -> bool;

  /** Compares override soundness for a vtable slot: same trailing parameters and return type as the
   *  inherited callable; receiver (field 0) may differ structurally (subclass `self`). */
  [[nodiscard]] static auto virtualOverrideSignaturesMatch(Type* derivedFn, Type* baseFn) -> bool;

  [[nodiscard]] static auto typecheckingImportPathsInProgress() -> std::unordered_set<std::string>&;

  struct TypecheckImportActiveGuard;

  [[nodiscard]] static auto normalizeUnionNarrowingIntegerLiteral(const std::string& value)
      -> std::string;

  [[nodiscard]] static auto normalizeUnionNarrowingFloatLiteral(const std::string& value)
      -> std::string;

  [[nodiscard]] static auto appendUnionNarrowingLiteralKey(std::string& out, const Literal* lit)
      -> bool;

  std::unique_ptr<SymbolTable> rootScope;
  SymbolTable* scope = nullptr;
  std::vector<std::unique_ptr<Type>> typeCache;
  /** Shared primitive/pointer types, owned by \c typeCache (see TypeInterner). */
  TypeInterner types{
      [this](std::unique_ptr<Type> type) -> Type* { return cacheType(std::move(type)); }};

  std::string mainFilePath;
  /// Memo for mainFileIsStdlib(): the path it was computed for, and the answer.
  std::optional<std::pair<std::string, bool>> mainFileIsStdlibMemo;
  std::optional<std::pair<std::string, bool>> mainFileIsPreludeMemo;
  GetExportsFn getExports;
  Timer* phaseTimer = nullptr;

  /** Stdlib::contains(mainFilePath), memoized: it canonicalizes paths with filesystem calls
   * and is consulted on hot paths (warnings, intrinsic checks). */
  auto mainFileIsStdlib() -> bool;
  /** Whether this unit is the prelude (base.les): it declares `str`, `list` and `dict` itself
   *  and does not import itself. */
  auto mainFileIsPrelude() -> bool;
  /** Mark \p sym when a function (or lambda) uses this module's top-level variable \p name, so
   *  codegen gives it module storage instead of a slot in the top-level code. */
  auto noteModuleVariableUse(const std::string& name, Value* sym) -> void;

  Value* currentFunction = nullptr;
  /** One instantiation of a generic function or method being checked (checkInstantiation). */
  struct FunctionInstantiation {
    Value* symbol = nullptr;
  };
  /** Set from checkInstantiation until visit(FuncDecl) of the template takes it. */
  FunctionInstantiation* instantiating = nullptr;
  /** An instantiation's body is being checked: its errors are collected, not thrown, also in
   *  the standard library. */
  bool checkingInstantiation = false;
  /** Set by lowering: the root scope of the module at a path. A class's methods are symbols of
   *  its module, which the module of a generic function called with that class need not import. */
  std::function<SymbolTable*(const std::string&)> moduleScopeOf;
  /** The modules of the types the instantiation being checked (or the lookup lowering asked
   *  for) names, beside this module and its imports: where those types' methods are found. */
  std::vector<SymbolTable*> typeArgumentScopes;
  /** For each class of this module and trait it implements (`<class>\n<trait>`): the method that
   *  meets each requirement, in the trait's order (checkTraitImplementation). */
  std::unordered_map<std::string, std::vector<Value*>> traitWitnesses;
  /** For each method a class takes from a trait's default (registerTraitDefaultMethodSymbol):
   *  the trait's type arguments in that class's `impl`, by parameter name. */
  std::unordered_map<const Value*, std::unordered_map<std::string, Type*>> traitDefaultBindings;
  /** A lookup lowering asked for (resolveMethodForLowering): private members are in reach. */
  bool resolvingForLowering = false;
  /** The type parameters of the instantiation being checked, by name, as the types they are. */
  std::unordered_map<std::string, Type*> boundTypeParameters;
  /** Where a generic lambda was last checked: what its body is checked in again for each use's
   *  type arguments (checkLambdaInstantiation). */
  struct GenericLambdaContext {
    SymbolTable* scope = nullptr;
    Value* function = nullptr;
    std::vector<SymbolTable*> functionScopes;
    std::vector<Value*> lambdas;
    bool inTopLevel = true;
    Type* classType = nullptr;
    Type* enumType = nullptr;
    std::unordered_map<std::string, Type*> genericTypes;
    std::unordered_map<std::string, std::vector<std::string>> traitBounds;
    std::unordered_map<std::string, Type*> boundTypeParameters;
  };
  std::unordered_map<const LambdaExpr*, GenericLambdaContext> genericLambdaContexts;
  /** The generic lambda checkLambdaInstantiation is checking as a concrete one. */
  const LambdaExpr* instantiatingLambda = nullptr;
  /** The instantiations checked so far (no scope owns them). */
  std::vector<std::unique_ptr<Value>> instantiatedFunctions;
  /** Records, for every specialization \p type mentions that another module's check made, what
   *  it specializes and with which type arguments (the maps this module's lookups read). */
  auto adoptSpecializations(Type* type, llvm::SmallPtrSetImpl<const Type*>& seen) -> void;
  /** Runs \p body, which checks code of a generic declaration, as code of the instantiation
   *  whose type parameters \p bindings binds (a method's or field default's \p owner is the class
   *  or enum specialization); false with \p error set when it does not check. */
  template <typename Body>
  auto checkWithBoundTypeParameters(Type* owner, bool declaresSelf, llvm::SMRange span,
                                    const std::unordered_map<std::string, Type*>& bindings,
                                    std::string& error, Body&& body) -> bool;
  /** The module's root scope, kept after takeRootScope for checkInstantiation. */
  SymbolTable* moduleScope = nullptr;
  Type* currentClassType = nullptr; // Set when visiting class methods, for self
  /** Set when visiting the methods of an enum or of an extension's built-in type: `self` is
   *  a value of it. */
  Type* currentEnumType = nullptr;
  /** While visiting class methods: whether the enclosing class is exported (method AST may not
   * carry export; parser clears ambient `export` for spans). */
  bool currentClassExported = false;
  SymbolTable* currentMethodInsertScope = nullptr;
  bool inTopLevel = true;
  bool declarationPass = false;
  std::unordered_map<std::string, Type*> currentGenericTypes;
  std::size_t lambdaCounter = 0U;

  // Errors (TypecheckErrors.cpp)
  /** The prelude's trait every error class implements. */
  static constexpr std::string_view ERROR_TRAIT_NAME = "Error";
  /** A place an error can come from: a `throw` of a known class (`error`), a call of a function
   *  that throws (`callee`, whose errors may still be inferred), or neither for an error whose
   *  class is not known (a rethrown `Error`). */
  struct ThrowSite {
    Type* error = nullptr;
    std::shared_ptr<ThrowsSpec> callee;
    llvm::SMRange span;
  };
  /** Where the errors of the code being checked go. */
  struct ThrowScope {
    enum class Kind : std::uint8_t {
      /** A named function: errors leave it when it is declared `throws` (`spec`). */
      FUNCTION,
      /** A lambda: it throws what its body lets out. */
      LAMBDA,
      /** The module's own statements: an error there stops the program. */
      TOP_LEVEL,
      /** The code of a `try?`, a `try!` or a `try ... catch`. */
      HANDLER,
    };
    Kind kind;
    std::shared_ptr<ThrowsSpec> spec;
    std::string name;
    std::vector<ThrowSite> sites;
  };
  std::vector<ThrowScope> throwScopes;
  /** The errors of \\p spec as the type an error parameter is bound to (`void`: none). */
  auto errorsAsType(const ThrowsSpec* spec) -> Type*;
  /** Binds the error parameters of \\p pattern (`func(...) throws E`) from what \\p actual
   *  throws. */
  auto bindErrorParameters(Type* pattern, Type* actual,
                           std::unordered_map<std::string, Type*>& bindings) -> void;
  static auto appendErrorsOfType(Type* type, ThrowsSpec& spec) -> void;
  /** \\p spec with its error parameters replaced by what \\p env binds them to; null when
   *  nothing can be thrown any more. */
  static auto substituteThrowsSpec(const std::shared_ptr<ThrowsSpec>& spec,
                                   const std::unordered_map<std::string, Type*>& env)
      -> std::shared_ptr<ThrowsSpec>;
  /** The type the typechecker gave an argument it already checked (a lambda, a name). */
  static auto checkedTypeOfArgument(const Expression* argument) -> Type*;
  /** What this call of a function of \\p calleeType can throw: its `throws`, with error
   *  parameters taken from the functions the call passes. Null when it cannot throw. */
  auto throwsSpecOfCall(const FuncCall* call, Type* calleeType) -> std::shared_ptr<ThrowsSpec>;
  /** The type of the constructor a `C(...)` call runs, as far as `throws` goes. */
  auto constructorTypeOfCall(const FuncCall* call, Type* classType) -> Type*;
  auto constructorOfCall(const FuncCall* call, Type* classType) -> Value*;
  /** The class a `C(...)` call builds an object of, else null. */
  static auto classConstructedBy(const FuncCall* call) -> Type*;
  /** `C(...)` of a `func new?` gives a `C?`; delegating to one (`self.new(...)`) is an error. */
  auto finishFailableConstruction(const FuncCall* call, ExprResult result) -> ExprResult;
  /** The constructor whose body is being checked is a `func new?`. */
  bool inFailableConstructor = false;
  /** What awaiting \p task (a `ThrowingTask<T, E>`) can throw: E's classes, or any error. */
  static auto errorSpecOfTask(Type* task) -> std::shared_ptr<ThrowsSpec>;
  /** `func() throws ...`: the type of a call that can throw \p spec. */
  auto functionTypeThrowing(std::shared_ptr<ThrowsSpec> spec) -> Type*;
  /** After an operator expression is checked: one whose operator `throws` needs a `try`. */
  auto noteOperatorMayThrow(const Expression* expr) -> void;
  /** What `==` on \p type can throw (an object's `==`, or a part's); null when nothing. */
  auto equalityThrowsSpec(Type* type) -> std::shared_ptr<ThrowsSpec>;
  /** A call the compiler writes (\p what, a pattern's `==`) that can throw \p thrown: it must be
   *  inside a `try`, as \p example shows. */
  auto noteImplicitCallMayThrow(const std::shared_ptr<ThrowsSpec>& thrown, llvm::SMRange span,
                                std::string_view what, std::string_view example) -> void;
  /** `a += b` / `a[i] = v` whose operator \p method throws: the statement is inside a `try`. */
  auto noteAssignmentMayThrow(const Assignment* node, const Value* method) -> void;
  /** The error parameters of the function being checked (`E` of `throws E`), by name. */
  std::unordered_map<std::string, Type*> currentErrorParams;
  /** The requirement the last method lookup on a trait value matched (resolveMethodCall). */
  Type* lastTraitRequirementMatched = nullptr;
  /** Inside the code a `try` covers (0 in a lambda's body until its own `try`). */
  unsigned tryDepth = 0;
  unsigned long throwSitesSeen = 0;
  /** A function with a bare `throws` and what its body lets out. */
  struct InferredThrows {
    std::shared_ptr<ThrowsSpec> spec;
    std::vector<ThrowSite> sites;
  };
  std::vector<InferredThrows> inferredThrows;
  /** An error leaving a function that lists its errors: checked once every list is known. */
  struct DeclaredThrowsCheck {
    std::shared_ptr<ThrowsSpec> declared;
    ThrowSite site;
    std::string function;
  };
  std::vector<DeclaredThrowsCheck> declaredThrowsChecks;
  /** The errors a `try ... catch` must take, checked once every list is known. */
  struct CatchCheck {
    const TryExpr* node;
    std::vector<ThrowSite> sites;
  };
  std::vector<CatchCheck> catchChecks;
  std::unordered_set<std::string> reportedThrowsErrors;
  /** The class of an object type (`C` or `*C`), else null. */
  [[nodiscard]] static auto errorClassOf(Type* type) -> Type*;
  [[nodiscard]] static auto isErrorTraitType(Type* type) -> bool;
  /** The prelude's `Error` trait as a type: what a `catch` without a type binds. */
  [[nodiscard]] auto errorTraitType(llvm::SMRange span) -> Type*;
  /** The class of \p type when it implements `Error`; an error naming \p type otherwise. */
  auto requireErrorClass(Type* type, llvm::SMRange span) -> Type*;
  /** The errors of a `throws` clause; \p infersFromBody for a bare one whose function has a
   *  body the compiler reads. Null without `throws`. */
  auto declaredThrowsSpec(bool present, const TypeExpr* written, bool infersFromBody)
      -> std::shared_ptr<ThrowsSpec>;
  auto functionThrowsSpec(const FuncDecl* node) -> std::shared_ptr<ThrowsSpec>;
  auto checkDeclaredErrorsAreErrors(const FuncDecl* node, const ThrowsSpec& spec) -> void;
  /** Whether a function of type \p from may be used as one of type \p to, as far as errors go. */
  [[nodiscard]] static auto throwsFitsFunctionType(Type* from, Type* to) -> bool;
  [[nodiscard]] static auto errorFitsSpec(Type* error, const ThrowsSpec& spec) -> bool;
  /** \p error is \p allowed or one of its subclasses. */
  [[nodiscard]] static auto errorIsA(Type* error, Type* allowed) -> bool;
  [[nodiscard]] static auto describeErrors(const ThrowsSpec& spec) -> std::string;
  /** Appends the error classes of \p site; false when it can be any error. */
  static auto errorsOfSite(const ThrowSite& site, std::vector<Type*>& errors) -> bool;
  auto enterThrowScope(ThrowScope::Kind kind, std::shared_ptr<ThrowsSpec> spec, std::string name)
      -> size_t;
  /** Ends the scope entered at \p index (and any left open inside it); its sites. */
  auto leaveThrowScope(size_t index) -> std::vector<ThrowSite>;
  auto noteThrown(ThrowSite site) -> void;
  /** After a call is resolved: one of a function that throws must be inside a `try`. With
   *  \p calleeType null, the type of the call's resolved symbol. */
  auto noteCallMayThrow(const FuncCall* call, Type* calleeType = nullptr) -> void;
  /** `T?` for the result of a `try?` (a `T?` or `void` as it is). */
  auto optionalResultOf(Type* type) -> Type*;
  /** What a lambda whose body let out \p sites throws; null for none. */
  auto lambdaThrowsSpec(const std::vector<ThrowSite>& sites) -> std::shared_ptr<ThrowsSpec>;
  /** Works out a bare `throws` now when the bodies it depends on are checked (a lambda calling
   *  the function, or `map(f)`, then knows what it throws); else the module's end does. */
  auto ensureThrowsResolved(const std::shared_ptr<ThrowsSpec>& spec) -> void;
  auto resolveInferredNow(ThrowsSpec* spec, std::vector<const ThrowsSpec*>& visiting) -> bool;
  static auto addInferredError(ThrowsSpec& spec, Type* error) -> bool;
  /** A method that stands in for another (an override, a trait's implementation) may throw
   *  only what that one says: checked once every list is known. */
  struct ImplementationThrowsCheck {
    std::shared_ptr<ThrowsSpec> implementation;
    std::shared_ptr<ThrowsSpec> declared;
    llvm::SMRange span;
    std::string what;
  };
  std::vector<ImplementationThrowsCheck> implementationThrowsChecks;
  /** \p implementation is called through \p declared (\p what, for the message). With
   *  \p widensInferred, a declared bare `throws` takes any error from then on: the body it was
   *  inferred from is no longer the only one. */
  auto noteThrowsOfImplementation(Type* implementation, Type* declared, llvm::SMRange span,
                                  std::string what, bool widensInferred) -> void;
  /** Once the module is checked: the errors of every function with a bare `throws`, then the
   *  checks that waited for them. */
  auto resolveInferredThrows() -> void;
  std::vector<SymbolTable*> functionScopeStack;
  /** The lambdas being checked, outermost first (see lambdaCaptureShadowFor). */
  std::vector<Value*> lambdaStack;
  /** Specialized class types: key = template toString + "|" + concrete types,
   * value = Type* with concrete fields. */
  std::unordered_map<std::string, Type*> specializedClassTypes;
  /** Template class type -> AST node, used when constructor/privacy decisions need declaration
   * info. */
  std::unordered_map<Type*, const Class*> classAstByType;
  /** While a top-level statement is tried early in the declaration pass: type errors propagate
   *  (recoverFromTypeError rethrows) so the statement can be retried after every declaration. */
  bool deferringTopLevelStatement = false;
  /** The module's top-level block (run()'s AST): only its statements are declarations or
   *  top-level code checked out of order. */
  const Compound* moduleBody = nullptr;
  /** Top-level classes, traits, enums and type aliases whose names hoistTypeDeclarations
   *  already declared. */
  std::unordered_set<const Statement*> hoistedTypeDecls;
  struct PendingTraitImplCheck {
    const Class* classNode;
    Type* classType;
    SymbolTable* outerScope;
    SymbolTable* classScope; // the class's generic scope, where `T` resolves
    std::unordered_map<std::string, Type*> genericTypes;
    Type* currentClass;
  };
  /** While declaring top-level classes, impl checks wait until every class is declared. */
  bool deferTraitImplChecks = false;
  std::vector<PendingTraitImplCheck> pendingTraitImplChecks;
  /** For each specialized class type, the substitution map (generic name ->
   * concrete type) used to create it. */
  mutable std::unordered_map<Type*, std::unordered_map<std::string, Type*>> specializedTypeEnv;
  /** For each specialized class type, the template class type it was created
   * from. */
  std::unordered_map<Type*, Type*> specializedTypeToTemplate;
  /** While visiting a class declaration: template Type* being built (fields added incrementally).
   */
  Type* classTemplateBeingDeclared = nullptr;
  /** Expected field count for `classTemplateBeingDeclared` (for incomplete specialization stubs).
   */
  size_t classFieldCountExpected = 0;
  /** Specialized trait existentials: key = trait name + concrete type strings (see
   * getOrCreateSpecializedTraitExistentialType). */
  std::unordered_map<std::string, Type*> specializedTraitExistentialTypes;
  /** Substitution env for each specialized trait existential (trait generic name -> type). */
  std::unordered_map<Type*, std::unordered_map<std::string, Type*>> specializedTraitExistentialEnv;
  /** Imported types materialized into this typechecker's cache so they outlive imported scopes. */
  std::unordered_map<Type*, Type*> importedTypeCopies;
  /** Guards recursive imported nominal materialization while trying canonical reuse. */
  std::vector<Type*> expectedTypes;
  /** Per `if` branch: stable storage identity → narrowed type for `is` / `is not` on unions. */
  std::vector<UnionNarrowingMap> unionNarrowingStack;
  /** The `if` branch whose narrowing at its end visit(Compound) copies into narrowingCapture. */
  const Compound* narrowingCaptureBlock = nullptr;
  UnionNarrowingMap* narrowingCapture = nullptr;
  /** What the last `if` checked leaves narrowed for the statements after it
   * (mergeNarrowingAfterIf), applied by the enclosing block after
   * fillUnionNarrowingForFollowingStatements. */
  std::optional<UnionNarrowingMap> narrowingAfterIf;

  /** Registered traits (trait key → AST, Type::makeTraitKey) for impl checks and existential
   *  method lookup: traits of one name from different modules are different entries. */
  std::unordered_map<std::string, const TraitDecl*> traitRegistry;
  /** The key of each registered trait declaration. */
  std::unordered_map<const TraitDecl*, std::string> traitDeclKeys;
  /** The root scope of the module that declares an imported trait: its requirements name types
   *  of that module, which the module implementing the trait need not import. */
  std::unordered_map<const TraitDecl*, SymbolTable*> importedTraitScopes;
  std::unordered_map<std::string, const TypeAlias*> typeAliasRegistry;
  std::unordered_set<std::string> typeAliasesResolving;
  std::unordered_set<std::string> recursiveTypeAliases;
  /** trait key -> methodName -> overload signatures (TY_FUNCTION: self + params, return type;
   *  multiple entries per name preserve overloads; see declareTraitMethodSignatures). */
  std::unordered_map<std::string, std::unordered_map<std::string, std::vector<Type*>>>
      traitMethodSignatures;
  /** Traits of this unit whose requirement signatures are built: by the trait's definition pass,
   *  or by the first call through a value of the trait before it (`let s: HasArea = ...` then
   *  `s.area()` at the top level, which is checked in the declaration pass). */
  std::unordered_set<const TraitDecl*> traitsWithMethodSignatures;
  /** While typechecking generic code: type parameter name -> the keys of its bounds' traits. */
  std::unordered_map<std::string, std::vector<std::string>> currentGenericParamTraitBounds;

  /** Declared generic param list for a class or function type (resolves to template for specialized
   * classes). */
  auto getDeclaredGenericParams(Type* type) const -> const std::vector<std::string>&;
  /** Whether \p formalReceiverClass is the class that owns the target `super` implementation for
   * static superclass \p staticSuperType (handles generic template vs specialization). */
  [[nodiscard]] auto superMethodReceiverMatchesFormal(Type* formalReceiverClass,
                                                      Type* staticSuperType) -> bool;

  /** Import alias (e.g. "import_math") -> absolute path, for resolving return types of
   * import_math.func(). */
  ImportAliasMap importAliasToPath;
  /** Named import/local binding -> (absolute path, exported name). */
  ImportedNameSourceMap importedNameToSource;
  /** The names `export Name` statements of this module made part of its interface. */
  std::unordered_set<std::string> reExportedNames;
  /** Cache of fully analyzed imported modules for import-aware symbol resolution: the modules
   *  this one imports (directly or via the implicit stdlib). */
  std::unordered_map<std::string, std::shared_ptr<ImportedModuleAnalysis>> importedModuleCache;
  /** All modules analyzed for this program; sub-typecheckers share their parent's. */
  /** Owned by the program's main typechecker; the sub-typecheckers it runs for imports borrow it.
   */
  std::unique_ptr<ProgramImportRegistry> ownedProgramImports =
      std::make_unique<ProgramImportRegistry>();
  ProgramImportRegistry* programImports = ownedProgramImports.get();
  auto checkStmt(const Statement* node) -> void;
  auto evalExpr(const Expression* node) -> ExprResult;
  /** Build AnalysisIndex for imported modules (LSP navigation); compiles skip it. */
  bool buildImportIndexes = true;
  /** Which imported modules leave the bodies of their non-generic functions unchecked, by file
   *  and source: those whose code an object supplies (the stdlib's shipped objects, a cached
   *  object of one of the program's own modules), so only their signatures (and generic code,
   *  instantiated in the program) are needed. Set by Driver::compileProgram when those objects
   *  are used; empty checks every body. */
  std::function<bool(const std::string& path, llvm::StringRef source)> skipBodiesOf;
  /** This unit leaves the bodies of its non-generic functions unchecked (see skipBodiesOf). */
  bool skipsOwnBodies = false;
  /** This unit left a body unchecked (ImportedModuleAnalysis::functionBodiesSkipped). */
  bool skippedFunctionBodies = false;
  /** SourceMgr that holds every file of the program (the main unit's), so a span from any
   *  module resolves in it: codegen walks imported generic templates from the importer. */
  std::shared_ptr<llvm::SourceMgr> programSourceMgr;
  /** Filled during the second pass; diagnosed after the full unit so calls like `Foo()` see `new`
   * as used first (see \c run). */
  std::vector<const Class*> classesPendingUnusedMemberDiagnosis;

  /** When non-null, unreachable-code and other warnings are appended here (severity Warning).
   *  Type errors are also recorded (severity Error) and typecheck continues where possible. */
  std::vector<AnalysisDiagnostic>* warningDiagnostics = nullptr;
  /** Source buffer for diagnostics emitted during this unit (main or one imported file). */
  std::shared_ptr<llvm::SourceMgr> diagnosticUnitSourceMgr;
  unsigned diagnosticUnitBufferId = 0;

  void appendSemanticDiagnostic(llvm::SMRange span, std::string message,
                                AnalysisDiagnosticSeverity severity);
  void emitWarning(llvm::SMRange span, std::string message);
  /** Warns when \p symbol (a function, method, class or enum) is `@deprecated`, unless the use
   *  is inside that declaration itself. */
  auto noteDeprecatedUse(llvm::SMRange span, const Value* symbol) -> void;
  /** Warns when the statement is a call of a `@mustUse` function: its result is dropped. */
  auto noteUnusedResult(const ExpressionStatement* node) -> void;
  void recoverFromTypeError(const TypeCheckError& err);
  /** A top-level `let`/`var` or expression statement: in the declaration pass it may use a
   *  function or class declared further down, so it is retried once everything is declared. */
  [[nodiscard]] static auto isDeferrableTopLevelStatement(const Statement* stmt) -> bool;
  /** Declaration pass, top level: typecheck \p stmt, or (if it fails, e.g. because it calls a
   *  function declared later) restore the checker's state and return false. */
  auto tryTopLevelStatementBeforeDeclarations(Statement* stmt) -> bool;
  void markValueRead(Value* sym);
  /** After resolving `alias.exportedName` via importAliasToPath, mark the corresponding
   * `import *` / `from` TY_IMPORT stub (if any) as used. */
  void markImportNameStubUsedForQualifiedAccess(const std::string& modulePath,
                                                const std::string& exportedName);
  void checkUnusedBindingsInScope(SymbolTable* blockScope);
  /** `export Name as Alias`: the module's interface gains exported copies of what \p name names
   * in the module it was imported from (same types and declaration sites). */
  auto reExportImportedName(const ImportedNameBinding& binding) -> void;
  /** (module, name) imported, or, for a name that module re-exports, where it is declared. */
  auto canonicalImportSource(std::pair<std::string, std::string> source)
      -> std::pair<std::string, std::string>;
  static constexpr int MAX_RE_EXPORT_CHAIN = 64;
  /** The call of the `@main` function: in the program's own file, with an `int` result or none. */
  auto checkProgramResult(const ExpressionStatement* node, Type* type) -> void;
  /** A module variable may not share its name with a type the module declares. */
  auto rejectModuleVariableNamedLikeOwnType(const std::string& name, llvm::SMRange span) -> void;
  void warnShadowingFromEnclosing(const std::string& name, llvm::SMRange span);
  [[nodiscard]] static auto tryGetLiteralBool(const Expression* e, bool& outValue) -> bool;
  void warnIfTrivialBoolCondition(const Expression* cond);
  void warnIfEmptyCompoundBody(const Compound* block, const char* context);
  [[nodiscard]] static auto isLossyImplicitConversion(Type* from, Type* to) -> bool;
  void warnIfLossyConversion(llvm::SMRange span, Type* from, Type* to);
  void diagnoseUnusedNonExportedClassMembers(const Class* classNode);
  /** Drops the vtable slot of this module's classes that nothing can dispatch on virtually (see
   *  Type::isClassWithoutVtableSlot). Runs once the module is checked, before any importer copies
   *  its types and before any layout is lowered. */
  static void markClassesWithoutVtableSlot(const Compound* ast);
  /** Rejects an integer literal (or its negation) checked against a narrower \p expected type. */
  auto checkIntegerLiteralFits(const Expression* node, Type* expected) -> void;
  /** Marks \p superType, and every copy of it imported here, as having a subclass. */
  void markClassHasDerivedClass(Type* superType);
  /** Visits an if/else or while body; the names it declares end with it. */
  auto visitBlockInOwnScope(const Compound* block) -> void;
  /** Inserts a `let`/`var` binding, recording it for the enclosing block (visitBlockInOwnScope). */
  auto insertBlockLocalSymbol(std::unique_ptr<Value> symbol) -> void;
  /** The block bookkeeping of insertBlockLocalSymbol for \p symbol, which the scope holds. */
  auto declareBlockLocalSymbol(Value* symbol) -> void;
  /** In the second pass over top-level code: keeps \p declared, the variable the first pass
   *  made for this declaration (now of type \p type); false when there is none to keep. */
  auto keepVariableOfFirstPass(Value* declared, Type* type) -> bool;
  struct BlockDeclarations {
    SymbolTable* scope = nullptr;
    std::vector<Value*> declared{};
    std::vector<Value*> shadowed{};
  };
  std::vector<BlockDeclarations> blockDeclarations;
  /** Bindings of finished blocks, hidden until the unit is checked (codegen needs them). */
  std::vector<std::pair<SymbolTable*, Value*>> hiddenBlockSymbols;
  /** Operators, overrides and trait methods: called without naming the method. */
  [[nodiscard]] auto methodIsCalledImplicitly(const Class* classNode, const FuncDecl* method)
      -> bool;

  /** The program's packages (null without a project): `import name` looks in the dependencies of
   *  the package that owns this unit's file before the stdlib. */
  std::shared_ptr<const PackageGraph> packageGraph;
  /** The file \p node imports (absolute, lexically normal), recorded on the node; nullopt, with
   *  the error reported, when it names nothing that can be imported from this unit. */
  auto resolveImport(const Import* node) -> std::optional<std::string>;
  /** `import name` (not a dependency): the stdlib module, or the error for a name that is none. */
  auto resolveStdlibImport(const Import* node) -> std::optional<std::string>;
  /** Typecheck an imported file and return its root scope (cached). Returns nullptr if path unknown
   * or typecheck fails. */
  auto getOrTypecheckImport(const std::string& absolutePath) -> SymbolTable*;
  /** Makes the module declaring a type that reached this unit through another import one whose
   *  scope this unit's lookups search (its methods are symbols of that scope), when the program
   *  has already analyzed it. Its names do not become visible to the unit's code. Answers
   *  whether the unit now has the module's analysis. */
  auto adoptDeclaringModule(const std::string& declarationFilePath) -> bool;
  /** Adopts every module \p module reached (its imports and their closure), as above. */
  auto adoptImportsOf(const ImportedModuleAnalysis& module) -> void;
  /** Registers the requirements of the trait \p traitType (an existential) from the module that
   *  declares it, when this unit has not: a value of it can arrive from anywhere. */
  auto registerTraitOfType(Type* traitType) -> void;

  void loadImplicitStdModule(const std::string& moduleFilename);
  /** If \p exportedName is an exported variable in the module at \p resolvedPath, insert a
   * same-type alias as \p localName into the current scope (for typechecking `import *` / `from`).
   */
  auto insertImportedVariableAlias(const std::string& resolvedPath, const std::string& exportedName,
                                   const std::string& localName) -> void;
  void validateParameterDefaultOrdering(llvm::SMRange span, const std::vector<Parameter*>& params);
  void registerEnumSyntheticMembers(const Enum* node, Type* enumTypePtr, SymbolTable* outerScope);
  [[nodiscard]] auto currentFunctionRootScope() const -> SymbolTable*;
  /** Rejects a use of a lambda's own name (LambdaExpr::getSelfName) it cannot have. */
  static auto checkLambdaSelfReferenceUse(const Value* sym, const std::string& name,
                                          llvm::SMRange span) -> void;
  /** Capture shadow for \p sym when it is an enclosing function's local used in a lambda. */
  auto lambdaCaptureShadowFor(Value* sym, const std::string& name, llvm::SMRange span) -> Value*;
  auto getOrCreateLambdaCaptureShadow(Value* lambda, Value* outerSym, const std::string& name,
                                      llvm::SMRange span) -> Value*;
  /** Get or create a specialized class type by substituting env into template's
   * fields. */
  auto getOrCreateSpecializedClassType(Type* classTemplate,
                                       const std::vector<std::string>& genericParamNames,
                                       const std::unordered_map<std::string, Type*>& env) -> Type*;
  /** `ClassName(args)`: prefer `new` whose `self` type equals \p classType (non-generic only) so a
   * subclass constructor is not resolved as the base `new` with the same trailing parameters. */
  auto lookupConstructorForAllocatedClass(SymbolTable* tab,
                                          const std::vector<Type*>& ctorParamTypes, Type* classType)
      -> Value*;
  auto lookupZeroArgConstructorForAllocatedClass(SymbolTable* tab, Type* classType) -> Value*;
  /** After all template fields exist, fill in placeholder specialized types created
   * mid-declaration. */
  void finalizeSpecializedTypesForTemplate(Type* classTemplate);
  /** Register canonical bookkeeping for a specialized class type. */
  void registerSpecializedClassType(Type* specialized, Type* classTemplate,
                                    std::unordered_map<std::string, Type*> env);
  /** Existential trait type with explicit type args (e.g. Iterator<int>). */
  auto getOrCreateSpecializedTraitExistentialType(Type* traitTemplate,
                                                  const std::string& lookupName,
                                                  const std::vector<std::string>& genericParamNames,
                                                  const std::vector<Type*>& explicitTypeArgs)
      -> Type*;
  /** Substitute env into type (for fields); returns cached type. */
  auto substituteInType(Type* t, const std::unordered_map<std::string, Type*>& env) -> Type*;
  using ActiveTypes = llvm::SmallPtrSet<Type const*, 8>;
  using ActiveTypePairs = llvm::SmallVector<std::pair<Type*, Type*>, 8>;
  auto substituteInType(Type* t, const std::unordered_map<std::string, Type*>& env,
                        llvm::SmallPtrSetImpl<Type const*>& active) -> Type*;
  auto tryReuseActiveSpecializedNominalType(Type* t,
                                            const std::unordered_map<std::string, Type*>& env,
                                            llvm::SmallPtrSetImpl<Type const*>& active) -> Type*;
  /** The type arguments of nominal type \p t under \p env, by generic parameter name: its own
   *  arguments substituted, or the env's binding when \p t is the template itself. Empty when a
   *  parameter stays unbound. */
  auto substitutedSpecializationEnv(Type* t, const std::vector<std::string>& genericParamNames,
                                    const std::unordered_map<std::string, Type*>& env,
                                    llvm::SmallPtrSetImpl<Type const*>& active)
      -> std::optional<std::unordered_map<std::string, Type*>>;
  /** The template \p type specializes, or \p type itself. */
  [[nodiscard]] auto templateOf(Type* type) const -> Type*;
  /** Whether \p holds for every pair of type arguments of the specializations \p a and \p b
   *  (false when either is not a registered specialization or lacks an argument). */
  auto allSpecializationArgs(Type* a, Type* b, const std::vector<std::string>& genericNames,
                             llvm::function_ref<bool(const std::string&, Type*, Type*)> holds) const
      -> bool;
  /** The union of \p arms in canonical form, or the single arm left after deduplication. Takes
   *  \p like's declaration site, and its name if an alias names it (TypeUtils::isNamedUnion);
   *  otherwise the name is spelled from \p arms (`int | null`, not the template's `V | null`). */
  auto makeUnionType(std::vector<Type*> arms, const Type* like = nullptr) -> Type*;
  /** A copy of \p field with type \p type; its declaration symbol forwards uses to the original. */
  [[nodiscard]] static auto cloneFieldAs(Field* field, Type* type) -> std::unique_ptr<Field>;
  [[nodiscard]] static auto cloneEnumVariants(const Type* source,
                                              llvm::function_ref<Type*(Type*)> mapType)
      -> std::vector<std::unique_ptr<EnumVariant>>;
  /** Replace \p dest's fields, static fields and enum variants with \p source's, their types
   *  passed through \p mapType. */
  static auto copyMembersInto(Type* dest, const Type* source,
                              llvm::function_ref<Type*(Type*)> mapType) -> void;
  /** Record \p actual as the type inferred for \p genericName, widening an earlier binding when
   *  one converts losslessly to the other. */
  auto bindInferredGeneric(std::unordered_map<std::string, Type*>& bindings,
                           const std::string& genericName, Type* actual, llvm::SMRange span)
      -> void;
  /** True if \p t mentions any name in \p classParamNames (enclosing class type parameters). */
  [[nodiscard]] auto
  typeUsesClassTypeParameter(Type* t, const std::unordered_set<std::string>& classParamNames) const
      -> bool;
  /** Same as the 2-arg overload; \p visitedNominalClasses breaks cycles on specialized class types
   *  (e.g. \c *Node<T> to \c Node<T>) while walking \c specializedTypeEnv argument types. */
  [[nodiscard]] auto
  typeUsesClassTypeParameter(Type* t, const std::unordered_set<std::string>& classParamNames,
                             std::unordered_set<Type*>& visitedNominalClasses) const -> bool;
  /** Infer generic bindings from a parameter/argument type pair. */
  auto inferGenericBindings(Type* pattern, Type* actual,
                            std::unordered_map<std::string, Type*>& bindings, llvm::SMRange span)
      -> void;
  /** Add what the context expects of \p pattern (a call's result) to \p bindings: a hint, not a
   *  constraint. A parameter the arguments bound keeps its type unless the expected one widens it
   *  losslessly, and an expectation that does not fit \p pattern binds nothing; a mismatch is the
   *  assignment's or the return's to report (`"${xs.reduce(f, 0)}"` binds `U` to `int`, not
   *  `str`). */
  auto inferGenericBindingsFromExpected(Type* pattern, Type* expected,
                                        std::unordered_map<std::string, Type*>& bindings,
                                        llvm::SMRange span) -> void;
  auto inferGenericBindings(Type* pattern, Type* actual,
                            std::unordered_map<std::string, Type*>& bindings, llvm::SMRange span,
                            ActiveTypePairs& activePairs) -> void;

  auto cacheType(std::unique_ptr<Type> type) -> Type*;
  /** `A...` (TypeExpr::isSpread): the spread of a pack in scope, or the tuple it is bound to. */
  auto resolvePackSpread(const TypeExpr* node) -> Type*;
  /** A function type's parameters for a pack bound to \p tuple: one per element. */
  auto appendPackParameters(std::vector<std::unique_ptr<Field>>& fields, Type* tuple,
                            const std::string& packName) -> void;
  /** A call that forwards a pack (`f(args...)`), or calls a function taking one: the pack goes
   *  whole, to a function value whose parameters end with it. */
  auto checkPackForwarding(const FuncCall* node, Type* funcType, const std::vector<Type*>& argTypes)
      -> void;
  /** Checks \p call with \p check (the visit of the call, or of the `a.f(...)` it is the right
   *  side of), first as written, where no variadic function (`f(xs: T...)`) takes it. When that
   *  fails and the lookups turned away a variadic function, the arguments its variadic parameter
   *  would take are gathered into a list literal (FuncCall::gatherVariadicArguments) and the call
   *  checked again, as if written `f(a, [1, 2]...)`, which is what codegen then sees. */
  auto checkCallGatheringVariadicArguments(const FuncCall* call,
                                           llvm::function_ref<ExprResult()> check) -> ExprResult;
  /** `f(xs...)` given to a function with neither a variadic parameter nor a pack is an error;
   *  one given to a pack function value is marked as forwarding the pack. */
  auto checkSpreadReachesVariadicParameter(const FuncCall* call) -> void;
  auto visitFuncCallResolvingCallee(const FuncCall* node) -> ExprResult;
  auto visitDotOp(const DotOp* node) -> ExprResult;
  auto materializeImportedType(Type* type) -> Type*;
  auto materializeImportedNominalType(Type* type) -> Type*;
  auto materializeImportedEnv(const std::unordered_map<std::string, Type*>& env)
      -> std::unordered_map<std::string, Type*>;
  /** Deep-copy a field graph for \c materializeImportedType (declaration symbols included). */
  [[nodiscard]] auto cloneImportedField(Field* field) -> std::unique_ptr<Field>;
  /** Primitive, pointer, function, tuple, and union type expressions; nullptr only for
   *  \c CUSTOM_TYPE. */
  [[nodiscard]] auto tryResolveNonCustomTypeExpr(const TypeExpr* node) -> Type*;
  auto resolveCustomTypeExpr(const TypeExpr* node) -> Type*;
  /** `moduleAlias.memberName` in a type: the type (and its symbol) exported by that module. */
  auto resolveQualifiedTypeName(const TypeExpr* node, const std::string& moduleAlias,
                                const std::string& memberName, Type*& typ, Value*& sym) -> void;
  auto resolveTypeAlias(const std::string& aliasName, llvm::SMRange span) -> Type*;
  auto finalizeRecursiveTypeAlias(Type* aliasStub, Type* resolvedType, const std::string& aliasName)
      -> Type*;
  auto resolveType(const TypeExpr* node) -> Type*;
  /** Returns the unified type for binary ops, or nullptr if incompatible. */
  auto getExtendedType(Type* left, Type* right) -> Type*;
  using ConstantInteger = __int128;
  /** The value of an expression made of integer literals and operators only (`+ - * / %`,
   *  bitwise operators and shifts of non-negative values, negation), else nothing. */
  static auto constantIntegerValue(const Expression* node) -> std::optional<ConstantInteger>;
  [[nodiscard]] static auto constantIntegerFits(ConstantInteger value, const Type* integer) -> bool;
  /** Whether \p node is such an expression with at least one operator beyond a literal's sign. */
  static auto isConstantIntegerExpression(const Expression* node) -> bool;
  /** Makes such an expression a constant of the sized integer type \p expected asks for
   *  (Expression::setConstantInteger), and throws when its value is not one of that type's. */
  auto typeConstantIntegerExpression(const Expression* node, Type* expected) -> void;
  /** Gives an integer literal or constant integer expression that is an operand of a binary
   *  operator the other operand's integer type (`b + 1` with `b: uint8`), checked to fit. */
  auto adaptIntegerLiteralOperand(TokenType op, const Expression* leftNode, ExprResult& left,
                                  const Expression* rightNode, ExprResult& right) -> void;
  /** Throws for integer operands neither of which widens to the other without loss. */
  static auto rejectMixedIntegerOperands(TokenType op, Type* leftTy, Type* rightTy,
                                         llvm::SMRange span) -> void;
  /** Widen two types for a common supertype (nominal generics, assignability, recursive class
   *  args). Used by \c getExtendedType after primitive rules. */
  auto unifyTypesForExtendedType(Type* a, Type* b, bool allowIncompatibleUnionLub = false) -> Type*;
  /** Infers a common literal element type, widening numerics first and otherwise building a union.
   */
  auto mergeLiteralInferredType(Type* current, Type* next) -> Type*;
  /** For `T | null`, returns `T`; otherwise nullptr. */
  [[nodiscard]] auto getOptionalPayloadType(Type* type) -> Type*;
  /** Whether `type` itself includes `null` as a value (for example `T?` or `A | B | null`). */
  [[nodiscard]] auto isNullableType(Type* type) -> bool;
  /** Broad compatibility relation used for unions, matching, and coercion-aware checks. */
  auto isAssignableTo(Type* from, Type* to) -> bool;
  /** Whether a value of \p type holds a value of \p inner in its own storage: it is \p inner,
   *  or a union (an optional) or tuple with such a member. Classes, lists and dicts hold
   *  references. */
  [[nodiscard]] static auto typeStoresInline(Type* type, Type* inner) -> bool;
  /** Explicit `as` between raw memory views: raw pointer <-> raw pointer, raw pointer <-> 64-bit
   *  integer (see Type::isRawPointer). Never implicit. */
  [[nodiscard]] static auto isRawPointerCast(Type* from, Type* to) -> bool;
  /** True when \p from can flow to \p to without precision loss. */
  auto isLosslesslyAssignableTo(Type* from, Type* to) -> bool;
  [[nodiscard]] static auto isSupportedUnionMemberType(Type* t) -> bool;
  /** What to do about a value that is not assignable, appended to the error: `as T` for a number
   *  of another numeric type, and for `null` given where a function returning an optional is
   *  expected (`func() -> int?`), how an optional function is written. Empty otherwise. */
  [[nodiscard]] auto notAssignableHint(Type* from, Type* to) -> std::string;
  /** Throws for a call of a union holding a function (`f(x)` with `f: (func(int) -> int)?`) that
   * was not narrowed to the function. */
  static auto rejectCallOfUnnarrowedFunctionUnion(llvm::SMRange span, const std::string& name,
                                                  Type* unionType) -> void;
  [[nodiscard]] auto lookupUnionNarrowedType(const UnionNarrowingStableKey& key) const -> Type*;
  [[nodiscard]] auto lookupUnionNarrowedType(Value* sym) const -> Type*;
  [[nodiscard]] auto lookupUnionNarrowedType(const Expression* expr) const -> Type*;
  [[nodiscard]] auto resolvedTypeIgnoringFlowNarrowing(const Expression* expr) -> Type*;
  [[nodiscard]] auto isStableSubscriptNarrowingIndex(const Expression* expr) const -> bool;
  auto appendUnionNarrowingExprKey(std::string& out, const Expression* expr) const -> bool;
  [[nodiscard]] auto tryGetUnionNarrowingKey(const Expression* expr) const
      -> std::optional<UnionNarrowingStableKey>;
  [[nodiscard]] auto tryGetIsOpUnionNarrowingKey(const IsOp* is) const
      -> std::optional<UnionNarrowingStableKey>;
  /** The subject of an `is` / `is not` test: its narrowing key and its (union) type. */
  struct IsTestOnUnion {
    UnionNarrowingStableKey key;
    Type* unionType;
  };
  /** Checks \p is's subject; empty unless it is narrowable storage of union type. An error in
   *  the subject is swallowed with \p recoverFromSubjectError. */
  auto resolveIsTestOnUnion(const IsOp* is, bool recoverFromSubjectError)
      -> std::optional<IsTestOnUnion>;
  auto fillUnionNarrowingForIfBlock(const If* node, unsigned blockIndex, UnionNarrowingMap& out)
      -> void;
  auto fillUnionNarrowingForFollowingStatements(const If* node, UnionNarrowingMap& out) -> void;
  auto collectUnionNarrowingForConditionAssumption(const Expression* cond, bool assumeTrue,
                                                   UnionNarrowingMap& out) -> bool;
  /** True when control never reaches the end of \p statements (return, exit, break, continue). */
  [[nodiscard]] auto statementsAlwaysExit(const std::vector<Statement*>& statements) -> bool;
  /** Drop from \p narrowing every entry rooted at storage that \p statements assign to. */
  auto eraseNarrowingAssignedIn(const std::vector<Statement*>& statements,
                                UnionNarrowingMap& narrowing) -> void;
  /** For `x == null` / `x != null` (either operand order): `x`, and whether the condition means
   *  "not null". Null for any other condition. */
  [[nodiscard]] static auto nullComparisonSubject(const Expression* cond, bool& subjectIsNotNull)
      -> const Expression*;
  auto collectUnionNarrowingForNullComparison(const Expression* subject, bool assumeNotNull,
                                              UnionNarrowingMap& out) -> bool;
  [[nodiscard]] static auto rhsTypeIsUnionMember(Type* unionTy, Type* rhs) -> bool;
  [[nodiscard]] auto unionCanSatisfyIsCheck(Type* unionTy, Type* rhs) -> bool;
  void appendExcludedTypesFromPriorIsArms(const If* node, unsigned blockIndex,
                                          const UnionNarrowingStableKey& key, Type* unionTy,
                                          std::vector<Type*>& excluded);
  /** Drop narrowing rooted at \p sym from every active frame (e.g. after assignment through it). */
  void invalidateUnionNarrowingForSymbol(Value* sym);
  /** Every narrowing in force (inner frames win). */
  [[nodiscard]] auto flattenedUnionNarrowing() const -> UnionNarrowingMap;
  /** `x = value` with `x` a local union (`str?`, `int | str`): from here `x` has the member
   * `value` has (`x ??= v`: the non-null members). */
  auto narrowAfterAssignment(const std::string& name, Value* sym, TokenType assignOp,
                             Type* valueType) -> void;
  /** Without `else`: the narrowing in force when every condition is false (none otherwise). */
  auto narrowingWhenIfIsSkipped(const If* node) -> std::optional<UnionNarrowingMap>;
  /** After an `if`: the variables every path that falls through leaves narrowed to one type. */
  [[nodiscard]] static auto
  mergeNarrowingAfterIf(const std::vector<UnionNarrowingMap>& fallThroughStates)
      -> UnionNarrowingMap;
  /** Adds what the `if` just checked leaves narrowed to \p frame (the enclosing block's). */
  auto applyNarrowingAfterIf(UnionNarrowingMap& frame) -> void;
  /** A loop's head is reached again after its body: nothing the body assigns stays narrowed. */
  auto forgetNarrowingAssignedInLoop(const Compound* body) -> void;
  /** The trait of a trait value's type (`Tr` or `*Tr`), else null. */
  [[nodiscard]] static auto traitOfValueType(Type* type) -> Type*;
  /** \p candidate is a class that implements \p traitType, itself or through a base class. */
  auto classImplementsTraitOfValue(Type* traitType, Type* candidate) -> bool;
  /** The variables an assignment in \p statements (nested blocks, `match` arms and lambdas
   * included) stores into, as far as they are in scope here. */
  auto collectAssignedRoots(const std::vector<Statement*>& statements, std::vector<Value*>& roots)
      -> void;
  auto collectAssignedRoots(const AST* node, std::vector<Value*>& roots) -> void;
  /** Outermost identifier-like storage for an assignment LHS (for invalidating narrowing on `a.b`
   *  or `a[i]`). */
  [[nodiscard]] auto rootStorageSymbolForAssignmentLhs(Expression* lhs) -> Value*;
  /** Records that the variable \p lhs stores into is assigned (see Value::needsSharedBox). */
  auto markStorageRootReassigned(Expression* lhs) -> void;
  /** `*p = v` / `*p += v`: \p deref is the target; checks the pointer, pointee and value. */
  auto typecheckStoreThroughPointer(const Assignment* node, const Expression* rhs,
                                    const UnaryOp* deref) -> void;
  /** `lhs op rhs` of \p node: the whole assignment, or one target of `a, b = b, a`. */
  auto checkAssignment(const Assignment* node, Expression* lhs, const Expression* rhs) -> void;
  /** `a, b = b, a`: as many values as targets, each assignable to its target. */
  auto checkParallelAssignment(const Assignment* node) -> void;
  /** Declared/storage type for a dot-assignment target, not the flow-narrowed read type. */
  [[nodiscard]] auto assignmentStorageTypeForDotLhs(const DotOp* lhs, Type* fallbackType) -> Type*;
  /** Remove union arms equal to types in \p toExclude (each match removes at most one arm).
   *  Returns nullptr if no arm was removed or no arm would remain. */
  auto narrowUnionByExcludingMembers(Type* unionTy, const std::vector<Type*>& toExclude) -> Type*;
  [[nodiscard]] auto functionTypesMatchForTraitImpl(Type* actualFn, Type* expectedFn) -> bool;
  /** A method call on a generic class's specialization: an error when an argument would bind
   *  one of the class's type parameters (\p fromArguments) to a type that is no value of what
   *  the receiver binds it to (\p ofReceiver). */
  auto rejectArgumentsAgainstReceiverTypeArguments(
      llvm::SMRange span, const std::string& methodName, Type* receiver,
      const std::unordered_map<std::string, Type*>& fromArguments,
      const std::unordered_map<std::string, Type*>& ofReceiver) -> void;
  [[nodiscard]] auto wrapReturnTypeIfNominal(Type* returnType) -> Type*;
  /** Result type of a binary operator (arithmetic, comparison, logical). Throws on unsupported op.
   */
  /** `==` / `!=` on tuples: the same size, each pair of elements comparable. */
  auto typecheckTupleComparison(TokenType op, Type* leftTy, Type* rightTy, llvm::SMRange span)
      -> Type*;
  auto typecheckBinaryOpResult(TokenType op, Type* leftTy, Type* rightTy, llvm::SMRange span,
                               Value** outOverload = nullptr, bool* outNegateOverload = nullptr)
      -> Type*;
  /** The list or dict type a list or dict literal on the right of `==` / `!=` takes from the
   *  left operand (`xs == []`), or null. */
  [[nodiscard]] auto collectionLiteralComparedWith(TokenType op, Type* leftType,
                                                   const Expression* right) -> Type*;
  /** The part of \p type that `==` cannot compare (a function or `any`), looking into list
   *  elements, dict keys and values, tuples and unions: lists and dicts compare their contents.
   *  Null when `==` applies. */
  [[nodiscard]] auto typeWithoutEquality(Type* type, std::vector<Type*>& visiting) const -> Type*;
  auto visitExprWithExpectedType(const Expression* node, Type* expected) -> ExprResult;
  [[nodiscard]] auto currentExpectedType() const -> Type*;
  [[nodiscard]] auto resolveMethodWithTraitEnv(Type* baseType, const std::string& methodName,
                                               const std::vector<Type*>& argTypes,
                                               llvm::SMRange span) -> ResolvedMethodCallInfo;
  auto resolveMethodReturnType(Type* baseType, const std::string& methodName,
                               const std::vector<Type*>& argTypes, llvm::SMRange span) -> Type*;
  auto isMutableListReceiver(const Expression* expr) -> bool;
  [[nodiscard]] auto isMutatingListFunction(const std::string& functionName) const -> bool;
  [[nodiscard]] auto isStdListClassType(Type* type) const -> bool;
  [[nodiscard]] auto isStdDictClassType(Type* type) const -> bool;
  [[nodiscard]] auto getStdListElementType(Type* type) const -> Type*;
  [[nodiscard]] auto isListIntrinsicName(const std::string& functionName) const -> bool;
  /** Whether `await` accepts a value of \p type. */
  [[nodiscard]] static auto isAwaitableType(Type* type) -> bool;
  /** Whether \p receiver's class implements \p operation as an awaitable operation. */
  auto hasAwaitableOperation(Type* receiver, const std::string& operation, llvm::SMRange span)
      -> bool;
  /** `await recv.op(args)` on an awaitable operation: marks the call for codegen. */
  auto markAwaitedOperation(const FuncCall* await) -> bool;
  /** `await recv.op(args)` at the top level (the parser's `recv.op(args).join()`). */
  auto awaitsOperationAtTopLevel(const DotOp* join) -> bool;
  auto visitListIntrinsicCall(const FuncCall* node, const std::vector<Type*>& argTypes)
      -> std::optional<ExprResult>;
  auto visitListMethodCall(Type* listType, const DotOp* node, const FuncCall* call)
      -> std::optional<ExprResult>;
  /** Map compound-assignment operator to the corresponding binary operator; nullopt if not
   * compound. */
  auto compoundToBinaryOp(TokenType op) -> std::optional<TokenType>;

  [[nodiscard]] auto typeAsPtrIfClassForOverload(Type* t) -> Type*;
  /** \p t's pointee for a pointer, else \p t. */
  [[nodiscard]] static auto pointeeOrSelf(Type* t) -> Type*;
  /** \p t's pointee for a pointer to a class (as nominal types are passed), else \p t. */
  [[nodiscard]] static auto classPointeeOrSelf(Type* t) -> Type*;
  /** The generic template \p t specializes, else \p t. */
  [[nodiscard]] auto templateOrSelf(Type* t) const -> Type*;
  /** The type arguments of the specialization \p t (null if it is none). */
  [[nodiscard]] auto specializationEnvOf(Type* t) const
      -> const std::unordered_map<std::string, Type*>*;
  /** The expected type, seen through a pointer. */
  [[nodiscard]] auto expectedShape() const -> Type*;
  /** The expected type when it is a specialization of the enum \p enumType's template. */
  [[nodiscard]] auto expectedEnumSpecialization(Type* enumType) const -> Type*;
  /** Overload signatures of \p methodName in trait \p traitName (null if none). */
  [[nodiscard]] auto traitMethodOverloads(const std::string& traitKey,
                                          const std::string& methodName)
      -> const std::vector<Type*>*;
  /** First non-null \p lookup result over the root scopes of the imported modules. */
  template <typename Lookup>
  auto lookupInImportedModules(Lookup&& lookup) -> Value*;
  /** Functions named \p name declared in \p declaredInClass, here and in imported modules. */
  [[nodiscard]] auto methodsNamed(const std::string& name, Type* declaredInClass)
      -> std::vector<Value*>;
  [[nodiscard]] static auto explicitGenericArity(const FuncCall* call) -> std::optional<size_t>;
  /** Binds \p generic's type parameters to \p call's explicit type arguments in \p env; false
   *  when the call has none. */
  auto bindExplicitTypeArgs(const FuncCall* call, Type* generic, llvm::SMRange span,
                            std::unordered_map<std::string, Type*>& env,
                            bool genericIsClass = false) -> bool;
  /** Checks \p argTypes against \p params (from \p firstParam) with \p env substituted. */
  void checkArgsMatchExplicitParams(const std::vector<Field*>& params, size_t firstParam,
                                    const std::vector<Type*>& argTypes,
                                    const std::unordered_map<std::string, Type*>& env,
                                    llvm::SMRange span);
  void inferGenericBindingsFromArgs(const std::vector<Field*>& params, size_t firstParam,
                                    const std::vector<Type*>& argTypes,
                                    std::unordered_map<std::string, Type*>& bindings,
                                    llvm::SMRange span);
  /** Checks \p call as a call of a function variable \p name of \p functionType, bound in a
   *  child scope (a narrowed variable, a field holding a function, a called expression). */
  auto visitCallOfFunctionValue(const std::string& name, Type* functionType, const FuncCall* call)
      -> ExprResult;
  /** `new` lookup types for building \p classType from \p argTypes: the receiver, then them. */
  [[nodiscard]] auto constructorLookupTypes(Type* classType, const std::vector<Type*>& argTypes)
      -> std::vector<Type*>;
  /** Functions whose signature had an error (already reported): their calls are not checked
   *  further, and neither are their bodies. */
  std::unordered_set<const Value*> functionsWithSignatureErrors;
  /** The \p candidates entry with a reported signature error, declared in \p declaredInClass
   *  (null for a free function). */
  /** The error for a call of \p name that no candidate accepts: each candidate and why it does
   *  not fit \p argTypes (the call's arguments, without a receiver; \p calledOnObject: the call
   *  has one), or "Function not found" when there is none. */
  [[nodiscard]] auto noMatchingCallError(const FuncCall* call, bool calledOnObject,
                                         llvm::SMRange span, const std::string& name,
                                         const std::vector<Value*>& candidates,
                                         const std::vector<Type*>& argTypes) -> TypeCheckError;
  /** Why \p candidate does not accept \p argTypes, shown as \p displayedArgTypes. */
  [[nodiscard]] auto describeCallMismatch(const Value* candidate, bool calledOnObject,
                                          const std::vector<Type*>& argTypes,
                                          const std::vector<std::string>& displayedArgTypes)
      -> std::string;
  /** \p type as a call diagnostic shows it: a class without its pointer, a function type as
   *  `func(int) -> str`. */
  [[nodiscard]] static auto callDiagnosticTypeName(Type* type) -> std::string;
  /** Why a variadic function (its \p formals without a receiver, the last one variadic with
   *  elements of type \p element) does not take \p argTypes, given one by one. */
  auto describeVariadicCallMismatch(const std::string& name, Type* functionType,
                                    const std::vector<Field*>& formals, Type* element,
                                    const std::vector<Type*>& argTypes,
                                    const std::vector<std::string>& displayedArgTypes)
      -> std::string;
  /** Rejects \p node (of type \p declared) when \p existing, the function its name and
   *  parameters found, is another declaration in the scope \p node is declared in. */
  auto rejectDuplicateFunction(const FuncDecl* node, Type* declared, Value* existing,
                               SymbolTable* insertScope) -> void;
  /** Which bound of \p functionType the type arguments \p bindings do not satisfy. */
  auto describeUnsatisfiedBounds(Type* functionType,
                                 const std::unordered_map<std::string, Type*>& bindings)
      -> std::string;
  /** The element type `T` of a variadic function's last parameter (`xs: T...`), else null. */
  [[nodiscard]] static auto variadicElementType(Type* fnType) -> Type*;
  /** `name(a: int, b: str = ...)`, for diagnostics. */
  [[nodiscard]] static auto describeCallSignature(const std::string& name, Type* fnType)
      -> std::string;
  [[nodiscard]] auto functionWithSignatureErrorsNamed(const std::vector<Value*>& candidates,
                                                      Type* declaredInClass) const -> Value*;
  /** In generic code, marks this module's non-exported functions named \p name as called from
   *  it, so the modules that instantiate the code can link to them
   * (`Value::isCalledFromGenericCode`). */
  void markPrivateFunctionsCalledFromGenericCode(const std::string& name);
  /** Whether \p node is an integer literal or its negation (`5`, `-5`). */
  [[nodiscard]] static auto isIntegerLiteral(const Expression* node) -> bool;
  /** The integer or float literal \p node is, or negates (`2`, `-2.5`); else null. */
  [[nodiscard]] static auto numericLiteralOf(const Expression* node) -> const Literal*;
  /** The floating-point type a numeric literal takes where \p expected is wanted (`float`,
   *  `float32`, or one of those made nullable); null when it keeps its own type. */
  [[nodiscard]] auto floatTypeForNumericLiteral(Type* expected) -> Type*;
  /** The integer type an integer literal takes where \p expected is wanted: \p expected itself
   *  when it is an integer type, the integer member of a union that has exactly one
   *  (`uint8?`); null otherwise. */
  [[nodiscard]] static auto integerTypeForLiteral(Type* expected) -> Type*;
  /** integerTypeForLiteral for an integer literal, when that is a type other than the `int` the
   *  literal has on its own; null otherwise. */
  [[nodiscard]] static auto sizedIntegerTypeForLiteral(const Literal* literal, Type* expected)
      -> Type*;
  /** Retypes the list, dict and integer literal arguments of \p call by the parameters of the
   *  first candidate they fit; returns whether one did (\p argTypes then holds the new types). */
  auto retypeLiteralArgsForCandidates(const FuncCall* call, const std::vector<Value*>& candidates,
                                      std::vector<Type*>& argTypes,
                                      const std::unordered_map<std::string, Type*>* env = nullptr)
      -> bool;
  [[nodiscard]] auto overloadArgTypesFromCall(const FuncCall* fc) -> std::vector<Type*>;
  /** `n.abs()` on a number or `bool`: a method an extension gives \p receiver, from this
   *  module, or an `export extension` of the prelude or of a module this one imports itself (a
   *  module's imports do not lend it their methods). */
  [[nodiscard]] auto lookupBuiltinTypeMethod(const std::string& name,
                                             const std::vector<Type*>& methodArgTypes,
                                             Type* receiver,
                                             std::optional<size_t> requiredGenericArity) -> Value*;
  /** Whether this module sees \p method of an extension (see lookupBuiltinTypeMethod). */
  [[nodiscard]] auto isBuiltinTypeMethodVisible(const Value* method) -> bool;
  /** The modules this unit's own `import` statements name (normalized paths). */
  std::unordered_set<std::string> directImports;
  /** Imported modules whose extension methods this unit calls: their imports are used. */
  std::unordered_set<std::string> modulesWithUsedExtensionMethods;
  [[nodiscard]] auto lookupFunctionInScopeThenImportedModuleCaches(
      const std::string& name, const std::vector<Type*>& methodArgTypes,
      Type* requiredDeclaredInClass = nullptr,
      std::optional<size_t> requiredGenericArity = std::nullopt) -> Value*;
  /** A method of the generic class \p receiverTemplate called on its specialization with
   *  \p env: matches the formals after substituting \p env, so `xs.extend(ys)` on `list<str>`
   *  finds `extend(other: list<T>)` (plain lookup compares `list<str>` with `list<T>`). */
  [[nodiscard]] auto
  lookupSpecializedMethod(const std::string& name, const std::vector<Type*>& methodArgTypes,
                          Type* receiverTemplate, const std::unordered_map<std::string, Type*>& env)
      -> Value*;
  [[nodiscard]] auto tryLookupFunctionViaDotImportLiterals(const DotOp* node,
                                                           const std::string& name,
                                                           const std::vector<Type*>& methodArgTypes)
      -> Value*;
  void inferClassTemplateParamsForStaticMethodCallOnTemplate(
      llvm::SMRange span, Type* receiverForLookup, Type* methodType,
      const std::vector<Type*>& methodArgTypes,
      std::unordered_map<std::string, Type*>& traitBoundSubs);
  [[nodiscard]] auto lookupSuperDispatchMethodInScopeThenImports(
      SymbolTable* insertScope, Type* superTy, const std::string& methodName,
      const std::vector<Type*>& argTypes, const std::unordered_map<std::string, Type*>* superSeed)
      -> Value*;
  /** For the LSP: records on \p call the signature of \p calleeType with \p bindings applied
   *  (`func() -> int` for `getVal` on a `Box<int>`), when an index is built. */
  void recordInstantiatedCalleeType(const FuncCall* call, Type* calleeType,
                                    const std::unordered_map<std::string, Type*>& bindings);
  auto finalizeResolvedMethodCallTyping(FuncCall* fc, Value* method,
                                        std::unordered_map<std::string, Type*>& methodTypeEnv,
                                        const std::vector<Type*>& methodArgTypes,
                                        llvm::SMRange span, Type* staticReceiverTemplate = nullptr)
      -> ExprResult;
  auto handleDotOpTyImportReceiver(const ExprResult& left, const DotOp* node) -> ExprResult;
  /// `m.f(args)` where module \p module has functions named f (\p candidates) and none takes
  /// arguments of \p argTypes.
  [[noreturn]] void throwNoMatchingModuleFunction(const FuncCall* call, const std::string& module,
                                                  const std::vector<Type*>& argTypes,
                                                  const std::vector<Value*>& candidates);
  /** `x.deinit()` / `super.deinit()`: only the runtime calls it. */
  static void rejectExplicitDeinitCall(const DotOp* node);
  auto typecheckDotOpSuperDispatch(const DotOp* node) -> ExprResult;
  auto typecheckDotOpMethodCall(const DotOp* node, FuncCall* fc, Type* base,
                                bool dotLeftDenotesTypeName) -> ExprResult;
  auto typecheckDotOpClassOrEnumMemberAccess(const DotOp* node, Type* base,
                                             bool dotLeftDenotesTypeName) -> ExprResult;
  void tryPeelDotReceiverFromNamedImportStub(const ExprResult& left, const DotOp* node,
                                             Type*& base, bool& dotLeftDenotesTypeName);
  /** `u.field` on a union of classes that all have \p field, with one type. */
  auto typecheckDotUnionFieldAccess(Type* unionTy, const DotOp* node) -> ExprResult;
  auto typecheckDotUnionMethodCall(Type* unionTy, const DotOp* node, FuncCall* fc) -> ExprResult;
  [[nodiscard]] auto maybeRetypeCallArgsForStringLiteralOverload(const FuncCall* node,
                                                                 std::vector<Type*>& argTypes)
      -> bool;
  [[nodiscard]] auto materializeForCallSite(Type* t, SymbolTable* importedScope) -> Type*;
  /** If true (generic class only), \c tryFinishGenericClassCallWithInferredTypeArgs is skipped so
   *  \c visit(FuncCall) can bind generics from \c currentExpectedType() in \c
   *  completeOrdinaryFuncCallTyping. */
  [[nodiscard]] auto deferGenericClassInferenceToContextualExpected(Type* classType) const -> bool;
  void visitCallArgumentsIgnoringResult(const FuncCall* fc);
  /** If lookup missed, resolve imports / class value / string-literal repair. Returns a result
   *  when \c visit(FuncCall) should return immediately. */
  auto resolveFuncCallCalleeOrEarlyReturn(const FuncCall* node, std::vector<Type*>& argTypes,
                                          SymbolTable*& importedScope,
                                          bool& funcCallResolvedViaImportedNameBinding,
                                          Value*& callee) -> std::optional<ExprResult>;
  void retypeCallArgumentsWithExpectedParams(
      const FuncCall* node, Type* funcType,
      const std::unordered_map<std::string, Type*>& genericBindings, std::vector<Type*>& argTypes);
  auto completeOrdinaryFuncCallTyping(const FuncCall* node, Value* callee,
                                      SymbolTable* importedScope, std::vector<Type*> argTypes)
      -> ExprResult;
  auto finishGenericClassCallWithExplicitTypeArgs(const FuncCall* callSite, Type* classType,
                                                  const std::vector<Type*>& argTypes,
                                                  SymbolTable* ctorLookupScope,
                                                  bool markConstructorSymbolRead) -> ExprResult;
  [[nodiscard]] auto tryFinishGenericClassCallWithInferredTypeArgs(
      const FuncCall* callSite, Type* classType, const std::vector<Type*>& argTypes,
      SymbolTable* ctorLookupScope, bool markConstructorSymbolRead) -> std::optional<ExprResult>;
  void mergeInferredGenericBindings(std::unordered_map<std::string, Type*>& targetBindings,
                                    const std::unordered_map<std::string, Type*>& inferredBindings,
                                    llvm::SMRange span,
                                    const std::vector<std::string>* allowedGenericNames = nullptr);
  [[nodiscard]] auto traitRequirementParamLookupTypes(Type* selfPtr, const FuncDecl* req)
      -> std::vector<Type*>;

  /** Returns true if some path through the statements reaches end of block without a return. */
  auto pathLeadsToEndWithoutReturn(const std::vector<Statement*>& statements, size_t index) -> bool;
  /** Returns true if the block always returns on every path. */
  auto blockAlwaysReturns(const Compound* body) -> bool;
  /** Whether \p sym's binding forbids changing what it refers to (`xs[0] = v`, `xs.push(v)`):
   *  true for `let`, false for `var` and for parameters, which only forbid rebinding. */
  [[nodiscard]] static auto bindingForbidsContentMutation(const Value* sym) -> bool;
  /** Whether evaluating \p expr may continue past it (not an `exit()` or always-returning block).
   */
  auto expressionFallsThrough(const Expression* expr) -> bool;
  /** Checks an `if`/`while` condition is a Bool, recording the error if it is not. */
  void checkCondition(const Expression* cond);
  void visitBranchBody(const Compound* block, const char* context);
  /** Enters a child scope declaring \p genericParams (also in \c currentGenericTypes). */
  auto enterGenericParamScope(const std::vector<GenericParamDecl>& genericParams) -> SymbolTable*;
  /** The keys of each type parameter's bounds, by name, the trait names resolved here. */
  auto traitBoundsOf(const std::vector<GenericParamDecl>& genericParams)
      -> std::unordered_map<std::string, std::vector<std::string>>;
  /** Those a generic function's, class's or enum's type records (setGenericSignature). */
  static auto traitBoundsOf(Type* genericType)
      -> std::unordered_map<std::string, std::vector<std::string>>;
  /** Records \p genericParams on \p genericType: their names, and their bounds as written and as
   *  trait keys (resolved in the current scope). */
  auto setGenericSignature(Type* genericType, const std::vector<GenericParamDecl>& genericParams)
      -> void;
  /** A variable or parameter of this unit named \p name, declared at \p span. */
  auto newStorageSymbol(const std::string& name, Type* type, ValueDeclarationKind kind,
                        llvm::SMRange span) -> std::unique_ptr<Value>;
  /** Declares \p params in the current scope, typed by \p paramTypes from \p firstType. */
  auto declareParameterSymbols(const std::vector<Parameter*>& params,
                               const std::vector<Type*>& paramTypes, size_t firstType,
                               bool storesFunctionValues, bool warnShadowing) -> void;
  [[nodiscard]] static auto parameterField(const Parameter* param, Type* paramType)
      -> std::unique_ptr<Field>;
  void validateNullCoalesceAssignment(const Assignment* node, Type* targetType, Type* rhsType,
                                      std::string_view targetKind);
  /** How the diagnostics of an assignment name its target. */
  struct AssignmentTarget {
    std::string_view kind{};
    std::string_view description{};
    std::string_view compoundDescription{};
    std::string_view notOptionalMessage{};
    /** For a variable: its name, which the missing-optional error names. */
    std::string_view variableName{};
  };
  /** Rejects `x.f = v` (and compound forms) on a `let` field outside its class's constructor. */
  auto rejectImmutableFieldAssignment(const Assignment* node, const DotOp* lhs) const -> void;
  /** `target = v`, `target op= v` or `target ??= v` for storage of type \p targetType. */
  auto checkAssignmentToStorage(const Assignment* node, const Expression* rhs, Type* targetType,
                                const AssignmentTarget& target) -> Type*;
  /** The value of an integer literal tuple or list index (null if \p index is no literal). */
  [[nodiscard]] static auto nonNegativeIndexLiteral(const Expression* index, bool tuple)
      -> std::optional<size_t>;
  void declareMatchPatternBindings(const MatchPattern& pattern, const EnumVariant* variant,
                                   bool warnShadowing);
  auto checkMatchValuePattern(const MatchPattern& pattern, Type* scrutineeType) -> Type*;
  /** The prelude's \p className (`list`, `dict`) specialized with \p env. */
  auto specializePreludeCollection(const char* className,
                                   std::unordered_map<std::string, Type*> env, llvm::SMRange span)
      -> Type*;
  /** The collection type a literal builds for \p expected (its one collection arm for a union). */
  [[nodiscard]] static auto expectedCollectionShape(Type* expected,
                                                    llvm::function_ref<bool(Type*)> isCollection)
      -> Type*;
  /** Type argument \p param (`K`, `V`) of a `dict` specialization. */
  [[nodiscard]] auto stdDictTypeArg(Type* type, const char* param) const -> Type*;
  /** A string literal's type: `cstr` where one is expected, else `str`. */
  auto stringLiteralType(llvm::SMRange span) -> Type*;
  auto visitIdentifier(const Literal* node) -> ExprResult;

  auto buildMethodFunctionType(FuncDecl* decl, Type* classType) -> Type*;
  /** Calls \p visitTrait for each trait \p classNode implements, with the impl clause's type
   *  arguments bound in \c currentGenericTypes. Unknown traits are an error or skipped. */
  auto forEachImplementedTrait(const Class* classNode, bool requireKnownTraits,
                               llvm::function_ref<void(const TraitDecl*)> visitTrait) -> void;
  auto registerTraitDefaultMethodSymbol(SymbolTable* insertScope, Type* classType,
                                        const TraitDecl* trait, FuncDecl* req) -> void;
  auto typecheckTraitDefaultBodies(const Class* classNode, Type* classType,
                                   SymbolTable* methodInsertScope) -> void;
  auto checkTraitImplementation(const Class* classNode, Type* classType,
                                SymbolTable* methodInsertScope) -> void;
  /** Replace `currentGenericTypes` with a copy that includes bindings for the trait's generic
   * parameters from `impl Trait<...>` (e.g. `Iterable<T>` or `Iterable<int>`). */
  auto mergeTraitImplTypeArgsIntoCurrentGenericEnv(const Class* classNode, size_t traitClauseIndex,
                                                   const TraitDecl* trait) -> void;
  auto verifyGenericTraitBounds(Value* callee, const std::unordered_map<std::string, Type*>& subs,
                                llvm::SMRange span) -> void;
  /** Every type argument in \p subs has the traits \p genericType's parameter bounds name (a
   *  generic function's, class's or enum's). */
  auto verifyTypeArgumentBounds(Type* genericType,
                                const std::unordered_map<std::string, Type*>& subs,
                                llvm::SMRange span) -> void;
  auto verifyTypeArgumentHasTrait(const std::string& paramName, Type* concrete,
                                  const std::string& traitKey, llvm::SMRange span) -> void;
  /** Why \p concrete cannot stand for the type parameter \p paramName bounded by the trait
   *  \p traitKey, or nothing when it can. */
  auto traitBoundProblem(const std::string& paramName, Type* concrete, const std::string& traitKey)
      -> std::optional<std::string>;
  /** Whether \p type has the trait a bound's key names (SymbolTable::traitBoundJudge). */
  auto satisfiesTraitBound(Type* type, const std::string& traitKey) -> bool;
  /** Asks this checker about trait bounds during overload resolution. */
  SymbolTable::TraitBoundJudge traitBoundJudge = [this](Type* type, const std::string& trait) {
    return satisfiesTraitBound(type, trait);
  };
  /** Whether \p classTy (or a base class) implements the trait \p traitKey (a bare name for the
   *  prelude's: `Display`, `Iterable`). */
  auto classDeclaresTrait(Type* classTy, const std::string& traitKey) -> bool;
  /** Whether the type parameter \p genericTy of the code being checked is bounded by the trait
   *  \p traitKey (`T` inside `outer<T: Named>`). */
  auto genericParamHasTraitBound(Type* genericTy, const std::string& traitKey) const -> bool;
  /** Whether \p classTy implements the trait type \p traitType (`HasArea`, `Store<int>`): a class
   *  converts to such a trait value. */
  auto classImplementsTraitType(Type* classTy, Type* traitType) -> bool;
  /** When \p type implements a trait named like \p traitKey's but declared elsewhere: a note
   *  for diagnostics saying so (empty otherwise). */
  auto otherTraitOfNameHint(Type* type, const std::string& traitKey) -> std::string;
  /** An enum's text: its own `str()` when it declares one, else the variant's name and payloads
   *  (`Circle(1.5)`), which needs every payload to have text. */
  auto enumHasText(Type* enumTy) -> bool;
  /** Enums whose text is being decided (a payload of `list<Self>` asks about the enum again). */
  std::vector<Type*> enumTextInProgress;

  /** Register trait AST nodes from an imported file so `impl Trait` resolves in the importer. */
  auto registerTraitsFromImportedModule(const std::string& absolutePath) -> void;

  /** The key of the trait type \p trait (a trait value's type, `Store<int>` too): what tells it
   *  from traits of its name in other modules (Type::traitKeysMatch). */
  [[nodiscard]] auto traitKeyOf(Type* trait) const -> std::string;
  /** The key of the trait \p name names in the current scope (as written in an `impl` list or a
   *  bound), or \p name itself when no trait of that name is visible. */
  [[nodiscard]] auto traitKeyOfName(const std::string& name) -> std::string;
  /** The key under which the trait \p key names is registered (\p key, or the registered trait
   *  of a bare name), or empty. */
  [[nodiscard]] auto registeredTraitKey(const std::string& key) const -> std::string;
  /** The registered declaration of the trait \p key names, or null. */
  [[nodiscard]] auto registeredTrait(const std::string& key) const -> const TraitDecl*;
  /** The keys of the traits \p node's `impl` list names, resolved in the current scope. */
  auto implTraitKeysOf(const Class* node) -> std::vector<std::string>;
  /** The key of a registered trait declaration. */
  [[nodiscard]] auto traitKeyOfDecl(const TraitDecl* trait) const -> std::string;
  /** `Iterator<int>` -> `Iterator` for trait registry / implTraitNames lookup. */
  [[nodiscard]] auto traitExistentialBaseName(const std::string& displayName) -> std::string;
  /** Same argument list identity as `SymbolTable::lookupFunction(name, paramTypes)` (self +
   * params).
   */
  [[nodiscard]] auto methodLookupSignatureKey(const std::string& name,
                                              const std::vector<Type*>& lookupArgs) -> std::string;
  /** Stable class-vtable slot key for a resolved method symbol. */
  [[nodiscard]] auto vtableMethodKey(const Value* methodSymbol) -> std::string;
  [[nodiscard]] auto classLexicalScopeMatchesForPrivate(Type* contextClass, Type* declaredIn)
      -> bool;
  auto enforcePrivateMemberReadable(llvm::SMRange span, Value* member) -> void;
  /** Move all owning Type nodes from an import analysis tree into \p dest so \c
   * SymbolTable typeRefs remain valid after \c importedModuleCache is cleared. */
  void mergeImportedAnalysisTypeCachesInto(std::vector<std::unique_ptr<Type>>& dest,
                                           const std::shared_ptr<ImportedModuleAnalysis>& mod);
  /** Make an imported module's specializations visible to this typechecker. */
  auto mergeImportedSpecializations(const ImportedModuleAnalysis& imported) -> void;
  /** True when \p sym is the nominal type name binding (not a value, function,
   *  or enum member), for CUSTOM_TYPE resolution after lookupStruct / lookup. */
  [[nodiscard]] auto isTypeSymbolForCustomTypeName(Value const* sym) -> bool;
  [[nodiscard]] static auto cloneFieldForInheritance(Field* source) -> std::unique_ptr<Field>;
  [[nodiscard]] static auto findVarDeclWithName(const std::vector<VarDecl*>& fields,
                                                const std::string& name) -> VarDecl*;

  /** When a class has no `func new`, register a constructor taking each field without a default. */
  void registerSynthesizedClassConstructor(const Class* node, Type* classTypePtr,
                                           SymbolTable* outerScope);
  /** A class's `func deinit()`: no parameters, result, type parameters or `overload`. */
  static void checkDeinitDeclaration(const FuncDecl* method);
  /** Merge superclass vtable slots with methods declared on \p classTy (see \c Class). */
  void mergeClassVtableOrder(const Class* node, Type* classTy, SymbolTable* methodLookupScope);
  /** Resolve an inherited method symbol for the same logical overload as \p derivedSym (walks
   *  superclasses; receiver type varies, tail parameter types must match OVERLOAD_IDENTITY). */
  [[nodiscard]] auto findInheritedVirtualMethodSymbol(SymbolTable* moduleScope, Type* subclassTy,
                                                      std::string const& name, Value* derivedSym)
      -> Value*;

public:
  /** Typecheck with no import * resolution. */
  explicit Typechecker();
  /** Typecheck with import * resolution; mainFilePath used for relative
   * imports. */
  Typechecker(std::string mainFilePath, GetExportsFn getExports,
              std::vector<AnalysisDiagnostic>* warningDiagnosticsOut = nullptr,
              std::shared_ptr<llvm::SourceMgr> diagnosticUnitSourceMgr = nullptr,
              unsigned diagnosticUnitBufferId = 0, Timer* phaseTimer = nullptr);
  ~Typechecker() = default;

  Typechecker(const Typechecker&) = delete;
  auto operator=(const Typechecker&) -> Typechecker& = delete;
  Typechecker(Typechecker&&) = delete;
  auto operator=(Typechecker&&) -> Typechecker& = delete;

  /** Run typecheck on the given AST. Throws TypeCheckError on first error when no diagnostic sink
   *  is set; with \c warningDiagnostics non-null, records errors and continues where possible. */
  auto run(const Compound* ast) -> void;

  /** Take ownership of the symbol table built during typecheck (call after
   * run()). */
  auto takeRootScope() -> std::unique_ptr<SymbolTable>;
  /** Take ownership of the type cache built during typecheck (call after
   * run()). */
  auto takeTypeCache() -> std::vector<std::unique_ptr<Type>>;
  /** Per-specialized-class and trait-existential generic bindings (e.g. T -> int), for codegen. */
  auto takeSpecializedTypeEnv()
      -> std::unordered_map<Type*, std::unordered_map<std::string, Type*>>;
  /** Specialized class type → its generic template (for substituting through `Base<T>`-style
   * supers).
   */
  auto takeSpecializedTypeToTemplate() -> std::unordered_map<Type*, Type*>;
  /** Stable registry key -> canonical specialized class type from typecheck. */
  auto takeSpecializedClassTypes() -> std::unordered_map<std::string, Type*>;
  auto takeImportAliasToPath() -> ImportAliasMap;
  auto takeImportedNameToSource() -> ImportedNameSourceMap;
  /** Whether imported modules get an AnalysisIndex (default true; the LSP needs them). */
  auto setBuildImportIndexes(bool enabled) -> void { buildImportIndexes = enabled; }
  /** See \c skipBodiesOf. */
  auto setSkipBodiesOf(std::function<bool(const std::string& path, llvm::StringRef source)> which)
      -> void {
    skipBodiesOf = std::move(which);
  }
  /** See \c packageGraph; imported modules' typecheckers get the same graph. */
  auto setPackageGraph(std::shared_ptr<const PackageGraph> graph) -> void {
    packageGraph = std::move(graph);
  }
  /** Every module analyzed for this program (including nested and implicit imports). */
  auto takeProgramImports() -> std::unique_ptr<ProgramImportRegistry> {
    // The registry moves to the analysis, where this checker (kept by it) still reads it.
    return std::move(ownedProgramImports);
  }
  auto takeImportedModules()
      -> std::unordered_map<std::string, std::shared_ptr<ImportedModuleAnalysis>>;
  /** The analysis that ran this checker has its results: the checker stays for
   *  checkInstantiation, without the diagnostics list and timer it was given. */
  auto setModuleScopeLookup(std::function<SymbolTable*(const std::string&)> lookup) -> void {
    moduleScopeOf = std::move(lookup);
  }
  auto detachFromAnalysis() -> void {
    warningDiagnostics = nullptr;
    phaseTimer = nullptr;
  }

  /**
   * Checks the body of the generic function or method \p node (declared in this module) with
   * every type parameter in scope bound by \p bindings, as the concrete function it then is:
   * afterwards the body's nodes hold that instantiation's types and resolved symbols
   * (Expression::getCheckedType, FuncCall::getResolvedSymbol, ...), until the next check of the
   * same declaration. \p owner is the class or enum specialization a method belongs to.
   * Returns the instantiation's symbol (its type is the concrete signature), or null with
   * \p error set when the body does not check for these types.
   */
  auto checkInstantiation(const FuncDecl* node, Type* owner,
                          const std::unordered_map<std::string, Type*>& bindings,
                          std::string& error) -> Value*;
  /** The same for the generic lambda \p node, whose value is one environment for all its
   *  instantiations: its body is checked where the lambda is written (with the type parameters
   *  bound there), as the concrete lambda it is for \p bindings. Returns that lambda's symbol
   *  (its captures are the template's, in the same order). */
  auto checkLambdaInstantiation(const LambdaExpr* node,
                                const std::unordered_map<std::string, Type*>& bindings,
                                std::string& error) -> Value*;
  /** Checks the default values of the fields the generic class \p node declares, for the
   *  specialization \p owner (type parameters bound by \p bindings): afterwards their nodes hold
   *  that specialization's types, as a method's do after checkInstantiation. */
  auto checkFieldDefaults(const Class* node, Type* owner,
                          const std::unordered_map<std::string, Type*>& bindings,
                          std::string& error) -> bool;
  /** The signature of the function \p templateType with its type parameters bound. */
  [[nodiscard]] auto instantiatedSignature(
      Type* templateType, const std::unordered_map<std::string, Type*>& bindings) -> Type* {
    return bindings.empty() ? templateType : substituteInType(templateType, bindings);
  }
  /** The method \p name of \p receiver's type that takes \p argTypes, for the calls lowering
   *  writes itself (`push` for a list literal, `iter`/`next` for a `for`, `str` for
   *  interpolation), resolved as a call in source would be; `method` is null when there is none.
   *  `traitBoundSubs` binds the type parameters of the class and the method. */
  /** The prelude's `Error` trait, seen from this module (an error in flight is one). */
  [[nodiscard]] auto errorTraitForLowering() -> Type*;
  /** Whether an extension may add methods to \p type: a built-in value type (a number,
   *  `bool`). A class or enum declares its methods itself. */
  static auto isExtensibleBuiltinType(const Type* type) -> bool;
  /** The methods extensions give \p receiver that this module sees (for completion). */
  [[nodiscard]] auto builtinTypeMethods(Type* receiver) -> std::vector<Value*>;
  [[nodiscard]] auto resolveMethodForLowering(Type* receiver, const std::string& name,
                                              const std::vector<Type*>& argTypes)
      -> ResolvedMethodCallInfo {
    // The compiler's own calls reach private members (a list literal, the class's `new`).
    llvm::SaveAndRestore<bool> const unrestricted(resolvingForLowering, true);
    llvm::SaveAndRestore<std::vector<SymbolTable*>> const savedScopes(typeArgumentScopes);
    llvm::SmallPtrSet<const Type*, 16> adopted;
    adoptSpecializations(receiver, adopted);
    for (Type* argType : argTypes) {
      adoptSpecializations(argType, adopted);
    }
    return resolveMethodWithTraitEnv(receiver, name, argTypes, llvm::SMRange());
  }
  /** A call of the method \p name on a value of the trait type \p trait: the requirement it
   *  names (its index among the trait's requirements, which is its place in every witness table)
   *  and that requirement's signature for this trait type. */
  struct TraitCall {
    size_t slot = 0;
    Type* signature = nullptr;
  };
  [[nodiscard]] auto traitCallForLowering(Type* trait, const std::string& name,
                                          const std::vector<Type*>& argTypes)
      -> std::optional<TraitCall>;
  /** For a method a class takes from a trait's default body (its declaration is the trait's
   *  requirement, checked per class like generic code: checkInstantiation with the class as
   *  owner): the trait's type arguments for that class. Null for any other symbol. */
  [[nodiscard]] auto traitDefaultForLowering(const Value* method) const
      -> const std::unordered_map<std::string, Type*>* {
    auto found = traitDefaultBindings.find(method);
    return found != traitDefaultBindings.end() ? &found->second : nullptr;
  }
  /** The signatures of the trait type \p trait's requirements (`self` first), in the trait's
   *  order: what a call through a value of the trait passes and gets back, whatever the method
   *  that meets the requirement declares (it may return a class where the trait says a trait). */
  [[nodiscard]] auto traitRequirementsForLowering(Type* trait) -> std::vector<Type*>;
  /** The methods with which the class \p cls (declared in this module) implements the trait
   *  \p trait, one per requirement in the trait's order; empty when it does not implement it. */
  [[nodiscard]] auto traitWitnessesForLowering(Type* cls, Type* trait) -> std::vector<Value*>;
  /** The methods of the class \p cls in vtable order: for each slot, what an object of \p cls
   *  runs (its own method, else the nearest superclass's). */
  [[nodiscard]] auto vtableMethods(Type* cls) -> std::vector<Value*>;
  /** The vtable slot of \p method, a method of \p cls or one of its superclasses; none for a
   *  static method, a constructor or `deinit`, which are never dispatched. */
  [[nodiscard]] auto vtableSlotOf(Type* cls, const Value* method) -> std::optional<size_t>;
  /** `*C` for a class `C`, the type itself otherwise: how values of the type are passed. */
  [[nodiscard]] auto valueTypeOf(Type* type) -> Type* {
    return type != nullptr && type->is(BaseType::TY_CLASS) ? types.pointerTo(type) : type;
  }

  auto visit(const Compound* node) -> void;
  auto visit(const VarDecl* node) -> void;
  auto visit(const If* node) -> void;
  auto visit(const While* node) -> void;
  auto visit(const ForIn* node) -> void;
  auto visit(const Import* node) -> void;
  auto visit(const ReExport* node) -> void;
  auto visit(const TypeAlias* node) -> void;
  auto visit(const Enum* node) -> void;
  auto visit(const Extension* node) -> void;
  auto visit(const Class* node) -> void;
  auto declareClassStub(const Class* node, SymbolTable* outerScope) -> Type*;
  auto hoistTypeDeclarations(const Compound* node) -> void;
  /** Declares the trait's name as a type (its requirements are resolved later). */
  auto declareTraitType(const TraitDecl* node) -> void;
  /** Declares the enum's name as a type (its variants are added by its declaration pass). */
  auto declareEnumStub(const Enum* node, SymbolTable* outerScope) -> Type*;
  /** Declares the alias's name (resolved when first used or at its declaration). */
  auto declareTypeAliasStub(const TypeAlias* node) -> void;
  auto runPendingTraitImplChecks() -> void;
  auto visit(const TraitDecl* node) -> void;
  /** Fills \c traitMethodSignatures for \p node (once per trait). */
  auto declareTraitMethodSignatures(const TraitDecl* node) -> void;
  /** \c declareTraitMethodSignatures before the trait's definition pass, for code checked earlier
   *  (top-level statements are checked in the declaration pass). False if a signature does not
   *  resolve yet; the definition pass reports why. */
  auto declareTraitMethodSignaturesEarly(const TraitDecl* node) -> bool;
  auto visit(const FuncDecl* node) -> void;
  auto visit(const ExternFuncDecl* node) -> void;
  auto visit(const Assignment* node) -> void;
  auto visit(const Break* node) -> void;
  auto visit(const Continue* node) -> void;
  auto visit(const Return* node) -> void;
  auto visit(const Defer* node) -> void;
  auto visit(const Throw* node) -> void;
  auto visit(const UnimplementedStatement* node) -> void;
  auto visit(const ExpressionStatement* node) -> void;

  auto visit(const FuncCall* node) -> ExprResult;
  auto visit(const CallExpr* node) -> ExprResult;
  auto visit(const LambdaExpr* node) -> ExprResult;
  auto visit(const BinaryOp* node) -> ExprResult;
  auto visit(const SubscriptOp* node) -> ExprResult;
  /** The type of each index of \p node (`m[i, j]`, a slice). */
  auto subscriptIndexTypes(const SubscriptOp* node) -> std::vector<Type*>;
  auto visit(const DotOp* node) -> ExprResult;
  auto visit(const CastOp* node) -> ExprResult;
  auto visit(const IsOp* node) -> ExprResult;
  auto visit(const MatchExpr* node) -> ExprResult;
  auto visit(const BlockExpr* node) -> ExprResult;
  auto visit(const TryExpr* node) -> ExprResult;
  auto visit(const UnaryOp* node) -> ExprResult;
  auto visit(const Literal* node) -> ExprResult;
  auto visit(const SuperExpr* node) -> ExprResult;
  auto visit(const StringInterpolation* node) -> ExprResult;
  auto visit(const ListLiteral* node) -> ExprResult;
  auto visit(const DictLiteral* node) -> ExprResult;
  auto visit(const TupleLiteral* node) -> ExprResult;
  auto visit(const Else* node) -> ExprResult;

  /** `${}` accepts str, numbers, bool, values whose type implements Display (classes, `Display`-
   *  typed values), enums, tuples, lists and dicts of those, and optionals of those. */
  [[nodiscard]] auto isAllowedStringInterpolationExprType(Type* t, bool allowOptional = true)
      -> bool;
  auto getStdStrType(llvm::SMRange span) -> Type*;
  auto isStdStrClassType(Type* type) const -> bool;
};

} // namespace lesma
