#include "liblesma/IR/Lower.h"

#include <algorithm>
#include <deque>
#include <functional>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <llvm/Support/Casting.h>
#include <llvm/Support/SaveAndRestore.h>
#include <llvm/Support/SourceMgr.h>

#include "liblesma/AST/AST.h"
#include "liblesma/Backend/BackendSupport.h"
#include "liblesma/Backend/CodegenError.h"
#include "liblesma/Backend/MangleUtils.h"
#include "liblesma/Common/IntegerLiteralParse.h"
#include "liblesma/Common/Intrinsics.h"
#include "liblesma/Common/OperatorUtils.h"
#include "liblesma/Common/Stdlib.h"
#include "liblesma/Common/Utils.h"
#include "liblesma/Driver/PackageGraph.h"
#include "liblesma/Frontend/Parser.h"
#include "liblesma/IR/ArcLower.h"
#include "liblesma/Symbol/SymbolTable.h"
#include "liblesma/Symbol/TypeInterner.h"
#include "liblesma/Symbol/TypeUtils.h"
#include "liblesma/Symbol/Value.h"
#include "liblesma/Typecheck/Typechecker.h"

namespace lesma::ir {

namespace {

using Bindings = std::unordered_map<std::string, Type*>;
using Args = llvm::SmallVector<ExprId, 4>;

/// Lowers a checked program to LesmaIR, starting from `main` and following calls: a function is
/// lowered when something that runs names it. Generic code is checked for the type arguments of
/// each use (Typechecker::checkInstantiation) and lowered right after, while its nodes hold that
/// instantiation's types. Nothing is resolved here: a node without the fact lowering needs is an
/// internal error.
class ProgramLowerer {
public:
  ProgramLowerer(const AnalysisResult& analysis, const LowerOptions& options)
      : analysis(analysis), options(options), packages(analysis.packages.get()),
        types([this](std::unique_ptr<Type> t) -> Type* {
          Type* raw = t.get();
          program.extraTypes.push_back(std::move(t));
          return raw;
        }) {}

  auto run() -> Program {
    collectModules();
    if (options.module.empty()) {
      lowerMain();
    } else {
      lowerModuleObject(moduleOf(options.module, {}));
    }
    while (!pending.empty()) {
      Request request = std::move(pending.front());
      pending.pop_front();
      lowerRequest(request);
    }
    return std::move(program);
  }

private:
  // ── The program's modules ──────────────────────────────────────────────────

  struct SourceModule {
    std::string path;
    const Compound* ast = nullptr;
    Typechecker* checker = nullptr;
    bool isMain = false;
    bool bodiesSkipped = false;
    /// The prefix of its functions' names (empty for the main module).
    std::string prefix;
  };

  const AnalysisResult& analysis;
  const LowerOptions& options;
  const PackageGraph* packages = nullptr;
  Program program;
  TypeInterner types;
  std::unordered_map<std::string, SourceModule> modules;
  /// Imported modules, each after the modules it imports: the order their top-level code runs in.
  std::vector<const SourceModule*> initOrder;
  /// Class declarations by `file\nname`, for their field defaults.
  std::unordered_map<std::string, const Class*> classNodes;

  auto collectModules() -> void {
    if (analysis.programImports != nullptr) {
      for (const auto& [path, imported] : *analysis.programImports) {
        if (imported == nullptr || imported->parser == nullptr) {
          continue;
        }
        modules[path] = SourceModule{
            .path = path,
            .ast = imported->parser->getAst(),
            .checker = imported->checker.get(),
            .isMain = false,
            .bodiesSkipped = imported->functionBodiesSkipped,
            .prefix = MangleUtils::getModuleSymbolPrefix(path, packages),
        };
      }
    }
    modules[analysis.mainFilePath] = SourceModule{
        .path = analysis.mainFilePath,
        .ast = analysis.parser != nullptr ? analysis.parser->getAst() : nullptr,
        .checker = analysis.checker.get(),
        .isMain = true,
        .bodiesSkipped = false,
        .prefix = "",
    };
    for (const auto& [path, mod] : modules) {
      if (mod.ast == nullptr) {
        continue;
      }
      for (Statement* stmt : mod.ast->getChildren()) {
        if (auto* cls = llvm::dyn_cast<Class>(stmt)) {
          classNodes[path + "\n" + cls->getIdentifier()] = cls;
        }
      }
    }
    for (const auto& [path, mod] : modules) {
      if (isPrebuilt(path)) {
        program.isWhole = false;
        program.prebuiltModules.insert(path);
        // Its object calls what it declares, which this one may never name.
        if (mod.ast != nullptr) {
          for (Statement* stmt : mod.ast->getChildren()) {
            if (auto* external = llvm::dyn_cast<ExternFuncDecl>(stmt)) {
              needLibrary(external);
            }
          }
        }
        // The one module that starts threads (`__thread_spawn` is its intrinsic).
        program.startsThreads = program.startsThreads ||
                                path == normalizeResolvedFilesystemPath(Stdlib::modulePath("thread.les"));
      }
    }
    program.isWhole = program.isWhole && options.module.empty();
    std::unordered_set<std::string> seen{analysis.mainFilePath};
    orderImportsOf(modules.at(analysis.mainFilePath), seen);
    // A class's methods live in its module's scope: every checker can find them from there.
    auto scopeOf = [this](const std::string& path) -> SymbolTable* {
      if (path == analysis.mainFilePath) {
        return analysis.rootScope.get();
      }
      auto it = analysis.programImports != nullptr ? analysis.programImports->find(path)
                                                   : ProgramImportRegistry::iterator{};
      return analysis.programImports != nullptr && it != analysis.programImports->end() &&
                     it->second != nullptr
                 ? it->second->rootScope.get()
                 : nullptr;
    };
    for (auto& [path, mod] : modules) {
      if (mod.checker != nullptr) {
        mod.checker->setModuleScopeLookup(scopeOf);
      }
    }
  }

  auto orderImportsOf(const SourceModule& mod, std::unordered_set<std::string>& seen) -> void {
    auto visit = [&](const std::string& path) {
      auto it = modules.find(path);
      if (it == modules.end() || !seen.insert(path).second) {
        return;
      }
      orderImportsOf(it->second, seen);
      initOrder.push_back(&it->second);
    };
    if (!Stdlib::isPrelude(mod.path)) {
      visit(Stdlib::preludePath());
    }
    if (mod.ast == nullptr) {
      return;
    }
    for (Statement* stmt : mod.ast->getChildren()) {
      if (auto* import = llvm::dyn_cast<Import>(stmt); import != nullptr) {
        visit(import->getResolvedPath());
      }
    }
  }

  /// Whether another object supplies the code of the module at \p path.
  auto isPrebuilt(const std::string& path) const -> bool {
    return path != options.module && options.isPrebuilt && options.isPrebuilt(path);
  }

  /// Whether an object linked with this one defines the instantiation \p name.
  auto isShippedInstantiation(const std::string& name) const -> bool {
    return options.shippedInstantiations != nullptr && options.shippedInstantiations->contains(name);
  }

  /// How a function or variable a module of this object declares is linked. Only a module's own
  /// object is called from other objects: nothing names what the object with `main` defines
  /// (the stdlib's objects never call into a program), so there everything is private, and the
  /// optimizer may specialize it, change how it is called and drop it once inlined.
  auto declaredLinkage() const -> Linkage {
    return options.module.empty() ? Linkage::Internal : Linkage::External;
  }
  /// How something made wherever it is needed (an instantiation, a constructor nobody wrote) is
  /// linked: a module's object shares its copy with the program's other objects.
  auto instantiatedLinkage() const -> Linkage {
    return options.module.empty() ? Linkage::Internal : Linkage::LinkOnce;
  }

  auto moduleOf(const std::string& path, llvm::SMRange span) -> const SourceModule& {
    auto it = modules.find(path);
    if (it == modules.end()) {
      fail(span, "no module for '{}'", path);
    }
    return it->second;
  }

  // ── Errors ─────────────────────────────────────────────────────────────────

  template <typename... T>
  [[noreturn]] static auto fail(llvm::SMRange span, fmt::format_string<T...> message, T&&... args)
      -> void {
    throw CodegenError(span, "LesmaIR: {}", fmt::format(message, std::forward<T>(args)...));
  }

  // ── Types ──────────────────────────────────────────────────────────────────

  /// A type as values of it are passed and stored: an object by pointer.
  auto valueType(Type* type) -> Type* {
    return type != nullptr && type->is(BaseType::TY_CLASS) ? types.pointerTo(type) : type;
  }
  auto boolType() -> Type* { return types.primitive(BaseType::TY_BOOL); }
  auto voidType() -> Type* { return types.primitive(BaseType::TY_VOID); }
  auto intType() -> Type* { return types.integer(64, true); }
  auto tagType() -> Type* { return types.integer(32, false); }

  static auto isVoid(Type* type) -> bool { return type == nullptr || type->is(BaseType::TY_VOID); }

  static auto templateOrSelf(Type* type) -> Type* {
    return type != nullptr && type->getSpecializationTemplate() != nullptr
               ? type->getSpecializationTemplate()
               : type;
  }

  /// The bindings of a class or enum specialization's type parameters.
  static auto specializationBindings(Type* nominal) -> Bindings {
    Bindings bindings;
    Type* const tmpl = nominal != nullptr ? nominal->getSpecializationTemplate() : nullptr;
    if (tmpl == nullptr) {
      return bindings;
    }
    const auto& names = tmpl->getGenericParams();
    const auto& args = nominal->getSpecializationArgs();
    for (std::size_t i = 0; i < names.size() && i < args.size(); ++i) {
      bindings[names[i]] = args[i];
    }
    return bindings;
  }

  static auto mentionsTypeParameter(Type* type) -> bool {
    return type != nullptr && TypeUtils::typeContainsGeneric(type, TypeUtils::GenericCheckMode::SpecializationArgsOnly);
  }

  // ── Functions: names, requests ─────────────────────────────────────────────

  struct Request {
    FuncId function = INVALID_ID;
    const SourceModule* module = nullptr;
    const FuncDecl* decl = nullptr;
    /// The class or enum (specialization) of a method.
    Type* owner = nullptr;
    /// Set for an instantiation: the type arguments its body is checked with.
    Bindings bindings;
    bool instantiation = false;
    /// A class without a `new`: the constructor that stores its field defaults.
    const Class* synthesizedConstructorOf = nullptr;
  };
  std::deque<Request> pending;
  std::uint32_t lambdaCount = 0;

  struct Callee {
    std::string name;
    Type* signature = nullptr;
  };

  auto parameterTypes(Type* signature) -> std::vector<Type*> {
    std::vector<Type*> out;
    for (Field* field : signature->getFields()) {
      out.push_back(field->type);
    }
    return out;
  }

  /// Declares the function \p name (its signature, no body yet) unless it is declared.
  auto declareFunction(const std::string& name, const std::string& sourceName, Type* signature,
                       const std::string& home, llvm::SMRange span, Linkage linkage)
      -> std::optional<FuncId> {
    if (program.functionByName.contains(name)) {
      return std::nullopt;
    }
    Function fn;
    fn.name = sourceName;
    fn.mangledName = name;
    fn.home = home;
    fn.linkage = linkage;
    fn.span = span;
    fn.returnType = valueType(signature->getReturnType());
    if (fn.returnType == nullptr) {
      fn.returnType = voidType();
    }
    fn.isVarArgs = signature->isVarArgs();
    // An object as the declaration says it: `*C` and `C?` may be null (and so may a buffer,
    // which the stdlib leaves unset until it is needed).
    auto neverNull = [](Type* declared) {
      return declared != nullptr && declared->is(BaseType::TY_CLASS);
    };
    fn.returnsNonNull = neverNull(signature->getReturnType());
    for (Field* field : signature->getFields()) {
      Type* const type = valueType(field->type);
      fn.addLocal(Local{
          .name = field->name,
          .type = type,
          .span = span,
          .isParam = true,
          .isClosurePair = type != nullptr && type->is(BaseType::TY_FUNCTION),
          .isNonNull = neverNull(field->type),
      });
    }
    fn.paramCount = static_cast<std::uint32_t>(fn.locals.size());
    return program.addFunction(std::move(fn));
  }

  /// The function a call of \p symbol reaches, declared and queued for lowering if this is its
  /// first use. \p owner is the class or enum specialization of a method, \p bindings the type
  /// arguments of the call (the owner's included).
  auto calleeFor(Value* symbol, Type* owner, const Bindings& callBindings, llvm::SMRange span,
                 bool called = true) -> Callee {
    if (symbol == nullptr) {
      fail(span, "the typechecker resolved no callee here");
    }
    const FuncDecl* const decl = symbol->getFunctionDeclaration();
    Type* const ownerNominal = TypeUtils::pointeeOrSelf(owner);
    if (decl == nullptr) {
      if (symbol->getName() == "new" && ownerNominal != nullptr &&
          ownerNominal->is(BaseType::TY_CLASS)) {
        return synthesizedConstructor(symbol, ownerNominal, callBindings, span);
      }
      fail(span, "'{}' has no declaration to lower", symbol->getName());
    }
    const SourceModule& mod = moduleOf(symbol->getDeclarationFilePath(), span);
    // A method the class takes from a trait's default is the trait's code for this class: it is
    // checked for it as generic code is for its type arguments.
    const Bindings* const traitArguments = mod.checker->traitDefaultForLowering(symbol);
    bool const instantiation =
        !decl->getGenericParams().empty() || !decl->getErrorParams().empty() ||
        traitArguments != nullptr ||
        (ownerNominal != nullptr && ownerNominal->getSpecializationTemplate() != nullptr);
    Bindings bindings = callBindings;
    if (traitArguments != nullptr) {
      bindings.insert(traitArguments->begin(), traitArguments->end());
    }
    // What a function argument throws (`throws E`): `void` for nothing, its error classes, or
    // `Error`. Each is an instantiation of its own, which checks for errors only when it must.
    for (const std::string& errorParam : decl->getErrorParams()) {
      if (auto bound = bindings.find(errorParam);
          bound == bindings.end() || bound->second == nullptr) {
        bindings[errorParam] = errorTrait(span);
      }
    }
    Type* signature = symbol->getType();
    std::string suffix;
    if (instantiation) {
      signature = mod.checker->instantiatedSignature(signature, bindings);
      std::vector<std::string> named = decl->getGenericParams();
      named.insert(named.end(), decl->getErrorParams().begin(), decl->getErrorParams().end());
      for (const std::string& param : named) {
        auto it = bindings.find(param);
        if (it == bindings.end() || it->second == nullptr) {
          fail(span, "no type argument for '{}' of '{}'", param, decl->getName());
        }
        suffix += suffix.empty() ? "|" : ",";
        suffix += MangleUtils::getTypeMangledName(span, it->second);
      }
    }
    if (mentionsTypeParameter(signature)) {
      fail(span, "'{}' is called with unbound type parameters: {}", decl->getName(),
           signature->toString());
    }
    std::string const name =
        MangleUtils::getFunctionMangledName(
            span, decl->getName(), parameterTypes(signature),
            ownerNominal != nullptr ? ownerNominal->getDisplayName() : "", mod.prefix) +
        suffix;
    // A module's own function comes with the module's object; an instantiation is made here,
    // unless one of those objects has it.
    bool const prebuilt = instantiation ? isShippedInstantiation(name) : isPrebuilt(mod.path);
    std::optional<FuncId> const fid =
        declareFunction(name, decl->getName(), signature, mod.path, decl->getSpan(),
                        prebuilt        ? Linkage::External
                        : instantiation ? instantiatedLinkage()
                                        : declaredLinkage());
    if (fid) {
      // A function that throws returns a zero result along with its error.
      Function& fn = program.functions[*fid];
      fn.returnsNonNull =
          isObjectAsWritten(decl->getReturnType(), fn.returnType) && !decl->canThrow();
    }
    if (fid && !prebuilt) {
      Function& fn = program.functions[*fid];
      fn.ownerNominal = ownerNominal;
      fn.isMethod = ownerNominal != nullptr && !decl->getIsStatic();
      if (fn.isMethod && ownerNominal->is(BaseType::TY_CLASS) && fn.paramCount > 0U) {
        fn.locals[0].isNonNull = true; // `self`
      }
      fn.isStaticMethod = ownerNominal != nullptr && decl->getIsStatic();
      fn.isConstructor = ownerNominal != nullptr && decl->getName() == "new";
      if (decl->isFailable()) {
        fn.returnType = boolType(); // whether it built the object
      }
      fn.isDestructor = ownerNominal != nullptr && decl->getName() == "deinit";
      fn.attributes = decl->getAttributes();
      pending.push_back(Request{
          .function = *fid,
          .module = &mod,
          .decl = decl,
          .owner = ownerNominal,
          .bindings = instantiation ? bindings : Bindings{},
          .instantiation = instantiation,
      });
    }
    if (called) {
      // A table only needs the function to exist; a call needs it to work.
      FuncId const callee = program.functionByName.at(name);
      calledFrom.try_emplace(callee, span);
      if (auto failed = uncheckable.find(callee); failed != uncheckable.end()) {
        reportUncheckable(span, failed->second, decl);
      }
    }
    return Callee{.name = name, .signature = signature};
  }
  /// The program's own error (not this backend's): it calls generic code with types the code
  /// does not check for.
  [[noreturn]] static auto reportUncheckable(llvm::SMRange call, const std::string& error,
                                             const FuncDecl* decl) -> void {
    throw CodegenError(call, "{} (in `{}`, which the program calls here)", error, decl->getName());
  }
  /// For each function some code calls: the first such call.
  std::unordered_map<FuncId, llvm::SMRange> calledFrom;
  /// The instantiations whose body does not check for their types (and nothing called when
  /// that was found), with the error.
  std::unordered_map<FuncId, std::string> uncheckable;

  /// The class declaring \p method, as \p receiver (a subclass, or a specialization of one) sees
  /// it: `list<int>` for a method of `list<T>` called on a `list<int>`.
  auto ownerOf(Value* method, Type* receiver, llvm::SMRange span) -> Type* {
    Type* const declaredIn = method != nullptr ? method->getMemberDeclaredInClass() : nullptr;
    if (declaredIn == nullptr) {
      return nullptr;
    }
    Type* const wanted = templateOrSelf(declaredIn);
    for (Type* cls = TypeUtils::pointeeOrSelf(receiver); cls != nullptr;
         cls = cls->is(BaseType::TY_CLASS) ? cls->getClassSuperclass() : nullptr) {
      if (templateOrSelf(cls)->isEqual(wanted)) {
        return cls;
      }
    }
    if (wanted->getGenericParams().empty()) {
      return wanted;
    }
    fail(span, "'{}' is a method of {}, which {} is not", method->getName(), wanted->toString(),
         receiver != nullptr ? receiver->toString() : "this receiver");
  }

  // ── The function being lowered ─────────────────────────────────────────────

  /// A block of the source: the statements it deferred so far, which run when control leaves it.
  struct DeferScope {
    std::vector<const Statement*> deferred;
    bool isLoopBody = false;
    /// The body of a `try` that handles errors: a throw inside goes no further.
    bool isTryBody = false;
  };

  /// Where control goes when it leaves the statement being lowered.
  enum class Exit : std::uint8_t { Function, Loop, Handler };

  struct FunctionContext {
    FuncId function = INVALID_ID;
    BlockId block = INVALID_ID;
    const SourceModule* module = nullptr;
    Type* owner = nullptr;
    LocalId self = INVALID_ID;
    std::unordered_map<const Value*, LocalId> locals;
    /// Locals known to hold a one-byte string, with the local that holds its byte.
    std::unordered_map<LocalId, LocalId> bytes;
    /// A module's top-level code: the variables it declares live in module storage.
    bool isTopLevel = false;
    /// The top-level code of the main module: its variables that no function uses are locals.
    bool isMainBody = false;
    /// The source blocks around the statement being lowered, with what each has deferred.
    std::vector<DeferScope> deferScopes;
    /// A `func new?`: it returns whether it built the object.
    bool failableConstructor = false;
  };
  std::vector<FunctionContext> contexts;
  std::uint32_t temporaryCount = 0;

  auto ctx() -> FunctionContext& { return contexts.back(); }
  auto fn() -> Function& { return program.functions[contexts.back().function]; }

  auto emit(llvm::SMRange span, StmtPayload payload) -> void {
    StmtId const id = fn().addStmt(Stmt{.span = span, .payload = std::move(payload)});
    fn().blocks[ctx().block].stmts.push_back(id);
  }

  auto makeExpr(Type* type, llvm::SMRange span, ExprPayload payload) -> ExprId {
    if (type == nullptr) {
      fail(span, "an expression without a type");
    }
    return fn().addExpr(Expr{.type = valueType(type), .span = span, .payload = std::move(payload)});
  }

  auto typeOfExpr(ExprId id) -> Type* { return fn().exprs[id].type; }

  /// A local of the current block that lowering needs for itself.
  auto newLocal(Type* type, llvm::SMRange span, const char* purpose) -> LocalId {
    LocalId const id = fn().addLocal(Local{
        .name = std::string("__") + purpose + std::to_string(temporaryCount++),
        .type = valueType(type),
        .span = span,
        .isMutable = true,
        .isClosurePair = type != nullptr && type->is(BaseType::TY_FUNCTION),
    });
    fn().blocks[ctx().block].declaredLocals.push_back(id);
    return id;
  }

  static auto localPlace(LocalId id, Type* type) -> Place {
    return Place{.kind = PlaceKind::Local, .local = id, .type = type};
  }

  auto readLocal(LocalId id, llvm::SMRange span) -> ExprId {
    return makeExpr(fn().locals[id].type, span, LocalRef{id});
  }

  auto initLocal(LocalId id, ExprId value, llvm::SMRange span) -> void {
    if (std::holds_alternative<AllocClass>(fn().exprs[value].payload)) {
      fn().locals[id].isNonNull = true;
    }
    emit(span, AssignStmt{.target = localPlace(id, fn().locals[id].type),
                          .value = value,
                          .isInit = true});
  }

  /// Runs \p body with a new block as the current one, and returns the block.
  template <typename Body> auto inNewBlock(Body&& body) -> BlockId {
    BlockId const saved = ctx().block;
    BlockId const block = fn().addBlock();
    ctx().block = block;
    body();
    ctx().block = saved;
    return block;
  }

  /// The type the typechecker gave \p expr.
  auto checkedType(const Expression* expr) -> Type* {
    Type* const type = expr->getCheckedType();
    if (type == nullptr) {
      fail(expr->getSpan(), "the typechecker recorded no type for this expression");
    }
    if (mentionsTypeParameter(type)) {
      fail(expr->getSpan(), "this expression still has a type parameter in its type ({})",
           type->toString());
    }
    return valueType(type);
  }

  // ── Requests ───────────────────────────────────────────────────────────────

  auto lowerRequest(const Request& request) -> void {
    if (request.synthesizedConstructorOf != nullptr) {
      lowerSynthesizedConstructor(request);
      return;
    }
    const FuncDecl* const decl = request.decl;
    program.functions[request.function].isCoroutine = decl->isCoroutine();
    Value* symbol = decl->getResolvedSymbol();
    if (request.instantiation) {
      std::string error;
      symbol = request.module->checker->checkInstantiation(decl, request.owner, request.bindings,
                                                           error);
      if (symbol == nullptr) {
        // These types do not fit the template. That is the program's error where it calls the
        // function; one that is only in a class's vtable or witness table (a `list<T>` method
        // that needs `==`) stops the program if something reaches it after all.
        if (auto call = calledFrom.find(request.function); call != calledFrom.end()) {
          reportUncheckable(call->second, error, decl);
        }
        uncheckable[request.function] = error;
        Function& stub = program.functions[request.function];
        stub.entryBlock = stub.addBlock();
        stub.blocks[stub.entryBlock].stmts.push_back(stub.addStmt(Stmt{
            .span = decl->getSpan(),
            .payload = TrapStmt{fmt::format("{} cannot be used with these types: {}",
                                            decl->getName(), error)},
        }));
        return;
      }
    }
    if (!decl->hasBody() || decl->isBodySkipped()) {
      fail(decl->getSpan(), "'{}' has no body to lower", decl->getName());
    }

    FunctionContext context;
    context.function = request.function;
    context.module = request.module;
    context.owner = request.owner;
    {
      Function& f = program.functions[request.function];
      f.entryBlock = f.addBlock();
      context.block = f.entryBlock;
      std::uint32_t index = 0;
      if (f.isMethod) {
        context.self = 0;
        index = 1;
      }
      for (Parameter* param : decl->getParameters()) {
        Value* const paramSymbol = param->getResolvedSymbol();
        if (paramSymbol == nullptr || index >= f.paramCount) {
          fail(decl->getSpan(), "parameter '{}' of '{}' has no symbol", param->name,
               decl->getName());
        }
        f.locals[index].isMutable = paramSymbol->getMutability();
        f.locals[index].isBoxed = paramSymbol->needsSharedBox();
        f.locals[index].isNonNull = isObjectAsWritten(param->type.get(), f.locals[index].type);
        context.locals[paramSymbol] = index;
        ++index;
      }
    }
    context.failableConstructor = decl->isFailable();
    contexts.push_back(std::move(context));
    if (fn().isConstructor) {
      storeFieldDefaults(request.owner, request.bindings, decl->getSpan());
    }
    lowerStatements(decl->getBody());
    if (ctx().failableConstructor) {
      emit(decl->getSpan(), ReturnStmt{makeExpr(boolType(), decl->getSpan(), ConstBool{true})});
    }
    contexts.pop_back();
  }

  /// Whether \p value is certainly an object: a new one, a string literal, or read from what is
  /// declared as one. Other values of a class's reference type may be a `*C` that is null.
  auto isCertainlyObject(ExprId value) -> bool {
    const ExprPayload& payload = fn().exprs[value].payload;
    if (const auto* local = std::get_if<LocalRef>(&payload)) {
      return fn().locals[local->id].isNonNull;
    }
    if (const auto* taken = std::get_if<TakeLocal>(&payload)) {
      return fn().locals[taken->id].isNonNull;
    }
    if (const auto* block = std::get_if<BlockExpr>(&payload)) {
      return block->tail != INVALID_ID && isCertainlyObject(block->tail);
    }
    if (const auto* call = std::get_if<CallDirect>(&payload)) {
      auto const callee = program.functionByName.find(call->callee);
      return callee != program.functionByName.end() &&
             program.functions[callee->second].returnsNonNull;
    }
    if (const auto* intrinsic = std::get_if<CallIntrinsic>(&payload)) {
      return intrinsic->id == IntrinsicId::StrOfByte;
    }
    return std::holds_alternative<ConstStr>(payload) || std::holds_alternative<AllocClass>(payload);
  }

  /// Whether a parameter or result written as \p written, of type \p type here, is an object:
  /// never null, unlike a `*C` the program wrote or a `C?`.
  static auto isObjectAsWritten(const TypeExpr* written, Type* type) -> bool {
    return written != nullptr && written->getType() != TokenType::PTR_TYPE &&
           isClassReference(type);
  }

  // ── Modules: `main`, top-level code, variables ─────────────────────────────

  auto globalNameOf(const Value* symbol) -> std::string {
    std::string name = symbol->getDeclaredName();
    if (Type* owner = symbol->getMemberDeclaredInClass()) {
      name = owner->getDisplayName() + "." + name; // a static field
    }
    return MangleUtils::getGlobalVariableSymbolName(symbol->getDeclarationFilePath(), name,
                                                    packages);
  }

  auto globalFor(const Value* symbol, llvm::SMRange span) -> GlobalId {
    if (symbol->getDeclarationFilePath().empty()) {
      fail(span, "variable '{}' has no declaring module", symbol->getName());
    }
    std::string const name = globalNameOf(symbol);
    if (auto it = program.globalByName.find(name); it != program.globalByName.end()) {
      return it->second;
    }
    Type* const type = valueType(symbol->getType());
    return program.addGlobal(Global{
        .name = symbol->getName(),
        .mangledName = name,
        .home = symbol->getDeclarationFilePath(),
        .type = type,
        .span = span,
        .isMutable = symbol->getMutability(),
        .isClosurePair = type != nullptr && type->is(BaseType::TY_FUNCTION),
        .isDefined = !isPrebuilt(symbol->getDeclarationFilePath()),
        .linkage = isPrebuilt(symbol->getDeclarationFilePath()) ? Linkage::External
                                                                : declaredLinkage(),
    });
  }

  /// Whether a top-level variable lives in module storage (else it is a local of `main`).
  auto isModuleVariable(const Value* symbol) -> bool {
    return !ctx().isMainBody || symbol->isExported() || symbol->isReferencedFromFunction() ||
           symbol->getMemberDeclaredInClass() != nullptr;
  }

  /// `main`: runs each imported module's top-level code, then the program's, and ends the
  /// program (`ProgramEndStmt`).
  auto lowerMain() -> void {
    const SourceModule& mainModule = modules.at(analysis.mainFilePath);
    Function mainFn;
    mainFn.name = "main";
    mainFn.mangledName = "main";
    mainFn.home = mainModule.path;
    mainFn.linkage = Linkage::External;
    mainFn.returnType = types.integer(32, true);
    FuncId const mainId = program.addFunction(std::move(mainFn));
    program.functions[mainId].entryBlock = program.functions[mainId].addBlock();

    std::vector<std::string> initializers;
    for (const SourceModule* mod : initOrder) {
      initializers.push_back(lowerModuleInitializer(*mod));
    }

    FunctionContext context;
    context.function = mainId;
    context.block = program.functions[mainId].entryBlock;
    context.module = &mainModule;
    context.isTopLevel = true;
    context.isMainBody = true;
    contexts.push_back(std::move(context));
    llvm::SMRange const span = mainModule.ast != nullptr ? mainModule.ast->getSpan() : llvm::SMRange();
    Type* const initType = moduleFunctionType();
    for (const std::string& initializer : initializers) {
      emit(span, ExprStmt{.value = makeExpr(voidType(), span,
                                            CallDirect{.callee = initializer,
                                                       .calleeType = initType,
                                                       .args = {}})});
    }
    exitCode = newLocal(types.integer(32, true), span, "exit");
    initLocal(exitCode, makeExpr(types.integer(32, true), span, ConstInt{0}), span);
    lowerTopLevel(mainModule);
    emit(span, ProgramEndStmt{.exitCode = readLocal(exitCode, span), .locals = {}, .globals = {}});
    exitCode = INVALID_ID;
    contexts.pop_back();
  }

  /// One module as an object of its own: its initializer, and every function, method and
  /// constructor it declares that is not generic (those are made where they are used).
  auto lowerModuleObject(const SourceModule& mod) -> void {
    if (mod.ast == nullptr) {
      fail({}, "no source for the module '{}'", mod.path);
    }
    (void) lowerModuleInitializer(mod);
    auto require = [&](const FuncDecl* decl, llvm::SMRange span) {
      Value* const symbol = decl->getResolvedSymbol();
      if (symbol == nullptr || !decl->hasBody() || !decl->getGenericParams().empty() ||
          !decl->getErrorParams().empty()) {
        return;
      }
      if (symbol->getExternDeclaration() != nullptr) {
        return; // named like the C function it wraps (`math.ceil`): calls reach that one
      }
      Type* const owner = symbol->getMemberDeclaredInClass();
      if (owner != nullptr && !owner->getGenericParams().empty()) {
        return; // a generic class's method
      }
      (void) calleeFor(symbol, owner, {}, span, /*called=*/false);
    };
    for (Statement* stmt : mod.ast->getChildren()) {
      if (auto* function = llvm::dyn_cast<FuncDecl>(stmt)) {
        require(function, stmt->getSpan());
      } else if (auto* cls = llvm::dyn_cast<Class>(stmt)) {
        for (FuncDecl* method : cls->getMethods()) {
          require(method, stmt->getSpan());
        }
      } else if (auto* enumeration = llvm::dyn_cast<Enum>(stmt)) {
        for (FuncDecl* method : enumeration->getMethods()) {
          require(method, stmt->getSpan());
        }
      }
    }
  }

  auto moduleFunctionType() -> Type* {
    if (moduleFunction == nullptr) {
      auto type = std::make_unique<Type>(BaseType::TY_FUNCTION, nullptr,
                                         std::vector<std::unique_ptr<Field>>{});
      type->setReturnType(voidType());
      moduleFunction = type.get();
      program.extraTypes.push_back(std::move(type));
    }
    return moduleFunction;
  }
  Type* moduleFunction = nullptr;
  /// In `main`: the local that holds the program's exit code.
  LocalId exitCode = INVALID_ID;

  /// The function that runs \p mod's top-level code; returns its name.
  auto lowerModuleInitializer(const SourceModule& mod) -> std::string {
    std::string const name = MangleUtils::getImportedModuleInitSymbolName(mod.path, packages);
    Function init;
    init.name = name;
    init.mangledName = name;
    init.home = mod.path;
    init.returnType = voidType();
    init.linkage = isPrebuilt(mod.path) ? Linkage::External : declaredLinkage();
    FuncId const id = program.addFunction(std::move(init));
    if (isPrebuilt(mod.path)) {
      return name; // its object runs its top-level code
    }
    program.functions[id].entryBlock = program.functions[id].addBlock();
    FunctionContext context;
    context.function = id;
    context.block = program.functions[id].entryBlock;
    context.module = &mod;
    context.isTopLevel = true;
    contexts.push_back(std::move(context));
    lowerTopLevel(mod);
    contexts.pop_back();
    return name;
  }

  auto lowerTopLevel(const SourceModule& mod) -> void {
    if (mod.ast == nullptr) {
      return;
    }
    if (mod.bodiesSkipped) {
      fail(mod.ast->getSpan(), "the bodies of '{}' were not checked", mod.path);
    }
    for (Statement* stmt : mod.ast->getChildren()) {
      if (auto* cls = llvm::dyn_cast<Class>(stmt)) {
        for (VarDecl* field : cls->getFields()) {
          if (!field->getIsStatic() || field->getValue() == nullptr) {
            continue;
          }
          Value* const symbol = field->getResolvedSymbol();
          if (symbol == nullptr) {
            fail(field->getSpan(), "a static field without a symbol");
          }
          GlobalId const global = globalFor(symbol, field->getSpan());
          Type* const type = program.globals[global].type;
          emit(field->getSpan(),
               AssignStmt{.target = Place{.kind = PlaceKind::Global, .global = global, .type = type},
                          .value = convert(lowerExpr(field->getValue()), type, field->getSpan()),
                          .isInit = true});
        }
      }
    }
    ctx().deferScopes.push_back(DeferScope{});
    for (Statement* stmt : mod.ast->getChildren()) {
      if (llvm::isa<Import, ReExport, TypeAlias, TraitDecl, Enum, Class, FuncDecl, ExternFuncDecl>(
              stmt)) {
        continue;
      }
      lowerStatement(stmt);
    }
    runDeferredOf(0U);
    ctx().deferScopes.pop_back();
  }

  // ── Classes: constructors, field defaults ──────────────────────────────────

  auto classNodeOf(Type* cls, llvm::SMRange span) -> const Class* {
    Type* const tmpl = templateOrSelf(cls);
    // A generic class's display name carries its parameters (`list<T>`).
    std::string const display = tmpl->getDisplayName();
    auto it = classNodes.find(tmpl->getDeclarationFilePath() + "\n" +
                              display.substr(0, display.find('<')));
    if (it == classNodes.end()) {
      fail(span, "no declaration found for class {}", tmpl->toString());
    }
    return it->second;
  }

  auto fieldIndex(Type* cls, const std::string& name, llvm::SMRange span) -> std::uint32_t {
    const auto& fields = cls->getFields();
    for (std::uint32_t i = 0; i < fields.size(); ++i) {
      if (fields[i]->name == name) {
        return i;
      }
    }
    fail(span, "{} has no field '{}'", cls->toString(), name);
  }

  /// The witness table of \p cls for \p trait, its functions lowered like any callee; returns
  /// the table's name.
  auto requireWitnessTable(Type* cls, Type* trait, llvm::SMRange span) -> std::string {
    std::string const name = MangleUtils::getTypeMangledName(span, cls) + "." +
                             MangleUtils::getTypeMangledName(span, trait);
    if (program.witnessTables.contains(name)) {
      return name;
    }
    program.witnessTables[name] = {};
    program.witnessAncestry[name] = classAncestry(cls, span);
    const SourceModule& mod = moduleOf(templateOrSelf(cls)->getDeclarationFilePath(), span);
    std::vector<Value*> const witnesses = mod.checker->traitWitnessesForLowering(cls, trait);
    if (witnesses.empty()) {
      fail(span, "no methods are recorded with which {} implements {}", cls->toString(),
           trait->toString());
    }
    std::vector<Type*> const requirements = mod.checker->traitRequirementsForLowering(trait);
    if (requirements.size() != witnesses.size()) {
      fail(span, "{} has {} requirements, {} meets {}", trait->toString(), requirements.size(),
           cls->toString(), witnesses.size());
    }
    std::vector<std::string> functions;
    for (std::size_t slot = 0; slot < witnesses.size(); ++slot) {
      Value* const witness = witnesses[slot];
      if (witness->getFunctionDeclaration() == nullptr) {
        fail(span, "the witness '{}' of {} for {} has no declaration", witness->getName(),
             cls->toString(), trait->toString());
      }
      Type* const owner = ownerOf(witness, cls, span);
      Callee const callee =
          calleeFor(witness, owner, specializationBindings(owner), span, /*called=*/false);
      functions.push_back(witnessAs(callee, requirements[slot], name + "." + std::to_string(slot),
                                    mod, span, isInHierarchy(cls) ? witness : nullptr));
    }
    program.witnessTables[name] = std::move(functions);
    return name;
  }

  /// The function a witness table holds for the method \p callee and the requirement it meets
  /// (\p required, `self` first): the method itself when it takes and returns what a call
  /// through the trait passes and expects, else a function that converts (a method may return
  /// its own class where the requirement says a trait).
  /// With \p virtualMethod (a class in a hierarchy), the function calls it virtually: the object a
  /// trait value holds may be of a subclass that overrides it.
  auto witnessAs(const Callee& callee, Type* required, const std::string& name,
                 const SourceModule& mod, llvm::SMRange span, Value* virtualMethod = nullptr)
      -> std::string {
    const auto& declared = callee.signature->getFields();
    const auto& wanted = required->getFields();
    if (declared.size() != wanted.size()) {
      fail(span, "'{}' takes {} parameters, the requirement it meets {}", callee.name,
           declared.size(), wanted.size());
    }
    auto same = [&](Type* a, Type* b) {
      return (isVoid(a) && isVoid(b)) || (!isVoid(a) && !isVoid(b) && sameType(valueType(a), valueType(b)));
    };
    bool direct = same(callee.signature->getReturnType(), required->getReturnType());
    for (std::size_t i = 1; i < declared.size() && direct; ++i) {
      direct = same(declared[i]->type, wanted[i]->type);
    }
    if (direct && virtualMethod == nullptr) {
      return callee.name;
    }
    // `self` as the method takes it, everything else as the requirement says.
    std::vector<std::unique_ptr<Field>> parameters;
    parameters.push_back(std::make_unique<Field>(declared[0]->name, declared[0]->type));
    for (std::size_t i = 1; i < wanted.size(); ++i) {
      parameters.push_back(std::make_unique<Field>(wanted[i]->name, wanted[i]->type));
    }
    auto made = std::make_unique<Type>(BaseType::TY_FUNCTION, nullptr, std::move(parameters));
    made->setReturnType(required->getReturnType());
    Type* const signature = made.get();
    program.extraTypes.push_back(std::move(made));
    auto declaredFunction =
        declareFunction(name, "witness", signature, mod.path, span, Linkage::Internal);
    if (!declaredFunction) {
      return name;
    }
    program.functions[*declaredFunction].entryBlock = program.functions[*declaredFunction].addBlock();
    FunctionContext context;
    context.function = *declaredFunction;
    context.block = program.functions[*declaredFunction].entryBlock;
    context.module = &mod;
    contexts.push_back(std::move(context));
    Args args;
    for (LocalId param = 0; param < fn().paramCount; ++param) {
      args.push_back(readLocal(param, span));
    }
    ExprId result = INVALID_ID;
    if (virtualMethod != nullptr) {
      ExprId const self = args.front();
      args.erase(args.begin());
      result = callMethod(virtualMethod, self, std::move(args), {}, span);
    } else {
      result = buildCall(callee, std::move(args), span);
    }
    if (isVoid(fn().returnType)) {
      emit(span, ExprStmt{.value = result});
    } else {
      emit(span, ReturnStmt{convert(result, fn().returnType, span)});
    }
    contexts.pop_back();
    return name;
  }

  /// A call of the method \p name on the trait value \p receiver.
  auto callTraitMethod(ExprId receiver, const std::string& name, Args args, llvm::SMRange span)
      -> ExprId {
    std::vector<Type*> argTypes;
    for (ExprId arg : args) {
      argTypes.push_back(typeOfExpr(arg));
    }
    auto call = checker().traitCallForLowering(typeOfExpr(receiver), name, argTypes);
    if (!call) {
      fail(span, "{} requires no method '{}' for these arguments",
           typeOfExpr(receiver)->toString(), name);
    }
    const auto& params = call->signature->getFields();
    if (params.size() != args.size() + 1U) {
      fail(span, "the requirement '{}' takes {} arguments, the call passes {}", name,
           params.size() - 1U, args.size());
    }
    for (std::size_t i = 0; i < args.size(); ++i) {
      args[i] = convert(args[i], params[i + 1U]->type, span);
    }
    Type* const result = valueType(call->signature->getReturnType());
    return makeExpr(result != nullptr ? result : voidType(), span,
                    CallTrait{.receiver = receiver,
                              .witnessSlot = static_cast<std::uint32_t>(call->slot),
                              .calleeType = call->signature,
                              .args = std::move(args)});
  }

  static auto isInHierarchy(Type* cls) -> bool {
    return cls->getClassSuperclass() != nullptr || cls->getClassHasDerivedClass();
  }

  /// Records what objects of \p cls need beside their fields, the first time one is created: the
  /// functions of its vtable and the `deinit`s of its chain (each lowered like any callee).
  auto requireClass(Type* cls, llvm::SMRange span) -> void {
    std::string const key = MangleUtils::getTypeMangledName(span, cls);
    if (program.classes.contains(key)) {
      return;
    }
    program.classes[key] = ClassInfo{.type = cls, .vtable = {}, .deinits = {}};
    std::vector<std::string> vtable;
    std::vector<std::string> deinits;
    const SourceModule& mod = moduleOf(templateOrSelf(cls)->getDeclarationFilePath(), span);
    if (isInHierarchy(cls)) {
      program.classes[key].ancestry = classAncestry(cls, span);
      for (Value* method : mod.checker->vtableMethods(cls)) {
        if (method == nullptr) {
          fail(span, "a vtable slot of {} has no method", cls->toString());
        }
        Type* const owner = ownerOf(method, cls, span);
        vtable.push_back(
            calleeFor(method, owner, specializationBindings(owner), span, /*called=*/false).name);
      }
    }
    for (Type* walk = cls; walk != nullptr; walk = walk->getClassSuperclass()) {
      for (FuncDecl* method : classNodeOf(walk, span)->getMethods()) {
        if (method->getName() == "deinit" && method->getResolvedSymbol() != nullptr) {
          deinits.push_back(calleeFor(method->getResolvedSymbol(), walk,
                                      specializationBindings(walk), span, /*called=*/false)
                                .name);
        }
      }
    }
    program.classes[key].vtable = std::move(vtable);
    program.classes[key].deinits = std::move(deinits);
  }

  /// A constructor starts by storing the defaults of the fields its class declares. For a
  /// specialization of a generic class (\p bindings), the defaults are checked for its type
  /// arguments first, like the body of a generic method.
  auto storeFieldDefaults(Type* cls, const Bindings& bindings, llvm::SMRange span) -> void {
    const Class* const node = classNodeOf(cls, span);
    bool checked = cls->getSpecializationTemplate() == nullptr;
    for (VarDecl* field : node->getFields()) {
      if (field->getIsStatic() || field->getValue() == nullptr ||
          field->getIdentifier() == nullptr) {
        continue;
      }
      if (!checked) {
        std::string error;
        if (!ctx().module->checker->checkFieldDefaults(node, cls, bindings, error)) {
          fail(field->getSpan(), "the field defaults of {} do not check: {}", cls->toString(),
               error);
        }
        checked = true;
      }
      std::uint32_t const index = fieldIndex(cls, field->getIdentifier()->getValue(), span);
      Type* const type = valueType(cls->getFields()[index]->type);
      emit(field->getSpan(),
           AssignStmt{.target = Place{.kind = PlaceKind::Field,
                                      .base = readLocal(ctx().self, field->getSpan()),
                                      .fieldIndex = index,
                                      .type = type},
                      .value = convert(lowerExpr(field->getValue()), type, field->getSpan()),
                      .isInit = true});
    }
  }

  static auto isSelf(const Expression* expr) -> bool {
    auto* name = llvm::dyn_cast<Literal>(expr);
    return name != nullptr && name->getType() == TokenType::IDENTIFIER && name->getValue() == "self";
  }

  /// Gives up the defaults a constructor of \p cls stored (storeFieldDefaults), before another
  /// constructor it delegates to stores them again.
  auto clearFieldDefaults(Type* cls, llvm::SMRange span) -> void {
    for (VarDecl* field : classNodeOf(cls, span)->getFields()) {
      if (field->getIsStatic() || field->getValue() == nullptr ||
          field->getIdentifier() == nullptr) {
        continue;
      }
      std::uint32_t const index = fieldIndex(cls, field->getIdentifier()->getValue(), span);
      Type* const type = valueType(cls->getFields()[index]->type);
      if (!isArcManagedType(type)) {
        continue;
      }
      emit(span, AssignStmt{.target = Place{.kind = PlaceKind::Field,
                                            .base = readLocal(ctx().self, span),
                                            .fieldIndex = index,
                                            .type = type},
                            .value = makeExpr(type, span, ConstNull{})});
    }
  }

  /// The constructor the typechecker gives a class that declares none (\p symbol): it stores the
  /// field defaults, then each argument into the field its parameter is named after.
  auto synthesizedConstructor(Value* symbol, Type* cls, const Bindings& bindings,
                              llvm::SMRange span) -> Callee {
    const Class* const node = classNodeOf(cls, span);
    const SourceModule& mod = moduleOf(templateOrSelf(cls)->getDeclarationFilePath(), span);
    Type* const signature = mod.checker->instantiatedSignature(symbol->getType(), bindings);
    if (mentionsTypeParameter(signature)) {
      fail(span, "the constructor of {} is called with unbound type parameters", cls->toString());
    }
    std::string const name = MangleUtils::getFunctionMangledName(
        span, "new", parameterTypes(signature), cls->getDisplayName(), mod.prefix);
    // No declaration to compile with its module: made by every object that constructs one.
    if (auto fid = declareFunction(name, "new", signature, mod.path, node->getSpan(),
                                   instantiatedLinkage())) {
      Function& ctor = program.functions[*fid];
      ctor.ownerNominal = cls;
      ctor.isMethod = true;
      ctor.isConstructor = true;
      pending.push_back(Request{.function = *fid,
                                .module = &mod,
                                .owner = cls,
                                .bindings = bindings,
                                .synthesizedConstructorOf = node});
    }
    return Callee{.name = name, .signature = signature};
  }

  auto lowerSynthesizedConstructor(const Request& request) -> void {
    Function& ctor = program.functions[request.function];
    llvm::SMRange const span = request.synthesizedConstructorOf->getSpan();
    ctor.entryBlock = ctor.addBlock();
    FunctionContext context;
    context.function = request.function;
    context.block = ctor.entryBlock;
    context.module = request.module;
    context.owner = request.owner;
    context.self = 0;
    contexts.push_back(std::move(context));
    storeFieldDefaults(request.owner, request.bindings, span);
    for (LocalId param = 1; param < fn().paramCount; ++param) {
      std::uint32_t const index = fieldIndex(request.owner, fn().locals[param].name, span);
      Type* const type = valueType(request.owner->getFields()[index]->type);
      emit(span, AssignStmt{.target = Place{.kind = PlaceKind::Field,
                                            .base = readLocal(0, span),
                                            .fieldIndex = index,
                                            .type = type},
                            .value = convert(readLocal(param, span), type, span),
                            .isInit = true});
    }
    contexts.pop_back();
  }

  // ── Conversions ────────────────────────────────────────────────────────────

  /// The index of \p member among \p unionType's members (an object's class and a reference to
  /// it are one member).
  auto unionMemberIndex(Type* unionType, Type* member) -> std::optional<std::uint32_t> {
    const auto& members = unionType->getUnionMembers();
    Type* const wanted = valueType(member);
    for (std::uint32_t i = 0; i < members.size(); ++i) {
      if (valueType(members[i])->isEqual(wanted)) {
        return i;
      }
    }
    return std::nullopt;
  }

  static auto isClassReference(Type* type) -> bool {
    return type != nullptr && type->is(BaseType::TY_PTR) && type->getElementType() != nullptr &&
           type->getElementType()->is(BaseType::TY_CLASS);
  }

  /// \p value as a \p target, where the typechecker allowed one for the other: the same type, a
  /// wider number, a superclass, a union or `any` that holds it, a trait it implements.
  auto convert(ExprId value, Type* target, llvm::SMRange span) -> ExprId {
    target = valueType(target);
    Type* const source = typeOfExpr(value);
    if (target == nullptr || sameType(source, target)) {
      return value;
    }
    if (target->is(BaseType::TY_VOID)) {
      return value;
    }
    if (target->is(BaseType::TY_ANY)) {
      return makeExpr(target, span, AnyBox{value});
    }
    if (target->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
      Type* const cls = TypeUtils::pointeeOrSelf(source);
      if (!cls->is(BaseType::TY_CLASS)) {
        fail(span, "a {} as a value of the trait {} is not lowered yet", source->toString(),
             target->toString());
      }
      return makeExpr(target, span,
                      TraitBox{.object = value,
                               .concreteClass = cls,
                               .witnessTable = requireWitnessTable(cls, target, span)});
    }
    if (target->is(BaseType::TY_UNION)) {
      if (auto index = unionMemberIndex(target, source)) {
        return makeExpr(target, span, UnionWrap{.value = value, .variantIndex = *index});
      }
      // A member the value converts to: a subclass for its superclass, a literal's type.
      const auto& members = target->getUnionMembers();
      for (std::uint32_t i = 0; i < members.size(); ++i) {
        if (convertsDirectly(source, valueType(members[i]))) {
          return makeExpr(target, span,
                          UnionWrap{.value = convert(value, members[i], span), .variantIndex = i});
        }
      }
      if (source->is(BaseType::TY_UNION)) {
        return rewrapUnion(value, target, span);
      }
      // What only one member can hold: an object for the trait it implements, a value for `any`.
      std::optional<std::uint32_t> only;
      for (std::uint32_t i = 0; i < members.size(); ++i) {
        if (source->is(BaseType::TY_NULL) == members[i]->is(BaseType::TY_NULL)) {
          only = only ? std::optional<std::uint32_t>(members.size()) : i;
        }
      }
      if (only && *only < members.size()) {
        return makeExpr(target, span,
                        UnionWrap{.value = convert(value, members[*only], span),
                                  .variantIndex = *only});
      }
    }
    if (source->is(BaseType::TY_INT) && target->is(BaseType::TY_INT)) {
      return makeExpr(target, span, Cast{.kind = CastKind::IntToInt, .value = value});
    }
    if (source->is(BaseType::TY_INT) && target->isFloatingPoint()) {
      return makeExpr(target, span, Cast{.kind = CastKind::IntToFloat, .value = value});
    }
    if (source->isFloatingPoint() && target->isFloatingPoint()) {
      return makeExpr(target, span, Cast{.kind = CastKind::FloatToFloat, .value = value});
    }
    if (isClassReference(source) && isClassReference(target) &&
        TypeUtils::isSubclassOf(source->getElementType(), target->getElementType())) {
      return makeExpr(target, span, Cast{.kind = CastKind::ClassUpcast, .value = value});
    }
    if (source->is(BaseType::TY_NULL) && target->is(BaseType::TY_PTR)) {
      return makeExpr(target, span, ConstNull{});
    }
    if (source->is(BaseType::TY_FUNCTION) && target->is(BaseType::TY_FUNCTION)) {
      return value; // the same signature, spelled by two declarations
    }
    if (source->is(BaseType::TY_PTR) && target->is(BaseType::TY_PTR) &&
        (source->isRawPointer() || target->isRawPointer() ||
         TypeUtils::pointeeOrSelf(source)->isEqual(TypeUtils::pointeeOrSelf(target)))) {
      return makeExpr(target, span, Cast{.kind = CastKind::PtrToPtr, .value = value});
    }
    if (source->is(BaseType::TY_STRING) && target->is(BaseType::TY_PTR)) {
      return makeExpr(target, span, Cast{.kind = CastKind::PtrToPtr, .value = value});
    }
    if (source->is(BaseType::TY_PTR) && target->is(BaseType::TY_STRING)) {
      return makeExpr(target, span, Cast{.kind = CastKind::PtrToPtr, .value = value});
    }
    fail(span, "no conversion from {} to {}", source->toString(), target->toString());
  }

  /// Equal types, or two spellings of one union (an alias and what it names).
  static auto sameType(Type* a, Type* b) -> bool {
    return a->isEqual(b) ||
           (a->is(BaseType::TY_UNION) && b->is(BaseType::TY_UNION) && a->toString() == b->toString());
  }

  /// The union \p value as the union \p target, which shares the member it holds: a wider union
  /// it converts to, or a narrower one the typechecker proved it is.
  auto rewrapUnion(ExprId value, Type* target, llvm::SMRange span) -> ExprId {
    Type* const source = typeOfExpr(value);
    LocalId const out = newLocal(target, span, "union");
    BlockId const block = inNewBlock([&] {
      LocalId const held = newLocal(source, span, "held");
      initLocal(held, value, span);
      SwitchStmt byMember;
      byMember.scrutinee = makeExpr(tagType(), span, UnionTag{readLocal(held, span)});
      const auto& members = source->getUnionMembers();
      for (std::uint32_t i = 0; i < members.size(); ++i) {
        auto index = unionMemberIndex(target, members[i]);
        if (!index) {
          continue; // a member the narrowing excluded
        }
        BlockId const arm = inNewBlock([&] {
          ExprId const member =
              members[i]->is(BaseType::TY_NULL)
                  ? makeExpr(members[i], span, ConstNull{})
                  : makeExpr(members[i], span,
                             UnionExtract{.value = readLocal(held, span), .variantIndex = i});
          initLocal(out, makeExpr(target, span, UnionWrap{.value = member, .variantIndex = *index}),
                    span);
        });
        byMember.cases.push_back(SwitchCase{.tagValue = i, .body = arm});
      }
      if (byMember.cases.empty()) {
        fail(span, "{} and {} share no member", source->toString(), target->toString());
      }
      emit(span, std::move(byMember));
    });
    return makeExpr(target, span,
                    BlockExpr{.block = block, .tail = makeExpr(target, span, TakeLocal{out})});
  }

  static auto convertsDirectly(Type* source, Type* target) -> bool {
    if (source->isEqual(target)) {
      return true;
    }
    if (source->is(BaseType::TY_INT) && (target->is(BaseType::TY_INT) || target->isFloatingPoint())) {
      return true;
    }
    if (source->isFloatingPoint() && target->isFloatingPoint()) {
      return true;
    }
    return isClassReference(source) && isClassReference(target) &&
           TypeUtils::isSubclassOf(source->getElementType(), target->getElementType());
  }

  /// A value of union type \p value read as the member the typechecker narrowed it to.
  auto narrow(ExprId value, Type* narrowed, llvm::SMRange span) -> ExprId {
    narrowed = valueType(narrowed);
    Type* const source = typeOfExpr(value);
    if (narrowed == nullptr || sameType(source, narrowed)) {
      return value;
    }
    if (source->is(BaseType::TY_UNION)) {
      if (auto index = unionMemberIndex(source, narrowed)) {
        return makeExpr(narrowed, span, UnionExtract{.value = value, .variantIndex = *index});
      }
      if (narrowed->is(BaseType::TY_UNION)) {
        return rewrapUnion(value, narrowed, span);
      }
      // The member is an `any` that holds it.
      for (Type* member : source->getUnionMembers()) {
        if (member->is(BaseType::TY_ANY)) {
          return makeExpr(narrowed, span, AnyUnbox{narrow(value, member, span)});
        }
      }
    }
    if (source->is(BaseType::TY_ANY)) {
      return makeExpr(narrowed, span, AnyUnbox{value});
    }
    if (source->is(BaseType::TY_TRAIT_EXISTENTIAL) && isClassReference(narrowed)) {
      // `if e is NotFound { e.path }`: the object the trait value holds.
      return makeExpr(narrowed, span, TraitUnbox{value});
    }
    if (isClassReference(source) && isClassReference(narrowed)) {
      return makeExpr(narrowed, span, Cast{.kind = CastKind::ClassDowncast, .value = value});
    }
    return convert(value, narrowed, span);
  }

  // ── Statements ─────────────────────────────────────────────────────────────

  /// The statements of the source block \p block, then what it deferred.
  auto lowerStatements(const Compound* block, bool isLoopBody = false) -> void {
    if (block == nullptr) {
      return;
    }
    ctx().deferScopes.push_back(DeferScope{.deferred = {}, .isLoopBody = isLoopBody});
    for (Statement* stmt : block->getChildren()) {
      lowerStatement(stmt);
    }
    runDeferredOf(ctx().deferScopes.size() - 1U);
    ctx().deferScopes.pop_back();
  }

  auto lowerBlock(const Compound* block, bool isLoopBody = false) -> BlockId {
    return inNewBlock([&] { lowerStatements(block, isLoopBody); });
  }

  /// Lowers what the scope \p index deferred, the last `defer` first: each time control leaves
  /// the scope (its end, a `return`, a `break`), the statements are lowered again there.
  auto runDeferredOf(std::size_t index) -> void {
    std::vector<const Statement*> const deferred = ctx().deferScopes[index].deferred;
    if (deferred.empty()) {
      return;
    }
    // A deferred statement is outside the scopes it runs for: it defers nothing to them.
    std::vector<DeferScope> around = std::move(ctx().deferScopes);
    ctx().deferScopes.clear();
    for (auto it = deferred.rbegin(); it != deferred.rend(); ++it) {
      emitBlock(inNewBlock([&] { lowerStatement(*it); }), (*it)->getSpan());
    }
    ctx().deferScopes = std::move(around);
  }

  /// Before a jump out of the function (or, with \p toLoop, out of the nearest loop body's
  /// pass): what the scopes it leaves deferred, innermost first.
  auto runDeferredForExit(bool toLoop) -> void {
    runDeferredForExit(toLoop ? Exit::Loop : Exit::Function);
  }

  auto runDeferredForExit(Exit exit) -> void {
    for (std::size_t index = ctx().deferScopes.size(); index-- > 0U;) {
      if (exit == Exit::Handler && ctx().deferScopes[index].isTryBody) {
        return;
      }
      runDeferredOf(index);
      if (exit == Exit::Loop && ctx().deferScopes[index].isLoopBody) {
        return;
      }
    }
  }

  auto hasDeferred() -> bool {
    return std::ranges::any_of(ctx().deferScopes,
                               [](const DeferScope& scope) { return !scope.deferred.empty(); });
  }

  /// Whether a throw from here runs something deferred on its way to its handler.
  auto hasDeferredBeforeHandler() -> bool {
    for (std::size_t index = ctx().deferScopes.size(); index-- > 0U;) {
      if (ctx().deferScopes[index].isTryBody) {
        return false;
      }
      if (!ctx().deferScopes[index].deferred.empty()) {
        return true;
      }
    }
    return false;
  }

  auto emitBlock(BlockId block, llvm::SMRange span) -> void {
    emit(span, ExprStmt{.value = makeExpr(voidType(), span,
                                          BlockExpr{.block = block, .tail = INVALID_ID})});
  }

  auto lowerStatement(const Statement* stmt) -> void {
    switch (stmt->getKind()) {
    case ASTKind::Compound:
      emitBlock(lowerBlock(llvm::cast<Compound>(stmt)), stmt->getSpan());
      return;
    case ASTKind::VarDecl:
      lowerVarDecl(llvm::cast<VarDecl>(stmt));
      return;
    case ASTKind::Assignment:
      lowerAssignment(llvm::cast<Assignment>(stmt));
      return;
    case ASTKind::If:
      lowerIf(llvm::cast<If>(stmt));
      return;
    case ASTKind::While: {
      auto* loop = llvm::cast<While>(stmt);
      emit(stmt->getSpan(), WhileStmt{.cond = lowerLoopCondition(loop->getCond()),
                                      .body = lowerBlock(loop->getBlock(), /*isLoopBody=*/true)});
      return;
    }
    case ASTKind::ForIn:
      lowerForIn(llvm::cast<ForIn>(stmt));
      return;
    case ASTKind::Break:
      runDeferredForExit(/*toLoop=*/true);
      emit(stmt->getSpan(), BreakStmt{});
      return;
    case ASTKind::Continue:
      runDeferredForExit(/*toLoop=*/true);
      emit(stmt->getSpan(), ContinueStmt{});
      return;
    case ASTKind::Return: {
      auto* ret = llvm::cast<Return>(stmt);
      ExprId value = INVALID_ID;
      if (ctx().failableConstructor) {
        // `return null`: no object; `return`: the object is built.
        runDeferredForExit(/*toLoop=*/false);
        emit(stmt->getSpan(), ReturnStmt{makeExpr(boolType(), stmt->getSpan(),
                                                  ConstBool{ret->getValue() == nullptr})});
        return;
      }
      if (ret->getValue() != nullptr) {
        value = lowerExpr(ret->getValue());
        if (!isVoid(fn().returnType)) {
          value = convert(value, fn().returnType, stmt->getSpan());
        }
      }
      if (fn().isCoroutine) {
        // `return __task.__set(x)`: the caller has had the task since the function started, so
        // what a return does is tell the task's waiters and end the coroutine.
        if (value == INVALID_ID || !isClassReference(typeOfExpr(value))) {
          fail(stmt->getSpan(), "an async function's return without its task");
        }
        LocalId const task = fn().addLocal(Local{.name = "__coro_task" + std::to_string(temporaryCount++),
                                                 .type = typeOfExpr(value),
                                                 .span = stmt->getSpan(),
                                                 .isMutable = true});
        initLocal(task, value, stmt->getSpan());
        runDeferredForExit(/*toLoop=*/false);
        emit(stmt->getSpan(),
             CoroFinishStmt{.wake = callNamedMethod(readLocal(task, stmt->getSpan()), "__wake", {},
                                                    stmt->getSpan()),
                            .task = task});
        return;
      }
      if (hasDeferred()) {
        // The value is computed first: what was deferred may change what it read.
        if (value != INVALID_ID && !isVoid(typeOfExpr(value))) {
          LocalId const held = newLocal(typeOfExpr(value), stmt->getSpan(), "returned");
          initLocal(held, value, stmt->getSpan());
          value = readLocal(held, stmt->getSpan());
        } else if (value != INVALID_ID) {
          emit(stmt->getSpan(), ExprStmt{.value = value});
          value = INVALID_ID;
        }
        runDeferredForExit(/*toLoop=*/false);
      }
      emit(stmt->getSpan(), ReturnStmt{value});
      return;
    }
    case ASTKind::Throw: {
      auto* thrown = llvm::cast<Throw>(stmt);
      Type* const trait = thrown->getErrorTrait();
      if (trait == nullptr) {
        fail(stmt->getSpan(), "a `throw` the typechecker gave no error type");
      }
      ExprId const error = convert(lowerExpr(thrown->getValue()), trait, stmt->getSpan());
      throwError(error, stmt->getSpan());
      return;
    }
    case ASTKind::Defer:
      if (ctx().deferScopes.empty()) {
        fail(stmt->getSpan(), "a `defer` outside any block");
      }
      ctx().deferScopes.back().deferred.push_back(llvm::cast<Defer>(stmt)->getStatement());
      return;
    case ASTKind::ExpressionStatement: {
      auto* es = llvm::cast<ExpressionStatement>(stmt);
      ExprId const value = lowerExpr(es->getExpression());
      if (es->isProgramResult() && exitCode != INVALID_ID && typeOfExpr(value)->is(BaseType::TY_INT)) {
        // The `@main` function's result is the program's exit code.
        emit(stmt->getSpan(),
             AssignStmt{.target = localPlace(exitCode, types.integer(32, true)),
                        .value = convert(value, types.integer(32, true), stmt->getSpan())});
        return;
      }
      emit(stmt->getSpan(), ExprStmt{.value = value});
      return;
    }
    case ASTKind::UnimplementedStatement:
      emit(stmt->getSpan(), TrapStmt{llvm::cast<UnimplementedStatement>(stmt)->getMessage()});
      return;
    case ASTKind::FuncDecl:
    case ASTKind::Class:
    case ASTKind::Enum:
    case ASTKind::Import:
    case ASTKind::ReExport:
    case ASTKind::TypeAlias:
    case ASTKind::TraitDecl:
    case ASTKind::ExternFuncDecl:
      return; // declarations: lowered when something uses them
    default:
      fail(stmt->getSpan(), "this kind of statement is not lowered yet");
    }
  }

  /// The condition of a loop, which runs on every pass: whatever lowering it needs beside the
  /// value (the locals of a `match`, a suspension for an `await`) runs with it.
  auto lowerLoopCondition(const Expression* condition) -> ExprId {
    llvm::SMRange const span = condition->getSpan();
    LocalId const result = newLocal(boolType(), span, "condition");
    BlockId const block =
        inNewBlock([&] { initLocal(result, lowerExpr(condition), span); });
    return makeExpr(boolType(), span, BlockExpr{.block = block, .tail = readLocal(result, span)});
  }

  /// Where the variable \p symbol lives, declaring it in the current block when it is a local.
  auto declareVariable(Value* symbol, llvm::SMRange span) -> Place {
    if (symbol == nullptr) {
      fail(span, "a variable without a symbol");
    }
    Type* const type = valueType(symbol->getType());
    // A generic lambda's variable holds its environment, whatever it is called with.
    bool const genericLambda = symbol->getOriginLambdaExpr() != nullptr &&
                               isGeneric(symbol->getOriginLambdaExpr());
    if (type == nullptr || (mentionsTypeParameter(type) && !genericLambda)) {
      fail(span, "variable '{}' has no concrete type", symbol->getName());
    }
    if (ctx().isTopLevel && ctx().block == fn().entryBlock && isModuleVariable(symbol)) {
      return Place{.kind = PlaceKind::Global, .global = globalFor(symbol, span), .type = type};
    }
    LocalId const id = fn().addLocal(Local{
        .name = symbol->getName(),
        .type = type,
        .span = span,
        .isMutable = symbol->getMutability(),
        .isBoxed = symbol->needsSharedBox(),
        .isClosurePair = type->is(BaseType::TY_FUNCTION),
    });
    fn().blocks[ctx().block].declaredLocals.push_back(id);
    ctx().locals[symbol] = id;
    if (symbol->needsSharedBox()) {
      emit(span, BoxStmt{id});
    }
    return localPlace(id, type);
  }

  auto lowerVarDecl(const VarDecl* node) -> void {
    auto names = node->getVarLiterals();
    if (names.size() > 1U) {
      // `let (a, b) = value`
      ExprId const tuple = lowerExpr(node->getValue());
      Type* const tupleType = typeOfExpr(tuple);
      if (!tupleType->is(BaseType::TY_TUPLE)) {
        fail(node->getSpan(), "destructuring a {} is not lowered yet", tupleType->toString());
      }
      LocalId const held = newLocal(tupleType, node->getSpan(), "tuple");
      initLocal(held, tuple, node->getSpan());
      const auto& symbols = node->getResolvedSymbols();
      for (std::uint32_t i = 0; i < names.size(); ++i) {
        if (i >= symbols.size() || symbols[i] == nullptr) {
          continue; // `_`
        }
        Place const target = declareVariable(symbols[i], names[i]->getSpan());
        ExprId const element =
            makeExpr(tupleType->getFields()[i]->type, names[i]->getSpan(),
                     TupleGet{.tuple = readLocal(held, node->getSpan()), .index = i});
        emit(names[i]->getSpan(),
             AssignStmt{.target = target,
                        .value = convert(element, target.type, names[i]->getSpan()),
                        .isInit = true});
      }
      return;
    }
    // The value is lowered before the variable exists: `let x = x + 1` reads the outer `x`.
    ExprId value = INVALID_ID;
    if (node->getValue() != nullptr) {
      value = lowerExpr(node->getValue());
    }
    Place const target = declareVariable(node->getResolvedSymbol(), node->getSpan());
    if (value != INVALID_ID) {
      ExprId converted = convert(value, target.type, node->getSpan());
      if (target.kind == PlaceKind::Local) {
        converted = rememberByte(target.local, converted, node->getSpan());
      }
      if (target.kind == PlaceKind::Local && isClassReference(target.type)) {
        Local& local = fn().locals[target.local];
        local.isNonNull = !local.isMutable && isCertainlyObject(converted);
      }
      emit(node->getSpan(), AssignStmt{.target = target, .value = converted, .isInit = true});
    }
  }

  auto lowerIf(const If* node) -> void { lowerIfFrom(node, 0U); }

  /// The branches of \p node from \p index on, into the current block. A branch whose condition
  /// is known while compiling is taken or dropped here: what is dropped is not lowered at all.
  auto lowerIfFrom(const If* node, std::size_t index) -> void {
    auto conds = node->getConds();
    auto blocks = node->getBlocks();
    if (index >= conds.size()) {
      return;
    }
    if (llvm::isa<Else>(conds[index])) {
      emitBlock(lowerBlock(blocks[index]), blocks[index]->getSpan());
      return;
    }
    ExprId const cond = lowerExpr(conds[index]);
    if (auto known = constantCondition(cond)) {
      if (*known) {
        emitBlock(lowerBlock(blocks[index]), blocks[index]->getSpan());
      } else {
        lowerIfFrom(node, index + 1U);
      }
      return;
    }
    BlockId const thenBlock = lowerBlock(blocks[index]);
    BlockId elseBlock = INVALID_ID;
    if (index + 1U < conds.size()) {
      elseBlock = inNewBlock([&] { lowerIfFrom(node, index + 1U); });
    }
    emit(conds[index]->getSpan(),
         IfStmt{.cond = cond, .thenBlock = thenBlock, .elseBlock = elseBlock});
  }

  // ── Places and assignment ──────────────────────────────────────────────────

  auto symbolLocal(const Value* symbol) -> std::optional<LocalId> {
    for (const Value* at = symbol; at != nullptr; at = at->getClosureSlotOuter()) {
      if (auto it = ctx().locals.find(at); it != ctx().locals.end()) {
        return it->second;
      }
    }
    return std::nullopt;
  }

  auto lowerPlace(const Expression* target) -> Place {
    if (auto* name = llvm::dyn_cast<Literal>(target)) {
      Value* const symbol = name->getResolvedSymbol();
      if (symbol == nullptr) {
        fail(target->getSpan(), "'{}' resolved to no symbol", name->getValue());
      }
      if (auto local = symbolLocal(symbol)) {
        return localPlace(*local, fn().locals[*local].type);
      }
      GlobalId const global = globalFor(symbol->getCaptureOrigin(), target->getSpan());
      return Place{.kind = PlaceKind::Global, .global = global, .type = program.globals[global].type};
    }
    if (auto* dot = llvm::dyn_cast<DotOp>(target)) {
      auto* member = llvm::dyn_cast<Literal>(dot->getRight());
      if (member == nullptr) {
        fail(target->getSpan(), "this assignment target is not lowered yet");
      }
      if (Value* symbol = member->getResolvedSymbol();
          symbol != nullptr && isStaticOrModuleVariable(dot, symbol)) {
        GlobalId const global = globalFor(symbol, target->getSpan());
        return Place{
            .kind = PlaceKind::Global, .global = global, .type = program.globals[global].type};
      }
      ExprId const object = lowerExpr(dot->getLeft());
      Type* const cls = TypeUtils::pointeeOrSelf(typeOfExpr(object));
      if (cls == nullptr || !cls->is(BaseType::TY_CLASS)) {
        fail(target->getSpan(), "assigning to a member of {} is not lowered yet",
             typeOfExpr(object)->toString());
      }
      std::uint32_t const index = fieldIndex(cls, member->getValue(), target->getSpan());
      return Place{.kind = PlaceKind::Field,
                   .base = object,
                   .fieldIndex = index,
                   .type = valueType(cls->getFields()[index]->type)};
    }
    if (auto* unary = llvm::dyn_cast<lesma::UnaryOp>(target);
        unary != nullptr && unary->getOperator() == TokenType::STAR) {
      ExprId const pointer = lowerExpr(unary->getExpression());
      Type* const pointee = typeOfExpr(pointer)->getElementType();
      if (pointee == nullptr) {
        fail(target->getSpan(), "storing through a {}", typeOfExpr(pointer)->toString());
      }
      return Place{.kind = PlaceKind::Deref, .base = pointer, .type = valueType(pointee)};
    }
    fail(target->getSpan(), "this assignment target is not lowered yet");
  }

  /// `m.x` or `C.x`: a module's variable or a class's static field, not a field of a value.
  static auto isStaticOrModuleVariable(const DotOp* dot, const Value* member) -> bool {
    auto* left = llvm::dyn_cast<Literal>(dot->getLeft());
    const Value* const leftSymbol = left != nullptr ? left->getResolvedSymbol() : nullptr;
    if (leftSymbol != nullptr && (leftSymbol->getCategory() == ValueCategory::MODULE_SYMBOL ||
                                  leftSymbol->getCategory() == ValueCategory::TYPE_SYMBOL)) {
      return member->getDeclarationKind() == ValueDeclarationKind::VARIABLE ||
             member->getDeclarationKind() == ValueDeclarationKind::PROPERTY;
    }
    return false;
  }

  auto readPlace(const Place& place, llvm::SMRange span) -> ExprId {
    switch (place.kind) {
    case PlaceKind::Local:
      return makeExpr(place.type, span, LocalRef{place.local});
    case PlaceKind::Global:
      return makeExpr(place.type, span, GlobalRef{place.global});
    case PlaceKind::Field:
      return makeExpr(place.type, span,
                      FieldGet{.object = place.base, .fieldIndex = place.fieldIndex});
    case PlaceKind::Deref:
      return makeExpr(place.type, span, Deref{place.base});
    }
    fail(span, "an unknown kind of place");
  }

  static auto compoundOperator(TokenType op) -> std::optional<TokenType> {
    switch (op) {
    case TokenType::PLUS_EQUAL:
      return TokenType::PLUS;
    case TokenType::MINUS_EQUAL:
      return TokenType::MINUS;
    case TokenType::STAR_EQUAL:
      return TokenType::STAR;
    case TokenType::SLASH_EQUAL:
      return TokenType::SLASH;
    case TokenType::MOD_EQUAL:
      return TokenType::MOD;
    case TokenType::POWER_EQUAL:
      return TokenType::POWER;
    case TokenType::XOR_EQUAL:
      return TokenType::XOR;
    case TokenType::AMPERSAND_EQUAL:
      return TokenType::AMPERSAND;
    case TokenType::PIPE_EQUAL:
      return TokenType::PIPE;
    case TokenType::SHIFT_LEFT_EQUAL:
      return TokenType::SHIFT_LEFT;
    case TokenType::SHIFT_RIGHT_EQUAL:
      return TokenType::SHIFT_RIGHT;
    default:
      return std::nullopt;
    }
  }

  auto lowerAssignment(const Assignment* node) -> void {
    llvm::SMRange const span = node->getSpan();
    if (!node->assignsSeveral()) {
      assignTo(node, node->getLeftHandSide(), [&] { return lowerExpr(node->getRightHandSide()); });
      return;
    }
    // `a, b = b, a`: every value is evaluated before any target is assigned.
    emitBlock(inNewBlock([&] {
                ExprId const values = lowerExpr(node->getRightHandSide());
                Type* const tuple = typeOfExpr(values);
                std::vector<Expression*> const targets = node->getTargets();
                if (!tuple->is(BaseType::TY_TUPLE) || tuple->getFields().size() != targets.size()) {
                  fail(span, "{} targets assigned from a {}", targets.size(), tuple->toString());
                }
                LocalId const held = newLocal(tuple, span, "values");
                initLocal(held, values, span);
                for (std::uint32_t i = 0; i < targets.size(); ++i) {
                  assignTo(node, targets[i], [&] {
                    return makeExpr(tuple->getFields()[i]->type, span,
                                    TupleGet{.tuple = readLocal(held, span), .index = i});
                  });
                }
              }),
              span);
  }

  /// `target op value` for the assignment \p node, one of whose targets \p target is;
  /// \p makeValue lowers the value where the source evaluates it (after the target's own parts).
  template <typename MakeValue>
  auto assignTo(const Assignment* node, const Expression* target, MakeValue&& makeValue) -> void {
    llvm::SMRange const span = node->getSpan();
    bool const compound = node->getOperator() != TokenType::EQUAL;
    // `target op= value` reads the target, then stores into it: what the target is found
    // through (an object, an index) is evaluated once and held for both.
    auto held = [&](ExprId part, const char* purpose) -> LocalId {
      LocalId const local = newLocal(typeOfExpr(part), span, purpose);
      initLocal(local, part, span);
      return local;
    };
    if (auto* subscript = llvm::dyn_cast<SubscriptOp>(target);
        subscript != nullptr && isString(checkedType(subscript->getLeft()))) {
      emitBlock(inNewBlock([&] { assignByte(node, subscript, makeValue); }), span);
      return;
    }
    if (auto* subscript = llvm::dyn_cast<SubscriptOp>(target)) {
      emitBlock(inNewBlock([&] {
                  ExprId base = lowerExpr(subscript->getLeft());
                  ExprId index = lowerExpr(subscript->getIndex());
                  ExprId value = INVALID_ID;
                  if (compound) {
                    LocalId const heldBase = held(base, "base");
                    LocalId const heldIndex = held(index, "index");
                    base = readLocal(heldBase, span);
                    index = readLocal(heldIndex, span);
                    ExprId const assigned = makeValue();
                    value = combineForAssignment(
                        node,
                        lowerSubscriptRead(subscript, readLocal(heldBase, span),
                                           readLocal(heldIndex, span)),
                        assigned);
                  } else {
                    value = makeValue();
                  }
                  Type* const baseType = typeOfExpr(base);
                  if (baseType->is(BaseType::TY_ARRAY)) {
                    emit(span,
                         ExprStmt{.value = makeExpr(
                                      voidType(), span,
                                      CallIntrinsic{.id = IntrinsicId::BufferSet,
                                                    .typeArgs = {baseType->getElementType()},
                                                    .args = {base, index,
                                                             convert(value,
                                                                     baseType->getElementType(),
                                                                     span)}})});
                  } else if (Value* setter = subscript->getSetterMethod()) {
                    emit(span,
                         ExprStmt{.value = checkIfThrows(
                                      setter, callMethod(setter, base, {index, value}, {}, span),
                                      span)});
                  } else {
                    // The prelude's collections, whose `[]=` the typechecker knows without
                    // looking it up.
                    emit(span,
                         ExprStmt{.value = callNamedMethod(
                                      base, std::string{OperatorUtils::SUBSCRIPT_SET_NAME},
                                      {index, value}, span)});
                  }
                }),
                span);
      return;
    }
    if (auto* dot = llvm::dyn_cast<DotOp>(target); dot != nullptr && readsUnion(dot->getLeft())) {
      assignUnionField(node, dot, makeValue());
      return;
    }
    Place place = lowerPlace(target);
    if (!compound) {
      ExprId const value = makeValue();
      emit(span, AssignStmt{.target = place, .value = convert(value, place.type, span)});
      return;
    }
    emitBlock(inNewBlock([&] {
                std::optional<LocalId> base;
                if (place.base != INVALID_ID) {
                  base = held(place.base, "base");
                }
                // The place again, through the object held once: each read is an expression.
                auto at = [&] {
                  Place again = place;
                  if (base) {
                    again.base = readLocal(*base, span);
                  }
                  return again;
                };
                if (appendsToString(node, place.type)) {
                  appendToString(node, at, makeValue(), target->getSpan());
                  return;
                }
                ExprId const value =
                    combineForAssignment(node, readPlace(at(), target->getSpan()), makeValue());
                emit(span, AssignStmt{.target = at(), .value = convert(value, place.type, span)});
              }),
              span);
  }

  static auto isString(Type* type) -> bool {
    return isClassReference(type) && TypeUtils::classPointeeOrSelf(type)->isBuiltinStringClass();
  }

  /// `text[index] = value` for a string: a store into the place that holds it, as `+=` is. The
  /// byte is written where it is when that place is all that holds the string; else the place
  /// gets a string with the other byte, so nothing else that holds this one (another variable, a
  /// literal) changes.
  template <typename MakeValue>
  auto assignByte(const Assignment* node, const SubscriptOp* target, MakeValue&& makeValue)
      -> void {
    llvm::SMRange const span = node->getSpan();
    const Expression* const holder = target->getLeft();
    Type* const strType = checkedType(holder);
    auto held = [&](ExprId part, const char* purpose) -> LocalId {
      LocalId const local = newLocal(typeOfExpr(part), span, purpose);
      initLocal(local, part, span);
      return local;
    };
    // The byte's index and value, once the string's own place is found.
    LocalId index = INVALID_ID;
    LocalId value = INVALID_ID;
    auto evaluateOperands = [&](auto&& readText) {
      index = held(convert(lowerExpr(target->getIndex()), intType(), span), "index");
      ExprId assigned = INVALID_ID;
      if (node->getOperator() == TokenType::EQUAL) {
        assigned = makeValue();
      } else {
        ExprId const operand = makeValue();
        assigned = combineForAssignment(
            node, lowerSubscriptRead(target, readText(), readLocal(index, span)), operand);
      }
      value = held(convert(assigned, strType, span), "byte");
    };
    auto withByte = [&](ExprId text) {
      return callNamedMethod(text, "__withByte", {readLocal(index, span), readLocal(value, span)},
                             span);
    };
    if (auto* outer = llvm::dyn_cast<SubscriptOp>(holder)) {
      // An element of a collection: read, changed, stored again.
      LocalId const collection = held(lowerExpr(outer->getLeft()), "base");
      LocalId const position = held(lowerExpr(outer->getIndex()), "position");
      auto readText = [&] {
        return lowerSubscriptRead(outer, readLocal(collection, span), readLocal(position, span));
      };
      evaluateOperands(readText);
      emit(span,
           ExprStmt{.value = callNamedMethod(
                        readLocal(collection, span), std::string{OperatorUtils::SUBSCRIPT_SET_NAME},
                        {readLocal(position, span), withByte(readText())}, span)});
      return;
    }
    auto* const dot = llvm::dyn_cast<DotOp>(holder);
    bool const isPlace =
        llvm::isa<Literal>(holder) ||
        (dot != nullptr && llvm::isa<Literal>(dot->getRight()) && !readsUnion(dot->getLeft()));
    if (!isPlace) {
      // A string nothing holds (a call's result): only the index is checked.
      LocalId const text = held(lowerExpr(holder), "text");
      evaluateOperands([&] { return readLocal(text, span); });
      emit(span, ExprStmt{.value = withByte(readLocal(text, span))});
      return;
    }
    Place const place = lowerPlace(holder);
    std::optional<LocalId> object;
    if (place.base != INVALID_ID) {
      object = held(place.base, "base");
    }
    auto at = [&] {
      Place again = place;
      if (object) {
        again.base = readLocal(*object, span);
      }
      return again;
    };
    auto readText = [&] { return narrow(readPlace(at(), span), strType, span); };
    evaluateOperands(readText);
    BlockId const changed = inNewBlock([&] {
      emit(span, ExprStmt{.value = callNamedMethod(
                              readText(), std::string{OperatorUtils::SUBSCRIPT_SET_NAME},
                              {readLocal(index, span), readLocal(value, span)}, span)});
    });
    BlockId const copied = inNewBlock([&] {
      emit(span,
           AssignStmt{.target = at(), .value = convert(withByte(readText()), place.type, span)});
    });
    emit(span, IfStmt{.cond = makeExpr(
                          boolType(), span,
                          CallIntrinsic{.id = IntrinsicId::StrIsUnique, .args = {readText()}}),
                      .thenBlock = changed,
                      .elseBlock = copied});
  }

  /// Whether \p expr is a `var` that holds a string.
  auto isStringVariable(const Expression* expr) -> bool {
    const auto* name = llvm::dyn_cast<Literal>(expr);
    Value* const symbol = name != nullptr ? name->getResolvedSymbol() : nullptr;
    return symbol != nullptr && symbol->getCaptureOrigin()->getMutability() &&
           symbol->getCaptureOrigin()->getDeclarationKind() == ValueDeclarationKind::VARIABLE &&
           symbol->getType() != nullptr && isString(valueType(symbol->getType()));
  }

  /// `text.cstr()` for a variable: C may write through the pointer (`qsort` on a string's
  /// bytes), so the variable first gets a string nothing else holds.
  auto bytesOfVariable(const Expression* variable, const FuncCall* call, llvm::SMRange span)
      -> ExprId {
    Place const place = lowerPlace(variable);
    BlockId const own = inNewBlock([&] {
      BlockId const copied = inNewBlock([&] {
        emit(span,
             AssignStmt{.target = place,
                        .value = callNamedMethod(readPlace(place, span), "__copied", {}, span)});
      });
      emit(span,
           IfStmt{.cond = makeExpr(boolType(), span,
                                   UnaryOp{.op = UnaryOpKind::Not,
                                           .operand = makeExpr(
                                               boolType(), span,
                                               CallIntrinsic{.id = IntrinsicId::StrIsUnique,
                                                             .args = {readPlace(place, span)}})}),
                  .thenBlock = copied});
    });
    ExprId const bytes =
        callMethod(call->getResolvedSymbol(), readPlace(place, span), {}, {}, span);
    return makeExpr(typeOfExpr(bytes), span, BlockExpr{.block = own, .tail = bytes});
  }

  // ── Bytes ──────────────────────────────────────────────────────────────────
  // `s[i]`, `chr(b)` and `for c in s` give one-byte strings. Code that looks at text a byte at a
  // time asks one question of each (`c == "x"`, `c.isDigit()`, `c >= "a"`), which is answered
  // from the byte: no string is read, and one nothing else uses is never named.

  /// The byte of the string \p value (an `int`) when lowering knows it to be a one-byte string.
  auto byteOf(ExprId value) -> std::optional<ExprId> {
    const Expr& expr = fn().exprs[value];
    llvm::SMRange const span = expr.span;
    if (const auto* literal = std::get_if<ConstStr>(&expr.payload)) {
      if (literal->value.size() != 1U) {
        return std::nullopt;
      }
      return makeExpr(intType(), span, ConstInt{static_cast<unsigned char>(literal->value[0])});
    }
    if (const auto* intrinsic = std::get_if<CallIntrinsic>(&expr.payload);
        intrinsic != nullptr && intrinsic->id == IntrinsicId::StrOfByte) {
      return intrinsic->args[0];
    }
    if (const auto* local = std::get_if<LocalRef>(&expr.payload)) {
      if (auto known = ctx().bytes.find(local->id); known != ctx().bytes.end()) {
        return readLocal(known->second, span);
      }
    }
    return std::nullopt;
  }

  /// \p value, about to be the only value the local \p id ever has: when it is a one-byte
  /// string, its byte gets a local of its own, which reads of \p id then use.
  auto rememberByte(LocalId id, ExprId value, llvm::SMRange span) -> ExprId {
    const Local& local = fn().locals[id];
    const auto* made = std::get_if<CallIntrinsic>(&fn().exprs[value].payload);
    if (local.isMutable || local.isBoxed || made == nullptr || made->id != IntrinsicId::StrOfByte) {
      return value;
    }
    Type* const type = typeOfExpr(value);
    ExprId const byte = made->args[0];
    LocalId const known = newLocal(intType(), span, "byte");
    initLocal(known, byte, span);
    ctx().bytes[id] = known;
    return stringOfByte(readLocal(known, span), type, span);
  }

  auto stringOfByte(ExprId byte, Type* strType, llvm::SMRange span) -> ExprId {
    return makeExpr(strType, span, CallIntrinsic{.id = IntrinsicId::StrOfByte, .args = {byte}});
  }

  /// `left op right` for two strings when it needs no call: both are one byte, or one side of an
  /// `==` is a literal.
  auto compareBytes(BinOpKind op, ExprId left, ExprId right, llvm::SMRange span)
      -> std::optional<ExprId> {
    if (!isString(typeOfExpr(left)) || !isString(typeOfExpr(right))) {
      return std::nullopt;
    }
    auto leftByte = byteOf(left);
    auto rightByte = leftByte ? byteOf(right) : std::nullopt;
    if (leftByte && rightByte) {
      return makeExpr(boolType(), span, BinOp{.op = op, .lhs = *leftByte, .rhs = *rightByte});
    }
    if (op != BinOpKind::Eq && op != BinOpKind::Ne) {
      return std::nullopt;
    }
    const auto* literal = std::get_if<ConstStr>(&fn().exprs[right].payload);
    ExprId text = left;
    if (literal == nullptr) {
      literal = std::get_if<ConstStr>(&fn().exprs[left].payload);
      text = right;
    }
    if (literal == nullptr) {
      return std::nullopt;
    }
    std::string const bytes = literal->value;
    ExprId const equal = makeExpr(
        boolType(), span,
        CallIntrinsic{
            .id = IntrinsicId::StrEqualsBytes,
            .args = {text, makeExpr(types.primitive(BaseType::TY_STRING), span, ConstCstr{bytes}),
                     makeExpr(intType(), span, ConstInt{bytes.size()})}});
    return op == BinOpKind::Eq
               ? equal
               : makeExpr(boolType(), span, UnaryOp{.op = UnaryOpKind::Not, .operand = equal});
  }

  /// The call of the string method \p name on \p receiver, a one-byte string, when its byte
  /// answers it.
  auto byteMethod(ExprId receiver, const std::string& name, const FuncCall* call,
                  llvm::SMRange span) -> std::optional<ExprId> {
    if (!isString(typeOfExpr(receiver)) || !call->getArguments().empty()) {
      return std::nullopt;
    }
    std::optional<ByteClass> const which = name == "isDigit"   ? std::optional(ByteClass::Digit)
                                           : name == "isAlpha" ? std::optional(ByteClass::Alpha)
                                           : name == "isAlnum" ? std::optional(ByteClass::Alnum)
                                           : name == "isSpace" ? std::optional(ByteClass::Space)
                                                               : std::nullopt;
    auto const byte = which ? byteOf(receiver) : std::nullopt;
    if (!byte) {
      return std::nullopt;
    }
    return makeExpr(
        boolType(), span,
        CallIntrinsic{.id = IntrinsicId::ByteIs,
                      .args = {*byte, makeExpr(intType(), span,
                                               ConstInt{static_cast<std::uint64_t>(*which)})}});
  }

  /// Whether \p type is what `s.bytes()` returns.
  static auto isBytesOfString(Type* type) -> bool {
    Type* const cls = isClassReference(type) ? TypeUtils::classPointeeOrSelf(type) : nullptr;
    return cls != nullptr && cls->toString() == "str_bytes" &&
           Stdlib::isPrelude(cls->getDeclarationFilePath());
  }

  /// `for c in text`, or `for b in text.bytes()` (\p asBytes): counted over the bytes of the
  /// string, held while the loop runs.
  auto lowerStringLoop(const ForIn* node, LocalId text, Value* loopSymbol, bool asBytes) -> void {
    llvm::SMRange const span = node->getSpan();
    Type* const strType = fn().locals[text].type;
    Type* const cls = TypeUtils::pointeeOrSelf(strType);
    auto field = [&](const char* name) {
      std::uint32_t const at = fieldIndex(cls, name, span);
      return makeExpr(cls->getFields()[at]->type, span,
                      FieldGet{.object = readLocal(text, span), .fieldIndex = at});
    };
    LocalId const length = newLocal(intType(), span, "length");
    initLocal(length, field("length"), span);
    LocalId const index = newLocal(intType(), span, "index");
    initLocal(index, makeExpr(intType(), span, ConstInt{0}), span);
    ExprId const more = makeExpr(
        boolType(), span,
        BinOp{.op = BinOpKind::Lt, .lhs = readLocal(index, span), .rhs = readLocal(length, span)});
    BlockId const body = inNewBlock([&] {
      ExprId const byte =
          makeExpr(types.integer(8, false), span,
                   CallIntrinsic{.id = IntrinsicId::CstrByteAt,
                                 .args = {field("storage"), readLocal(index, span)}});
      LocalId const item = newLocal(intType(), span, "item");
      initLocal(item, convert(byte, intType(), span), span);
      // The index moves on before the body, so `continue` cannot skip it.
      emit(span,
           AssignStmt{.target = localPlace(index, intType()),
                      .value = makeExpr(intType(), span,
                                        BinOp{.op = BinOpKind::Add,
                                              .lhs = readLocal(index, span),
                                              .rhs = makeExpr(intType(), span, ConstInt{1})})});
      Place const target = declareVariable(loopSymbol, node->getIdentifier()->getSpan());
      ExprId element = asBytes ? readLocal(item, span)
                               : stringOfByte(readLocal(item, span), strType, span);
      if (!asBytes && target.kind == PlaceKind::Local) {
        element = rememberByte(target.local, element, span);
      }
      emit(span, AssignStmt{.target = target,
                            .value = convert(element, target.type, span),
                            .isInit = true});
      lowerStatements(node->getBlock(), /*isLoopBody=*/true);
    });
    emit(span, WhileStmt{.cond = more, .body = body});
  }

  /// Whether \p node is `s += t` on a `str` place of type \p placeType.
  static auto appendsToString(const Assignment* node, Type* placeType) -> bool {
    Value* const method = node->getOperatorMethod();
    Type* const owner = method != nullptr ? method->getMemberDeclaredInClass() : nullptr;
    return node->getOperator() == TokenType::PLUS_EQUAL && owner != nullptr &&
           TypeUtils::classPointeeOrSelf(owner)->isBuiltinStringClass() &&
           TypeUtils::classPointeeOrSelf(placeType)->isBuiltinStringClass();
  }

  /// `s += t` on the place \p at gives: \p appended goes onto the string where it is when the
  /// place holds the only reference to it (nobody else can see it change), else the place gets
  /// `s + t`, as for any other operator. So a string built piece by piece costs linear time in
  /// every build and on every target. The value is evaluated before the string is read: holding
  /// the string across it would count a second reference.
  template <typename PlaceAgain>
  auto appendToString(const Assignment* node, PlaceAgain&& at, ExprId appended,
                      llvm::SMRange targetSpan) -> void {
    llvm::SMRange const span = node->getSpan();
    Type* const strType = at().type;
    std::function<ExprId()> readValue;
    ExprId inPlace = 0;
    const auto* literal = std::get_if<ConstStr>(&fn().exprs[appended].payload);
    if (literal != nullptr && !backend::targetTriple().isWasm()) {
      // A literal's bytes are appended as they are: it only becomes a `str` when `s` is copied.
      std::string const bytes = literal->value;
      Type* const literalType = typeOfExpr(appended);
      inPlace = makeExpr(
          boolType(), span,
          CallIntrinsic{.id = IntrinsicId::StrAppendBytes,
                        .args = {readPlace(at(), targetSpan),
                                 makeExpr(types.primitive(BaseType::TY_STRING), span, ConstCstr{bytes}),
                                 makeExpr(intType(), span, ConstInt{bytes.size()})}});
      readValue = [=, this] { return makeExpr(literalType, span, ConstStr{bytes}); };
    } else if (auto const byte = byteOf(appended)) {
      LocalId const value = newLocal(intType(), span, "appended");
      initLocal(value, *byte, span);
      inPlace = makeExpr(boolType(), span,
                         CallIntrinsic{.id = IntrinsicId::StrAppendByte,
                                       .args = {readPlace(at(), targetSpan),
                                                readLocal(value, span)}});
      readValue = [=, this] { return stringOfByte(readLocal(value, span), strType, span); };
    } else {
      LocalId const value = newLocal(strType, span, "appended");
      initLocal(value, convert(appended, strType, span), span);
      inPlace = makeExpr(boolType(), span,
                         CallIntrinsic{.id = IntrinsicId::StrAppendInPlace,
                                       .args = {readPlace(at(), targetSpan),
                                                readLocal(value, span)}});
      readValue = [=, this] { return readLocal(value, span); };
    }
    BlockId const copied = inNewBlock([&] {
      ExprId const joined =
          combineForAssignment(node, readPlace(at(), targetSpan), readValue());
      emit(span, AssignStmt{.target = at(), .value = convert(joined, strType, span)});
    });
    emit(span, IfStmt{.cond = makeExpr(boolType(), span,
                                       UnaryOp{.op = UnaryOpKind::Not, .operand = inPlace}),
                      .thenBlock = copied});
  }

  /// Whether \p expr is read as a union (not narrowed to one of its members).
  static auto readsUnion(const Expression* expr) -> bool {
    Type* const type = expr->getLspFlowSensitiveType() != nullptr ? expr->getLspFlowSensitiveType()
                                                                  : expr->getCheckedType();
    return type != nullptr && type->is(BaseType::TY_UNION);
  }

  /// `u.field = value` on a union of classes that all have the field: stored into the object
  /// it holds.
  auto assignUnionField(const Assignment* node, const DotOp* target, ExprId assigned) -> void {
    llvm::SMRange const span = node->getSpan();
    auto* member = llvm::dyn_cast<Literal>(target->getRight());
    if (member == nullptr) {
      fail(span, "this assignment target is not lowered yet");
    }
    BlockId const block = inNewBlock([&] {
      ExprId const holder = lowerExpr(target->getLeft());
      Type* const unionType = typeOfExpr(holder);
      LocalId const held = newLocal(unionType, span, "holder");
      initLocal(held, holder, span);
      LocalId const value = newLocal(typeOfExpr(assigned), span, "assigned");
      initLocal(value, assigned, span);
      SwitchStmt byMember;
      byMember.scrutinee = makeExpr(tagType(), span, UnionTag{readLocal(held, span)});
      const auto& members = unionType->getUnionMembers();
      for (std::uint32_t i = 0; i < members.size(); ++i) {
        if (!members[i]->is(BaseType::TY_CLASS)) {
          fail(span, "a field of {}, which is not a class", members[i]->toString());
        }
        BlockId const arm = inNewBlock([&] {
          std::uint32_t const index = fieldIndex(members[i], member->getValue(), span);
          Place const place{
              .kind = PlaceKind::Field,
              .base = makeExpr(members[i], span,
                               UnionExtract{.value = readLocal(held, span), .variantIndex = i}),
              .fieldIndex = index,
              .type = valueType(members[i]->getFields()[index]->type)};
          ExprId stored = readLocal(value, span);
          if (node->getOperator() != TokenType::EQUAL) {
            // The object is read again for the current value: an expression is used once.
            Place current = place;
            current.base = makeExpr(members[i], span,
                                    UnionExtract{.value = readLocal(held, span), .variantIndex = i});
            stored = combineForAssignment(node, readPlace(current, span), stored);
          }
          emit(span, AssignStmt{.target = place, .value = convert(stored, place.type, span)});
        });
        byMember.cases.push_back(SwitchCase{.tagValue = i, .body = arm});
      }
      emit(span, std::move(byMember));
    });
    emitBlock(block, span);
  }

  /// `current op= value`: the value to store.
  auto combineForAssignment(const Assignment* node, ExprId current, ExprId value) -> ExprId {
    TokenType const op = node->getOperator();
    if (op == TokenType::NULL_COALESCE_EQUAL) {
      // What is stored is the place's own type: the value it has, or the new one.
      return lowerNullCoalesce(current, [&] { return value; }, typeOfExpr(current), node->getSpan());
    }
    auto binary = compoundOperator(op);
    if (!binary) {
      fail(node->getSpan(), "this assignment operator is not lowered yet");
    }
    if (Value* method = node->getOperatorMethod()) {
      return checkIfThrows(method, callMethod(method, current, {value}, {}, node->getSpan()),
                           node->getSpan());
    }
    return lowerBuiltinBinary(*binary, current, value, typeOfExpr(current), node->getSpan());
  }

  // ── For ────────────────────────────────────────────────────────────────────

  auto checker() -> Typechecker& { return *ctx().module->checker; }

  /// The method \p name of \p receiver's type taking \p args, called on it: for the calls
  /// lowering writes itself. The typechecker resolves it, as it would a call in source.
  auto callNamedMethod(ExprId receiver, const std::string& name, Args args, llvm::SMRange span)
      -> ExprId {
    if (typeOfExpr(receiver)->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
      return callTraitMethod(receiver, name, std::move(args), span);
    }
    std::vector<Type*> argTypes;
    for (ExprId arg : args) {
      argTypes.push_back(typeOfExpr(arg));
    }
    ResolvedMethodCallInfo const resolved =
        checker().resolveMethodForLowering(typeOfExpr(receiver), name, argTypes);
    if (resolved.method == nullptr) {
      fail(span, "{} has no method '{}' for these arguments", typeOfExpr(receiver)->toString(),
           name);
    }
    return callMethod(resolved.method, receiver, std::move(args), resolved.traitBoundSubs, span);
  }

  /// The call of the prelude's `range(...)` that \p iterable is, if it is one.
  static auto preludeRangeCall(const Expression* iterable) -> const FuncCall* {
    auto* call = llvm::dyn_cast<FuncCall>(iterable);
    const Value* const callee = call != nullptr ? call->getResolvedSymbol() : nullptr;
    if (callee == nullptr || callee->getName() != "range" ||
        callee->getFunctionDeclaration() == nullptr ||
        !Stdlib::isPrelude(callee->getDeclarationFilePath()) || call->spreadsLastArgument() ||
        call->gathersVariadicArguments() || call->getArguments().empty() ||
        call->getArguments().size() > 3U) {
      return nullptr;
    }
    return call;
  }

  /// `for i in range(start, stop, step)`: the loop the prelude's range iterator would run
  /// (`range_iter.next`), counted in place instead of through an iterator object.
  auto lowerRangeLoop(const ForIn* node, const FuncCall* range, Value* loopSymbol) -> void {
    llvm::SMRange const span = node->getSpan();
    BlockId const outer = inNewBlock([&] {
      Args bounds;
      for (Expression* argument : range->getArguments()) {
        bounds.push_back(convert(lowerExpr(argument), intType(), argument->getSpan()));
      }
      auto constant = [&](std::uint64_t value) { return makeExpr(intType(), span, ConstInt{value}); };
      auto held = [&](ExprId value, const char* purpose) {
        LocalId const local = newLocal(intType(), span, purpose);
        initLocal(local, value, span);
        return local;
      };
      LocalId const current = held(bounds.size() == 1U ? constant(0) : bounds[0], "current");
      LocalId const stop = held(bounds.size() == 1U ? bounds[0] : bounds[1], "stop");
      // The direction is the step's sign: known for a step written as a number.
      std::optional<std::int64_t> knownStep = bounds.size() < 3U ? std::optional<std::int64_t>(1)
                                                                 : std::nullopt;
      if (bounds.size() == 3U) {
        if (const auto* literal = std::get_if<ConstInt>(&fn().exprs[bounds[2]].payload)) {
          knownStep = static_cast<std::int64_t>(literal->bits);
        }
      }
      LocalId const step = held(bounds.size() == 3U ? bounds[2] : constant(1), "step");
      auto compare = [&](BinOpKind op, ExprId left, ExprId right) {
        return makeExpr(boolType(), span, BinOp{.op = op, .lhs = left, .rhs = right});
      };
      auto ascending = [&] {
        return compare(BinOpKind::Lt, readLocal(current, span), readLocal(stop, span));
      };
      auto descending = [&] {
        return compare(BinOpKind::Gt, readLocal(current, span), readLocal(stop, span));
      };
      ExprId more = INVALID_ID;
      if (knownStep) {
        more = *knownStep > 0   ? ascending()
               : *knownStep < 0 ? descending()
                                : makeExpr(boolType(), span, ConstBool{false});
      } else {
        auto both = [&](ExprId sign, ExprId inside) {
          return makeExpr(boolType(), span, ShortCircuit{.isAnd = true, .lhs = sign, .rhs = inside});
        };
        more = makeExpr(
            boolType(), span,
            ShortCircuit{.isAnd = false,
                         .lhs = both(compare(BinOpKind::Gt, readLocal(step, span), constant(0)),
                                     ascending()),
                         .rhs = both(compare(BinOpKind::Lt, readLocal(step, span), constant(0)),
                                     descending())});
      }
      BlockId const body = inNewBlock([&] {
        // The count moves on before the body, so `continue` cannot skip it.
        LocalId const item = held(readLocal(current, span), "item");
        emit(span, AssignStmt{.target = localPlace(current, intType()),
                              .value = makeExpr(intType(), span,
                                                BinOp{.op = BinOpKind::Add,
                                                      .lhs = readLocal(current, span),
                                                      .rhs = readLocal(step, span)})});
        Place const target = declareVariable(loopSymbol, node->getIdentifier()->getSpan());
        emit(span, AssignStmt{.target = target,
                              .value = convert(readLocal(item, span), target.type, span),
                              .isInit = true});
        lowerStatements(node->getBlock(), /*isLoopBody=*/true);
      });
      emit(span, WhileStmt{.cond = more, .body = body});
    });
    emitBlock(outer, span);
  }

  auto lowerForIn(const ForIn* node) -> void {
    llvm::SMRange const span = node->getSpan();
    Value* const loopSymbol =
        node->getIdentifier() != nullptr ? node->getIdentifier()->getResolvedSymbol() : nullptr;
    if (loopSymbol == nullptr) {
      fail(span, "a `for` without a loop variable symbol");
    }
    if (const FuncCall* range = preludeRangeCall(node->getIterable());
        range != nullptr && !node->iteratesDictEntries() && node->getDestructure() == nullptr) {
      lowerRangeLoop(node, range, loopSymbol);
      return;
    }
    BlockId const outer = inNewBlock([&] {
      ExprId iterable = lowerExpr(node->getIterable());
      if (node->iteratesDictEntries()) {
        iterable = callNamedMethod(iterable, "items", {}, span);
      }
      Type* const iterableType = typeOfExpr(iterable);
      Type* const iterableClass = TypeUtils::pointeeOrSelf(iterableType);
      LocalId const source = newLocal(iterableType, span, "iterable");
      initLocal(source, iterable, span);

      // What the typechecker found iterable: a buffer, an `Iterable` class over one (its first
      // field), or an iterator.
      Type* const bufferType = node->getIteratedBuffer();
      if (bufferType != nullptr &&
          (mentionsTypeParameter(bufferType) ||
           (!iterableType->is(BaseType::TY_ARRAY) &&
            (!iterableClass->is(BaseType::TY_CLASS) || iterableClass->getFields().empty() ||
             !sameType(iterableClass->getFields().front()->type, bufferType))))) {
        fail(span, "the loop was checked over a {}, which {} does not hold",
             bufferType->toString(), iterableType->toString());
      }
      auto bindLoopVariable = [&](ExprId element) {
        Place const target = declareVariable(loopSymbol, node->getIdentifier()->getSpan());
        emit(span, AssignStmt{.target = target,
                              .value = convert(element, target.type, span),
                              .isInit = true});
        if (VarDecl* destructure = node->getDestructure()) {
          lowerVarDecl(destructure);
        }
      };
      if (bufferType != nullptr) {
        auto buffer = [&]() -> ExprId {
          ExprId const held = readLocal(source, span);
          return iterableType->is(BaseType::TY_ARRAY)
                     ? held
                     : makeExpr(bufferType, span, FieldGet{.object = held, .fieldIndex = 0});
        };
        LocalId const index = newLocal(intType(), span, "index");
        initLocal(index, makeExpr(intType(), span, ConstInt{0}), span);
        ExprId const length =
            makeExpr(intType(), span,
                     CallIntrinsic{.id = IntrinsicId::BufferLen,
                                   .typeArgs = {bufferType->getElementType()},
                                   .args = {buffer()}});
        ExprId const more = makeExpr(
            boolType(), span,
            BinOp{.op = BinOpKind::Lt, .lhs = readLocal(index, span), .rhs = length});
        BlockId const body = inNewBlock([&] {
          ExprId const element =
              makeExpr(bufferType->getElementType(), span,
                       CallIntrinsic{.id = IntrinsicId::BufferGetUnchecked,
                                     .typeArgs = {bufferType->getElementType()},
                                     .args = {buffer(), readLocal(index, span)}});
          // The index moves on before the body, so `continue` cannot skip it.
          LocalId const item = newLocal(bufferType->getElementType(), span, "item");
          initLocal(item, element, span);
          emit(span, AssignStmt{.target = localPlace(index, intType()),
                                .value = makeExpr(
                                    intType(), span,
                                    BinOp{.op = BinOpKind::Add,
                                          .lhs = readLocal(index, span),
                                          .rhs = makeExpr(intType(), span, ConstInt{1})})});
          bindLoopVariable(readLocal(item, span));
          lowerStatements(node->getBlock(), /*isLoopBody=*/true);
        });
        emit(span, WhileStmt{.cond = more, .body = body});
        return;
      }
      if (isString(iterableType) && node->getDestructure() == nullptr) {
        lowerStringLoop(node, source, loopSymbol, /*asBytes=*/false);
        return;
      }
      if (isBytesOfString(iterableType) && node->getDestructure() == nullptr) {
        Type* const cls = TypeUtils::classPointeeOrSelf(iterableType);
        std::uint32_t const at = fieldIndex(cls, "source", span);
        Type* const strType = cls->getFields()[at]->type;
        LocalId const text = newLocal(strType, span, "text");
        initLocal(text,
                  makeExpr(strType, span,
                           FieldGet{.object = readLocal(source, span), .fieldIndex = at}),
                  span);
        lowerStringLoop(node, text, loopSymbol, /*asBytes=*/true);
        return;
      }
      ExprId const iterator = callNamedMethod(readLocal(source, span), "iter", {}, span);
      LocalId const iteratorLocal = newLocal(typeOfExpr(iterator), span, "iterator");
      initLocal(iteratorLocal, iterator, span);
      BlockId const body = inNewBlock([&] {
        ExprId const next =
            node->awaitsNext() && fn().isCoroutine
                ? awaitOperation(readLocal(iteratorLocal, span), "next", {}, span)
                               : callNamedMethod(readLocal(iteratorLocal, span), "next", {}, span);
        Type* const nextType = typeOfExpr(next);
        LocalId const nextLocal = newLocal(nextType, span, "next");
        initLocal(nextLocal, next, span);
        BlockId const done = inNewBlock([&] { emit(span, BreakStmt{}); });
        emit(span, IfStmt{.cond = isNull(readLocal(nextLocal, span), span), .thenBlock = done});
        bindLoopVariable(narrow(readLocal(nextLocal, span), loopSymbol->getType(), span));
        lowerStatements(node->getBlock(), /*isLoopBody=*/true);
      });
      emit(span, WhileStmt{.cond = makeExpr(boolType(), span, ConstBool{true}), .body = body});
    });
    emitBlock(outer, span);
  }

  /// Whether the nullable \p value holds `null`.
  auto isNull(ExprId value, llvm::SMRange span) -> ExprId {
    Type* const type = typeOfExpr(value);
    if (!type->is(BaseType::TY_UNION)) {
      fail(span, "a null test of {}", type->toString());
    }
    const auto& members = type->getUnionMembers();
    for (std::uint32_t i = 0; i < members.size(); ++i) {
      if (members[i]->is(BaseType::TY_NULL)) {
        return makeExpr(boolType(), span,
                        BinOp{.op = BinOpKind::Eq,
                              .lhs = makeExpr(tagType(), span, UnionTag{value}),
                              .rhs = makeExpr(tagType(), span, ConstInt{i})});
      }
    }
    // A union the typechecker narrowed to its members other than `null`: never null.
    BlockId const evaluated = inNewBlock([&] { emit(span, ExprStmt{.value = value}); });
    return makeExpr(boolType(), span,
                    BlockExpr{.block = evaluated,
                              .tail = makeExpr(boolType(), span, ConstBool{false})});
  }

  // ── Expressions ────────────────────────────────────────────────────────────

  auto lowerExpr(const Expression* expr) -> ExprId {
    if (expr == nullptr) {
      fail({}, "a missing expression");
    }
    if (Type* constant = expr->getConstantIntegerType()) {
      return makeExpr(constant, expr->getSpan(),
                      ConstInt{static_cast<std::uint64_t>(expr->getConstantIntegerBits())});
    }
    ExprId value = INVALID_ID;
    switch (expr->getKind()) {
    case ASTKind::Literal:
      value = lowerLiteral(llvm::cast<Literal>(expr));
      break;
    case ASTKind::StringInterpolation:
      value = lowerInterpolation(llvm::cast<StringInterpolation>(expr));
      break;
    case ASTKind::UnaryOp:
      value = lowerUnary(llvm::cast<lesma::UnaryOp>(expr));
      break;
    case ASTKind::BinaryOp:
      value = lowerBinary(llvm::cast<BinaryOp>(expr));
      break;
    case ASTKind::SubscriptOp: {
      auto* subscript = llvm::cast<SubscriptOp>(expr);
      value = lowerSubscriptRead(subscript, lowerExpr(subscript->getLeft()),
                                 lowerExpr(subscript->getIndex()));
      break;
    }
    case ASTKind::DotOp:
      value = lowerDot(llvm::cast<DotOp>(expr));
      if (auto* call = llvm::dyn_cast<FuncCall>(llvm::cast<DotOp>(expr)->getRight())) {
        value = checkAfterCall(call, value);
      }
      break;
    case ASTKind::FuncCall:
      value =
          checkAfterCall(llvm::cast<FuncCall>(expr), lowerCall(llvm::cast<FuncCall>(expr), expr));
      break;
    case ASTKind::CallExpr: {
      auto* call = llvm::cast<CallExpr>(expr);
      value = checkAfterCall(call->getCall(), callClosure(lowerExpr(call->getCallee()),
                                                          call->getCall(), expr->getSpan()));
      break;
    }
    case ASTKind::TryExpr:
      value = lowerTry(llvm::cast<TryExpr>(expr));
      break;
    case ASTKind::LambdaExpr:
      value = lowerLambda(llvm::cast<LambdaExpr>(expr));
      break;
    case ASTKind::CastOp:
      value = lowerCast(llvm::cast<CastOp>(expr));
      break;
    case ASTKind::IsOp:
      value = lowerIs(llvm::cast<IsOp>(expr));
      break;
    case ASTKind::MatchExpr:
      value = lowerMatch(llvm::cast<MatchExpr>(expr));
      break;
    case ASTKind::BlockExpr:
      value = lowerBlockExpr(llvm::cast<lesma::BlockExpr>(expr));
      break;
    case ASTKind::ListLiteral:
      value = lowerListLiteral(llvm::cast<ListLiteral>(expr));
      break;
    case ASTKind::DictLiteral:
      value = lowerDictLiteral(llvm::cast<DictLiteral>(expr));
      break;
    case ASTKind::TupleLiteral:
      value = lowerTupleLiteral(llvm::cast<TupleLiteral>(expr));
      break;
    default:
      fail(expr->getSpan(), "this kind of expression is not lowered yet");
    }
    // `a + b` through an operator that throws.
    if (expr->usesThrowingOperator()) {
      value = checkForError(value, expr->getSpan());
    }
    // What was read (a variable's or field's own type, a callee's result) as the type the
    // typechecker gave the expression here: a union narrowed to a member, most often.
    Type* wanted = expr->getLspFlowSensitiveType();
    if (wanted == nullptr) {
      wanted = expr->getCheckedType();
    }
    if (wanted == nullptr || isVoid(wanted) || isVoid(typeOfExpr(value)) ||
        mentionsTypeParameter(wanted) || wanted->is(BaseType::TY_IMPORT)) {
      return value;
    }
    return narrow(value, wanted, expr->getSpan());
  }

  auto lowerLiteral(const Literal* node) -> ExprId {
    llvm::SMRange const span = node->getSpan();
    switch (node->getType()) {
    case TokenType::INTEGER: {
      // A literal takes the type it is used as (`area(2)` for a float, `f(5)` for a uint8).
      Type* const type = node->getFloatLiteralType() != nullptr
                             ? node->getFloatLiteralType()
                             : node->getIntegerLiteralType() != nullptr
                                   ? node->getIntegerLiteralType()
                                   : checkedType(node);
      if (type->isFloatingPoint()) {
        return makeExpr(type, span, ConstFloat{std::strtod(node->getValue().c_str(), nullptr)});
      }
      auto bits = parseLesmaIntegerLiteralBits(node->getValue());
      if (!bits) {
        fail(span, "the integer literal '{}' has no value", node->getValue());
      }
      return makeExpr(type, span, ConstInt{static_cast<std::uint64_t>(*bits)});
    }
    case TokenType::DOUBLE:
      return makeExpr(node->getFloatLiteralType() != nullptr ? node->getFloatLiteralType()
                                                             : checkedType(node),
                      span,
                      ConstFloat{std::strtod(node->getValue().c_str(), nullptr)});
    case TokenType::BOOL:
      return makeExpr(boolType(), span, ConstBool{node->getValue() == "true"});
    case TokenType::NIL:
      return makeExpr(types.primitive(BaseType::TY_NULL), span, ConstNull{});
    case TokenType::STRING: {
      Type* const type = node->getResolvedStrClassType() != nullptr
                             ? valueType(node->getResolvedStrClassType())
                             : checkedType(node);
      if (isClassReference(type)) {
        return makeExpr(type, span, ConstStr{node->getValue()});
      }
      return makeExpr(type, span, ConstCstr{node->getValue()});
    }
    case TokenType::IDENTIFIER:
      return lowerIdentifier(node);
    default:
      fail(span, "this kind of literal is not lowered yet");
    }
  }

  auto enumVariantIndex(Type* enumType, const std::string& name, llvm::SMRange span)
      -> std::uint32_t {
    const auto& variants = enumType->getEnumVariants();
    for (std::uint32_t i = 0; i < variants.size(); ++i) {
      if (variants[i]->name == name) {
        return i;
      }
    }
    fail(span, "{} has no variant '{}'", enumType->toString(), name);
  }

  auto lowerIdentifier(const Literal* node) -> ExprId {
    llvm::SMRange const span = node->getSpan();
    Value* const symbol = node->getResolvedSymbol();
    if (symbol == nullptr) {
      if (node->getValue() == "self" && ctx().self != INVALID_ID) {
        return readLocal(ctx().self, span);
      }
      fail(span, "'{}' resolved to no symbol", node->getValue());
    }
    if (auto local = symbolLocal(symbol)) {
      return readLocal(*local, span);
    }
    if (node->getValue() == "self" && ctx().self != INVALID_ID) {
      return readLocal(ctx().self, span);
    }
    Value* const origin = symbol->getCaptureOrigin();
    switch (origin->getDeclarationKind()) {
    case ValueDeclarationKind::FUNCTION:
    case ValueDeclarationKind::METHOD: {
      if (origin->isEnumVariantConstructor()) {
        break;
      }
      if (const ExternFuncDecl* external = origin->getExternDeclaration()) {
        declareExtern(origin, external);
        return makeExpr(origin->getType(), span, FuncRef{external->getName()});
      }
      if (!origin->getType()->getGenericParams().empty()) {
        fail(span, "a generic function used as a value is not lowered yet");
      }
      return makeExpr(origin->getType(), span, FuncRef{calleeFor(origin, nullptr, {}, span).name});
    }
    case ValueDeclarationKind::VARIABLE:
    case ValueDeclarationKind::PROPERTY: {
      if (origin->isLambdaSelfReference()) {
        return selfClosure(origin, span);
      }
      if (auto constant = platformConstant(origin, span)) {
        return *constant;
      }
      GlobalId const global = globalFor(origin, span);
      return makeExpr(program.globals[global].type, span, GlobalRef{global});
    }
    default:
      break;
    }
    Type* const type = checkedType(node);
    if (type->is(BaseType::TY_ENUM)) {
      return makeExpr(type, span,
                      EnumMake{.variantIndex = enumVariantIndex(type, node->getValue(), span),
                               .payloads = {}});
    }
    fail(span, "'{}' is not a value lowering knows how to read", node->getValue());
  }

  /// `platform.os`, `platform.arch`, `platform.isUnix` and `platform.pointerSize` are the
  /// target's, known while compiling: a condition on them picks its branch here (see
  /// constantCondition), so a branch may call a C function only its platform has.
  auto platformConstant(const Value* symbol, llvm::SMRange span) -> std::optional<ExprId> {
    const std::string& name = symbol->getName();
    if ((name != "os" && name != "arch" && name != "isUnix" && name != "pointerSize") ||
        symbol->getDeclarationFilePath() != platformModulePath()) {
      return std::nullopt;
    }
    const llvm::Triple& triple = backend::targetTriple();
    if (name == "isUnix") {
      return makeExpr(boolType(), span, ConstBool{triple.isOSDarwin() || triple.isOSLinux()});
    }
    if (name == "pointerSize") {
      return makeExpr(intType(), span, ConstInt{triple.isArch32Bit() ? 4U : 8U});
    }
    Type* const type = symbol->getType();
    if (type == nullptr || !type->is(BaseType::TY_ENUM)) {
      return std::nullopt;
    }
    std::string variant;
    if (name == "os") {
      variant = triple.isWasm()        ? "Wasm"
                : triple.isOSDarwin()  ? "MacOS"
                : triple.isOSWindows() ? "Windows"
                                       : "Linux";
    } else {
      variant = triple.isWasm()                            ? "Wasm32"
                : triple.getArch() == llvm::Triple::x86_64 ? "X86_64"
                                                           : "Arm64";
    }
    return makeExpr(type, span,
                    EnumMake{.variantIndex = enumVariantIndex(type, variant, span), .payloads = {}});
  }

  auto platformModulePath() -> const std::string& {
    if (platformModule.empty()) {
      platformModule = normalizeResolvedFilesystemPath(Stdlib::modulePath("platform.les"));
    }
    return platformModule;
  }
  std::string platformModule;

  /// The value of \p id when it is known while compiling: a constant, a comparison of two
  /// payload-free enum values, a negation of one of those.
  auto constantCondition(ExprId id) -> std::optional<bool> {
    const ExprPayload& payload = fn().exprs[id].payload;
    if (const auto* constant = std::get_if<ConstBool>(&payload)) {
      return constant->value;
    }
    if (const auto* unary = std::get_if<UnaryOp>(&payload);
        unary != nullptr && unary->op == UnaryOpKind::Not) {
      if (auto inner = constantCondition(unary->operand)) {
        return !*inner;
      }
    }
    return std::nullopt;
  }

  auto declareExtern(const Value* symbol, const ExternFuncDecl* decl) -> ExternId {
    if (auto it = program.externByName.find(decl->getName()); it != program.externByName.end()) {
      return it->second;
    }
    needLibrary(decl);
    return program.addExtern(ExternDecl{.name = decl->getName(),
                                        .library = decl->getLibrary(),
                                        .type = symbol->getType(),
                                        .isVarArgs = decl->getVarArgs()});
  }

  /// Records that the program may call \p decl out of the C library it names.
  auto needLibrary(const ExternFuncDecl* decl) -> void {
    if (decl->getLibrary().empty()) {
      return;
    }
    std::vector<std::string>& symbols = program.libraries[decl->getLibrary()];
    if (std::ranges::find(symbols, decl->getName()) == symbols.end()) {
      symbols.push_back(decl->getName());
    }
  }

  // ── Operators ──────────────────────────────────────────────────────────────

  auto lowerUnary(const lesma::UnaryOp* node) -> ExprId {
    llvm::SMRange const span = node->getSpan();
    if (Value* method = node->getOperatorMethod()) {
      return callMethod(method, lowerExpr(node->getExpression()), {}, {}, span);
    }
    Type* const type = checkedType(node);
    switch (node->getOperator()) {
    case TokenType::AMPERSAND: {
      Place const place = lowerPlace(node->getExpression());
      switch (place.kind) {
      case PlaceKind::Local:
        return makeExpr(type, span, AddrOfLocal{place.local});
      case PlaceKind::Global:
        return makeExpr(type, span, AddrOfGlobal{place.global});
      case PlaceKind::Field:
        return makeExpr(type, span,
                        AddrOfField{.object = place.base, .fieldIndex = place.fieldIndex});
      case PlaceKind::Deref:
        return place.base;
      }
      fail(span, "the address of this is not lowered yet");
    }
    case TokenType::STAR:
      return makeExpr(type, span, Deref{lowerExpr(node->getExpression())});
    case TokenType::MINUS:
      return makeExpr(type, span,
                      UnaryOp{.op = UnaryOpKind::Neg,
                              .operand = convert(lowerExpr(node->getExpression()), type, span)});
    case TokenType::BANG:
    case TokenType::NOT:
      return makeExpr(boolType(), span,
                      UnaryOp{.op = UnaryOpKind::Not, .operand = lowerExpr(node->getExpression())});
    case TokenType::TILDE:
      return makeExpr(type, span,
                      UnaryOp{.op = UnaryOpKind::BitNot,
                              .operand = convert(lowerExpr(node->getExpression()), type, span)});
    default:
      fail(span, "this unary operator is not lowered yet");
    }
  }

  static auto builtinOperator(TokenType token) -> std::optional<BinOpKind> {
    switch (token) {
    case TokenType::PLUS:
      return BinOpKind::Add;
    case TokenType::MINUS:
      return BinOpKind::Sub;
    case TokenType::STAR:
      return BinOpKind::Mul;
    case TokenType::SLASH:
      return BinOpKind::Div;
    case TokenType::MOD:
      return BinOpKind::Mod;
    case TokenType::POWER:
      return BinOpKind::Pow;
    case TokenType::AMPERSAND:
      return BinOpKind::BitAnd;
    case TokenType::PIPE:
      return BinOpKind::BitOr;
    case TokenType::XOR:
      return BinOpKind::BitXor;
    case TokenType::SHIFT_LEFT:
      return BinOpKind::Shl;
    case TokenType::SHIFT_RIGHT:
      return BinOpKind::Shr;
    case TokenType::EQUAL_EQUAL:
      return BinOpKind::Eq;
    case TokenType::BANG_EQUAL:
      return BinOpKind::Ne;
    case TokenType::LESS:
      return BinOpKind::Lt;
    case TokenType::LESS_EQUAL:
      return BinOpKind::Le;
    case TokenType::GREATER:
      return BinOpKind::Gt;
    case TokenType::GREATER_EQUAL:
      return BinOpKind::Ge;
    default:
      return std::nullopt;
    }
  }

  static auto isComparison(BinOpKind op) -> bool {
    return op == BinOpKind::Eq || op == BinOpKind::Ne || op == BinOpKind::Lt ||
           op == BinOpKind::Le || op == BinOpKind::Gt || op == BinOpKind::Ge;
  }

  static auto isNumeric(Type* type) -> bool {
    return type->is(BaseType::TY_INT) || type->isFloatingPoint();
  }

  /// The type both operands of a built-in operator have: the wider of two numbers.
  auto commonOperandType(Type* left, Type* right, llvm::SMRange span) -> Type* {
    if (left->isEqual(right)) {
      return left;
    }
    if (isNumeric(left) && isNumeric(right)) {
      if (left->isFloatingPoint() != right->isFloatingPoint()) {
        return left->isFloatingPoint() ? left : right;
      }
      if (left->isFloatingPoint()) {
        return TypeUtils::isLosslessNumericWidening(left, right) ? right : left;
      }
      return TypeUtils::isLosslessNumericWidening(left, right) ? right : left;
    }
    fail(span, "a built-in operator on {} and {}", left->toString(), right->toString());
  }

  /// `left op right` where the operator is the language's own; \p result is the type the
  /// typechecker gave it.
  auto lowerBuiltinBinary(TokenType token, ExprId left, ExprId right, Type* result,
                          llvm::SMRange span) -> ExprId {
    auto op = builtinOperator(token);
    if (!op) {
      fail(span, "this binary operator is not lowered yet");
    }
    Type* const leftType = typeOfExpr(left);
    Type* const rightType = typeOfExpr(right);
    auto isRaw = [](Type* type) { return type->isRawPointer() || type->is(BaseType::TY_STRING); };
    if (isComparison(*op) && isRaw(leftType) != isRaw(rightType) &&
        (leftType->is(BaseType::TY_INT) || rightType->is(BaseType::TY_INT))) {
      // A raw pointer against an address (`p == 0`).
      Type* const pointer = isRaw(leftType) ? leftType : rightType;
      auto asPointer = [&](ExprId value) {
        return isRaw(typeOfExpr(value))
                   ? value
                   : makeExpr(pointer, span, Cast{.kind = CastKind::IntToPtr, .value = value});
      };
      return makeExpr(boolType(), span,
                      BinOp{.op = *op, .lhs = asPointer(left), .rhs = asPointer(right)});
    }
    if (*op == BinOpKind::Eq || *op == BinOpKind::Ne) {
      if (!(isNumeric(leftType) && isNumeric(rightType)) && !leftType->is(BaseType::TY_BOOL) &&
          !leftType->is(BaseType::TY_STRING) && !leftType->isRawPointer()) {
        return lowerStructuralEquality(left, right, *op == BinOpKind::Ne, span);
      }
    }
    if (*op == BinOpKind::Shl || *op == BinOpKind::Shr) {
      return makeExpr(leftType, span,
                      BinOp{.op = *op, .lhs = left, .rhs = convert(right, leftType, span)});
    }
    Type* const operand = isComparison(*op) ? commonOperandType(leftType, rightType, span)
                                            : valueType(result);
    return makeExpr(isComparison(*op) ? boolType() : operand, span,
                    BinOp{.op = *op,
                          .lhs = convert(left, operand, span),
                          .rhs = convert(right, operand, span)});
  }

  /// `==` on values without an `==` method: a union against `null` is a tag test, anything else
  /// (enums, tuples, unions, objects by identity) is compared by the emitter from the type.
  auto lowerStructuralEquality(ExprId left, ExprId right, bool negate, llvm::SMRange span)
      -> ExprId {
    Type* const leftType = typeOfExpr(left);
    Type* const rightType = typeOfExpr(right);
    if (leftType->is(BaseType::TY_NULL) && rightType->is(BaseType::TY_NULL)) {
      return makeExpr(boolType(), span, ConstBool{!negate});
    }
    if (rightType->is(BaseType::TY_NULL) || leftType->is(BaseType::TY_NULL)) {
      ExprId const subject = rightType->is(BaseType::TY_NULL) ? left : right;
      ExprId test = INVALID_ID;
      if (typeOfExpr(subject)->is(BaseType::TY_UNION)) {
        test = isNull(subject, span);
      } else if (typeOfExpr(subject)->is(BaseType::TY_PTR) ||
                 typeOfExpr(subject)->is(BaseType::TY_STRING)) {
        test = makeExpr(boolType(), span,
                        BinOp{.op = BinOpKind::Eq,
                              .lhs = subject,
                              .rhs = makeExpr(typeOfExpr(subject), span, ConstNull{})});
      } else {
        // A value that cannot be null (the typechecker warns): never equal to it.
        test = makeExpr(boolType(), span, ConstBool{false});
      }
      return negate ? makeExpr(boolType(), span, UnaryOp{.op = UnaryOpKind::Not, .operand = test})
                    : test;
    }
    Type* common = leftType;
    if (!leftType->isEqual(rightType)) {
      common = convertsDirectly(leftType, rightType) || rightType->is(BaseType::TY_UNION) ||
                       rightType->is(BaseType::TY_ANY)
                   ? rightType
                   : leftType;
    }
    ExprId const equal = lowerEquals(convert(left, common, span), convert(right, common, span), span);
    if (!negate) {
      return equal;
    }
    if (const auto* known = std::get_if<ConstBool>(&fn().exprs[equal].payload)) {
      return makeExpr(boolType(), span, ConstBool{!known->value});
    }
    return makeExpr(boolType(), span, UnaryOp{.op = UnaryOpKind::Not, .operand = equal});
  }

  /// `left == right` for two values of one type, as that type defines it: numbers and raw
  /// pointers by value, an object through its class's `==` when it has one (a `str` by content)
  /// and by identity otherwise, a tuple by its elements, an enum or a union by what it holds.
  auto lowerEquals(ExprId left, ExprId right, llvm::SMRange span) -> ExprId {
    Type* const type = typeOfExpr(left);
    auto plain = [&] {
      return makeExpr(boolType(), span, BinOp{.op = BinOpKind::Eq, .lhs = left, .rhs = right});
    };
    if (isVoid(type)) {
      // There is one `void` value: both sides run, and are equal.
      BlockId const evaluated = inNewBlock([&] {
        emit(span, ExprStmt{.value = left});
        emit(span, ExprStmt{.value = right});
      });
      return makeExpr(boolType(), span,
                      BlockExpr{.block = evaluated,
                                .tail = makeExpr(boolType(), span, ConstBool{true})});
    }
    if (isNumeric(type) || type->is(BaseType::TY_BOOL) || type->is(BaseType::TY_STRING) ||
        type->is(BaseType::TY_NULL) || type->is(BaseType::TY_ARRAY) ||
        (type->is(BaseType::TY_PTR) && !isClassReference(type))) {
      return plain();
    }
    if (auto const equal = compareBytes(BinOpKind::Eq, left, right, span)) {
      return *equal;
    }
    if (isClassReference(type)) {
      ResolvedMethodCallInfo const equal = checker().resolveMethodForLowering(
          type, std::string{*OperatorUtils::getBinaryOperatorName(TokenType::EQUAL_EQUAL)}, {type});
      return equal.method != nullptr
                 ? checkIfThrows(
                       equal.method,
                       callMethod(equal.method, left, {right}, equal.traitBoundSubs, span), span)
                 : plain();
    }
    if (type->is(BaseType::TY_ENUM)) {
      // Two variants known while compiling (`platform.os == OS.Linux`): so is the answer.
      const auto* leftKnown = std::get_if<EnumMake>(&fn().exprs[left].payload);
      const auto* rightKnown = std::get_if<EnumMake>(&fn().exprs[right].payload);
      if (leftKnown != nullptr && rightKnown != nullptr && leftKnown->payloads.empty() &&
          rightKnown->payloads.empty()) {
        return makeExpr(boolType(), span,
                        ConstBool{leftKnown->variantIndex == rightKnown->variantIndex});
      }
    }
    if (!type->isOneOf({BaseType::TY_TUPLE, BaseType::TY_ENUM, BaseType::TY_UNION})) {
      fail(span, "`==` on {} is not lowered yet", type->toString());
    }
    // An aggregate: both sides are held, then compared part by part.
    LocalId const out = newLocal(boolType(), span, "equal");
    BlockId const block = inNewBlock([&] {
      LocalId const a = newLocal(type, span, "left");
      LocalId const b = newLocal(type, span, "right");
      initLocal(a, left, span);
      initLocal(b, right, span);
      auto set = [&](ExprId value) {
        emit(span, AssignStmt{.target = localPlace(out, boolType()), .value = value});
      };
      auto allOf = [&](const std::vector<ExprId>& parts) {
        ExprId all = makeExpr(boolType(), span, ConstBool{true});
        for (auto it = parts.rbegin(); it != parts.rend(); ++it) {
          all = it == parts.rbegin()
                    ? *it
                    : makeExpr(boolType(), span,
                               ShortCircuit{.isAnd = true, .lhs = *it, .rhs = all});
        }
        return all;
      };
      if (type->is(BaseType::TY_TUPLE)) {
        std::vector<ExprId> parts;
        const auto& fields = type->getFields();
        for (std::uint32_t i = 0; i < fields.size(); ++i) {
          parts.push_back(lowerEquals(
              makeExpr(fields[i]->type, span, TupleGet{.tuple = readLocal(a, span), .index = i}),
              makeExpr(fields[i]->type, span, TupleGet{.tuple = readLocal(b, span), .index = i}),
              span));
        }
        set(allOf(parts));
        return;
      }
      bool const isEnum = type->is(BaseType::TY_ENUM);
      auto tagOf = [&](LocalId local) {
        return isEnum ? makeExpr(tagType(), span, EnumTag{readLocal(local, span)})
                      : makeExpr(tagType(), span, UnionTag{readLocal(local, span)});
      };
      set(makeExpr(boolType(), span, ConstBool{false}));
      // The same variant (or member) on both sides: equal when what it holds is.
      SwitchStmt byTag;
      byTag.scrutinee = tagOf(a);
      std::size_t const count =
          isEnum ? type->getEnumVariants().size() : type->getUnionMembers().size();
      for (std::uint32_t i = 0; i < count; ++i) {
        BlockId const arm = inNewBlock([&] {
          std::vector<ExprId> parts;
          if (isEnum) {
            const auto& payloads = type->getEnumVariants()[i]->payloadTypes;
            for (std::uint32_t j = 0; j < payloads.size(); ++j) {
              auto payload = [&](LocalId local) {
                return makeExpr(payloads[j], span,
                                EnumPayload{.value = readLocal(local, span),
                                            .variantIndex = i,
                                            .fieldIndex = j});
              };
              parts.push_back(lowerEquals(payload(a), payload(b), span));
            }
          } else if (Type* member = type->getUnionMembers()[i];
                     !member->is(BaseType::TY_NULL) && !isVoid(member)) {
            auto held = [&](LocalId local) {
              return makeExpr(member, span,
                              UnionExtract{.value = readLocal(local, span), .variantIndex = i});
            };
            parts.push_back(lowerEquals(held(a), held(b), span));
          }
          set(allOf(parts));
        });
        byTag.cases.push_back(SwitchCase{.tagValue = i, .body = arm});
      }
      BlockId const sameTag = inNewBlock([&] { emit(span, std::move(byTag)); });
      emit(span, IfStmt{.cond = makeExpr(boolType(), span,
                                         BinOp{.op = BinOpKind::Eq, .lhs = tagOf(a), .rhs = tagOf(b)}),
                        .thenBlock = sameTag});
    });
    return makeExpr(boolType(), span, BlockExpr{.block = block, .tail = readLocal(out, span)});
  }

  // ── Hashes ─────────────────────────────────────────────────────────────────
  // `__hash(key)` agrees with `==` (`lowerEquals`) for every type `__hashable` says it can hash:
  // equal values have equal hashes.

  /// The `==` a class's values are compared with, or null for identity.
  auto equalsMethodOf(Type* type) -> Value* {
    return checker()
        .resolveMethodForLowering(
            type, std::string{*OperatorUtils::getBinaryOperatorName(TokenType::EQUAL_EQUAL)},
            {type})
        .method;
  }

  /// The method `@derive(Eq)` wrote to hash the fields its `==` compares, if that is the `==`
  /// \p type's values are compared with.
  auto derivedHashOf(Type* type, const Value* equals) -> Value* {
    Value* const hash =
        checker().resolveMethodForLowering(type, std::string{Parser::DERIVED_HASH_NAME}, {}).method;
    if (hash == nullptr || hash->getFunctionDeclaration() == nullptr ||
        equals->getFunctionDeclaration() == nullptr) {
      return nullptr;
    }
    // Written together, for one class: a subclass with an `==` of its own is not hashed by it.
    return hash->getFunctionDeclaration()->getSpan().Start ==
                   equals->getFunctionDeclaration()->getSpan().Start
               ? hash
               : nullptr;
  }

  auto isHashable(Type* type) -> bool {
    std::vector<Type*> within;
    return isHashable(type, within);
  }

  /// \p within are the classes whose fields are being looked at: a class that holds itself (a
  /// `Node?` field) is hashable when the rest of it is.
  auto isHashable(Type* type, std::vector<Type*>& within) -> bool {
    auto each = [&](Type* part) { return isVoid(part) || isHashable(valueType(part), within); };
    if (isNumeric(type) || type->is(BaseType::TY_BOOL) || type->is(BaseType::TY_NULL) ||
        isString(type)) {
      return true;
    }
    if (type->is(BaseType::TY_TUPLE)) {
      return std::ranges::all_of(type->getFields(), [&](const Field* f) { return each(f->type); });
    }
    if (type->is(BaseType::TY_ENUM)) {
      return std::ranges::all_of(type->getEnumVariants(), [&](const EnumVariant* variant) {
        return std::ranges::all_of(variant->payloadTypes, each);
      });
    }
    if (type->is(BaseType::TY_UNION)) {
      return std::ranges::all_of(type->getUnionMembers(), each);
    }
    if (!isClassReference(type)) {
      return false;
    }
    Value* const equals = equalsMethodOf(type);
    if (equals == nullptr) {
      return true; // compared by identity
    }
    if (derivedHashOf(type, equals) == nullptr) {
      return false; // an `==` of the program's own, which nothing hashes alike
    }
    Type* const cls = TypeUtils::pointeeOrSelf(type);
    if (std::ranges::any_of(within, [&](Type* other) { return sameType(other, cls); })) {
      return true;
    }
    within.push_back(cls);
    bool const fields =
        std::ranges::all_of(cls->getFields(), [&](const Field* f) { return each(f->type); });
    within.pop_back();
    return fields;
  }

  auto lowerHash(ExprId value, llvm::SMRange span) -> ExprId {
    Type* const type = typeOfExpr(value);
    if (isNumeric(type) || type->is(BaseType::TY_BOOL) || isString(type)) {
      return makeExpr(intType(), span, CallIntrinsic{.id = IntrinsicId::Hash, .args = {value}});
    }
    if (type->is(BaseType::TY_NULL) || isVoid(type)) {
      return makeExpr(intType(), span, ConstInt{0});
    }
    if (isClassReference(type)) {
      Value* const equals = equalsMethodOf(type);
      if (equals != nullptr) {
        return callMethod(derivedHashOf(type, equals), value, {}, {}, span);
      }
      ExprId const address =
          makeExpr(intType(), span, Cast{.kind = CastKind::PtrToInt, .value = value});
      return makeExpr(intType(), span, CallIntrinsic{.id = IntrinsicId::Hash, .args = {address}});
    }
    // An aggregate: a number for what it is (a variant, a member), then each part's hash.
    LocalId const out = newLocal(intType(), span, "hash");
    BlockId const block = inNewBlock([&] {
      LocalId const held = newLocal(type, span, "key");
      fn().locals[held].isMutable = false;
      initLocal(held, value, span);
      auto constant = [&](std::uint64_t bits) { return makeExpr(intType(), span, ConstInt{bits}); };
      auto binary = [&](BinOpKind op, ExprId left, ExprId right) {
        return makeExpr(intType(), span, BinOp{.op = op, .lhs = left, .rhs = right});
      };
      auto set = [&](ExprId hash) {
        emit(span, AssignStmt{.target = localPlace(out, intType()), .value = hash});
      };
      // hash = (hash ^ hash >> 32 ^ part) * golden ratio: the multiply carries every bit to the
      // top, where the index reads; the shift brings them down again, so order matters.
      auto mix = [&](ExprId part) {
        ExprId const folded = binary(BinOpKind::BitXor, readLocal(out, span),
                                     binary(BinOpKind::Shr, readLocal(out, span), constant(32)));
        set(binary(BinOpKind::Mul, binary(BinOpKind::BitXor, folded, part),
                   constant(0x9e3779b97f4a7c15ULL)));
      };
      if (type->is(BaseType::TY_TUPLE)) {
        set(constant(0));
        const auto& fields = type->getFields();
        for (std::uint32_t i = 0; i < fields.size(); ++i) {
          mix(lowerHash(
              makeExpr(fields[i]->type, span, TupleGet{.tuple = readLocal(held, span), .index = i}),
              span));
        }
        return;
      }
      bool const isEnum = type->is(BaseType::TY_ENUM);
      auto tag = [&] {
        return isEnum ? makeExpr(tagType(), span, EnumTag{readLocal(held, span)})
                      : makeExpr(tagType(), span, UnionTag{readLocal(held, span)});
      };
      set(binary(BinOpKind::Mul, convert(tag(), intType(), span), constant(0x9e3779b97f4a7c15ULL)));
      SwitchStmt byTag;
      byTag.scrutinee = tag();
      std::size_t const count =
          isEnum ? type->getEnumVariants().size() : type->getUnionMembers().size();
      for (std::uint32_t i = 0; i < count; ++i) {
        BlockId const arm = inNewBlock([&] {
          if (isEnum) {
            const auto& payloads = type->getEnumVariants()[i]->payloadTypes;
            for (std::uint32_t j = 0; j < payloads.size(); ++j) {
              mix(lowerHash(makeExpr(payloads[j], span,
                                     EnumPayload{.value = readLocal(held, span),
                                                 .variantIndex = i,
                                                 .fieldIndex = j}),
                            span));
            }
          } else if (Type* member = type->getUnionMembers()[i];
                     !member->is(BaseType::TY_NULL) && !isVoid(member)) {
            mix(lowerHash(makeExpr(member, span,
                                   UnionExtract{.value = readLocal(held, span), .variantIndex = i}),
                          span));
          }
        });
        byTag.cases.push_back(SwitchCase{.tagValue = i, .body = arm});
      }
      emit(span, std::move(byTag));
    });
    return makeExpr(intType(), span, BlockExpr{.block = block, .tail = readLocal(out, span)});
  }

  auto lowerBinary(const BinaryOp* node) -> ExprId {
    llvm::SMRange const span = node->getSpan();
    TokenType const token = node->getOperator();
    if (token == TokenType::NULL_COALESCE) {
      return lowerNullCoalesce(
          lowerExpr(node->getLeft()), [&] { return lowerExpr(node->getRight()); },
          checkedType(node), span);
    }
    if (token == TokenType::AND || token == TokenType::OR) {
      ExprId const left = lowerExpr(node->getLeft());
      // The right side runs only if the left one does not decide: its statements stay inside it.
      LocalId result = INVALID_ID;
      BlockId const rightBlock = inNewBlock([&] {
        ExprId const right = lowerExpr(node->getRight());
        result = newLocal(boolType(), span, "rhs");
        initLocal(result, right, span);
      });
      // The result local belongs to the enclosing block, which outlives the right side.
      auto& declared = fn().blocks[rightBlock].declaredLocals;
      declared.erase(std::remove(declared.begin(), declared.end(), result), declared.end());
      fn().blocks[ctx().block].declaredLocals.push_back(result);
      ExprId const right = makeExpr(boolType(), span,
                                    BlockExpr{.block = rightBlock, .tail = readLocal(result, span)});
      return makeExpr(boolType(), span,
                      ShortCircuit{.isAnd = token == TokenType::AND, .lhs = left, .rhs = right});
    }
    ExprId const left = lowerExpr(node->getLeft());
    ExprId const right = lowerExpr(node->getRight());
    if (Value* method = node->getOperatorMethod()) {
      if (auto const op = builtinOperator(token); op && isComparison(*op)) {
        if (auto const compared = compareBytes(*op, left, right, span)) {
          return *compared;
        }
      }
      ExprId const call = callMethod(method, left, {right}, {}, span);
      return node->isOperatorNegated()
                 ? makeExpr(boolType(), span, UnaryOp{.op = UnaryOpKind::Not, .operand = call})
                 : call;
    }
    return lowerBuiltinBinary(token, left, right, checkedType(node), span);
  }

  /// `value ?? fallback`: \p makeFallback lowers the fallback where it runs.
  template <typename Fallback>
  auto lowerNullCoalesce(ExprId value, Fallback&& makeFallback, Type* result, llvm::SMRange span)
      -> ExprId {
    result = valueType(result);
    Type* const valueTy = typeOfExpr(value);
    if (!valueTy->is(BaseType::TY_UNION)) {
      return convert(value, result, span); // never null
    }
    LocalId const out = newLocal(result, span, "coalesced");
    BlockId const block = inNewBlock([&] {
      LocalId const held = newLocal(valueTy, span, "optional");
      initLocal(held, value, span);
      BlockId const whenNull = inNewBlock([&] {
        initLocal(out, convert(makeFallback(), result, span), span);
      });
      BlockId const whenSet = inNewBlock([&] {
        // Every member but `null`: the result type holds them all.
        initLocal(out, withoutNull(readLocal(held, span), result, span), span);
      });
      emit(span, IfStmt{.cond = isNull(readLocal(held, span), span),
                        .thenBlock = whenNull,
                        .elseBlock = whenSet});
    });
    return makeExpr(result, span,
                    BlockExpr{.block = block, .tail = makeExpr(result, span, TakeLocal{out})});
  }

  /// The nullable \p value, known not to be null, as \p result.
  auto withoutNull(ExprId value, Type* result, llvm::SMRange span) -> ExprId {
    Type* const type = typeOfExpr(value);
    const auto& members = type->getUnionMembers();
    if (members.size() == 2U) {
      Type* const payload = members[0]->is(BaseType::TY_NULL) ? members[1] : members[0];
      return convert(narrow(value, payload, span), result, span);
    }
    if (!result->is(BaseType::TY_UNION)) {
      fail(span, "{} without its null as a {}", type->toString(), result->toString());
    }
    return rewrapUnion(value, result, span); // every other member is one of the result's
  }

  auto lowerSubscriptRead(const SubscriptOp* node, ExprId base, ExprId index) -> ExprId {
    llvm::SMRange const span = node->getSpan();
    Type* const baseType = typeOfExpr(base);
    if (baseType->is(BaseType::TY_TUPLE)) {
      auto* literal = llvm::dyn_cast<Literal>(node->getIndex());
      auto position = literal != nullptr ? parseLesmaIntegerLiteral(literal->getValue())
                                         : std::nullopt;
      if (!position || *position < 0 ||
          static_cast<std::size_t>(*position) >= baseType->getFields().size()) {
        fail(span, "a tuple index that is not a literal in range");
      }
      auto const at = static_cast<std::uint32_t>(*position);
      return makeExpr(baseType->getFields()[at]->type, span, TupleGet{.tuple = base, .index = at});
    }
    if (baseType->is(BaseType::TY_ARRAY)) {
      return makeExpr(baseType->getElementType(), span,
                      CallIntrinsic{.id = IntrinsicId::BufferGet,
                                    .typeArgs = {baseType->getElementType()},
                                    .args = {base, convert(index, intType(), span)}});
    }
    if (isString(baseType)) {
      return stringOfByte(
          callNamedMethod(base, "__byteAt", {convert(index, intType(), span)}, span), baseType,
          span);
    }
    if (Value* method = node->getOperatorMethod()) {
      return callMethod(method, base, {index}, {}, span);
    }
    // The prelude's collections, whose `[]` the typechecker knows without looking it up.
    return callNamedMethod(base, std::string{OperatorUtils::SUBSCRIPT_GET_NAME}, {index}, span);
  }

  // ── Calls ──────────────────────────────────────────────────────────────────

  /// A call of \p callee with \p args, each converted to its parameter's type.
  auto buildCall(const Callee& callee, Args args, llvm::SMRange span) -> ExprId {
    const auto& params = callee.signature->getFields();
    if (args.size() != params.size() && !callee.signature->isVarArgs()) {
      fail(span, "'{}' takes {} arguments, the call passes {}", callee.name, params.size(),
           args.size());
    }
    for (std::size_t i = 0; i < args.size() && i < params.size(); ++i) {
      args[i] = convert(args[i], params[i]->type, span);
    }
    Type* result = valueType(callee.signature->getReturnType());
    return makeExpr(result != nullptr ? result : voidType(), span,
                    CallDirect{.callee = callee.name,
                               .calleeType = callee.signature,
                               .args = std::move(args)});
  }

  /// A call of the method \p method on \p receiver. \p callBindings are the type arguments the
  /// call itself binds (the receiver's own are added).
  auto callMethod(Value* method, ExprId receiver, Args args, const Bindings& callBindings,
                  llvm::SMRange span) -> ExprId {
    Type* const owner = ownerOf(method, typeOfExpr(receiver), span);
    Callee const callee = calleeFor(method, owner, methodBindings(method, owner, callBindings), span);
    Args all;
    if (!method->isStaticMethod()) {
      all.push_back(receiver);
    }
    all.append(args.begin(), args.end());
    // A method of a class in a hierarchy runs whatever the object's own class declares.
    Type* const receiverClass = TypeUtils::pointeeOrSelf(typeOfExpr(receiver));
    if (owner != nullptr && receiverClass->is(BaseType::TY_CLASS) && isInHierarchy(receiverClass)) {
      const SourceModule& mod = moduleOf(templateOrSelf(receiverClass)->getDeclarationFilePath(), span);
      if (auto slot = mod.checker->vtableSlotOf(receiverClass, method)) {
        const auto& params = callee.signature->getFields();
        if (all.size() != params.size()) {
          fail(span, "'{}' takes {} arguments, the call passes {}", callee.name, params.size(),
               all.size());
        }
        for (std::size_t i = 0; i < all.size(); ++i) {
          all[i] = convert(all[i], params[i]->type, span);
        }
        ExprId const self = all.front();
        all.erase(all.begin());
        // An object the runtime made (a string) carries no vtable: the call then runs what the
        // receiver's own class declares, so that class's vtable exists.
        requireClass(receiverClass, span);
        Type* const result = valueType(callee.signature->getReturnType());
        return makeExpr(result != nullptr ? result : voidType(), span,
                        CallVirtual{.receiver = self,
                                    .vtableSlot = static_cast<std::uint32_t>(*slot),
                                    .calleeType = callee.signature,
                                    .args = std::move(all)});
      }
    }
    return buildCall(callee, std::move(all), span);
  }

  /// The type arguments of a call of \p method on the class or enum \p owner: the owner's own
  /// are its specialization's, and \p callBindings gives those the method itself declares.
  static auto methodBindings(const Value* method, Type* owner, const Bindings& callBindings)
      -> Bindings {
    Bindings bindings = specializationBindings(owner);
    const FuncDecl* const decl = method->getFunctionDeclaration();
    if (decl == nullptr) {
      return bindings;
    }
    for (const std::string& param : decl->getGenericParams()) {
      if (auto bound = callBindings.find(param); bound != callBindings.end()) {
        bindings[param] = bound->second;
      }
    }
    for (const std::string& param : decl->getErrorParams()) {
      if (auto bound = callBindings.find(param); bound != callBindings.end()) {
        bindings[param] = bound->second;
      }
    }
    return bindings;
  }

  static auto bindingsOf(const FuncCall* call) -> Bindings {
    Bindings bindings;
    for (const auto& [name, type] : call->getGenericBindingEnv()) {
      bindings[name] = type;
    }
    return bindings;
  }

  /// The arguments of \p call, with the defaults of the parameters it leaves out.
  auto lowerArguments(const FuncCall* call, Value* callee, std::size_t firstParameter) -> Args {
    Args args = lowerWrittenArguments(call);
    appendDefaults(args, callee, firstParameter, call->getSpan());
    return args;
  }

  /// The arguments \p call writes. A forwarded pack (`g(args...)`) is a tuple here, which
  /// passes its elements one by one.
  auto lowerWrittenArguments(const FuncCall* call) -> Args {
    Args args;
    for (Expression* argument : call->getArguments()) {
      args.push_back(lowerExpr(argument));
    }
    if (!call->forwardsPackValues() || args.empty()) {
      return args;
    }
    llvm::SMRange const span = call->getSpan();
    ExprId const pack = args.pop_back_val();
    Type* const tuple = typeOfExpr(pack);
    if (!tuple->is(BaseType::TY_TUPLE)) {
      fail(span, "a forwarded pack of type {}", tuple->toString());
    }
    // Held for the call: each element is read from it.
    LocalId const held = newLocal(tuple, span, "pack");
    initLocal(held, pack, span);
    const auto& fields = tuple->getFields();
    for (std::uint32_t i = 0; i < fields.size(); ++i) {
      args.push_back(makeExpr(fields[i]->type, span,
                              TupleGet{.tuple = readLocal(held, span), .index = i}));
    }
    return args;
  }

  /// Adds to \p args the defaults of the parameters of \p callee that the call left out.
  auto appendDefaults(Args& args, Value* callee, std::size_t firstParameter, llvm::SMRange span)
      -> void {
    const FuncDecl* const decl = callee != nullptr ? callee->getFunctionDeclaration() : nullptr;
    if (decl == nullptr || callee->getType() == nullptr) {
      return;
    }
    std::size_t const wanted = callee->getType()->getFields().size() - firstParameter;
    auto params = decl->getParameters();
    for (std::size_t i = args.size(); i < wanted && i < params.size(); ++i) {
      if (params[i]->defaultVal == nullptr) {
        fail(span, "no argument and no default for parameter '{}'", params[i]->name);
      }
      llvm::SaveAndRestore<llvm::SMRange> const ofCall(defaultsOfCall, span);
      args.push_back(lowerExpr(params[i]->defaultVal.get()));
    }
  }

  /// The call \p call; \p whole is the expression whose type is the call's (the call, or the
  /// `m.f()` it is the right side of).
  auto lowerCall(const FuncCall* call, const Expression* whole) -> ExprId {
    llvm::SMRange const span = call->getSpan();
    if (const IntrinsicSpec* intrinsic = lookupIntrinsic(call->getName());
        intrinsic != nullptr && (intrinsic->id == IntrinsicId::CoroBegin ||
                                 intrinsic->id == IntrinsicId::CoroAwait)) {
      return lowerCoroutineIntrinsic(call, intrinsic->id, whole);
    }
    if (const IntrinsicSpec* intrinsic = lookupIntrinsic(call->getName())) {
      llvm::SmallVector<Type*, 2> typeArgs;
      for (TypeExpr* typeArg : call->getExplicitTypeArgs()) {
        typeArgs.push_back(checkedType(typeArg));
      }
      Args args;
      for (Expression* argument : call->getArguments()) {
        args.push_back(lowerExpr(argument));
      }
      Type* result = whole->getCheckedType() != nullptr ? checkedType(whole) : voidType();
      if (intrinsic->id == IntrinsicId::Hash && args.size() == 1U) {
        return isHashable(typeOfExpr(args[0])) ? lowerHash(args[0], span)
                                               : makeExpr(intType(), span, ConstInt{0});
      }
      if (intrinsic->id == IntrinsicId::Hashable && args.size() == 1U) {
        return makeExpr(boolType(), span, ConstBool{isHashable(typeOfExpr(args[0]))});
      }
      if (intrinsic->id == IntrinsicId::Describe && args.size() == 1U) {
        return lowerDescribe(args[0], result, span);
      }
      if (intrinsic->id == IntrinsicId::CallerLocation) {
        return lowerCallerLocation(result, span);
      }
      if (intrinsic->id == IntrinsicId::StrRtIsNative) {
        // Known while compiling, like `platform.os`: the stdlib's `if __str_rt_is_native()`
        // lowers only the branch its target takes, so a WebAssembly program never names the
        // native runtime's functions (it has no such runtime to link).
        return makeExpr(boolType(), span, ConstBool{!backend::targetTriple().isWasm()});
      }
      if (intrinsic->id == IntrinsicId::ThreadSpawn) {
        program.startsThreads = true;
      }
      if (intrinsic->id == IntrinsicId::BufferPop && args.size() == 1U) {
        return lowerBufferPop(args[0], span);
      }
      if (intrinsic->id == IntrinsicId::BufferCopy && args.size() == 1U) {
        return lowerBufferCopy(args[0], span);
      }
      return makeExpr(result, span,
                      CallIntrinsic{.id = intrinsic->id,
                                    .typeArgs = std::move(typeArgs),
                                    .args = std::move(args)});
    }
    Value* const symbol = call->getResolvedSymbol();
    if (symbol == nullptr) {
      fail(span, "the call of '{}' resolved to no symbol", call->getName());
    }
    Value* const origin = symbol->getCaptureOrigin();
    if (const LambdaExpr* lambda = origin->getOriginLambdaExpr();
        lambda != nullptr && isGeneric(lambda)) {
      return callGenericLambda(lambda, readSymbol(symbol, span), call, span);
    }
    // A variable, parameter or field holding a function.
    if (call->getNarrowedCalleeType() != nullptr || symbolLocal(symbol) != std::nullopt ||
        origin->getDeclarationKind() == ValueDeclarationKind::VARIABLE ||
        origin->getDeclarationKind() == ValueDeclarationKind::PARAMETER) {
      ExprId callee = readSymbol(symbol, span);
      if (Type* narrowed = call->getNarrowedCalleeType()) {
        callee = narrow(callee, narrowed, span);
      }
      return callClosure(callee, call, span);
    }
    if (origin->isEnumVariantConstructor()) {
      return makeEnumValue(checkedType(whole), call->getName(), call, span);
    }
    if (call->getAllocatedClassMonomorph() != nullptr ||
        (origin->getCategory() == ValueCategory::TYPE_SYMBOL && origin->getType() != nullptr &&
         origin->getType()->is(BaseType::TY_CLASS))) {
      Type* const cls = call->getAllocatedClassMonomorph() != nullptr
                            ? TypeUtils::pointeeOrSelf(call->getAllocatedClassMonomorph())
                            : origin->getType();
      return constructObject(cls, call, origin, span);
    }
    if (const ExternFuncDecl* external = origin->getExternDeclaration()) {
      return callExtern(origin, external, call, span);
    }
    Args args = lowerArguments(call, origin, 0U);
    if (args.size() == 1U && Stdlib::isPrelude(origin->getDeclarationFilePath())) {
      // `chr(b)` and, for a one-byte string, `ord(c)`: the byte itself.
      if (origin->getName() == "chr" && typeOfExpr(args[0])->is(BaseType::TY_INT)) {
        return stringOfByte(makeExpr(intType(), span,
                                     BinOp{.op = BinOpKind::BitAnd,
                                           .lhs = convert(args[0], intType(), span),
                                           .rhs = makeExpr(intType(), span, ConstInt{0xFFU})}),
                            checkedType(whole), span);
      }
      if (origin->getName() == "ord" && isString(typeOfExpr(args[0]))) {
        if (auto const byte = byteOf(args[0])) {
          return *byte;
        }
      }
    }
    return buildCall(calleeFor(origin, nullptr, bindingsOf(call), span), std::move(args), span);
  }

  // ── Buffers ────────────────────────────────────────────────────────────────

  auto bufferIntrinsic(IntrinsicId id, Type* result, Type* element, Args args, llvm::SMRange span)
      -> ExprId {
    return makeExpr(result, span,
                    CallIntrinsic{.id = id, .typeArgs = {element}, .args = std::move(args)});
  }

  /// \p type or null: one more member for a union, a union of the two otherwise.
  auto optionalOf(Type* type) -> Type* {
    std::vector<Type*> members;
    if (type->is(BaseType::TY_UNION)) {
      members = type->getUnionMembers();
    } else {
      members.push_back(type);
    }
    members.push_back(types.primitive(BaseType::TY_NULL));
    return TypeUtils::makeUnionType(members, nullptr, [this](std::unique_ptr<Type> made) {
      Type* raw = made.get();
      program.extraTypes.push_back(std::move(made));
      return raw;
    });
  }

  /// `__buffer_pop(buffer)`: the last element, moved out, or `null` from an empty buffer.
  auto lowerBufferPop(ExprId buffer, llvm::SMRange span) -> ExprId {
    Type* const bufferType = typeOfExpr(buffer);
    if (!bufferType->is(BaseType::TY_ARRAY)) {
      fail(span, "`__buffer_pop` of a {}", bufferType->toString());
    }
    Type* const element = valueType(bufferType->getElementType());
    Type* const optional = optionalOf(element);
    LocalId const out = newLocal(optional, span, "popped");
    BlockId const block = inNewBlock([&] {
      LocalId const held = newLocal(bufferType, span, "buffer");
      initLocal(held, buffer, span);
      auto length = [&] {
        return bufferIntrinsic(IntrinsicId::BufferLen, intType(), element, {readLocal(held, span)},
                               span);
      };
      BlockId const empty = inNewBlock([&] {
        initLocal(out,
                  convert(makeExpr(types.primitive(BaseType::TY_NULL), span, ConstNull{}), optional,
                          span),
                  span);
      });
      BlockId const some = inNewBlock([&] {
        LocalId const last = newLocal(intType(), span, "last");
        initLocal(last,
                  makeExpr(intType(), span,
                           BinOp{.op = BinOpKind::Sub,
                                 .lhs = length(),
                                 .rhs = makeExpr(intType(), span, ConstInt{1})}),
                  span);
        initLocal(out,
                  convert(bufferIntrinsic(IntrinsicId::BufferTakeUnchecked, element, element,
                                          {readLocal(held, span), readLocal(last, span)}, span),
                          optional, span),
                  span);
        emit(span, ExprStmt{.value = bufferIntrinsic(IntrinsicId::BufferSetLen, voidType(), element,
                                                     {readLocal(held, span), readLocal(last, span)},
                                                     span)});
      });
      emit(span, IfStmt{.cond = makeExpr(boolType(), span,
                                         BinOp{.op = BinOpKind::Eq,
                                               .lhs = length(),
                                               .rhs = makeExpr(intType(), span, ConstInt{0})}),
                        .thenBlock = empty,
                        .elseBlock = some});
    });
    return makeExpr(optional, span,
                    BlockExpr{.block = block, .tail = makeExpr(optional, span, TakeLocal{out})});
  }

  /// Whether a copy of a buffer of \p element copies each element too: lists hold their
  /// elements by value, so a list of lists is copied all the way down.
  static auto isCopiedWithItsBuffer(Type* element) -> bool {
    Type* const cls = TypeUtils::pointeeOrSelf(element);
    return element->is(BaseType::TY_ARRAY) ||
           (cls->is(BaseType::TY_CLASS) && !cls->getFields().empty() &&
            cls->getFields().front()->type != nullptr &&
            cls->getFields().front()->type->is(BaseType::TY_ARRAY));
  }

  /// `__buffer_copy(buffer)`: a new buffer of the same elements; an element that is a buffer or
  /// a class over one (a list, a dict) is copied itself, with its `copy()`.
  auto lowerBufferCopy(ExprId buffer, llvm::SMRange span) -> ExprId {
    Type* const bufferType = typeOfExpr(buffer);
    if (!bufferType->is(BaseType::TY_ARRAY)) {
      fail(span, "`__buffer_copy` of a {}", bufferType->toString());
    }
    Type* const element = valueType(bufferType->getElementType());
    if (!isCopiedWithItsBuffer(element)) {
      return bufferIntrinsic(IntrinsicId::BufferCopy, bufferType, element, {buffer}, span);
    }
    LocalId const out = newLocal(bufferType, span, "copy");
    BlockId const block = inNewBlock([&] {
      LocalId const held = newLocal(bufferType, span, "buffer");
      initLocal(held, buffer, span);
      initLocal(out, bufferIntrinsic(IntrinsicId::BufferNew, bufferType, element, {}, span), span);
      LocalId const count = newLocal(intType(), span, "count");
      initLocal(count,
                bufferIntrinsic(IntrinsicId::BufferLen, intType(), element, {readLocal(held, span)},
                                span),
                span);
      emit(span, ExprStmt{.value = bufferIntrinsic(IntrinsicId::BufferReserve, voidType(), element,
                                                   {readLocal(out, span), readLocal(count, span)},
                                                   span)});
      LocalId const index = newLocal(intType(), span, "index");
      initLocal(index, makeExpr(intType(), span, ConstInt{0}), span);
      BlockId const body = inNewBlock([&] {
        ExprId const original =
            bufferIntrinsic(IntrinsicId::BufferGetUnchecked, element, element,
                            {readLocal(held, span), readLocal(index, span)}, span);
        ExprId const copied = element->is(BaseType::TY_ARRAY)
                                  ? lowerBufferCopy(original, span)
                                  : callNamedMethod(original, "copy", {}, span);
        emit(span, ExprStmt{.value = bufferIntrinsic(IntrinsicId::BufferPush, voidType(), element,
                                                     {readLocal(out, span),
                                                      convert(copied, element, span)},
                                                     span)});
        emit(span, AssignStmt{.target = localPlace(index, intType()),
                              .value = makeExpr(
                                  intType(), span,
                                  BinOp{.op = BinOpKind::Add,
                                        .lhs = readLocal(index, span),
                                        .rhs = makeExpr(intType(), span, ConstInt{1})})});
      });
      emit(span, WhileStmt{.cond = makeExpr(boolType(), span,
                                            BinOp{.op = BinOpKind::Lt,
                                                  .lhs = readLocal(index, span),
                                                  .rhs = readLocal(count, span)}),
                           .body = body});
    });
    return makeExpr(bufferType, span,
                    BlockExpr{.block = block, .tail = makeExpr(bufferType, span, TakeLocal{out})});
  }

  // ── Async functions ────────────────────────────────────────────────────────

  auto coroutineHandle(llvm::SMRange span) -> ExprId {
    if (!fn().isCoroutine) {
      fail(span, "a suspension outside an async function");
    }
    return makeExpr(intType(), span, CoroHandle{});
  }

  /// `__coro_begin(task)` at the start of an async function, `__coro_await(task)` for `await`.
  auto lowerCoroutineIntrinsic(const FuncCall* call, IntrinsicId id, const Expression* whole)
      -> ExprId {
    llvm::SMRange const span = call->getSpan();
    auto arguments = call->getArguments();
    if (arguments.size() != 1U) {
      fail(span, "{} takes the task", call->getName());
    }
    if (id == IntrinsicId::CoroAwait && isAwaitedOperation(arguments[0])) {
      return lowerExpr(arguments[0]); // `await ch.recv()`: the operation suspends by itself
    }
    ExprId const task = lowerExpr(arguments[0]);
    if (id == IntrinsicId::CoroBegin) {
      // The caller gets the task; the scheduler gets the handle and runs the rest later.
      LocalId const held = newLocal(typeOfExpr(task), span, "task");
      initLocal(held, task, span);
      emit(span, CoroBeginStmt{.task = readLocal(held, span)});
      ExprId const handle = coroutineHandle(span);
      emit(span, CoroSuspendStmt{.registered = callNamedMethod(readLocal(held, span), "__start",
                                                               {handle}, span),
                                 .conditional = false});
      return makeExpr(voidType(), span, ConstVoid{});
    }
    // `await task`: wait until it is done (unless it is), then its result.
    BlockId const outerBlock = ctx().block;
    Type* resultType = voidType();
    LocalId resultLocal = INVALID_ID;
    BlockId const block = inNewBlock([&] {
      LocalId const held = newLocal(typeOfExpr(task), span, "awaited");
      initLocal(held, task, span);
      ExprId const handle = coroutineHandle(span);
      emit(span, CoroSuspendStmt{.registered = callNamedMethod(readLocal(held, span), "__addWaiter",
                                                               {handle}, span),
                                 .conditional = true});
      ExprId const res = callNamedMethod(readLocal(held, span), "__result", {}, span);
      resultType = typeOfExpr(res);
      if (resultType->is(BaseType::TY_VOID)) {
        emit(span, ExprStmt{.value = res});
      } else {
        resultLocal = fn().addLocal(Local{
            .name = "__await_res" + std::to_string(temporaryCount++),
            .type = valueType(resultType),
            .span = span,
            .isMutable = true,
            .isClosurePair = resultType->is(BaseType::TY_FUNCTION),
        });
        fn().blocks[outerBlock].declaredLocals.push_back(resultLocal);
        initLocal(resultLocal, res, span);
      }
    });
    (void) whole;
    ExprId const tail = resultLocal == INVALID_ID
                            ? makeExpr(voidType(), span, ConstVoid{})
                            : makeExpr(resultType, span,
                                       isArcManagedType(resultType) ? ExprPayload{TakeLocal{resultLocal}}
                                                                    : ExprPayload{LocalRef{resultLocal}});
    return makeExpr(resultType, span, BlockExpr{.block = block, .tail = tail});
  }

  /// `receiver.operation(args)` where the receiver's class makes the operation awaitable.
  static auto isAwaitedOperation(const Expression* expr) -> bool {
    auto* dot = llvm::dyn_cast<DotOp>(expr);
    auto* operation = dot != nullptr ? llvm::dyn_cast<FuncCall>(dot->getRight()) : nullptr;
    return operation != nullptr && operation->isAwaitedOperation();
  }

  /// `await receiver.operation(args)` where the receiver's class makes the operation awaitable:
  /// `__await_<operation>(handle, word, args)` starts it and says whether to wait, and
  /// `__await_<operation>_result(word)` is its value.
  auto awaitOperation(ExprId receiver, const std::string& operation, Args args,
                      llvm::SMRange span) -> ExprId {
    BlockId const outerBlock = ctx().block;
    Type* resultType = voidType();
    LocalId resultLocal = INVALID_ID;
    // The wait is part of the expression: it happens where the expression is evaluated, each
    // time it is. `held` lives only for this await so `while await ...` releases it per pass.
    BlockId const block = inNewBlock([&] {
      LocalId const held = newLocal(typeOfExpr(receiver), span, "awaited");
      LocalId const word = newLocal(intType(), span, "word");
      auto wordAddress = [&] {
        return makeExpr(intType(), span,
                        Cast{.kind = CastKind::PtrToInt,
                             .value = makeExpr(types.pointerTo(intType()), span, AddrOfLocal{word})});
      };
      initLocal(held, receiver, span);
      initLocal(word, makeExpr(intType(), span, ConstInt{0}), span);
      Args startArgs{coroutineHandle(span), wordAddress()};
      startArgs.append(args.begin(), args.end());
      emit(span, CoroSuspendStmt{.registered = callNamedMethod(readLocal(held, span),
                                                               "__await_" + operation,
                                                               std::move(startArgs), span),
                                 .conditional = true});
      ExprId const res = callNamedMethod(readLocal(held, span),
                                         "__await_" + operation + "_result", {wordAddress()}, span);
      resultType = typeOfExpr(res);
      if (resultType->is(BaseType::TY_VOID)) {
        emit(span, ExprStmt{.value = res});
      } else {
        resultLocal = fn().addLocal(Local{
            .name = "__await_res" + std::to_string(temporaryCount++),
            .type = valueType(resultType),
            .span = span,
            .isMutable = true,
            .isClosurePair = resultType->is(BaseType::TY_FUNCTION),
        });
        fn().blocks[outerBlock].declaredLocals.push_back(resultLocal);
        initLocal(resultLocal, res, span);
      }
    });
    ExprId const tail = resultLocal == INVALID_ID
                            ? makeExpr(voidType(), span, ConstVoid{})
                            : makeExpr(resultType, span,
                                       isArcManagedType(resultType) ? ExprPayload{TakeLocal{resultLocal}}
                                                                    : ExprPayload{LocalRef{resultLocal}});
    return makeExpr(resultType, span, BlockExpr{.block = block, .tail = tail});
  }

  /// The value of the variable \p symbol.
  auto readSymbol(Value* symbol, llvm::SMRange span) -> ExprId {
    if (auto local = symbolLocal(symbol)) {
      return readLocal(*local, span);
    }
    if (symbol->getCaptureOrigin()->isLambdaSelfReference()) {
      return selfClosure(symbol->getCaptureOrigin(), span);
    }
    GlobalId const global = globalFor(symbol->getCaptureOrigin(), span);
    return makeExpr(program.globals[global].type, span, GlobalRef{global});
  }

  /// The arguments of \p call for a function value of type \p type, each as its parameter's
  /// type; a parameter the call leaves out takes the default the lambda declared (evaluated here,
  /// at each such call).
  auto functionValueArguments(const FuncCall* call, Type* type, llvm::SMRange span) -> Args {
    const auto& params = type->getFields();
    Args args = lowerWrittenArguments(call);
    for (std::size_t i = args.size(); i < params.size(); ++i) {
      if (params[i]->defaultExpression == nullptr) {
        break;
      }
      args.push_back(lowerExpr(params[i]->defaultExpression));
    }
    if (args.size() != params.size()) {
      fail(span, "a function value of type {} called with {} arguments", type->toString(),
           args.size());
    }
    for (std::size_t i = 0; i < args.size(); ++i) {
      args[i] = convert(args[i], params[i]->type, span);
    }
    return args;
  }

  auto callClosure(ExprId callee, const FuncCall* call, llvm::SMRange span) -> ExprId {
    Type* const type = typeOfExpr(callee);
    if (!type->is(BaseType::TY_FUNCTION)) {
      fail(span, "a call of a value of type {}", type->toString());
    }
    Args args = functionValueArguments(call, type, span);
    Type* const result = valueType(type->getReturnType());
    return makeExpr(result != nullptr ? result : voidType(), span,
                    CallClosure{.callee = callee, .args = std::move(args)});
  }

  auto callExtern(const Value* symbol, const ExternFuncDecl* decl, const FuncCall* call,
                  llvm::SMRange span) -> ExprId {
    ExternId const id = declareExtern(symbol, decl);
    const auto& params = symbol->getType()->getFields();
    Args args;
    for (Expression* argument : call->getArguments()) {
      args.push_back(lowerExpr(argument));
    }
    for (std::size_t i = 0; i < args.size(); ++i) {
      if (i >= params.size()) {
        args[i] = variadicCArgument(args[i], span);
      } else if (params[i]->type->is(BaseType::TY_FUNCTION)) {
        args[i] = cCallback(args[i], span);
      } else {
        args[i] = convert(args[i], params[i]->type, span);
      }
    }
    Type* const result = valueType(symbol->getType()->getReturnType());
    return makeExpr(result != nullptr ? result : voidType(), span,
                    CallExtern{.callee = id,
                               .cName = decl->getName(),
                               .calleeType = symbol->getType(),
                               .isVarArgs = decl->getVarArgs(),
                               .args = std::move(args)});
  }

  /// \p value as C's `...` takes it: a `str` as its text, and numbers after C's default
  /// promotions (what `va_arg` reads).
  auto variadicCArgument(ExprId value, llvm::SMRange span) -> ExprId {
    Type* const type = typeOfExpr(value);
    if (Type* cls = TypeUtils::pointeeOrSelf(type);
        isClassReference(type) && cls->isBuiltinStringClass()) {
      return callNamedMethod(value, "cstr", {}, span);
    }
    if (type->is(BaseType::TY_FLOAT32)) {
      return makeExpr(types.primitive(BaseType::TY_FLOAT), span,
                      Cast{.kind = CastKind::FloatToFloat, .value = value});
    }
    if (type->is(BaseType::TY_BOOL) || (type->is(BaseType::TY_INT) && type->getIntWidth() < 32U)) {
      return makeExpr(types.integer(32, !type->is(BaseType::TY_BOOL) && type->isSigned()), span,
                      Cast{.kind = CastKind::IntToInt, .value = value});
    }
    return value;
  }

  /// A function passed to C: C calls its code alone, so it is a named function's address. A
  /// function value's code takes its environment first, which C has nowhere to pass.
  auto cCallback(ExprId value, llvm::SMRange span) -> ExprId {
    const auto* named = std::get_if<FuncRef>(&fn().exprs[value].payload);
    if (named == nullptr) {
      fail(span, "only a named function can be passed to a C function (a closure's captured "
                 "variables have nowhere to go)");
    }
    return makeExpr(types.pointerTo(types.integer(8, true)), span, FuncAddress{named->callee});
  }

  auto makeEnumValue(Type* enumType, const std::string& variant, const FuncCall* call,
                     llvm::SMRange span) -> ExprId {
    if (!enumType->is(BaseType::TY_ENUM)) {
      fail(span, "the variant '{}' of a {}", variant, enumType->toString());
    }
    std::uint32_t const index = enumVariantIndex(enumType, variant, span);
    const auto& payloadTypes = enumType->getEnumVariants()[index]->payloadTypes;
    Args payloads;
    if (call != nullptr) {
      for (Expression* argument : call->getArguments()) {
        payloads.push_back(lowerExpr(argument));
      }
    }
    if (payloads.size() != payloadTypes.size()) {
      fail(span, "variant '{}' holds {} values, {} were given", variant, payloadTypes.size(),
           payloads.size());
    }
    for (std::size_t i = 0; i < payloads.size(); ++i) {
      payloads[i] = convert(payloads[i], payloadTypes[i], span);
    }
    return makeExpr(enumType, span,
                    EnumMake{.variantIndex = index, .payloads = std::move(payloads)});
  }

  /// `C(args)`: a new object, then its constructor.
  auto constructObject(Type* cls, const FuncCall* call, Value* symbol, llvm::SMRange span)
      -> ExprId {
    if (mentionsTypeParameter(cls)) {
      fail(span, "constructing {}, whose type arguments are not known", cls->toString());
    }
    Type* const reference = types.pointerTo(cls);
    LocalId const object = newLocal(reference, span, "object");
    requireClass(cls, span);
    bool failable = false;
    Type* const optional = optionalOf(cls);
    LocalId result = INVALID_ID;
    BlockId const block = inNewBlock([&] {
      std::uint64_t const checksBefore = errorChecksMade;
      ExprId constructed =
          callConstructor(cls, readLocal(object, span), call, symbol, span, &failable);
      if (errorChecksMade != checksBefore) {
        // An argument may throw: the arguments come first, so an error leaves no object behind.
        if (auto* direct = std::get_if<CallDirect>(&fn().exprs[constructed].payload)) {
          llvm::SmallVector<ExprId, 4> const args = direct->args;
          for (std::size_t i = 1; i < args.size(); ++i) {
            LocalId const held = newLocal(typeOfExpr(args[i]), span, "argument");
            initLocal(held, args[i], span);
            ExprId const read = readLocal(held, span);
            std::get<CallDirect>(fn().exprs[constructed].payload).args[i] = read;
          }
        }
      }
      initLocal(object, makeExpr(reference, span, AllocClass{cls}), span);
      auto destroyUnbuilt = [&] {
        // The object was never built: what its constructor assigned goes, its `deinit` does not
        // run.
        emit(span,
             ExprStmt{.value = makeExpr(
                          voidType(), span,
                          CallIntrinsic{.id = IntrinsicId::DestroyUnbuilt,
                                        .typeArgs = {cls},
                                        .args = {makeExpr(reference, span, TakeLocal{object})}})});
      };
      if (call != nullptr && call->buildsObjectThatMayThrow()) {
        constructed = checkForError(constructed, span, destroyUnbuilt);
      }
      if (!failable) {
        emit(span, ExprStmt{.value = constructed});
        return;
      }
      // `func new?`: the object, or `null` when the constructor gave none.
      result = fn().addLocal(Local{.name = "__built" + std::to_string(temporaryCount++),
                                   .type = optional,
                                   .span = span,
                                   .isMutable = true});
      BlockId const built = inNewBlock([&] {
        emit(span, AssignStmt{.target = localPlace(result, optional),
                              .value = convert(makeExpr(reference, span, TakeLocal{object}),
                                               optional, span),
                              .isInit = true});
      });
      BlockId const none = inNewBlock([&] {
        destroyUnbuilt();
        emit(span, AssignStmt{.target = localPlace(result, optional),
                              .value = convert(
                                  makeExpr(types.primitive(BaseType::TY_NULL), span, ConstNull{}),
                                  optional, span),
                              .isInit = true});
      });
      emit(span, IfStmt{.cond = constructed, .thenBlock = built, .elseBlock = none});
    });
    if (result != INVALID_ID) {
      fn().blocks[ctx().block].declaredLocals.push_back(result);
      return makeExpr(
          optional, span,
          BlockExpr{.block = block, .tail = makeExpr(optional, span, TakeLocal{result})});
    }
    return makeExpr(reference, span,
                    BlockExpr{.block = block, .tail = makeExpr(reference, span, TakeLocal{object})});
  }

  /// The call of \p cls's constructor on the new object \p self for `C(args)` (\p call).
  auto callConstructor(Type* cls, ExprId self, const FuncCall* call, Value* symbol,
                       llvm::SMRange span, bool* failable = nullptr) -> ExprId {
    Value* constructor = nullptr;
    if (symbol != nullptr && symbol->getFunctionDeclaration() != nullptr &&
        symbol->getName() == "new") {
      constructor = symbol;
    }
    Args args;
    if (constructor != nullptr) {
      args = lowerArguments(call, constructor, 1U);
    } else {
      for (Expression* argument : call->getArguments()) {
        args.push_back(lowerExpr(argument));
      }
      // The class's name was resolved, not the constructor the arguments pick.
      std::vector<Type*> argTypes;
      for (ExprId arg : args) {
        argTypes.push_back(typeOfExpr(arg));
      }
      constructor = checker().resolveMethodForLowering(types.pointerTo(cls), "new", argTypes).method;
      appendDefaults(args, constructor, 1U, span);
    }
    if (constructor == nullptr) {
      fail(span, "no constructor of {} takes these arguments", cls->toString());
    }
    Type* const owner = ownerOf(constructor, types.pointerTo(cls), span);
    Bindings bindings = specializationBindings(owner);
    Callee const callee = calleeFor(constructor, owner, bindings, span);
    Args all{self};
    all.append(args.begin(), args.end());
    ExprId const built = buildCall(callee, std::move(all), span);
    const FuncDecl* const decl = constructor->getFunctionDeclaration();
    if (decl != nullptr && decl->isFailable()) {
      fn().exprs[built].type = boolType(); // whether it built the object
      if (failable != nullptr) {
        *failable = true;
      }
    }
    return built;
  }

  // ── Members ────────────────────────────────────────────────────────────────

  auto lowerDot(const DotOp* node) -> ExprId {
    llvm::SMRange const span = node->getSpan();
    auto* call = llvm::dyn_cast<FuncCall>(node->getRight());
    auto* member = llvm::dyn_cast<Literal>(node->getRight());
    if (call == nullptr && member == nullptr) {
      fail(span, "this member access is not lowered yet");
    }

    if (llvm::isa<SuperExpr>(node->getLeft())) {
      if (call == nullptr || ctx().self == INVALID_ID) {
        fail(span, "`super` outside a method call");
      }
      Value* const method = call->getResolvedSymbol();
      if (method == nullptr) {
        fail(span, "`super.{}` resolved to no method", call->getName());
      }
      Type* const owner = ownerOf(method, fn().locals[ctx().self].type, span);
      Args args{readLocal(ctx().self, span)};
      Args const rest = lowerArguments(call, method, 1U);
      args.append(rest.begin() + (call->passesSelfToSuperConstructor() ? 1 : 0), rest.end());
      return buildCall(calleeFor(method, owner, specializationBindings(owner), span),
                       std::move(args), span);
    }

    if (call != nullptr && call->isFromAsyncSyntax() && call->isAwaitedOperation()) {
      // `await ch.recv()` at the top level, written `ch.recv().join()`: the operation blocks.
      return lowerExpr(node->getLeft());
    }

    if (auto qualifier = qualifierOf(node->getLeft())) {
      Type* named = *qualifier;
      // An enum reached through an imported name: the member's own type says which.
      if (named == nullptr && node->getCheckedType() != nullptr &&
          TypeUtils::pointeeOrSelf(node->getCheckedType())->is(BaseType::TY_ENUM) &&
          TypeUtils::findEnumVariant(TypeUtils::pointeeOrSelf(node->getCheckedType()),
                                     call != nullptr ? call->getName() : member->getValue()) !=
              nullptr) {
        named = TypeUtils::pointeeOrSelf(node->getCheckedType());
      }
      // A static method of a type imported by name.
      if (named == nullptr && call != nullptr && call->getResolvedSymbol() != nullptr &&
          call->getResolvedSymbol()->getMemberDeclaredInClass() != nullptr &&
          !call->getResolvedSymbol()->isEnumVariantConstructor()) {
        named = call->getResolvedSymbol()->getMemberDeclaredInClass();
      }
      if (named != nullptr) {
        return lowerStaticMember(node, named, call, member);
      }
      return call != nullptr ? lowerCall(call, node) : lowerIdentifier(member);
    }

    if (call != nullptr && call->getName() == "cstr" && call->getArguments().empty() &&
        isStringVariable(node->getLeft())) {
      return bytesOfVariable(node->getLeft(), call, span);
    }
    ExprId const receiver = lowerExpr(node->getLeft());
    Type* const receiverType = typeOfExpr(receiver);
    Type* const receiverNominal = TypeUtils::pointeeOrSelf(receiverType);
    if (call != nullptr && call->isStructuralText()) {
      return textOf(receiver, checkedType(node), span);
    }
    if (receiverType->is(BaseType::TY_UNION)) {
      return lowerUnionMember(node, receiver, call, member);
    }
    if (call != nullptr) {
      // Awaited in an async function: a suspension. At the top level the operation blocks.
      if (call->isAwaitedOperation() && fn().isCoroutine) {
        Args args;
        for (Expression* argument : call->getArguments()) {
          args.push_back(lowerExpr(argument));
        }
        return awaitOperation(receiver, call->getName(), std::move(args), span);
      }
      if (call->getCallsFieldValue()) {
        std::uint32_t const index = fieldIndex(receiverNominal, call->getName(), span);
        ExprId field = makeExpr(receiverNominal->getFields()[index]->type, span,
                                FieldGet{.object = receiver, .fieldIndex = index});
        if (Type* narrowed = call->getNarrowedCalleeType()) {
          field = narrow(field, narrowed, span);
        }
        return callClosure(field, call, span);
      }
      if (receiverNominal->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
        Args args;
        for (Expression* argument : call->getArguments()) {
          args.push_back(lowerExpr(argument));
        }
        return callTraitMethod(receiver, call->getName(), std::move(args), span);
      }
      Value* const method = call->getResolvedSymbol();
      if (method == nullptr) {
        fail(span, "the call of '{}' on {} resolved to no method", call->getName(),
             receiverType->toString());
      }
      if (auto const answered = byteMethod(receiver, call->getName(), call, span)) {
        return *answered;
      }
      ExprId const called = callMethod(
          method, receiver, lowerArguments(call, method, method->isStaticMethod() ? 0U : 1U),
          bindingsOf(call), span);
      if (fn().isConstructor && call->getName() == "new" && ctx().self != INVALID_ID &&
          isSelf(node->getLeft())) {
        // `self.new(...)`: the constructor it calls stores the field defaults again, so the ones
        // this constructor stored are given up first.
        BlockId const before = inNewBlock([&] { clearFieldDefaults(ctx().owner, span); });
        return makeExpr(typeOfExpr(called), span, BlockExpr{.block = before, .tail = called});
      }
      return called;
    }
    if (receiverNominal->is(BaseType::TY_CLASS)) {
      std::uint32_t const index = fieldIndex(receiverNominal, member->getValue(), span);
      return makeExpr(receiverNominal->getFields()[index]->type, span,
                      FieldGet{.object = receiver, .fieldIndex = index});
    }
    fail(span, "member '{}' of {} is not lowered yet", member->getValue(), receiverType->toString());
  }

  /// `u.field` or `u.method(args)` on a union of classes that all have the member: the member
  /// of the object it holds.
  auto lowerUnionMember(const DotOp* node, ExprId receiver, const FuncCall* call,
                        const Literal* member) -> ExprId {
    llvm::SMRange const span = node->getSpan();
    Type* const unionType = typeOfExpr(receiver);
    Type* const resultType = node->getCheckedType() != nullptr ? checkedType(node) : voidType();
    bool const hasValue = !isVoid(resultType);
    LocalId const result = hasValue ? newLocal(resultType, span, "member") : INVALID_ID;
    BlockId const block = inNewBlock([&] {
      LocalId const held = newLocal(unionType, span, "holder");
      initLocal(held, receiver, span);
      // The arguments are evaluated once, whichever member takes them.
      std::vector<LocalId> arguments;
      std::vector<Type*> argumentTypes;
      if (call != nullptr) {
        for (Expression* argument : call->getArguments()) {
          ExprId const value = lowerExpr(argument);
          arguments.push_back(newLocal(typeOfExpr(value), argument->getSpan(), "argument"));
          argumentTypes.push_back(typeOfExpr(value));
          initLocal(arguments.back(), value, argument->getSpan());
        }
      }
      SwitchStmt byMember;
      byMember.scrutinee = makeExpr(tagType(), span, UnionTag{readLocal(held, span)});
      const auto& members = unionType->getUnionMembers();
      for (std::uint32_t i = 0; i < members.size(); ++i) {
        if (!members[i]->is(BaseType::TY_CLASS)) {
          fail(span, "a member of {}, which is not a class", members[i]->toString());
        }
        BlockId const arm = inNewBlock([&] {
          ExprId const object = makeExpr(
              members[i], span, UnionExtract{.value = readLocal(held, span), .variantIndex = i});
          ExprId value = INVALID_ID;
          if (call == nullptr) {
            std::uint32_t const index = fieldIndex(members[i], member->getValue(), span);
            value = makeExpr(members[i]->getFields()[index]->type, span,
                             FieldGet{.object = object, .fieldIndex = index});
          } else {
            ResolvedMethodCallInfo const resolved = checker().resolveMethodForLowering(
                typeOfExpr(object), call->getName(), argumentTypes);
            if (resolved.method == nullptr) {
              fail(span, "{} has no method '{}' for these arguments", members[i]->toString(),
                   call->getName());
            }
            Bindings bindings = resolved.traitBoundSubs;
            const auto& parameters = resolved.method->getType()->getGenericParams();
            auto explicitArgs = call->getExplicitTypeArgs();
            for (std::size_t j = 0; j < parameters.size() && j < explicitArgs.size(); ++j) {
              // A type argument names a class, not a reference to one.
              Type* const written = checkedType(explicitArgs[j]);
              bindings[parameters[j]] = isClassReference(written) ? written->getElementType()
                                                                  : written;
            }
            Args args;
            for (LocalId argument : arguments) {
              args.push_back(readLocal(argument, span));
            }
            appendDefaults(args, resolved.method, 1U, span);
            value = callMethod(resolved.method, object, std::move(args), bindings, span);
          }
          if (hasValue) {
            initLocal(result, convert(value, resultType, span), span);
          } else {
            emit(span, ExprStmt{.value = value});
          }
        });
        byMember.cases.push_back(SwitchCase{.tagValue = i, .body = arm});
      }
      emit(span, std::move(byMember));
    });
    return makeExpr(hasValue ? resultType : voidType(), span,
                    BlockExpr{.block = block,
                              .tail = hasValue ? makeExpr(resultType, span, TakeLocal{result})
                                               : INVALID_ID});
  }

  /// What \p left names when it is not a value: a class or enum, or a module (null); nothing
  /// when it is a value. `Shape`, `m`, `m.Shape`, `list<int>`.
  auto qualifierOf(const Expression* left) -> std::optional<Type*> {
    auto typeOf = [](const Value* symbol) -> Type* {
      Type* const type = symbol != nullptr ? TypeUtils::pointeeOrSelf(symbol->getType()) : nullptr;
      return type != nullptr && type->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM}) ? type
                                                                                       : nullptr;
    };
    auto isQualifier = [](const Value* symbol) {
      return symbol != nullptr && (symbol->getCategory() == ValueCategory::MODULE_SYMBOL ||
                                   symbol->getCategory() == ValueCategory::TYPE_SYMBOL);
    };
    if (auto* name = llvm::dyn_cast<Literal>(left);
        name != nullptr && name->getType() == TokenType::IDENTIFIER) {
      Value* const symbol = name->getResolvedSymbol();
      if (!isQualifier(symbol) || symbolLocal(symbol) != std::nullopt) {
        return std::nullopt;
      }
      return typeOf(symbol);
    }
    if (auto* typeExpr = llvm::dyn_cast<TypeExpr>(left)) {
      return TypeUtils::pointeeOrSelf(checkedType(typeExpr));
    }
    if (auto* dot = llvm::dyn_cast<DotOp>(left)) {
      // `m.Shape`: a module's type.
      auto* module = llvm::dyn_cast<Literal>(dot->getLeft());
      auto* name = llvm::dyn_cast<Literal>(dot->getRight());
      if (module == nullptr || name == nullptr || !isQualifier(module->getResolvedSymbol()) ||
          symbolLocal(module->getResolvedSymbol()) != std::nullopt ||
          typeOf(module->getResolvedSymbol()) != nullptr) {
        return std::nullopt;
      }
      if (Type* named = typeOf(name->getResolvedSymbol());
          named != nullptr && isQualifier(name->getResolvedSymbol())) {
        return named;
      }
    }
    return std::nullopt;
  }

  /// `Type.member`: an enum's variant, a static method, a static field.
  auto lowerStaticMember(const DotOp* node, Type* named, const FuncCall* call, const Literal* member)
      -> ExprId {
    llvm::SMRange const span = node->getSpan();
    Type* nominal = TypeUtils::pointeeOrSelf(named);
    if (nominal == nullptr) {
      fail(span, "a member of an unknown type");
    }
    if (nominal->is(BaseType::TY_ENUM)) {
      Type* enumType = node->getCheckedType() != nullptr ? checkedType(node) : nominal;
      std::string const name = call != nullptr ? call->getName() : member->getValue();
      bool isVariant = false;
      for (const EnumVariant* variant : nominal->getEnumVariants()) {
        isVariant = isVariant || variant->name == name;
      }
      if (isVariant) {
        if (!enumType->is(BaseType::TY_ENUM)) {
          enumType = nominal;
        }
        if (mentionsTypeParameter(enumType)) {
          fail(span, "the type arguments of {} are not known here", enumType->toString());
        }
        return makeEnumValue(enumType, name, call, span);
      }
    }
    if (call == nullptr) {
      return lowerIdentifier(member);
    }
    Value* const method = call->getResolvedSymbol();
    if (method == nullptr) {
      fail(span, "'{}.{}' resolved to no method", nominal->toString(), call->getName());
    }
    Type* owner = nominal;
    if (!nominal->getGenericParams().empty() && nominal->getSpecializationTemplate() == nullptr) {
      // `Cell.of(7)`: the class's type arguments are the ones the call binds. A call that binds
      // none (`Cell.count()`) runs the method as the class declares it, which a method that
      // does not use them can.
      Bindings const bound = bindingsOf(call);
      bool const all = std::ranges::all_of(nominal->getGenericParams(), [&](const std::string& name) {
        auto it = bound.find(name);
        return it != bound.end() && it->second != nullptr && !mentionsTypeParameter(it->second);
      });
      if (all) {
        owner = TypeUtils::pointeeOrSelf(checker().instantiatedSignature(nominal, bound));
      }
    }
    if (method->getMemberDeclaredInClass() == nullptr) {
      return buildCall(calleeFor(method, nullptr, bindingsOf(call), span),
                       lowerArguments(call, method, 0U), span);
    }
    return buildCall(calleeFor(method, owner, methodBindings(method, owner, bindingsOf(call)), span),
                     lowerArguments(call, method, 0U), span);
  }

  // ── Closures ───────────────────────────────────────────────────────────────

  /// What a closure's environment holds for one captured variable.
  struct Capture {
    std::string name;
    Type* type = nullptr;
    bool isMutable = false;
    bool isBoxed = false;
    bool isNonNull = false;
  };

  /// A generic lambda where it is written: the environment made there is what every
  /// instantiation is called with, so each has that environment's layout.
  struct GenericLambda {
    std::string name;
    const SourceModule* module = nullptr;
    Type* owner = nullptr;
    Linkage linkage = Linkage::Internal;
    std::vector<Capture> captures;
    /// The signatures of the instantiations lowered so far, by function name.
    std::unordered_map<std::string, Type*> instances;
  };
  std::unordered_map<const LambdaExpr*, GenericLambda> genericLambdas;
  /// The generic lambdas an instantiation of which is being lowered.
  std::unordered_set<const LambdaExpr*> lambdaInstancesInProgress;

  static auto isGeneric(const LambdaExpr* node) -> bool { return !node->getGenericParams().empty(); }

  /// The closure being run, read as the lambda's own name (\p symbol) inside its body.
  auto selfClosure(const Value* symbol, llvm::SMRange span) -> ExprId {
    if (!fn().takesClosureEnv) {
      fail(span, "'{}' names a lambda from outside its body", symbol->getName());
    }
    return makeExpr(symbol->getType(), span, SelfClosure{});
  }

  /// What the lambda \p symbol uses of its surroundings, read where it is written: each value
  /// is copied into its environment (a variable both sides assign: its box).
  auto lowerCaptures(const Value* symbol, llvm::SMRange span, std::vector<Capture>& described)
      -> Args {
    Args captures;
    for (Value* outer : symbol->getClosureCaptureOuters()) {
      std::optional<LocalId> here = symbolLocal(outer);
      if (!here && outer->getName() == "self" && ctx().self != INVALID_ID) {
        here = ctx().self;
      }
      if (here) {
        const Local& captured = fn().locals[*here];
        captures.push_back(readLocal(*here, span));
        described.push_back(Capture{.name = captured.name,
                                    .type = captured.type,
                                    .isMutable = captured.isMutable,
                                    .isBoxed = captured.isBoxed,
                                    .isNonNull = captured.isNonNull});
        continue;
      }
      if (outer->getCaptureOrigin()->isLambdaSelfReference()) {
        // A lambda inside a lambda that calls the outer one by its name.
        ExprId const self = selfClosure(outer->getCaptureOrigin(), span);
        captures.push_back(self);
        described.push_back(Capture{.name = outer->getName(), .type = typeOfExpr(self)});
        continue;
      }
      fail(span, "the lambda captures '{}', which is not a local here", outer->getName());
    }
    return captures;
  }

  auto lowerLambda(const LambdaExpr* node) -> ExprId {
    llvm::SMRange const span = node->getSpan();
    Value* const symbol = node->getResolvedSymbol();
    if (symbol == nullptr || symbol->getType() == nullptr ||
        !symbol->getType()->is(BaseType::TY_FUNCTION)) {
      fail(span, "a lambda without a symbol or a function type");
    }
    std::string const prefix = ctx().module->prefix;
    std::string const name = (prefix.empty() ? std::string() : "&" + prefix + "=>") + ".__lambda_" +
                             std::to_string(lambdaCount++);
    // Named by a count of this lowering: private to the object, also inside an instantiation
    // (each object's copy of one uses its own).
    Linkage const linkage = Linkage::Internal;
    std::vector<Capture> described;
    Args captures = lowerCaptures(symbol, span, described);
    if (isGeneric(node)) {
      // Nothing to run yet: each call lowers the lambda for its type arguments.
      genericLambdas[node] = GenericLambda{.name = name,
                                           .module = ctx().module,
                                           .owner = ctx().owner,
                                           .linkage = linkage,
                                           .captures = std::move(described),
                                           .instances = {}};
      return makeExpr(symbol->getType(), span,
                      ClosureMake{.callee = "", .captures = std::move(captures)});
    }
    Type* const type = checkedType(node);
    lowerLambdaFunction(node, symbol, type, name, described, ctx().module, ctx().owner, linkage);
    return makeExpr(type, span, ClosureMake{.callee = name, .captures = std::move(captures)});
  }

  /// The function \p name of the lambda \p node as \p symbol's check left it (the lambda itself,
  /// or one instantiation of a generic one), reading \p captures from its environment.
  auto lowerLambdaFunction(const LambdaExpr* node, const Value* symbol, Type* type,
                           const std::string& name, const std::vector<Capture>& captures,
                           const SourceModule* module, Type* owner, Linkage linkage) -> void {
    llvm::SMRange const span = node->getSpan();
    auto declared = declareFunction(name, "lambda", type, module->path, span, linkage);
    if (!declared) {
      fail(span, "the lambda '{}' is lowered twice", name);
    }
    FuncId const id = *declared;
    program.functions[id].takesClosureEnv = true;
    program.functions[id].entryBlock = program.functions[id].addBlock();

    FunctionContext context;
    context.function = id;
    context.block = program.functions[id].entryBlock;
    context.module = module;
    context.owner = owner;
    std::uint32_t index = 0;
    // `args: A...`: the lambda takes the pack's values one by one, as its type says, and its
    // body sees them as one tuple.
    const Parameter* pack = nullptr;
    for (Parameter* param : node->getParameters()) {
      Value* const paramSymbol = param->getResolvedSymbol();
      if (param->type != nullptr && param->type->isSpread()) {
        pack = param;
        break;
      }
      if (paramSymbol == nullptr || index >= program.functions[id].paramCount) {
        fail(span, "a lambda parameter without a symbol");
      }
      program.functions[id].locals[index].isBoxed = paramSymbol->needsSharedBox();
      program.functions[id].locals[index].isNonNull =
          isObjectAsWritten(param->type.get(), program.functions[id].locals[index].type);
      context.locals[paramSymbol] = index++;
    }
    const auto& outers = symbol->getClosureCaptureOuters();
    if (outers.size() != captures.size()) {
      fail(span, "the lambda captures {} variables, its environment holds {}", outers.size(),
           captures.size());
    }
    for (std::uint32_t slot = 0; slot < captures.size(); ++slot) {
      const Capture& captured = captures[slot];
      LocalId const inside = program.functions[id].addLocal(Local{
          .name = captured.name,
          .type = captured.type,
          .span = span,
          .isMutable = captured.isMutable,
          .isBoxed = captured.isBoxed,
          .isClosurePair = captured.type != nullptr && captured.type->is(BaseType::TY_FUNCTION),
          .isCaptureEnvSlot = true,
          .isNonNull = captured.isNonNull,
          .captureIndex = slot,
      });
      context.locals[outers[slot]] = inside;
      if (outers[slot]->getName() == "self") {
        context.self = inside;
      }
    }
    contexts.push_back(std::move(context));
    if (pack != nullptr) {
      Value* const packSymbol = pack->getResolvedSymbol();
      if (packSymbol == nullptr || !packSymbol->getType()->is(BaseType::TY_TUPLE)) {
        fail(span, "the pack parameter '{}' is not a tuple here", pack->name);
      }
      llvm::SmallVector<ExprId, 4> elements;
      for (LocalId param = index; param < fn().paramCount; ++param) {
        elements.push_back(readLocal(param, span));
      }
      Place const tuple = declareVariable(packSymbol, span);
      emit(span, AssignStmt{.target = tuple,
                            .value = makeExpr(tuple.type, span, TupleMake{std::move(elements)}),
                            .isInit = true});
    }
    if (node->isExpressionBody()) {
      ExprId value = lowerExpr(node->getExpressionBody());
      if (isVoid(fn().returnType)) {
        emit(span, ExprStmt{.value = value});
      } else {
        emit(span, ReturnStmt{convert(value, fn().returnType, span)});
      }
    } else {
      lowerStatements(node->getBlockBody());
    }
    contexts.pop_back();
  }

  /// A call of the generic lambda \p lambda, whose value (its environment) is \p closure: the
  /// lambda is checked and lowered for the call's type arguments on their first use.
  auto callGenericLambda(const LambdaExpr* lambda, ExprId closure, const FuncCall* call,
                         llvm::SMRange span) -> ExprId {
    auto made = genericLambdas.find(lambda);
    if (made == genericLambdas.end()) {
      fail(span, "'{}' is called where its lambda was never made", call->getName());
    }
    Bindings const bindings = bindingsOf(call);
    std::string name = made->second.name;
    for (const std::string& param : lambda->getGenericParams()) {
      auto bound = bindings.find(param);
      if (bound == bindings.end() || bound->second == nullptr ||
          mentionsTypeParameter(bound->second)) {
        fail(span, "no type argument for '{}' of '{}'", param, call->getName());
      }
      name += (name == made->second.name ? "|" : ",") +
              MangleUtils::getTypeMangledName(span, bound->second);
    }
    if (!made->second.instances.contains(name)) {
      if (!lambdaInstancesInProgress.insert(lambda).second) {
        // Its body's nodes hold the types of the instantiation being lowered.
        fail(span, "a generic lambda that calls itself with other type arguments is not "
                   "lowered yet");
      }
      GenericLambda const info = made->second; // copied: lowering the body may add lambdas
      std::string error;
      Value* const symbol = info.module->checker->checkLambdaInstantiation(lambda, bindings, error);
      if (symbol == nullptr) {
        fail(span, "'{}' cannot be used with these types: {}", call->getName(), error);
      }
      genericLambdas.at(lambda).instances[name] = symbol->getType();
      lowerLambdaFunction(lambda, symbol, symbol->getType(), name, info.captures, info.module,
                          info.owner, info.linkage);
      lambdaInstancesInProgress.erase(lambda);
    }
    Type* const signature = genericLambdas.at(lambda).instances.at(name);
    Args args = functionValueArguments(call, signature, span);
    Type* const result = valueType(signature->getReturnType());
    return makeExpr(result != nullptr ? result : voidType(), span,
                    CallDirect{.callee = name,
                               .calleeType = signature,
                               .args = std::move(args),
                               .environment = closure});
  }

  // ── Casts and type tests ───────────────────────────────────────────────────

  auto lowerCast(const CastOp* node) -> ExprId {
    llvm::SMRange const span = node->getSpan();
    Type* const target = checkedType(node->getType());
    ExprId const value = lowerExpr(node->getExpression());
    Type* const source = typeOfExpr(value);
    if (source->isEqual(target)) {
      return value;
    }
    if (source->is(BaseType::TY_ANY)) {
      return castFromAny(value, target, span);
    }
    if (source->is(BaseType::TY_UNION)) {
      return narrow(value, target, span);
    }
    if (target->is(BaseType::TY_ANY) || target->is(BaseType::TY_UNION) ||
        target->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
      return convert(value, target, span);
    }
    auto cast = [&](CastKind kind) { return makeExpr(target, span, Cast{.kind = kind, .value = value}); };
    bool const sourcePointer = source->is(BaseType::TY_PTR) || source->is(BaseType::TY_STRING);
    bool const targetPointer = target->is(BaseType::TY_PTR) || target->is(BaseType::TY_STRING);
    if (source->is(BaseType::TY_INT) && target->is(BaseType::TY_INT)) {
      return cast(CastKind::IntToInt);
    }
    if (source->is(BaseType::TY_INT) && target->isFloatingPoint()) {
      return cast(CastKind::IntToFloat);
    }
    if (source->isFloatingPoint() && target->is(BaseType::TY_INT)) {
      return cast(CastKind::FloatToInt);
    }
    if (source->isFloatingPoint() && target->isFloatingPoint()) {
      return cast(CastKind::FloatToFloat);
    }
    if (source->is(BaseType::TY_BOOL) && target->is(BaseType::TY_INT)) {
      return cast(CastKind::IntToInt);
    }
    if (isClassReference(source) && isClassReference(target)) {
      return cast(TypeUtils::isSubclassOf(source->getElementType(), target->getElementType())
                      ? CastKind::ClassUpcast
                      : CastKind::ClassDowncast);
    }
    if (sourcePointer && target->is(BaseType::TY_INT)) {
      return cast(CastKind::PtrToInt);
    }
    if (source->is(BaseType::TY_INT) && targetPointer) {
      return cast(CastKind::IntToPtr);
    }
    if (sourcePointer && targetPointer) {
      return cast(CastKind::PtrToPtr);
    }
    fail(span, "the cast from {} to {} is not lowered yet", source->toString(), target->toString());
  }

  /// `value as T` for an `any`: what it holds, which must be a \p target (for a union, one of
  /// its members); the program stops otherwise.
  auto castFromAny(ExprId value, Type* target, llvm::SMRange span) -> ExprId {
    if (!target->is(BaseType::TY_UNION)) {
      return makeExpr(target, span, AnyUnbox{.value = value, .checked = true});
    }
    LocalId const out = newLocal(target, span, "cast");
    BlockId const block = inNewBlock([&] {
      LocalId const held = newLocal(typeOfExpr(value), span, "any");
      initLocal(held, value, span);
      // The members are tried in order; none holding it is the failed cast.
      BlockId rest = inNewBlock([&] { emit(span, TrapStmt{"Runtime cast from any failed"}); });
      const auto& members = target->getUnionMembers();
      for (std::uint32_t i = static_cast<std::uint32_t>(members.size()); i-- > 0U;) {
        if (members[i]->is(BaseType::TY_NULL)) {
          continue; // an `any` never holds `null`
        }
        Type* const member = valueType(members[i]);
        BlockId const holds = inNewBlock([&] {
          initLocal(out,
                    makeExpr(target, span,
                             UnionWrap{.value = makeExpr(member, span,
                                                         AnyUnbox{.value = readLocal(held, span)}),
                                       .variantIndex = i}),
                    span);
        });
        rest = inNewBlock([&] {
          emit(span, IfStmt{.cond = makeExpr(boolType(), span,
                                             AnyIs{.value = readLocal(held, span),
                                                   .testType = member,
                                                   .negate = false}),
                            .thenBlock = holds,
                            .elseBlock = rest});
        });
      }
      emitBlock(rest, span);
    });
    return makeExpr(target, span,
                    BlockExpr{.block = block, .tail = makeExpr(target, span, TakeLocal{out})});
  }

  /// Whether the `any` \p value holds a \p tested (for a union: one of its members).
  auto anyHolds(ExprId value, Type* tested, llvm::SMRange span) -> ExprId {
    if (tested->is(BaseType::TY_ANY)) {
      BlockId const evaluated = inNewBlock([&] { emit(span, ExprStmt{.value = value}); });
      return makeExpr(boolType(), span,
                      BlockExpr{.block = evaluated,
                                .tail = makeExpr(boolType(), span, ConstBool{true})});
    }
    if (!tested->is(BaseType::TY_UNION)) {
      return makeExpr(boolType(), span, AnyIs{.value = value, .testType = tested, .negate = false});
    }
    LocalId const held = newLocal(typeOfExpr(value), span, "any");
    LocalId const out = newLocal(boolType(), span, "holds");
    BlockId const block = inNewBlock([&] {
      initLocal(held, value, span);
      ExprId any = makeExpr(boolType(), span, ConstBool{false});
      for (Type* member : tested->getUnionMembers()) {
        if (member->is(BaseType::TY_NULL)) {
          continue;
        }
        any = makeExpr(boolType(), span,
                       ShortCircuit{.isAnd = false,
                                    .lhs = any,
                                    .rhs = makeExpr(boolType(), span,
                                                    AnyIs{.value = readLocal(held, span),
                                                          .testType = valueType(member),
                                                          .negate = false})});
      }
      initLocal(out, any, span);
    });
    return makeExpr(boolType(), span, BlockExpr{.block = block, .tail = readLocal(out, span)});
  }

  auto lowerIs(const IsOp* node) -> ExprId {
    llvm::SMRange const span = node->getSpan();
    bool const negate = node->getOperator() == TokenType::IS_NOT;
    ExprId const value = lowerExpr(node->getLeft());
    Type* const type = typeOfExpr(value);
    Type* const tested = valueType(node->getResolvedRhsType() != nullptr
                                       ? node->getResolvedRhsType()
                                       : checkedType(node->getRight()));
    auto negated = [&](ExprId test) {
      return negate ? makeExpr(boolType(), span, UnaryOp{.op = UnaryOpKind::Not, .operand = test})
                    : test;
    };
    if (type->is(BaseType::TY_UNION)) {
      auto index = unionMemberIndex(type, tested);
      if (!index) {
        // Not a member itself: what the union's `any` holds.
        for (std::uint32_t i = 0; i < type->getUnionMembers().size(); ++i) {
          Type* const member = type->getUnionMembers()[i];
          if (!member->is(BaseType::TY_ANY)) {
            continue;
          }
          LocalId const held = newLocal(type, span, "tested");
          LocalId const out = newLocal(boolType(), span, "is");
          BlockId const block = inNewBlock([&] {
            initLocal(held, value, span);
            ExprId const isAny = makeExpr(
                boolType(), span,
                BinOp{.op = BinOpKind::Eq,
                      .lhs = makeExpr(tagType(), span, UnionTag{readLocal(held, span)}),
                      .rhs = makeExpr(tagType(), span, ConstInt{i})});
            ExprId const holds = makeExpr(
                boolType(), span,
                AnyIs{.value = makeExpr(member, span,
                                        UnionExtract{.value = readLocal(held, span),
                                                     .variantIndex = i}),
                      .testType = tested,
                      .negate = false});
            initLocal(out, makeExpr(boolType(), span,
                                    ShortCircuit{.isAnd = true, .lhs = isAny, .rhs = holds}),
                      span);
          });
          return negated(makeExpr(boolType(), span,
                                  BlockExpr{.block = block, .tail = readLocal(out, span)}));
        }
        fail(span, "testing {} for {}, which is not one of its members", type->toString(),
             tested->toString());
      }
      return negated(makeExpr(boolType(), span,
                              BinOp{.op = BinOpKind::Eq,
                                    .lhs = makeExpr(tagType(), span, UnionTag{value}),
                                    .rhs = makeExpr(tagType(), span, ConstInt{*index})}));
    }
    if (type->is(BaseType::TY_ANY)) {
      return negated(anyHolds(value, tested, span));
    }
    if (type->is(BaseType::TY_TRAIT_EXISTENTIAL) && isClassReference(tested)) {
      return negated(traitHolds(value, tested->getElementType(), span));
    }
    if (isClassReference(type) && isClassReference(tested) && !sameType(type, tested) &&
        TypeUtils::isSubclassOf(tested->getElementType(), type->getElementType())) {
      // `error is NotFound` with `error: IoError`: the class the object is.
      Type* const base = type->getElementType();
      return negated(makeExpr(
          boolType(), span,
          ClassIs{.value = value,
                  .needle =
                      "|" + MangleUtils::getTypeMangledName(span, tested->getElementType()) + "|",
                  .staticAncestry = classAncestry(base, span)}));
    }
    // A value of one type (a union the typechecker narrowed here included): the answer is known,
    // and the value is still evaluated.
    BlockId const evaluated = inNewBlock([&] { emit(span, ExprStmt{.value = value}); });
    return makeExpr(boolType(), span,
                    BlockExpr{.block = evaluated,
                              .tail = makeExpr(boolType(), span,
                                               ConstBool{sameType(type, tested) != negate})});
  }

  // ── Errors ─────────────────────────────────────────────────────────────────

  /// The prelude's `Error` trait: what an error in flight is.
  auto errorTrait(llvm::SMRange span) -> Type* {
    if (errorTraitType == nullptr) {
      for (auto& [path, mod] : modules) {
        if (Stdlib::isPrelude(path) && mod.checker != nullptr) {
          errorTraitType = mod.checker->errorTraitForLowering();
        }
      }
      if (errorTraitType == nullptr) {
        fail(span, "the prelude's `Error` trait is not known here");
      }
    }
    return errorTraitType;
  }
  Type* errorTraitType = nullptr;
  /// How many calls lowering has checked for an error so far: what lowering an expression added
  /// says whether it can throw.
  std::uint64_t errorChecksMade = 0;

  /// \p buffer holds \p length elements from here on: the elements before one that may throw,
  /// which an error then releases with the buffer.
  auto bufferHolds(LocalId buffer, Type* element, std::size_t length, llvm::SMRange span) -> void {
    emit(span,
         ExprStmt{.value = bufferIntrinsic(
                      IntrinsicId::BufferSetLen, voidType(), element,
                      {readLocal(buffer, span),
                       makeExpr(intType(), span, ConstInt{static_cast<std::uint64_t>(length)})},
                      span)});
  }

  /// "path:line:column" of \p span, for an error's trace.
  auto locationText(llvm::SMRange span) -> std::string {
    const llvm::SourceMgr* const sources = analysis.sourceMgr.get();
    unsigned const buffer = sources != nullptr && span.Start.isValid()
                                ? sources->FindBufferContainingLoc(span.Start)
                                : 0U;
    if (buffer == 0U) {
      return {};
    }
    auto const [line, column] = sources->getLineAndColumn(span.Start, buffer);
    return fmt::format("{}:{}:{}", sources->getMemoryBuffer(buffer)->getBufferIdentifier().str(),
                       line, column);
  }

  /// Hands \p error (an `Error`) to the handler around, or out of the function, running what
  /// the blocks it leaves deferred.
  auto throwError(ExprId error, llvm::SMRange span) -> void {
    bool const inHandler = std::ranges::any_of(
        ctx().deferScopes, [](const DeferScope& scope) { return scope.isTryBody; });
    if (!inHandler && (ctx().isTopLevel || fn().isCoroutine)) {
      // Top-level code and async bodies hand every error to a `catch` (the parser writes one
      // where the program has none), whose classes the typechecker proved take them all.
      emit(span, ExprStmt{.value = error});
      emit(span, TrapStmt{"Runtime error: an error no `catch` took"});
      return;
    }
    if (hasDeferredBeforeHandler()) {
      // The error waits while the deferred statements run: they may throw and catch their own.
      LocalId const held = newLocal(typeOfExpr(error), span, "error");
      initLocal(held, error, span);
      runDeferredForExit(Exit::Handler);
      error = makeExpr(typeOfExpr(error), span, TakeLocal{held});
    }
    emit(span, ThrowStmt{.error = error, .location = locationText(span)});
  }

  /// \p value, a call that can leave an error: when it does, \p beforeLeaving runs (on the error
  /// path), then the error goes on as a `throw` would.
  template <typename BeforeLeaving>
  auto checkForError(ExprId value, llvm::SMRange span, BeforeLeaving&& beforeLeaving) -> ExprId {
    ++errorChecksMade;
    BlockId const onError = inNewBlock([&] {
      Type* const trait = errorTrait(span);
      LocalId const held = newLocal(trait, span, "error");
      initLocal(held,
                makeExpr(trait, span,
                         CallIntrinsic{.id = IntrinsicId::ErrorTake, .typeArgs = {}, .args = {}}),
                span);
      beforeLeaving();
      throwError(makeExpr(trait, span, TakeLocal{held}), span);
    });
    return makeExpr(typeOfExpr(value), span, ErrorCheck{.value = value, .onError = onError});
  }

  auto checkForError(ExprId value, llvm::SMRange span) -> ExprId {
    return checkForError(value, span, [] {});
  }

  /// \p value, a call of \p method the program did not write as a call (an operator of an
  /// assignment): checked when the method throws.
  auto checkIfThrows(const Value* method, ExprId value, llvm::SMRange span) -> ExprId {
    Type* const type = method != nullptr ? method->getType() : nullptr;
    return type != nullptr && type->canThrow() ? checkForError(value, span) : value;
  }

  /// \p value, the call \p call; checked for an error when the function it calls can throw (a
  /// constructor's call checks itself: it has an object to destroy).
  auto checkAfterCall(const FuncCall* call, ExprId value) -> ExprId {
    if (call == nullptr || !call->canThrow() || call->buildsObjectThatMayThrow()) {
      return value;
    }
    return checkForError(value, call->getSpan());
  }

  /// `|C|Base|`: the classes an object of \p cls is, which `is` looks for in a trait value.
  auto classAncestry(Type* cls, llvm::SMRange span) -> std::string {
    std::string text = "|";
    for (Type* c = cls; c != nullptr && c->is(BaseType::TY_CLASS); c = c->getClassSuperclass()) {
      text += MangleUtils::getTypeMangledName(span, c) + "|";
    }
    return text;
  }

  /// Whether the trait value \p value holds an object of \p cls (or a subclass of it).
  auto traitHolds(ExprId value, Type* cls, llvm::SMRange span) -> ExprId {
    return makeExpr(
        boolType(), span,
        TraitIs{.value = value, .needle = "|" + MangleUtils::getTypeMangledName(span, cls) + "|"});
  }

  /// `try e`, `try? e` and `try e catch ...` (the parser wrote `try!` and a top-level `try` as a
  /// `catch` that stops the program).
  auto lowerTry(const TryExpr* node) -> ExprId {
    llvm::SMRange const span = node->getSpan();
    if (node->getMode() == TryMode::PROPAGATE) {
      return lowerExpr(node->getOperand());
    }
    Type* const trait = node->getErrorTrait() != nullptr ? node->getErrorTrait() : errorTrait(span);
    Type* resultType = node->isValueDiscarded() || node->getResolvedType() == nullptr
                           ? voidType()
                           : valueType(node->getResolvedType());
    LocalId result = INVALID_ID;
    if (!isVoid(resultType)) {
      result = fn().addLocal(Local{
          .name = "__try" + std::to_string(temporaryCount++),
          .type = resultType,
          .span = span,
          .isMutable = true,
          .isClosurePair = resultType->is(BaseType::TY_FUNCTION),
      });
      fn().blocks[ctx().block].declaredLocals.push_back(result);
    }
    auto store = [&](ExprId value) {
      if (result == INVALID_ID) {
        emit(span, ExprStmt{.value = value});
        return;
      }
      emit(span, AssignStmt{.target = localPlace(result, resultType),
                            .value = convert(value, resultType, span),
                            .isInit = true});
    };
    bool const optional = node->getMode() == TryMode::OPTIONAL;
    // `try?` on code without a value says whether it finished.
    bool const finished = optional && result != INVALID_ID && resultType->is(BaseType::TY_BOOL) &&
                          isVoid(checkedTypeOrVoid(node->getOperand()));
    BlockId const block = inNewBlock([&] {
      BlockId const body = inNewBlock([&] {
        ctx().deferScopes.push_back(
            DeferScope{.deferred = {}, .isLoopBody = false, .isTryBody = true});
        ExprId const value = lowerExpr(node->getOperand());
        ctx().deferScopes.pop_back();
        if (finished) {
          emit(span, ExprStmt{.value = value});
          store(makeExpr(boolType(), span, ConstBool{true}));
        } else if (result != INVALID_ID && !isVoid(typeOfExpr(value))) {
          store(value);
        } else {
          emit(span, ExprStmt{.value = value});
        }
      });
      LocalId error = INVALID_ID;
      BlockId const handler = inNewBlock([&] {
        error = newLocal(trait, span, "caught");
        if (optional) {
          traceHandled(span);
          if (result != INVALID_ID) {
            store(finished ? makeExpr(boolType(), span, ConstBool{false})
                           : makeExpr(types.primitive(BaseType::TY_NULL), span, ConstNull{}));
          }
          return;
        }
        lowerCatchClauses(node, 0U, error, result, resultType, span);
      });
      emit(span, TryStmt{.body = body, .error = error, .handler = handler});
    });
    ExprId const tail = result == INVALID_ID ? makeExpr(voidType(), span, ConstVoid{})
                                             : makeExpr(resultType, span,
                                                        isArcManagedType(resultType)
                                                            ? ExprPayload{TakeLocal{result}}
                                                            : ExprPayload{LocalRef{result}});
    return makeExpr(isVoid(resultType) ? voidType() : resultType, span,
                    BlockExpr{.block = block, .tail = tail});
  }

  auto checkedTypeOrVoid(const Expression* expr) -> Type* {
    Type* const type = expr->getCheckedType();
    return type != nullptr ? type : voidType();
  }

  /// The handler took the error: the places it passed are forgotten.
  auto traceHandled(llvm::SMRange span) -> void {
    emit(span, ExprStmt{.value = makeExpr(voidType(), span,
                                          CallIntrinsic{.id = IntrinsicId::ErrorTraceClear,
                                                        .typeArgs = {},
                                                        .args = {}})});
  }

  /// The clauses of \p node from \p index on, in the handler whose error is the local \p error:
  /// the first whose classes the error is runs; with none left, the error goes on.
  auto lowerCatchClauses(const TryExpr* node, std::size_t index, LocalId error, LocalId result,
                         Type* resultType, llvm::SMRange span) -> void {
    const std::vector<CatchClause>& clauses = node->getClauses();
    if (index >= clauses.size()) {
      throwError(makeExpr(fn().locals[error].type, span, TakeLocal{error}), span);
      return;
    }
    const CatchClause& clause = clauses[index];
    auto runClause = [&] {
      if (!clause.endsProgram) {
        traceHandled(clause.span);
      }
      if (clause.binding != nullptr) {
        bindCaughtError(clause, error);
      }
      ExprId const value = lowerExpr(clause.body.get());
      if (result != INVALID_ID && clause.fallsThrough && !isVoid(typeOfExpr(value))) {
        emit(clause.span, AssignStmt{.target = localPlace(result, resultType),
                                     .value = convert(value, resultType, clause.span),
                                     .isInit = true});
      } else {
        emit(clause.span, ExprStmt{.value = value});
      }
    };
    if (clause.errorTypes.empty()) {
      runClause();
      return;
    }
    ExprId taken = INVALID_ID;
    for (Type* cls : clause.errorTypes) {
      ExprId const test = traitHolds(readLocal(error, clause.span), cls, clause.span);
      taken = taken == INVALID_ID
                  ? test
                  : makeExpr(boolType(), clause.span,
                             ShortCircuit{.isAnd = false, .lhs = taken, .rhs = test});
    }
    BlockId const thenBlock = inNewBlock(runClause);
    BlockId const elseBlock =
        inNewBlock([&] { lowerCatchClauses(node, index + 1U, error, result, resultType, span); });
    emit(clause.span, IfStmt{.cond = taken, .thenBlock = thenBlock, .elseBlock = elseBlock});
  }

  /// The variable of a `catch` clause: the error, as the class it is (`catch e: A`), as their
  /// union (`catch e: A | B`) or as an `Error`.
  auto bindCaughtError(const CatchClause& clause, LocalId error) -> void {
    llvm::SMRange const span = clause.nameSpan;
    Place const place = declareVariable(clause.binding, span);
    Type* const type = place.type;
    ExprId const caught = readLocal(error, span);
    if (clause.errorTypes.empty() || type->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
      emit(span, AssignStmt{.target = place, .value = convert(caught, type, span), .isInit = true});
      return;
    }
    if (clause.errorTypes.size() == 1U) {
      emit(span, AssignStmt{.target = place,
                            .value = convert(makeExpr(types.pointerTo(clause.errorTypes.front()),
                                                      span, TraitUnbox{caught}),
                                             type, span),
                            .isInit = true});
      return;
    }
    // A union: the member the object is.
    std::function<void(std::size_t)> bindFrom = [&](std::size_t i) {
      Type* const cls = clause.errorTypes[i];
      ExprId const object =
          makeExpr(types.pointerTo(cls), span, TraitUnbox{readLocal(error, span)});
      BlockId const thenBlock = inNewBlock([&] {
        emit(span,
             AssignStmt{.target = place, .value = convert(object, type, span), .isInit = true});
      });
      if (i + 1U == clause.errorTypes.size()) {
        emitBlock(thenBlock, span);
        return;
      }
      BlockId const elseBlock = inNewBlock([&] { bindFrom(i + 1U); });
      emit(span, IfStmt{.cond = traitHolds(readLocal(error, span), cls, span),
                        .thenBlock = thenBlock,
                        .elseBlock = elseBlock});
    };
    bindFrom(0U);
  }

  // ── Match, blocks ──────────────────────────────────────────────────────────

  /// `left == right` as a `match` arm tests it.
  auto equalsForMatch(ExprId left, ExprId right, llvm::SMRange span) -> ExprId {
    return lowerEquals(left, right, span);
  }

  auto lowerMatch(const MatchExpr* node) -> ExprId {
    llvm::SMRange const span = node->getSpan();
    Type* const resultType = node->getResolvedType() != nullptr ? valueType(node->getResolvedType())
                                                                : checkedType(node);
    bool const hasValue = !isVoid(resultType);
    LocalId const result = hasValue ? newLocal(resultType, span, "match") : INVALID_ID;
    BlockId const block = inNewBlock([&] {
      ExprId const scrutinee = lowerExpr(node->getScrutinee());
      Type* const scrutineeType = typeOfExpr(scrutinee);
      LocalId const subject = newLocal(scrutineeType, span, "subject");
      fn().locals[subject].isMutable = false;
      initLocal(subject, rememberByte(subject, scrutinee, span), span);

      auto lowerArm = [&](const MatchArm& arm) -> BlockId {
        return inNewBlock([&] {
          if (arm.pattern.kind == MatchPatternKind::VARIANT && !arm.pattern.bindings.empty()) {
            Type* const enumType = scrutineeType;
            const auto& payloadTypes =
                enumType->getEnumVariants()[arm.pattern.resolvedVariantIndex]->payloadTypes;
            for (std::uint32_t i = 0; i < arm.pattern.bindings.size(); ++i) {
              if (arm.pattern.bindings[i] == "_") {
                continue;
              }
              Value* const binding = arm.bodyScope != nullptr
                                         ? arm.bodyScope->lookup(arm.pattern.bindings[i])
                                         : nullptr;
              if (binding == nullptr || i >= payloadTypes.size()) {
                fail(arm.pattern.span, "the pattern binds '{}' to nothing", arm.pattern.bindings[i]);
              }
              Place const target = declareVariable(binding, arm.pattern.span);
              ExprId const payload = makeExpr(
                  payloadTypes[i], arm.pattern.span,
                  EnumPayload{.value = readLocal(subject, arm.pattern.span),
                              .variantIndex = arm.pattern.resolvedVariantIndex,
                              .fieldIndex = i});
              emit(arm.pattern.span,
                   AssignStmt{.target = target,
                              .value = convert(payload, target.type, arm.pattern.span),
                              .isInit = true});
            }
          }
          ExprId const value = lowerExpr(arm.body.get());
          if (hasValue && arm.fallsThrough && !isVoid(typeOfExpr(value))) {
            initLocal(result, convert(value, resultType, arm.body->getSpan()), arm.body->getSpan());
          } else {
            emit(arm.body->getSpan(), ExprStmt{.value = value});
          }
        });
      };

      if (node->getUsesEnumDispatch()) {
        // A variant known while compiling (`match platform.os`): only its arm is lowered.
        if (const auto* known = std::get_if<EnumMake>(&fn().exprs[scrutinee].payload);
            known != nullptr && known->payloads.empty()) {
          std::uint32_t const variant = known->variantIndex;
          const MatchArm* taken = nullptr;
          for (const MatchArm& arm : node->getArms()) {
            bool const matches = arm.pattern.kind == MatchPatternKind::VARIANT
                                     ? arm.pattern.resolvedVariantIndex == variant
                                     : true;
            if (matches && (taken == nullptr || arm.pattern.kind == MatchPatternKind::VARIANT)) {
              taken = &arm;
              if (arm.pattern.kind == MatchPatternKind::VARIANT) {
                break;
              }
            }
          }
          if (taken != nullptr) {
            emitBlock(lowerArm(*taken), span);
          }
          return;
        }
        SwitchStmt dispatch;
        dispatch.scrutinee = makeExpr(tagType(), span, EnumTag{readLocal(subject, span)});
        for (const MatchArm& arm : node->getArms()) {
          BlockId const body = lowerArm(arm);
          if (arm.pattern.kind == MatchPatternKind::VARIANT) {
            dispatch.cases.push_back(
                SwitchCase{.tagValue = arm.pattern.resolvedVariantIndex, .body = body});
          } else {
            dispatch.defaultBlock = body;
          }
        }
        emit(span, std::move(dispatch));
        return;
      }
      // Value patterns: tested in order.
      const auto& arms = node->getArms();
      BlockId rest = INVALID_ID;
      std::size_t count = arms.size();
      if (count > 0U && (arms[count - 1U].pattern.kind == MatchPatternKind::WILDCARD ||
                         arms[count - 1U].pattern.kind == MatchPatternKind::ELSE_)) {
        rest = lowerArm(arms[count - 1U]);
        --count;
      }
      for (std::size_t i = count; i-- > 0U;) {
        const MatchArm& arm = arms[i];
        if (arm.pattern.valueExpr == nullptr) {
          fail(arm.pattern.span, "this kind of pattern is not lowered yet");
        }
        BlockId const test = inNewBlock([&] {
          ExprId const pattern = lowerExpr(arm.pattern.valueExpr.get());
          ExprId const matches =
              equalsForMatch(readLocal(subject, arm.pattern.span),
                             convert(pattern, scrutineeType, arm.pattern.span), arm.pattern.span);
          emit(arm.pattern.span,
               IfStmt{.cond = matches, .thenBlock = lowerArm(arm), .elseBlock = rest});
        });
        rest = test;
      }
      if (rest != INVALID_ID) {
        emitBlock(rest, span);
      }
    });
    return makeExpr(hasValue ? resultType : voidType(), span,
                    BlockExpr{.block = block,
                              .tail = hasValue ? makeExpr(resultType, span, TakeLocal{result})
                                               : INVALID_ID});
  }

  auto lowerBlockExpr(const lesma::BlockExpr* node) -> ExprId {
    llvm::SMRange const span = node->getSpan();
    Type* const type = node->getResolvedType() != nullptr ? valueType(node->getResolvedType())
                                                          : checkedType(node);
    bool const hasValue = !isVoid(type) && node->getTailExpr() != nullptr;
    LocalId const result = hasValue ? newLocal(type, span, "block") : INVALID_ID;
    BlockId const block = inNewBlock([&] {
      lowerStatements(node->getBody());
      if (node->getTailExpr() == nullptr) {
        return;
      }
      ExprId const tail = lowerExpr(node->getTailExpr());
      if (hasValue) {
        initLocal(result, convert(tail, type, span), span);
      } else {
        emit(span, ExprStmt{.value = tail});
      }
    });
    return makeExpr(hasValue ? type : voidType(), span,
                    BlockExpr{.block = block,
                              .tail = hasValue ? makeExpr(type, span, TakeLocal{result})
                                               : INVALID_ID});
  }

  // ── Text, collections ──────────────────────────────────────────────────────

  auto concatText(ExprId text, ExprId tail, llvm::SMRange span) -> ExprId {
    return callNamedMethod(
        text, std::string{*OperatorUtils::getBinaryOperatorName(TokenType::PLUS)}, {tail}, span);
  }

  /// The `str()` of a class or enum that declares one.
  auto textMethodOf(Type* type) -> ResolvedMethodCallInfo {
    Type* const nominal = TypeUtils::pointeeOrSelf(type);
    if (nominal == nullptr || !nominal->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM})) {
      return {};
    }
    ResolvedMethodCallInfo text = checker().resolveMethodForLowering(valueType(nominal), "str", {});
    // A free function taking the value first is not the type's own text.
    if (text.method != nullptr && text.method->getMemberDeclaredInClass() == nullptr) {
      return {};
    }
    return text;
  }

  /// Whether a value of \p type has text: what interpolation accepts, on concrete types.
  auto hasText(Type* type) -> bool {
    std::unordered_set<Type*> visiting;
    auto has = [&](auto&& self, Type* at) -> bool {
      at = TypeUtils::pointeeOrSelf(at);
      if (at == nullptr) {
        return false;
      }
      if (isNumeric(at) || at->is(BaseType::TY_BOOL) || at->is(BaseType::TY_STRING)) {
        return true;
      }
      if (!visiting.insert(at).second) {
        return true; // a recursive type: written as far as its parts are
      }
      bool result = false;
      if (at->is(BaseType::TY_UNION)) {
        result = std::ranges::all_of(at->getUnionMembers(), [&](Type* member) {
          return member->is(BaseType::TY_NULL) || self(self, member);
        });
      } else if (at->is(BaseType::TY_TUPLE)) {
        result = std::ranges::all_of(at->getFields(),
                                     [&](Field* field) { return self(self, field->type); });
      } else if (at->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
        result = checker().traitCallForLowering(at, "str", {}).has_value();
      } else if (textMethodOf(at).method != nullptr) {
        // Its `str()`; a specialization's (`list<T>.str()`) writes its type arguments.
        result = std::ranges::all_of(at->getSpecializationArgs(),
                                     [&](Type* arg) { return self(self, arg); });
      } else if (at->is(BaseType::TY_ENUM)) {
        result = std::ranges::all_of(at->getEnumVariants(), [&](const EnumVariant* variant) {
          return std::ranges::all_of(variant->payloadTypes,
                                     [&](Type* payload) { return self(self, payload); });
        });
      }
      visiting.erase(at);
      return result;
    };
    return has(has, type);
  }

  /// \p value as text, as interpolation writes it; with \p quote, as an element of a list, a
  /// tuple or an enum is written (a string in quotes).
  auto textOf(ExprId value, Type* strType, llvm::SMRange span, bool quote = false) -> ExprId {
    Type* const type = typeOfExpr(value);
    if (type->isEqual(strType)) {
      return quote ? callNamedMethod(value, "__quoted", {}, span) : value;
    }
    if (isNumeric(type) || type->is(BaseType::TY_BOOL) || type->is(BaseType::TY_STRING)) {
      return makeExpr(strType, span, FormatToStr{.value = value});
    }
    if (type->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
      return callTraitMethod(value, "str", {}, span);
    }
    if (ResolvedMethodCallInfo const text = textMethodOf(type); text.method != nullptr) {
      return callMethod(text.method, value, {}, text.traitBoundSubs, span);
    }
    if (!type->isOneOf({BaseType::TY_UNION, BaseType::TY_TUPLE, BaseType::TY_ENUM})) {
      fail(span, "a {} has no text", type->toString());
    }
    // An aggregate is held, then written part by part.
    LocalId const out = newLocal(strType, span, "text");
    BlockId const block = inNewBlock([&] {
      LocalId const held = newLocal(type, span, "shown");
      initLocal(held, value, span);
      auto literal = [&](const std::string& text) {
        return makeExpr(strType, span, ConstStr{text});
      };
      // `name(a, b)`; a one-element tuple is `(a,)`.
      auto parenthesized = [&](const std::string& name, const std::vector<ExprId>& parts) {
        ExprId text = literal(name + "(");
        for (std::size_t i = 0; i < parts.size(); ++i) {
          if (i > 0U) {
            text = concatText(text, literal(", "), span);
          }
          text = concatText(text, textOf(parts[i], strType, span, /*quote=*/true), span);
        }
        return concatText(text, literal(name.empty() && parts.size() == 1U ? ",)" : ")"), span);
      };
      if (type->is(BaseType::TY_TUPLE)) {
        std::vector<ExprId> parts;
        const auto& fields = type->getFields();
        for (std::uint32_t i = 0; i < fields.size(); ++i) {
          parts.push_back(makeExpr(fields[i]->type, span,
                                   TupleGet{.tuple = readLocal(held, span), .index = i}));
        }
        initLocal(out, parenthesized("", parts), span);
        return;
      }
      SwitchStmt byTag;
      if (type->is(BaseType::TY_UNION)) {
        // The member it holds, as that member alone is written.
        byTag.scrutinee = makeExpr(tagType(), span, UnionTag{readLocal(held, span)});
        const auto& members = type->getUnionMembers();
        for (std::uint32_t i = 0; i < members.size(); ++i) {
          BlockId const arm = inNewBlock([&] {
            initLocal(out,
                      members[i]->is(BaseType::TY_NULL)
                          ? literal("null")
                          : textOf(makeExpr(members[i], span,
                                            UnionExtract{.value = readLocal(held, span),
                                                         .variantIndex = i}),
                                   strType, span, quote),
                      span);
          });
          byTag.cases.push_back(SwitchCase{.tagValue = i, .body = arm});
        }
      } else {
        // The variant's name, with what it holds in parentheses (`Circle(1.5)`).
        byTag.scrutinee = makeExpr(tagType(), span, EnumTag{readLocal(held, span)});
        const auto& variants = type->getEnumVariants();
        for (std::uint32_t i = 0; i < variants.size(); ++i) {
          BlockId const arm = inNewBlock([&] {
            std::vector<ExprId> parts;
            for (std::uint32_t j = 0; j < variants[i]->payloadTypes.size(); ++j) {
              parts.push_back(makeExpr(variants[i]->payloadTypes[j], span,
                                       EnumPayload{.value = readLocal(held, span),
                                                   .variantIndex = i,
                                                   .fieldIndex = j}));
            }
            initLocal(out,
                      parts.empty() ? literal(variants[i]->name)
                                    : parenthesized(variants[i]->name, parts),
                      span);
          });
          byTag.cases.push_back(SwitchCase{.tagValue = i, .body = arm});
        }
      }
      emit(span, std::move(byTag));
    });
    return makeExpr(strType, span,
                    BlockExpr{.block = block, .tail = makeExpr(strType, span, TakeLocal{out})});
  }

  /// `__describe(value)`: its text as an element's, or `<Type>` for a type without text.
  auto lowerDescribe(ExprId value, Type* strType, llvm::SMRange span) -> ExprId {
    if (hasText(typeOfExpr(value))) {
      return textOf(value, strType, span, /*quote=*/true);
    }
    BlockId const evaluated = inNewBlock([&] { emit(span, ExprStmt{.value = value}); });
    return makeExpr(
        strType, span,
        BlockExpr{.block = evaluated,
                  .tail = makeExpr(strType, span,
                                   ConstStr{"<" + TypeUtils::pointeeOrSelf(typeOfExpr(value))
                                                      ->toString() + ">"})});
  }

  /// `__caller_location()`: "path:line:column" of the call; as a parameter's default, of the
  /// call that leaves the argument out.
  auto lowerCallerLocation(Type* strType, llvm::SMRange span) -> ExprId {
    llvm::SMRange const at = defaultsOfCall.Start.isValid() ? defaultsOfCall : span;
    std::string text = "<unknown>";
    const llvm::SourceMgr* const sources = analysis.sourceMgr.get();
    unsigned const buffer = sources != nullptr && at.Start.isValid()
                                ? sources->FindBufferContainingLoc(at.Start)
                                : 0U;
    if (buffer != 0U) {
      auto const [line, column] = sources->getLineAndColumn(at.Start, buffer);
      text = fmt::format("{}:{}:{}", sources->getMemoryBuffer(buffer)->getBufferIdentifier().str(),
                         line, column);
    }
    return makeExpr(strType, span, ConstStr{text});
  }
  /// While the defaults of a call's missing arguments are lowered: the call.
  llvm::SMRange defaultsOfCall{};

  auto lowerInterpolation(const StringInterpolation* node) -> ExprId {
    llvm::SMRange const span = node->getSpan();
    Type* const strType = node->getResolvedStrClassType() != nullptr
                              ? valueType(node->getResolvedStrClassType())
                              : checkedType(node);
    const auto& chunks = node->getChunks();
    auto parts = node->getExprs();
    // Fast path: `"prefix${int}"` -> one single `__lesma_rt_str_lit_i64` allocation.
    if (parts.size() == 1U && chunks.size() == 2U && !chunks[0].empty() && chunks[1].empty()) {
      ExprId const value = lowerExpr(parts[0]);
      Type* const valType = typeOfExpr(value);
      if (valType != nullptr && valType->is(BaseType::TY_INT) &&
          (valType->isSigned() || valType->getIntWidth() < 64U)) {
        return makeExpr(strType, span, FormatToStr{.value = value, .prefix = chunks[0]});
      }
      return concatText(makeExpr(strType, span, ConstStr{chunks[0]}),
                        textOf(value, strType, parts[0]->getSpan()), span);
    }
    std::vector<ExprId> pieces;
    for (std::size_t i = 0; i < chunks.size() || i < parts.size(); ++i) {
      if (i < chunks.size() && !chunks[i].empty()) {
        pieces.push_back(makeExpr(strType, span, ConstStr{chunks[i]}));
      }
      if (i < parts.size()) {
        pieces.push_back(textOf(lowerExpr(parts[i]), strType, parts[i]->getSpan()));
      }
    }
    if (pieces.empty()) {
      return makeExpr(strType, span, ConstStr{""});
    }
    ExprId text = pieces.front();
    for (std::size_t i = 1; i < pieces.size(); ++i) {
      text = concatText(text, pieces[i], span);
    }
    return text;
  }

  auto lowerListLiteral(const ListLiteral* node) -> ExprId {
    llvm::SMRange const span = node->getSpan();
    Type* const type = node->getResolvedType() != nullptr ? valueType(node->getResolvedType())
                                                          : checkedType(node);
    Type* const cls = TypeUtils::pointeeOrSelf(type);
    if (!cls->is(BaseType::TY_CLASS) || mentionsTypeParameter(cls)) {
      fail(span, "a list literal of type {}", type->toString());
    }
    requireClass(cls, span);
    const auto& fields = cls->getFields();
    if (!fields.empty() && fields[0]->type != nullptr && fields[0]->type->is(BaseType::TY_ARRAY) &&
        fields[0]->type->getElementType() != nullptr) {
      Type* const bufType = fields[0]->type;
      Type* const elemType = valueType(bufType->getElementType());
      auto elements = node->getElements();
      LocalId const list = newLocal(type, span, "list");
      BlockId const block = inNewBlock([&] {
        LocalId const buf = newLocal(bufType, span, "list.buf");
        initLocal(list, makeExpr(type, span, AllocClass{cls}), span);
        initLocal(buf, bufferIntrinsic(IntrinsicId::BufferNew, bufType, elemType, {}, span), span);
        if (!elements.empty()) {
          ExprId const count =
              makeExpr(intType(), span, ConstInt{static_cast<std::uint64_t>(elements.size())});
          emit(span, ExprStmt{.value = bufferIntrinsic(IntrinsicId::BufferReserve, voidType(),
                                                       elemType, {readLocal(buf, span), count},
                                                       span)});
          for (std::size_t i = 0; i < elements.size(); ++i) {
            llvm::SMRange const itemSpan = elements[i]->getSpan();
            std::uint64_t const checksBefore = errorChecksMade;
            ExprId const val = convert(lowerExpr(elements[i]), elemType, itemSpan);
            if (i > 0U && errorChecksMade != checksBefore) {
              bufferHolds(buf, elemType, i, itemSpan);
            }
            ExprId const idx =
                makeExpr(intType(), itemSpan, ConstInt{static_cast<std::uint64_t>(i)});
            emit(itemSpan,
                 ExprStmt{.value = bufferIntrinsic(IntrinsicId::BufferInitUnchecked, voidType(),
                                                   elemType, {readLocal(buf, itemSpan), idx, val},
                                                   itemSpan)});
          }
          emit(span, ExprStmt{.value = bufferIntrinsic(IntrinsicId::BufferSetLen, voidType(),
                                                       elemType, {readLocal(buf, span), count},
                                                       span)});
        }
        emit(span, AssignStmt{.target = Place{.kind = PlaceKind::Field,
                                              .base = readLocal(list, span),
                                              .fieldIndex = 0U,
                                              .type = bufType},
                              .value = makeExpr(bufType, span, TakeLocal{buf}),
                              .isInit = true});
      });
      return makeExpr(type, span,
                      BlockExpr{.block = block, .tail = makeExpr(type, span, TakeLocal{list})});
    }
    LocalId const list = newLocal(type, span, "list");
    BlockId const block = inNewBlock([&] {
      initLocal(list, makeExpr(type, span, AllocClass{cls}), span);
      emit(span, ExprStmt{.value = callNamedMethod(readLocal(list, span), "new", {}, span)});
      for (Expression* element : node->getElements()) {
        emit(element->getSpan(),
             ExprStmt{.value = callNamedMethod(readLocal(list, span), "push",
                                               {lowerExpr(element)}, element->getSpan())});
      }
    });
    return makeExpr(type, span,
                    BlockExpr{.block = block, .tail = makeExpr(type, span, TakeLocal{list})});
  }

  auto lowerDictLiteral(const DictLiteral* node) -> ExprId {
    llvm::SMRange const span = node->getSpan();
    Type* const type = node->getResolvedType() != nullptr ? valueType(node->getResolvedType())
                                                          : checkedType(node);
    Type* const cls = TypeUtils::pointeeOrSelf(type);
    if (!cls->is(BaseType::TY_CLASS) || mentionsTypeParameter(cls)) {
      fail(span, "a dict literal of type {}", type->toString());
    }
    auto keys = node->getKeys();
    auto values = node->getValues();
    requireClass(cls, span);
    const auto& fields = cls->getFields();
    if (fields.size() >= 2U && fields[0]->type != nullptr && fields[1]->type != nullptr &&
        fields[0]->type->is(BaseType::TY_ARRAY) && fields[1]->type->is(BaseType::TY_ARRAY) &&
        fields[0]->type->getElementType() != nullptr &&
        fields[1]->type->getElementType() != nullptr) {
      Type* const keyBufType = fields[0]->type;
      Type* const valBufType = fields[1]->type;
      Type* const keyType = valueType(keyBufType->getElementType());
      Type* const valType = valueType(valBufType->getElementType());
      std::size_t const pairCount = std::min(keys.size(), values.size());
      LocalId const dict = newLocal(type, span, "dict");
      BlockId const block = inNewBlock([&] {
        LocalId const kbuf = newLocal(keyBufType, span, "dict.keys");
        LocalId const vbuf = newLocal(valBufType, span, "dict.vals");
        initLocal(dict, makeExpr(type, span, AllocClass{cls}), span);
        initLocal(kbuf, bufferIntrinsic(IntrinsicId::BufferNew, keyBufType, keyType, {}, span),
                  span);
        initLocal(vbuf, bufferIntrinsic(IntrinsicId::BufferNew, valBufType, valType, {}, span),
                  span);
        if (pairCount > 0U) {
          ExprId const count =
              makeExpr(intType(), span, ConstInt{static_cast<std::uint64_t>(pairCount)});
          emit(span, ExprStmt{.value = bufferIntrinsic(IntrinsicId::BufferReserve, voidType(),
                                                       keyType, {readLocal(kbuf, span), count},
                                                       span)});
          emit(span, ExprStmt{.value = bufferIntrinsic(IntrinsicId::BufferReserve, voidType(),
                                                       valType, {readLocal(vbuf, span), count},
                                                       span)});
          for (std::size_t i = 0; i < pairCount; ++i) {
            llvm::SMRange const kSpan = keys[i]->getSpan();
            llvm::SMRange const vSpan = values[i]->getSpan();
            std::uint64_t checksBefore = errorChecksMade;
            ExprId const keyVal = convert(lowerExpr(keys[i]), keyType, kSpan);
            if (i > 0U && errorChecksMade != checksBefore) {
              bufferHolds(kbuf, keyType, i, kSpan);
              bufferHolds(vbuf, valType, i, kSpan);
            }
            ExprId const idxK = makeExpr(intType(), kSpan, ConstInt{static_cast<std::uint64_t>(i)});
            emit(kSpan,
                 ExprStmt{.value = bufferIntrinsic(IntrinsicId::BufferInitUnchecked, voidType(),
                                                   keyType, {readLocal(kbuf, kSpan), idxK, keyVal},
                                                   kSpan)});
            checksBefore = errorChecksMade;
            ExprId const valVal = convert(lowerExpr(values[i]), valType, vSpan);
            if (errorChecksMade != checksBefore) {
              bufferHolds(kbuf, keyType, i + 1U, vSpan);
              bufferHolds(vbuf, valType, i, vSpan);
            }
            ExprId const idxV = makeExpr(intType(), vSpan, ConstInt{static_cast<std::uint64_t>(i)});
            emit(vSpan,
                 ExprStmt{.value = bufferIntrinsic(IntrinsicId::BufferInitUnchecked, voidType(),
                                                   valType, {readLocal(vbuf, vSpan), idxV, valVal},
                                                   vSpan)});
          }
          emit(span, ExprStmt{.value = bufferIntrinsic(IntrinsicId::BufferSetLen, voidType(),
                                                       keyType, {readLocal(kbuf, span), count},
                                                       span)});
          emit(span, ExprStmt{.value = bufferIntrinsic(IntrinsicId::BufferSetLen, voidType(),
                                                       valType, {readLocal(vbuf, span), count},
                                                       span)});
        }
        emit(span, AssignStmt{.target = Place{.kind = PlaceKind::Field,
                                              .base = readLocal(dict, span),
                                              .fieldIndex = 0U,
                                              .type = keyBufType},
                              .value = makeExpr(keyBufType, span, TakeLocal{kbuf}),
                              .isInit = true});
        emit(span, AssignStmt{.target = Place{.kind = PlaceKind::Field,
                                              .base = readLocal(dict, span),
                                              .fieldIndex = 1U,
                                              .type = valBufType},
                              .value = makeExpr(valBufType, span, TakeLocal{vbuf}),
                              .isInit = true});
      });
      return makeExpr(type, span,
                      BlockExpr{.block = block, .tail = makeExpr(type, span, TakeLocal{dict})});
    }
    LocalId const dict = newLocal(type, span, "dict");
    BlockId const block = inNewBlock([&] {
      initLocal(dict, makeExpr(type, span, AllocClass{cls}), span);
      emit(span, ExprStmt{.value = callNamedMethod(readLocal(dict, span), "new", {}, span)});
      for (std::size_t i = 0; i < keys.size() && i < values.size(); ++i) {
        ExprId const key = lowerExpr(keys[i]);
        ExprId const value = lowerExpr(values[i]);
        emit(keys[i]->getSpan(),
             ExprStmt{.value = callNamedMethod(readLocal(dict, span),
                                               std::string{OperatorUtils::SUBSCRIPT_SET_NAME},
                                               {key, value}, keys[i]->getSpan())});
      }
    });
    return makeExpr(type, span,
                    BlockExpr{.block = block, .tail = makeExpr(type, span, TakeLocal{dict})});
  }

  auto lowerTupleLiteral(const TupleLiteral* node) -> ExprId {
    llvm::SMRange const span = node->getSpan();
    Type* const type = node->getResolvedType() != nullptr ? node->getResolvedType()
                                                          : checkedType(node);
    if (!type->is(BaseType::TY_TUPLE)) {
      fail(span, "a tuple literal of type {}", type->toString());
    }
    const auto& fields = type->getFields();
    llvm::SmallVector<ExprId, 4> elements;
    std::size_t i = 0;
    for (Expression* element : node->getElements()) {
      if (i >= fields.size()) {
        fail(span, "a tuple literal with more elements than its type");
      }
      elements.push_back(convert(lowerExpr(element), fields[i++]->type, element->getSpan()));
    }
    return makeExpr(type, span, TupleMake{std::move(elements)});
  }
};

} // namespace

auto lowerProgram(const AnalysisResult& analysis, const LowerOptions& options) -> Program {
  return ProgramLowerer(analysis, options).run();
}

} // namespace lesma::ir
