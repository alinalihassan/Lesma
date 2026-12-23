#include "liblesma/Backend/LlvmEmitter.h"

#include <cmath>
#include <cstdlib>
#include <optional>
#include <string>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include <llvm/Bitcode/BitcodeWriter.h>
#include <llvm/BinaryFormat/Dwarf.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DIBuilder.h>
#include <llvm/IR/DebugInfoMetadata.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/MDBuilder.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/raw_ostream.h>

#include "liblesma/Backend/BackendSupport.h"
#include "liblesma/Backend/CodegenError.h"
#include "liblesma/Backend/CodegenRuntimeNames.h"
#include "liblesma/Backend/LlvmTypeLayout.h"
#include "liblesma/Backend/MangleUtils.h"
#include "liblesma/Backend/ObjectCache.h"
#include "liblesma/Common/Intrinsics.h"
#include "liblesma/Common/LesmaVersion.h"
#include "liblesma/Common/Stdlib.h"
#include "liblesma/Common/Utils.h"
#include "liblesma/IR/ArcLower.h"
#include "liblesma/IR/Lower.h"
#include "liblesma/IR/Traverse.h"
#include "liblesma/Symbol/TypeUtils.h"

namespace lesma::backend {

namespace {

/// Writes a LesmaIR program as one LLVM module: an LLVM construct per node, with every layout
/// rule in LlvmTypeLayout. Nothing is decided here; what cannot be written yet is an error.
class ProgramEmitter {
public:
  ProgramEmitter(const ir::Program& program, llvm::LLVMContext& ctx, const llvm::DataLayout& dl,
                 const llvm::Triple& triple, const EmitOptions& options)
      : program(program), options(options),
        llvmMod(std::make_unique<llvm::Module>(std::string{codegen::runtime::LLVM_MODULE_NAME},
                                               ctx)),
        builder(ctx),
        layout(*llvmMod, builder, options.arcDebug, options.arcTrace,
               /*singleThreaded=*/program.functionByName.contains("main") &&
                   !program.startsThreads,
               /*isProgramModule=*/program.functionByName.contains("main")) {
    llvmMod->setDataLayout(dl);
    llvmMod->setTargetTriple(triple);
  }

  auto emit() -> std::unique_ptr<llvm::Module> {
    hasMain = program.functionByName.contains("main");
    beginDebugInfo();
    // The object with `main` defines what the whole program shares; a module's object names it.
    // The flag is never set in a program that starts no thread: its counts are plain increments.
    llvm::GlobalVariable* const threadsActive = layout.getOrCreateArcThreadsActiveFlag(hasMain);
    if (hasMain) {
      threadsActive->setConstant(!program.startsThreads);
    }
    layout.setDeinitsOf([this](Type* cls) {
      std::vector<llvm::Function*> deinits;
      if (const ir::ClassInfo* info = classInfo(cls)) {
        for (const std::string& name : info->deinits) {
          deinits.push_back(functionNamed(name, {}));
        }
      }
      return deinits;
    });
    for (const ir::Global& global : program.globals) {
      llvm::Type* const type = layout.getStoredType(global.type);
      auto* variable = new llvm::GlobalVariable(
          *llvmMod, type, false, linkageOf(global.linkage),
          global.isDefined ? llvm::Constant::getNullValue(type) : nullptr, global.mangledName);
      hideShared(variable);
      globals.push_back(variable);
    }
    if (hasMain) {
      emitProgramArguments();
    }
    for (const ir::ExternDecl& external : program.externs) {
      llvm::FunctionCallee callee =
          llvmMod->getOrInsertFunction(external.name, externType(external.type, external.isVarArgs));
      if (auto* fn = llvm::dyn_cast<llvm::Function>(callee.getCallee())) {
        layout.applyRuntimeAttrs(fn);
      }
      externs.push_back(callee);
    }
    for (const ir::Function& fn : program.functions) {
      funcs.push_back(declareFunction(fn));
    }
    for (ir::FuncId id = 0; id < program.functions.size(); ++id) {
      if (program.functions[id].hasBody()) {
        emitFunctionBody(program.functions[id], funcs[id]);
      }
    }
    endDebugInfo();
    return std::move(llvmMod);
  }

private:
  const ir::Program& program;
  const EmitOptions& options;
  std::unique_ptr<llvm::Module> llvmMod;
  llvm::IRBuilder<> builder;
  LlvmTypeLayout layout;

  // ── Debug info (`-g`) ──────────────────────────────────────────────────────

  std::unique_ptr<llvm::DIBuilder> debug;
  llvm::DICompileUnit* debugUnit = nullptr;
  llvm::DISubroutineType* debugFunctionType = nullptr;
  std::unordered_map<std::string, llvm::DIFile*> debugFiles;

  auto debugFile(const std::string& path) -> llvm::DIFile* {
    auto [found, added] = debugFiles.try_emplace(path, nullptr);
    if (added) {
      llvm::SmallString<512> native(path);
      llvm::sys::path::native(native);
      llvm::StringRef const full = native.empty() ? llvm::StringRef("<stdin>") : native.str();
      llvm::StringRef const dir = llvm::sys::path::parent_path(full);
      found->second = debug->createFile(llvm::sys::path::filename(full),
                                        dir.empty() ? llvm::StringRef(".") : dir);
    }
    return found->second;
  }

  auto beginDebugInfo() -> void {
    if (options.debugSources == nullptr) {
      return;
    }
    debug = std::make_unique<llvm::DIBuilder>(*llvmMod);
    // The unit is the program's file (the object's first function is `main`, or the module's
    // initializer).
    std::string const unitFile = program.functions.empty() ? std::string() : program.functions.front().home;
    debugUnit = debug->createCompileUnit(llvm::dwarf::DW_LANG_C99, debugFile(unitFile),
                                         std::string("Lesma ") + LESMA_VERSION, options.optimized,
                                         "", 0U, llvm::StringRef(),
                                         llvm::DICompileUnit::DebugEmissionKind::FullDebug);
    debugFunctionType = debug->createSubroutineType(
        debug->getOrCreateTypeArray(llvm::ArrayRef<llvm::Metadata*>{}));
    llvmMod->addModuleFlag(llvm::Module::Warning, "Debug Info Version",
                           llvm::DEBUG_METADATA_VERSION);
    llvmMod->addModuleFlag(llvm::Module::Warning, "Dwarf Version", llvm::dwarf::DWARF_VERSION);
  }

  auto endDebugInfo() -> void {
    if (debug == nullptr) {
      return;
    }
    // The functions the emitter writes itself (helpers, thunks) are not the program's: what
    // was written into them while a function of the program was open has no place there.
    for (llvm::Function& function : *llvmMod) {
      if (function.getSubprogram() != nullptr) {
        continue;
      }
      for (llvm::BasicBlock& block : function) {
        for (llvm::Instruction& instruction : block) {
          instruction.setDebugLoc(llvm::DebugLoc());
        }
      }
    }
    debug->finalize();
  }

  /// The line and column of \p span's start, or 0s outside the program's sources.
  auto debugPosition(llvm::SMRange span) const -> std::pair<unsigned, unsigned> {
    if (options.debugSources == nullptr || !span.Start.isValid()) {
      return {0U, 0U};
    }
    unsigned const buffer = options.debugSources->FindBufferContainingLoc(span.Start);
    if (buffer == 0U) {
      return {0U, 0U};
    }
    return options.debugSources->getLineAndColumn(span.Start, buffer);
  }

  /// From here on, what is written belongs to \p span (of the function being written).
  auto atSource(llvm::SMRange span) -> void {
    llvm::DISubprogram* const subprogram =
        debug != nullptr && cur.llvmFn != nullptr ? cur.llvmFn->getSubprogram() : nullptr;
    if (subprogram == nullptr) {
      return;
    }
    auto const [line, column] = debugPosition(span);
    if (line != 0U) {
      builder.SetCurrentDebugLocation(
          llvm::DILocation::get(llvmMod->getContext(), line, column, subprogram));
    }
  }

  /// A debugger's type for a variable of \p type: numbers as they are, anything else by name.
  auto debugType(Type* type) -> llvm::DIType* {
    std::string const name = type != nullptr ? type->toString() : "void";
    if (type != nullptr && type->is(BaseType::TY_INT)) {
      return debug->createBasicType(name, type->getIntWidth(),
                                    type->isSigned() ? llvm::dwarf::DW_ATE_signed
                                                     : llvm::dwarf::DW_ATE_unsigned);
    }
    if (type != nullptr && type->isFloatingPoint()) {
      return debug->createBasicType(name, type->is(BaseType::TY_FLOAT32) ? 32U : 64U,
                                    llvm::dwarf::DW_ATE_float);
    }
    if (type != nullptr && type->is(BaseType::TY_BOOL)) {
      return debug->createBasicType(name, 8U, llvm::dwarf::DW_ATE_boolean);
    }
    std::uint64_t const bits = type != nullptr ? layout.typeAllocSize(layout.getStoredType(type)) * 8U : 0U;
    return bits == 64U ? static_cast<llvm::DIType*>(debug->createPointerType(
                             debug->createUnspecifiedType(name), 64U))
                       : debug->createUnspecifiedType(name);
  }

  /// Describes the function being written and its named variables.
  auto describeFunction(const ir::Function& fn) -> void {
    if (debug == nullptr) {
      builder.SetCurrentDebugLocation(llvm::DebugLoc());
      return;
    }
    llvm::DIFile* const file = debugFile(fn.home);
    unsigned const line = debugPosition(fn.span).first;
    llvm::DISubprogram* const subprogram = debug->createFunction(
        file, fn.name, cur.llvmFn->getName(), file, line, debugFunctionType, line,
        llvm::DINode::FlagPrototyped,
        llvm::DISubprogram::toSPFlags(cur.llvmFn->hasLocalLinkage(), /*IsDefinition=*/true,
                                      options.optimized));
    cur.llvmFn->setSubprogram(subprogram);
    auto* const start = llvm::DILocation::get(llvmMod->getContext(), line, 0U, subprogram);
    builder.SetCurrentDebugLocation(start);
    for (ir::LocalId id = 0; id < fn.locals.size(); ++id) {
      const ir::Local& local = fn.locals[id];
      if (local.name.empty() || local.name.starts_with("__") || local.isBoxed) {
        continue; // the compiler's own, or a box (whose value is behind it)
      }
      unsigned const at = std::max(debugPosition(local.span).first, line);
      llvm::DILocalVariable* const variable =
          local.isParam ? debug->createParameterVariable(subprogram, local.name, id + 1U, file, at,
                                                         debugType(local.type))
                        : debug->createAutoVariable(subprogram, local.name, file, at,
                                                    debugType(local.type));
      debug->insertDeclare(cur.slots[id], variable, debug->createExpression(),
                           llvm::DILocation::get(llvmMod->getContext(), at, 0U, subprogram),
                           builder.GetInsertBlock());
    }
  }

  std::vector<llvm::GlobalVariable*> globals;
  std::vector<llvm::FunctionCallee> externs;
  std::vector<llvm::Function*> funcs;
  llvm::GlobalVariable* argcGlobal = nullptr;
  llvm::GlobalVariable* argvGlobal = nullptr;
  /// Whether this object is the one with the program's `main`.
  bool hasMain = false;

  static auto linkageOf(ir::Linkage linkage) -> llvm::GlobalValue::LinkageTypes {
    switch (linkage) {
      case ir::Linkage::Internal:
        return llvm::GlobalValue::InternalLinkage;
      case ir::Linkage::External:
        return llvm::GlobalValue::ExternalLinkage;
      case ir::Linkage::LinkOnce:
        return llvm::GlobalValue::LinkOnceODRLinkage;
    }
    return llvm::GlobalValue::InternalLinkage;
  }
  /// How something other objects of the program name too is linked: private when there are no
  /// other objects.
  auto sharedLinkage() const -> llvm::GlobalValue::LinkageTypes {
    return program.isWhole ? llvm::GlobalValue::InternalLinkage
                           : llvm::GlobalValue::ExternalLinkage;
  }
  /// How something every object that needs it defines identically (a vtable, an instantiation)
  /// is linked.
  auto duplicatedLinkage() const -> llvm::GlobalValue::LinkageTypes {
    return program.isWhole ? llvm::GlobalValue::InternalLinkage
                           : llvm::GlobalValue::LinkOnceODRLinkage;
  }
  /// The program's objects are one image: nothing of it is visible outside.
  static auto hideShared(llvm::GlobalValue* value) -> void {
    if (!value->hasLocalLinkage()) {
      value->setVisibility(llvm::GlobalValue::HiddenVisibility);
    }
  }

  struct ActiveFn {
    const ir::Function* irFn = nullptr;
    llvm::Function* llvmFn = nullptr;
    /// Each local's stack slot (null for pure-SSA locals; for a shared variable it holds the box).
    std::vector<llvm::AllocaInst*> slots;
    /// Locals emitted directly as LLVM SSA values (zero alloca/store/load).
    std::vector<bool> isSsa;
    std::vector<llvm::Value*> ssaValues;
    std::vector<std::pair<llvm::BasicBlock*, llvm::BasicBlock*>> loops; // (next pass, after)
    /// The `TryStmt`s whose bodies are being written: where a throw goes, and the local it
    /// stores the error in.
    std::vector<std::pair<llvm::BasicBlock*, ir::LocalId>> handlers;
    llvm::Value* environment = nullptr;
    // An async function, once it has begun: its coroutine, and where its paths end.
    llvm::Value* coroId = nullptr;
    llvm::Value* coroHandle = nullptr;
    llvm::Value* coroTask = nullptr;
    llvm::BasicBlock* coroCleanup = nullptr;
    llvm::BasicBlock* coroReturn = nullptr;
  };
  ActiveFn cur;

  /// Everything this backend cannot lower yet stops the compile: a silently wrong program (a
  /// zero where a value belongs) would pass any test that only looks at the exit code.
  [[noreturn]] static auto notImplemented(llvm::SMRange span, const std::string& what) -> void {
    throw CodegenError(span, "LesmaIR backend: {} is not implemented", what);
  }

  auto exprType(ir::ExprId id) const -> Type* { return cur.irFn->exprs[id].type; }

  // ── Declarations ───────────────────────────────────────────────────────────

  /// `args()` reads the program's arguments through three functions `main` fills.
  auto emitProgramArguments() -> void {
    argcGlobal = new llvm::GlobalVariable(*llvmMod, builder.getInt64Ty(), false,
                                          llvm::GlobalValue::InternalLinkage, builder.getInt64(0),
                                          "lesma.argc");
    argvGlobal = new llvm::GlobalVariable(*llvmMod, builder.getPtrTy(), false,
                                          llvm::GlobalValue::InternalLinkage,
                                          llvm::ConstantPointerNull::get(builder.getPtrTy()),
                                          "lesma.argv");
    auto define = [&](std::string_view name, llvm::Type* result, llvm::ArrayRef<llvm::Type*> params) {
      auto* fn = llvm::Function::Create(llvm::FunctionType::get(result, params, false),
                                        sharedLinkage(), name, llvmMod.get());
      hideShared(fn);
      builder.SetInsertPoint(llvm::BasicBlock::Create(llvmMod->getContext(), "entry", fn));
      return fn;
    };
    define(codegen::runtime::PROGRAM_ARGC, builder.getInt64Ty(), {});
    builder.CreateRet(builder.CreateLoad(builder.getInt64Ty(), argcGlobal));
    define(codegen::runtime::PROGRAM_ARGV, builder.getPtrTy(), {});
    builder.CreateRet(builder.CreateLoad(builder.getPtrTy(), argvGlobal));
    auto* arg = define(codegen::runtime::PROGRAM_ARG, builder.getPtrTy(), {builder.getInt64Ty()});
    auto* argv = builder.CreateLoad(builder.getPtrTy(), argvGlobal);
    builder.CreateRet(builder.CreateLoad(
        builder.getPtrTy(), builder.CreateInBoundsGEP(builder.getPtrTy(), argv, arg->getArg(0))));
  }

  /// The type of a C function: a function parameter is the callback's code pointer.
  auto externType(Type* type, bool varArgs) -> llvm::FunctionType* {
    llvm::SmallVector<llvm::Type*, 8> params;
    for (Field* field : type->getFields()) {
      params.push_back(field->type->is(BaseType::TY_FUNCTION) ? builder.getPtrTy()
                                                              : layout.getValueType(field->type));
    }
    return llvm::FunctionType::get(layout.getValueType(type->getReturnType()), params, varArgs);
  }

  /// The type of a Lesma function with the signature \p type; with \p closure, of the code of a
  /// function value, which takes its environment first.
  auto functionType(Type* type, bool closure) -> llvm::FunctionType* {
    llvm::SmallVector<llvm::Type*, 8> params;
    if (closure) {
      params.push_back(builder.getPtrTy());
    }
    for (Field* field : type->getFields()) {
      params.push_back(layout.getStoredType(field->type));
    }
    return llvm::FunctionType::get(layout.getValueType(type->getReturnType()), params,
                                   type->isVarArgs());
  }

  auto declareFunction(const ir::Function& fn) -> llvm::Function* {
    bool const isMain = fn.mangledName == "main";
    llvm::SmallVector<llvm::Type*, 8> params;
    if (isMain) {
      params = {builder.getInt32Ty(), builder.getPtrTy()};
    }
    if (fn.takesClosureEnv) {
      params.push_back(builder.getPtrTy());
    }
    for (std::uint32_t i = 0; i < fn.paramCount; ++i) {
      params.push_back(layout.getStoredType(fn.locals[i].type));
    }
    auto* type = llvm::FunctionType::get(layout.getValueType(fn.returnType), params, fn.isVarArgs);
    llvm::GlobalValue::LinkageTypes const linkage =
        isMain || !fn.hasBody() ? llvm::GlobalValue::ExternalLinkage : linkageOf(fn.linkage);
    // WebAssembly checks a call's signature, and the C runtime there calls a `main` that takes
    // arguments by this name (clang names it so too).
    auto* function = llvm::Function::Create(
        type, linkage, isMain && targetIsWasm() ? "__main_argc_argv" : fn.mangledName,
        llvmMod.get());
    if (!isMain) {
      hideShared(function);
    }
    function->addFnAttr(llvm::Attribute::NoUnwind);
    if (fn.attributes != nullptr) {
      if (fn.attributes->inlineHint == InlineHint::ALWAYS) {
        function->addFnAttr(llvm::Attribute::AlwaysInline);
      } else if (fn.attributes->inlineHint == InlineHint::NEVER) {
        function->addFnAttr(llvm::Attribute::NoInline);
      }
    }
    if (fn.name == "runtimeError" && Stdlib::contains(fn.home)) {
      function->addFnAttr(llvm::Attribute::Cold);
      function->addFnAttr(llvm::Attribute::NoReturn);
    }
    // An object is never null and is all there: what lets a loop read its fields once.
    auto objectFacts = [&](Type* reference) {
      llvm::AttrBuilder facts(llvmMod->getContext());
      Type* const object = reference->is(BaseType::TY_PTR) ? reference->getElementType() : reference;
      std::uint64_t const bytes = layout.dereferenceableBytes(object);
      if (bytes != 0U) {
        facts.addAttribute(llvm::Attribute::NonNull);
        facts.addAttribute(llvm::Attribute::NoUndef);
        facts.addAlignmentAttr(llvm::Align(8));
        facts.addDereferenceableAttr(bytes);
      }
      return facts;
    };
    auto isScalar = [](Type* t) -> bool {
      return t != nullptr &&
             t->isOneOf({BaseType::TY_INT, BaseType::TY_FLOAT, BaseType::TY_FLOAT32,
                         BaseType::TY_BOOL});
    };
    unsigned const firstParam = (isMain ? 2U : 0U) + (fn.takesClosureEnv ? 1U : 0U);
    for (std::uint32_t i = 0; i < fn.paramCount; ++i) {
      if (fn.locals[i].isOwnedParam) {
        function->addFnAttr("lesma.owned_params");
      }
      if (fn.locals[i].isNonNull) {
        function->addParamAttrs(firstParam + i, objectFacts(fn.locals[i].type));
      } else if (isScalar(fn.locals[i].type)) {
        function->addParamAttr(firstParam + i, llvm::Attribute::NoUndef);
      }
    }
    if (fn.returnsNonNull) {
      function->addRetAttrs(objectFacts(fn.returnType));
    } else if (!type->getReturnType()->isVoidTy() && isScalar(fn.returnType)) {
      function->addRetAttr(llvm::Attribute::NoUndef);
    }
    return function;
  }

  auto functionNamed(const std::string& name, llvm::SMRange span) -> llvm::Function* {
    auto it = program.functionByName.find(name);
    if (it == program.functionByName.end()) {
      throw CodegenError(span, "LesmaIR backend: no function named {}", name);
    }
    return funcs[it->second];
  }

  /// The code a function value holds for the function \p name: a function taking an (unused)
  /// environment first, as every function value's code does.
  auto closureCode(const std::string& name, Type* signature, llvm::SMRange span) -> llvm::Function* {
    std::string const thunkName = name + ".closure";
    if (auto* existing = llvmMod->getFunction(thunkName)) {
      return existing;
    }
    llvm::FunctionCallee target;
    if (auto it = program.functionByName.find(name); it != program.functionByName.end()) {
      target = funcs[it->second];
    } else if (auto ext = program.externByName.find(name); ext != program.externByName.end()) {
      target = externs[ext->second];
    } else {
      throw CodegenError(span, "LesmaIR backend: no function named {}", name);
    }
    auto* thunk = llvm::Function::Create(functionType(signature, true),
                                         llvm::GlobalValue::InternalLinkage, thunkName,
                                         llvmMod.get());
    auto saved = builder.saveIP();
    builder.SetInsertPoint(llvm::BasicBlock::Create(llvmMod->getContext(), "entry", thunk));
    llvm::SmallVector<llvm::Value*, 8> args;
    for (unsigned i = 1; i < thunk->arg_size(); ++i) {
      args.push_back(thunk->getArg(i));
    }
    llvm::Value* result = builder.CreateCall(target, args);
    if (thunk->getReturnType()->isVoidTy()) {
      builder.CreateRetVoid();
    } else {
      builder.CreateRet(result);
    }
    builder.restoreIP(saved);
    return thunk;
  }

  auto closurePair(llvm::Value* code, llvm::Value* environment) -> llvm::Value* {
    llvm::Value* pair = llvm::PoisonValue::get(layout.getClosurePairType());
    pair = builder.CreateInsertValue(pair, code, 0U);
    return builder.CreateInsertValue(pair, environment, 1U);
  }

  // ── Classes ────────────────────────────────────────────────────────────────

  auto classInfo(Type* cls) -> const ir::ClassInfo* {
    auto it = program.classes.find(MangleUtils::getTypeMangledName({}, cls));
    return it != program.classes.end() ? &it->second : nullptr;
  }

  /// The vtable of \p cls: its methods by slot; null for a class outside any hierarchy.
  auto vtableOf(Type* cls, llvm::SMRange span) -> llvm::Constant* {
    const ir::ClassInfo* const info = classInfo(cls);
    if (info == nullptr || (info->vtable.empty() && info->ancestry.empty()) ||
        cls->isClassWithoutVtableSlot()) {
      return nullptr;
    }
    std::string const name = "__lesma_vtable_" + MangleUtils::getTypeMangledName({}, cls);
    if (auto* existing = llvmMod->getGlobalVariable(name, true)) {
      return existing;
    }
    // First the classes the object is (`|C|Base|`), which `is` reads; then the methods.
    std::vector<llvm::Constant*> slots{constantText(info->ancestry)};
    for (const std::string& method : info->vtable) {
      slots.push_back(functionNamed(method, span));
    }
    auto* type = llvm::ArrayType::get(builder.getPtrTy(), slots.size());
    auto* table = new llvm::GlobalVariable(*llvmMod, type, true, duplicatedLinkage(),
                                           llvm::ConstantArray::get(type, slots), name);
    hideShared(table);
    return table;
  }

  auto witnessTable(const std::string& name, llvm::SMRange span) -> llvm::Constant* {
    std::string const globalName = "__lesma_witness_" + name;
    if (auto* existing = llvmMod->getGlobalVariable(globalName, true)) {
      return existing;
    }
    auto it = program.witnessTables.find(name);
    if (it == program.witnessTables.end()) {
      throw CodegenError(span, "LesmaIR backend: no witness table {}", name);
    }
    // First the classes the object is (`|C|Base|`), which `is` on a trait value reads.
    std::vector<llvm::Constant*> slots;
    auto ancestry = program.witnessAncestry.find(name);
    slots.push_back(constantText(ancestry != program.witnessAncestry.end() ? ancestry->second
                                                                           : std::string{"|"}));
    for (const std::string& method : it->second) {
      slots.push_back(functionNamed(method, span));
    }
    auto* type = llvm::ArrayType::get(builder.getPtrTy(), slots.size());
    auto* table = new llvm::GlobalVariable(*llvmMod, type, true, duplicatedLinkage(),
                                           llvm::ConstantArray::get(type, slots), globalName);
    hideShared(table);
    return table;
  }

  /// A constant NUL-terminated copy of \p text (one per text in the module).
  auto constantText(const std::string& text) -> llvm::Constant* {
    auto [it, inserted] = constantTexts.try_emplace(text, nullptr);
    if (inserted) {
      llvm::Constant* const bytes = llvm::ConstantDataArray::getString(llvmMod->getContext(), text);
      auto* global = new llvm::GlobalVariable(*llvmMod, bytes->getType(), true,
                                              llvm::GlobalValue::PrivateLinkage, bytes, ".text");
      global->setUnnamedAddr(llvm::GlobalValue::UnnamedAddr::Global);
      it->second = global;
    }
    return it->second;
  }
  std::unordered_map<std::string, llvm::Constant*> constantTexts;

  // ── Errors ─────────────────────────────────────────────────────────────────

  /// Where this thread keeps the error in flight: an object and its `Error` witness table.
  auto errorSlot() -> llvm::Value* {
    if (targetIsWasm()) {
      // No runtime library and no threads: one slot, which every module defines alike.
      auto* type = llvm::ArrayType::get(builder.getPtrTy(), 2U);
      if (auto* existing = llvmMod->getGlobalVariable("__lesma_error_slot", true)) {
        return existing;
      }
      auto* slot =
          new llvm::GlobalVariable(*llvmMod, type, false, llvm::GlobalValue::WeakODRLinkage,
                                   llvm::Constant::getNullValue(type), "__lesma_error_slot");
      slot->setVisibility(llvm::GlobalValue::HiddenVisibility);
      return slot;
    }
    if (layout.isSingleThreaded()) {
      return llvmMod->getOrInsertGlobal("__lesma_rt_only_error_slot",
                                        llvm::ArrayType::get(builder.getPtrTy(), 2U));
    }
    return builder.CreateCall(layout.runtimeFunc("__lesma_rt_error_slot", builder.getPtrTy(), {}));
  }

  auto errorTraceCall(const char* name, llvm::ArrayRef<llvm::Value*> args) -> void {
    if (targetIsWasm()) {
      return; // no runtime to keep the trace
    }
    llvm::SmallVector<llvm::Type*, 1> params(args.size(), builder.getPtrTy());
    builder.CreateCall(layout.runtimeFunc(name, builder.getVoidTy(), params), args);
  }

  /// `throw`: \p error to the innermost handler being written, or out of the function.
  auto emitThrow(llvm::Value* error, const std::string& location, llvm::SMRange span) -> void {
    if (!location.empty()) {
      errorTraceCall("__lesma_rt_error_trace_push", {constantText(location)});
    }
    if (!cur.handlers.empty()) {
      auto [handler, local] = cur.handlers.back();
      builder.CreateStore(error, cur.slots[local]);
      builder.CreateBr(handler);
      return;
    }
    if (cur.coroHandle != nullptr || cur.irFn->mangledName == "main") {
      notImplemented(span, "an error leaving an async function or the program's top level");
    }
    llvm::Value* const slot = errorSlot();
    llvm::Type* const ptr = builder.getPtrTy();
    builder.CreateStore(builder.CreateExtractValue(error, 0U), slot);
    builder.CreateStore(builder.CreateExtractValue(error, 1U),
                        builder.CreateConstInBoundsGEP1_64(ptr, slot, 1U));
    llvm::Type* const result = cur.llvmFn->getReturnType();
    if (result->isVoidTy()) {
      builder.CreateRetVoid();
    } else {
      builder.CreateRet(llvm::Constant::getNullValue(result));
    }
  }

  // ── Closure environments and boxes ─────────────────────────────────────────

  /// What an environment stores for the captured local \p local: its box, or a copy.
  auto captureStoredType(const ir::Local& local) -> llvm::Type* {
    return local.isBoxed ? static_cast<llvm::Type*>(builder.getPtrTy())
                         : layout.getStoredType(local.type);
  }

  /// A function that destroys a counted block holding one value of each of \p types in order (a
  /// closure's environment, a shared variable's box); a null type is a box, held by reference.
  auto destroyFnFor(llvm::ArrayRef<Type*> types, llvm::ArrayRef<llvm::Type*> stored,
                    const char* kind) -> llvm::Function* {
    std::string name = std::string("__lesma_arc_destroy_") + kind;
    for (Type* type : types) {
      name += "_" + (type != nullptr ? MangleUtils::getTypeMangledName({}, type) : "box");
    }
    if (auto* existing = llvmMod->getFunction(name)) {
      return existing;
    }
    auto* fn = llvm::Function::Create(
        llvm::FunctionType::get(builder.getVoidTy(), {builder.getPtrTy()}, false),
        hasMain ? llvm::GlobalValue::InternalLinkage : llvm::GlobalValue::LinkOnceODRLinkage, name,
        llvmMod.get());
    if (!hasMain) {
      fn->setVisibility(llvm::GlobalValue::HiddenVisibility);
    }
    auto saved = builder.saveIP();
    builder.SetInsertPoint(llvm::BasicBlock::Create(llvmMod->getContext(), "entry", fn));
    auto* block = llvm::StructType::get(llvmMod->getContext(), stored);
    for (unsigned i = 0; i < types.size(); ++i) {
      llvm::Value* value =
          builder.CreateLoad(stored[i], builder.CreateStructGEP(block, fn->getArg(0), i));
      if (types[i] == nullptr) {
        layout.emitArcReleasePtr(value);
      } else {
        layout.emitArcReleaseValue(value, types[i]);
      }
    }
    layout.emitArcFree(fn->getArg(0));
    builder.CreateRetVoid();
    builder.restoreIP(saved);
    return fn;
  }

  auto environmentType(const ir::Function& callee) -> llvm::StructType* {
    std::vector<llvm::Type*> stored;
    for (const ir::Local& local : callee.locals) {
      if (local.isCaptureEnvSlot) {
        if (local.captureIndex >= stored.size()) {
          stored.resize(local.captureIndex + 1U);
        }
        stored[local.captureIndex] = captureStoredType(local);
      }
    }
    return llvm::StructType::get(llvmMod->getContext(), stored);
  }

  auto emitBox(const ir::Local& local) -> llvm::Value* {
    llvm::Type* const stored = layout.getStoredType(local.type);
    Type* types[] = {local.type};
    llvm::Type* storedTypes[] = {stored};
    return layout.emitArcAlloc(builder.getInt64(layout.typeAllocSize(stored)),
                               destroyFnFor(types, storedTypes, "box"), local.name + ".box");
  }

  // ── Functions ──────────────────────────────────────────────────────────────

  /// Where the local \p id's value is: its slot, or for a shared variable its box.
  auto localAddress(ir::LocalId id) -> llvm::Value* {
    if (cur.irFn->locals[id].isBoxed) {
      return builder.CreateLoad(builder.getPtrTy(), cur.slots[id]);
    }
    return cur.slots[id];
  }

  /// Identifies locals that can be emitted directly as LLVM SSA values (no `alloca`, entry
  /// zero-store, store, or load): non-escaped single-def locals and non-mutated parameters whose
  /// single definition strictly dominates every use and release.
  auto computeSsaLocals(const ir::Function& irFn) const -> std::vector<bool> {
    std::size_t const n = irFn.locals.size();
    std::vector<bool> ssa(n, false);
    if (irFn.isCoroutine || n == 0U || irFn.entryBlock == ir::INVALID_ID) {
      return ssa;
    }
    std::vector<bool> bad(n, false);
    std::vector<bool> defined(n, false);
    std::vector<std::uint32_t> defCount(n, 0U);
    for (ir::LocalId id = 0; id < n; ++id) {
      const ir::Local& loc = irFn.locals[id];
      if (loc.isBoxed || loc.isCaptureEnvSlot) {
        bad[id] = true;
      } else if (debug != nullptr && !loc.name.empty() && !loc.name.starts_with("__")) {
        // Keep stack slots for user-named variables under `-g` so `dbg.declare` describes them.
        bad[id] = true;
      } else if (loc.isParam) {
        defined[id] = true;
        defCount[id] = 1U;
      }
    }

    auto visitExpr = [&](auto&& selfExpr, auto&& selfBlock, ir::ExprId eid,
                         std::vector<ir::LocalId>& blockDefs, bool inCondBranch) -> void {
      if (eid == ir::INVALID_ID) {
        return;
      }
      const ir::ExprPayload& payload = irFn.exprs[eid].payload;
      if (const auto* ref = std::get_if<ir::LocalRef>(&payload)) {
        if (!defined[ref->id]) {
          bad[ref->id] = true;
        }
        return;
      }
      if (const auto* addr = std::get_if<ir::AddrOfLocal>(&payload)) {
        bad[addr->id] = true;
        return;
      }
      if (const auto* take = std::get_if<ir::TakeLocal>(&payload)) {
        bad[take->id] = true;
        return;
      }
      if (const auto* tmp = std::get_if<ir::Temporary>(&payload)) {
        selfExpr(selfExpr, selfBlock, tmp->value, blockDefs, inCondBranch);
        if (inCondBranch || defCount[tmp->slot] != 0U) {
          bad[tmp->slot] = true;
        } else {
          ++defCount[tmp->slot];
          defined[tmp->slot] = true;
          blockDefs.push_back(tmp->slot);
        }
        return;
      }
      if (const auto* sc = std::get_if<ir::ShortCircuit>(&payload)) {
        selfExpr(selfExpr, selfBlock, sc->lhs, blockDefs, inCondBranch);
        std::vector<ir::LocalId> rhsDefs;
        selfExpr(selfExpr, selfBlock, sc->rhs, rhsDefs, /*inCondBranch=*/true);
        for (ir::LocalId lid : rhsDefs) {
          defined[lid] = false;
        }
        return;
      }
      if (const auto* check = std::get_if<ir::ErrorCheck>(&payload)) {
        selfExpr(selfExpr, selfBlock, check->value, blockDefs, inCondBranch);
        // The error path: what it defines is not there after the check.
        std::vector<ir::LocalId> errorDefs;
        selfBlock(selfBlock, selfExpr, check->onError, errorDefs);
        for (ir::LocalId lid : errorDefs) {
          defined[lid] = false;
        }
        return;
      }
      if (const auto* be = std::get_if<ir::BlockExpr>(&payload)) {
        std::vector<ir::LocalId> nestedDefs;
        selfBlock(selfBlock, selfExpr, be->block, nestedDefs);
        selfExpr(selfExpr, selfBlock, be->tail, nestedDefs, /*inCondBranch=*/false);
        for (ir::LocalId lid : nestedDefs) {
          defined[lid] = false;
        }
        return;
      }
      ir::forEachChildExpr(irFn.exprs[eid], [&](ir::ExprId child) {
        selfExpr(selfExpr, selfBlock, child, blockDefs, inCondBranch);
      });
    };

    auto visitBlock = [&](auto&& selfBlock, auto&& selfExpr, ir::BlockId bid,
                          std::vector<ir::LocalId>& blockDefs) -> void {
      if (bid == ir::INVALID_ID) {
        return;
      }
      for (ir::StmtId sid : irFn.blocks[bid].stmts) {
        const ir::StmtPayload& payload = irFn.stmts[sid].payload;
        if (const auto* assign = std::get_if<ir::AssignStmt>(&payload)) {
          if (assign->target.base != ir::INVALID_ID) {
            selfExpr(selfExpr, selfBlock, assign->target.base, blockDefs, false);
          }
          selfExpr(selfExpr, selfBlock, assign->value, blockDefs, false);
          if (assign->target.kind == ir::PlaceKind::Local) {
            ir::LocalId const lid = assign->target.local;
            if (!assign->isInit || assign->releasesOld || defCount[lid] != 0U) {
              bad[lid] = true;
            } else {
              ++defCount[lid];
              defined[lid] = true;
              blockDefs.push_back(lid);
            }
          }
        } else if (const auto* rel = std::get_if<ir::ReleaseStmt>(&payload)) {
          if (rel->local != ir::INVALID_ID) {
            if (rel->clearSlot || !defined[rel->local]) {
              bad[rel->local] = true;
            }
          } else {
            selfExpr(selfExpr, selfBlock, rel->value, blockDefs, false);
          }
        } else if (const auto* branch = std::get_if<ir::IfStmt>(&payload)) {
          selfExpr(selfExpr, selfBlock, branch->cond, blockDefs, false);
          for (ir::BlockId child : {branch->thenBlock, branch->elseBlock}) {
            std::vector<ir::LocalId> childDefs;
            selfBlock(selfBlock, selfExpr, child, childDefs);
            for (ir::LocalId lid : childDefs) {
              defined[lid] = false;
            }
          }
        } else if (const auto* loop = std::get_if<ir::WhileStmt>(&payload)) {
          std::vector<ir::LocalId> condDefs;
          selfExpr(selfExpr, selfBlock, loop->cond, condDefs, false);
          std::vector<ir::LocalId> bodyDefs;
          selfBlock(selfBlock, selfExpr, loop->body, bodyDefs);
          for (ir::LocalId lid : bodyDefs) {
            defined[lid] = false;
          }
          for (ir::LocalId lid : condDefs) {
            defined[lid] = false;
          }
        } else if (const auto* sw = std::get_if<ir::SwitchStmt>(&payload)) {
          selfExpr(selfExpr, selfBlock, sw->scrutinee, blockDefs, false);
          for (const ir::SwitchCase& arm : sw->cases) {
            std::vector<ir::LocalId> armDefs;
            selfBlock(selfBlock, selfExpr, arm.body, armDefs);
            for (ir::LocalId lid : armDefs) {
              defined[lid] = false;
            }
          }
          if (sw->defaultBlock != ir::INVALID_ID) {
            std::vector<ir::LocalId> defDefs;
            selfBlock(selfBlock, selfExpr, sw->defaultBlock, defDefs);
            for (ir::LocalId lid : defDefs) {
              defined[lid] = false;
            }
          }
        } else if (const auto* end = std::get_if<ir::ProgramEndStmt>(&payload)) {
          selfExpr(selfExpr, selfBlock, end->exitCode, blockDefs, false);
          for (ir::LocalId lid : end->locals) {
            bad[lid] = true;
          }
        } else if (const auto* finish = std::get_if<ir::CoroFinishStmt>(&payload)) {
          bad[finish->task] = true;
          selfExpr(selfExpr, selfBlock, finish->wake, blockDefs, false);
        } else if (const auto* attempt = std::get_if<ir::TryStmt>(&payload)) {
          bad[attempt->error] = true; // stored by every throw in the body
          for (ir::BlockId child : {attempt->body, attempt->handler}) {
            std::vector<ir::LocalId> childDefs;
            selfBlock(selfBlock, selfExpr, child, childDefs);
            for (ir::LocalId lid : childDefs) {
              defined[lid] = false;
            }
          }
        } else {
          ir::forEachStmtChild(
              irFn.stmts[sid],
              [&](ir::ExprId child) { selfExpr(selfExpr, selfBlock, child, blockDefs, false); },
              [&](ir::BlockId /*child*/) {});
        }
      }
    };

    std::vector<ir::LocalId> rootDefs;
    visitBlock(visitBlock, visitExpr, irFn.entryBlock, rootDefs);
    for (ir::LocalId id = 0; id < n; ++id) {
      if (!bad[id] && defCount[id] == 1U) {
        ssa[id] = true;
      }
    }
    return ssa;
  }

  auto emitFunctionBody(const ir::Function& irFn, llvm::Function* llvmFn) -> void {
    cur = ActiveFn{};
    cur.irFn = &irFn;
    cur.llvmFn = llvmFn;
    cur.isSsa = computeSsaLocals(irFn);
    cur.ssaValues.assign(irFn.locals.size(), nullptr);
    auto* entry = llvm::BasicBlock::Create(llvmMod->getContext(), "entry", llvmFn);
    builder.SetInsertPoint(entry);
    // Nothing of the function written before this one belongs here.
    builder.SetCurrentDebugLocation(llvm::DebugLoc());

    unsigned argIndex = 0;
    if (irFn.mangledName == "main") {
      builder.CreateStore(builder.CreateSExt(llvmFn->getArg(0), builder.getInt64Ty()), argcGlobal);
      builder.CreateStore(llvmFn->getArg(1), argvGlobal);
      argIndex = 2;
    }
    if (irFn.takesClosureEnv) {
      cur.environment = llvmFn->getArg(argIndex++);
    }
    // Only non-SSA locals need a stack slot.
    cur.slots.assign(irFn.locals.size(), nullptr);
    for (ir::LocalId id = 0; id < irFn.locals.size(); ++id) {
      if (cur.isSsa[id]) {
        continue;
      }
      const ir::Local& local = irFn.locals[id];
      llvm::Type* const type = local.isBoxed ? static_cast<llvm::Type*>(builder.getPtrTy())
                                             : layout.getStoredType(local.type);
      auto* slot = builder.CreateAlloca(type, nullptr, local.name);
      builder.CreateStore(llvm::Constant::getNullValue(type), slot);
      cur.slots[id] = slot;
    }
    describeFunction(irFn);
    llvm::StructType* const envType = irFn.takesClosureEnv ? environmentType(irFn) : nullptr;
    for (ir::LocalId id = 0; id < irFn.locals.size(); ++id) {
      const ir::Local& local = irFn.locals[id];
      if (local.isParam) {
        llvm::Value* const arg = llvmFn->getArg(argIndex++);
        if (cur.isSsa[id]) {
          cur.ssaValues[id] = arg;
        } else if (local.isBoxed) {
          // A parameter shared with closures: its box holds a count of its own.
          llvm::Value* const box = emitBox(local);
          layout.emitArcRetainValue(arg, local.type);
          builder.CreateStore(arg, box);
          builder.CreateStore(box, cur.slots[id]);
        } else {
          builder.CreateStore(arg, cur.slots[id]);
        }
      } else if (local.isCaptureEnvSlot) {
        llvm::Type* const stored = captureStoredType(local);
        auto* captured = builder.CreateLoad(
            stored, builder.CreateStructGEP(envType, cur.environment, local.captureIndex));
        if (local.isNonNull && !local.isBoxed) {
          layout.attachObjectFacts(captured,
                                   layout.dereferenceableBytes(local.type->getElementType()));
        }
        builder.CreateStore(captured, cur.slots[id]);
      }
    }
    emitBlock(irFn.entryBlock);
    if (!builder.GetInsertBlock()->hasTerminator()) {
      if (llvmFn->getReturnType()->isVoidTy()) {
        builder.CreateRetVoid();
      } else {
        // Reached only where the typechecker proved every path returns or stops.
        builder.CreateUnreachable();
      }
    }
    if (cur.coroHandle != nullptr) {
      // Every path of the coroutine ends here: the frame is freed, and whoever called or
      // resumed it gets control back (the first caller: the task).
      builder.SetInsertPoint(cur.coroCleanup);
      layout.emitHeapFree(
          builder.CreateIntrinsic(llvm::Intrinsic::coro_free, {}, {cur.coroId, cur.coroHandle}));
      builder.CreateBr(cur.coroReturn);
      builder.SetInsertPoint(cur.coroReturn);
      builder.CreateIntrinsic(llvm::Intrinsic::coro_end, {},
                              {cur.coroHandle, builder.getFalse(),
                               llvm::ConstantTokenNone::get(llvmMod->getContext())});
      builder.CreateRet(cur.coroTask);
    }
  }

  /// Suspends the coroutine (\p save was taken before its handle was given away): control
  /// returns to whoever called or resumed it, and comes back here when it is resumed.
  auto emitSuspend(llvm::Value* save) -> void {
    llvm::Value* const state =
        builder.CreateIntrinsic(llvm::Intrinsic::coro_suspend, {}, {save, builder.getFalse()});
    auto* resumed = newBlock("coro.resumed");
    llvm::SwitchInst* const dispatch = builder.CreateSwitch(state, cur.coroReturn, 2U);
    dispatch->addCase(builder.getInt8(0), resumed);
    dispatch->addCase(builder.getInt8(1), cur.coroCleanup);
    builder.SetInsertPoint(resumed);
  }

  auto emitBlock(ir::BlockId id) -> void {
    for (ir::StmtId stmt : cur.irFn->blocks[id].stmts) {
      if (builder.GetInsertBlock()->hasTerminator()) {
        // Code after a `return` or `break`: emitted into a block nothing reaches.
        builder.SetInsertPoint(
            llvm::BasicBlock::Create(llvmMod->getContext(), "unreachable", cur.llvmFn));
      }
      emitStmt(cur.irFn->stmts[stmt]);
    }
  }

  /// Releases what the local \p id holds (for a shared variable: its box).
  auto releaseLocal(ir::LocalId id, bool clearSlot) -> void {
    if (cur.isSsa[id]) {
      layout.emitArcReleaseValue(cur.ssaValues[id], cur.irFn->locals[id].type);
      return;
    }
    llvm::AllocaInst* const slot = cur.slots[id];
    llvm::Type* const stored = slot->getAllocatedType();
    llvm::Value* const held = builder.CreateLoad(stored, slot);
    if (cur.irFn->locals[id].isBoxed) {
      layout.emitArcReleasePtr(held);
    } else {
      layout.emitArcReleaseValue(held, cur.irFn->locals[id].type);
    }
    if (clearSlot) {
      builder.CreateStore(llvm::Constant::getNullValue(stored), slot);
    }
  }

  auto newBlock(const char* name) -> llvm::BasicBlock* {
    return llvm::BasicBlock::Create(llvmMod->getContext(), name, cur.llvmFn);
  }

  auto branchTo(llvm::BasicBlock* target) -> void {
    if (!builder.GetInsertBlock()->hasTerminator()) {
      builder.CreateBr(target);
    }
  }

  auto placeAddress(const ir::Place& place) -> llvm::Value* {
    switch (place.kind) {
    case ir::PlaceKind::Local:
      return localAddress(place.local);
    case ir::PlaceKind::Global:
      return globals[place.global];
    case ir::PlaceKind::Field:
      return fieldAddress(emitExpr(place.base), exprType(place.base), place.fieldIndex);
    case ir::PlaceKind::Deref:
      return emitExpr(place.base);
    }
    notImplemented({}, "this kind of place");
  }

  auto fieldAddress(llvm::Value* object, Type* objectType, std::uint32_t index) -> llvm::Value* {
    Type* const cls = TypeUtils::classPointeeOrSelf(objectType);
    return builder.CreateStructGEP(layout.getNominalStructType(cls), object,
                                   TypeUtils::classDataFieldStructIndex(cls, index));
  }

  static auto isVoid(Type* type) -> bool { return type == nullptr || type->is(BaseType::TY_VOID); }

  // ── Statements ─────────────────────────────────────────────────────────────

  auto emitStmt(const ir::Stmt& stmt) -> void {
    atSource(stmt.span);
    std::visit(
        [&](const auto& p) {
          using T = std::decay_t<decltype(p)>;
          if constexpr (std::is_same_v<T, ir::AssignStmt>) {
            if (p.target.kind == ir::PlaceKind::Local && cur.isSsa[p.target.local]) {
              llvm::Value* const value = emitValue(p.value);
              llvm::Type* const stored = layout.getStoredType(p.target.type);
              if (value == nullptr || value->getType() != stored) {
                notImplemented(stmt.span, "storing a value whose representation is not its place's (" +
                                              exprType(p.value)->toString() + " into " +
                                              p.target.type->toString() + ")");
              }
              cur.ssaValues[p.target.local] = value;
              return;
            }
            llvm::Value* const address = placeAddress(p.target);
            llvm::Value* const value = emitValue(p.value);
            llvm::Type* const stored = layout.getStoredType(p.target.type);
            if (value == nullptr || value->getType() != stored) {
              notImplemented(stmt.span, "storing a value whose representation is not its place's (" +
                                            exprType(p.value)->toString() + " into " +
                                            p.target.type->toString() + ")");
            }
            bool const isField = p.target.kind == ir::PlaceKind::Field;
            auto marked = [&](llvm::Instruction* access) {
              if (isField) {
                layout.attachFieldTbaa(access, p.target.type);
              }
              return access;
            };
            if (p.releasesOld) {
              llvm::Value* const old = marked(builder.CreateLoad(stored, address));
              marked(builder.CreateStore(value, address));
              layout.emitArcReleaseValue(old, p.target.type);
            } else {
              marked(builder.CreateStore(value, address));
            }
          } else if constexpr (std::is_same_v<T, ir::ExprStmt>) {
            (void) emitExpr(p.value);
          } else if constexpr (std::is_same_v<T, ir::IfStmt>) {
            llvm::Value* const cond = emitExpr(p.cond);
            auto* thenBB = newBlock("if.then");
            auto* endBB = newBlock("if.end");
            auto* elseBB = p.elseBlock != ir::INVALID_ID ? newBlock("if.else") : endBB;
            builder.CreateCondBr(cond, thenBB, elseBB);
            builder.SetInsertPoint(thenBB);
            emitBlock(p.thenBlock);
            branchTo(endBB);
            if (p.elseBlock != ir::INVALID_ID) {
              builder.SetInsertPoint(elseBB);
              emitBlock(p.elseBlock);
              branchTo(endBB);
            }
            builder.SetInsertPoint(endBB);
          } else if constexpr (std::is_same_v<T, ir::WhileStmt>) {
            auto* condBB = newBlock("while.cond");
            auto* bodyBB = newBlock("while.body");
            auto* endBB = newBlock("while.end");
            builder.CreateBr(condBB);
            builder.SetInsertPoint(condBB);
            llvm::Value* const cond = emitExpr(p.cond);
            builder.CreateCondBr(cond, bodyBB, endBB);
            builder.SetInsertPoint(bodyBB);
            cur.loops.emplace_back(condBB, endBB);
            emitBlock(p.body);
            cur.loops.pop_back();
            branchTo(condBB);
            builder.SetInsertPoint(endBB);
          } else if constexpr (std::is_same_v<T, ir::SwitchStmt>) {
            llvm::Value* const scrutinee = emitExpr(p.scrutinee);
            auto* endBB = newBlock("switch.end");
            auto* defaultBB = p.defaultBlock != ir::INVALID_ID ? newBlock("switch.default") : endBB;
            auto* dispatch =
                builder.CreateSwitch(scrutinee, defaultBB, static_cast<unsigned>(p.cases.size()));
            auto* tagType = llvm::cast<llvm::IntegerType>(scrutinee->getType());
            for (const ir::SwitchCase& arm : p.cases) {
              auto* armBB = newBlock("switch.case");
              dispatch->addCase(llvm::ConstantInt::get(tagType, arm.tagValue), armBB);
              builder.SetInsertPoint(armBB);
              emitBlock(arm.body);
              branchTo(endBB);
            }
            if (p.defaultBlock != ir::INVALID_ID) {
              builder.SetInsertPoint(defaultBB);
              emitBlock(p.defaultBlock);
              branchTo(endBB);
            }
            builder.SetInsertPoint(endBB);
          } else if constexpr (std::is_same_v<T, ir::BreakStmt>) {
            builder.CreateBr(cur.loops.back().second);
          } else if constexpr (std::is_same_v<T, ir::ContinueStmt>) {
            builder.CreateBr(cur.loops.back().first);
          } else if constexpr (std::is_same_v<T, ir::CoroBeginStmt>) {
            cur.llvmFn->setPresplitCoroutine();
            auto* null = llvm::ConstantPointerNull::get(builder.getPtrTy());
            cur.coroId = builder.CreateIntrinsic(llvm::Intrinsic::coro_id, {},
                                                 {builder.getInt32(0), null, null, null});
            llvm::Value* const size =
                builder.CreateIntrinsic(llvm::Intrinsic::coro_size, {builder.getInt64Ty()}, {});
            llvm::Value* const frame = layout.emitHeapAlloc(size);
            cur.coroHandle =
                builder.CreateIntrinsic(llvm::Intrinsic::coro_begin, {}, {cur.coroId, frame});
            cur.coroTask = emitExpr(p.task);
            cur.coroCleanup = newBlock("coro.cleanup");
            cur.coroReturn = newBlock("coro.return");
          } else if constexpr (std::is_same_v<T, ir::CoroSuspendStmt>) {
            // Saved before the handle is given away: a worker may resume the coroutine before
            // this thread reaches the suspend.
            llvm::Value* const save =
                builder.CreateIntrinsic(llvm::Intrinsic::coro_save, {}, {cur.coroHandle});
            llvm::Value* const registered = emitExpr(p.registered);
            if (!p.conditional) {
              emitSuspend(save);
              return;
            }
            auto* suspend = newBlock("await.suspend");
            auto* ready = newBlock("await.ready");
            builder.CreateCondBr(registered, suspend, ready);
            builder.SetInsertPoint(suspend);
            emitSuspend(save);
            builder.CreateBr(ready);
            builder.SetInsertPoint(ready);
          } else if constexpr (std::is_same_v<T, ir::CoroFinishStmt>) {
            llvm::Value* const lock = emitExpr(p.wake);
            const ir::Local& task = cur.irFn->locals[p.task];
            layout.emitArcReleaseValue(
                builder.CreateLoad(layout.getStoredType(task.type), cur.slots[p.task]), task.type);
            builder.CreateCall(layout.runtimeFunc("pthread_mutex_unlock", builder.getInt32Ty(),
                                                  {builder.getPtrTy()}),
                               {lock});
            builder.CreateBr(cur.coroCleanup);
          } else if constexpr (std::is_same_v<T, ir::ReturnStmt>) {
            llvm::Value* const value = p.value != ir::INVALID_ID ? emitExpr(p.value) : nullptr;
            if (cur.llvmFn->getReturnType()->isVoidTy()) {
              builder.CreateRetVoid();
            } else if (value != nullptr && value->getType() == cur.llvmFn->getReturnType()) {
              builder.CreateRet(value);
            } else {
              notImplemented(stmt.span, "returning a value whose representation is not the "
                                        "function's result");
            }
          } else if constexpr (std::is_same_v<T, ir::RetainStmt>) {
            layout.emitArcRetainValue(emitExpr(p.value), p.type);
          } else if constexpr (std::is_same_v<T, ir::ReleaseStmt>) {
            if (p.local == ir::INVALID_ID) {
              layout.emitArcReleaseValue(emitExpr(p.value), p.type);
              return;
            }
            releaseLocal(p.local, p.clearSlot);
          } else if constexpr (std::is_same_v<T, ir::ProgramEndStmt>) {
            llvm::Value* const exitCode = emitExpr(p.exitCode);
            llvm::Value* const quiet = emitThreadExitHookCall();
            auto* release = newBlock("end.release");
            auto* running = newBlock("end.running");
            auto* done = newBlock("end.done");
            builder.CreateCondBr(quiet, release, running);
            builder.SetInsertPoint(release);
            for (ir::LocalId local : p.locals) {
              releaseLocal(local, /*clearSlot=*/true);
            }
            for (ir::GlobalId global : p.globals) {
              Type* const type = program.globals[global].type;
              layout.emitArcReleaseValue(
                  builder.CreateLoad(layout.getStoredType(type), globals[global]), type);
            }
            layout.emitArcDebugReport(/*counted=*/true);
            builder.CreateBr(done);
            // A task may use any variable: they are left alone.
            builder.SetInsertPoint(running);
            layout.emitArcDebugReport(/*counted=*/false);
            builder.CreateBr(done);
            builder.SetInsertPoint(done);
            builder.CreateRet(exitCode);
          } else if constexpr (std::is_same_v<T, ir::BoxStmt>) {
            builder.CreateStore(emitBox(cur.irFn->locals[p.local]), cur.slots[p.local]);
          } else if constexpr (std::is_same_v<T, ir::TrapStmt>) {
            layout.emitRuntimeFailure(p.message + "\n");
          } else if constexpr (std::is_same_v<T, ir::ThrowStmt>) {
            emitThrow(emitExpr(p.error), p.location, stmt.span);
          } else if constexpr (std::is_same_v<T, ir::TryStmt>) {
            auto* handlerBB = newBlock("try.handler");
            auto* endBB = newBlock("try.end");
            cur.handlers.emplace_back(handlerBB, p.error);
            emitBlock(p.body);
            cur.handlers.pop_back();
            branchTo(endBB);
            builder.SetInsertPoint(handlerBB);
            emitBlock(p.handler);
            branchTo(endBB);
            builder.SetInsertPoint(endBB);
          } else {
            notImplemented(stmt.span, "this kind of statement");
          }
        },
        stmt.payload);
  }

  /// `base ** exponent` on integers of \p type, exactly (by squaring, wrapping like `*`); a
  /// negative exponent stops the program.
  auto integerPowerFn(llvm::IntegerType* type, bool isSigned) -> llvm::Function* {
    std::string const name = "__lesma_ipow_" + std::string(isSigned ? "i" : "u") +
                             std::to_string(type->getBitWidth());
    if (auto* existing = llvmMod->getFunction(name)) {
      return existing;
    }
    auto* fn = llvm::Function::Create(llvm::FunctionType::get(type, {type, type}, false),
                                      llvm::GlobalValue::InternalLinkage, name, llvmMod.get());
    auto saved = builder.saveIP();
    auto block = [&](const char* label) {
      return llvm::BasicBlock::Create(llvmMod->getContext(), label, fn);
    };
    auto* entry = block("entry");
    auto* invalid = block("negative");
    auto* loop = block("loop");
    auto* multiply = block("multiply");
    auto* square = block("square");
    auto* done = block("done");
    llvm::Value* const zero = llvm::ConstantInt::get(type, 0);
    llvm::Value* const one = llvm::ConstantInt::get(type, 1);
    builder.SetInsertPoint(entry);
    builder.CreateCondBr(isSigned ? builder.CreateICmpSLT(fn->getArg(1), zero) : builder.getFalse(),
                         invalid, loop);
    builder.SetInsertPoint(invalid);
    builder.CreateIntrinsic(llvm::Intrinsic::trap, llvm::ArrayRef<llvm::Type*>{},
                            llvm::ArrayRef<llvm::Value*>{});
    builder.CreateUnreachable();
    builder.SetInsertPoint(loop);
    auto* result = builder.CreatePHI(type, 2U, "result");
    auto* base = builder.CreatePHI(type, 2U, "base");
    auto* exponent = builder.CreatePHI(type, 2U, "exponent");
    builder.CreateCondBr(builder.CreateICmpEQ(exponent, zero), done, multiply);
    builder.SetInsertPoint(multiply);
    llvm::Value* const odd = builder.CreateICmpNE(builder.CreateAnd(exponent, one), zero);
    llvm::Value* const multiplied =
        builder.CreateSelect(odd, builder.CreateMul(result, base), result);
    builder.CreateBr(square);
    builder.SetInsertPoint(square);
    llvm::Value* const squared = builder.CreateMul(base, base);
    llvm::Value* const halved = builder.CreateLShr(exponent, one);
    builder.CreateBr(loop);
    result->addIncoming(one, entry);
    result->addIncoming(multiplied, square);
    base->addIncoming(fn->getArg(0), entry);
    base->addIncoming(squared, square);
    exponent->addIncoming(fn->getArg(1), entry);
    exponent->addIncoming(halved, square);
    builder.SetInsertPoint(done);
    builder.CreateRet(result);
    builder.restoreIP(saved);
    return fn;
  }

  auto emitBinOp(const ir::BinOp& op) -> llvm::Value* {
    llvm::Value* lhs = emitExpr(op.lhs);
    llvm::Value* rhs = emitExpr(op.rhs);
    Type* lty = cur.irFn->exprs[op.lhs].type;
    Type* rty = cur.irFn->exprs[op.rhs].type;
    bool const isFloat = (lhs->getType()->isFloatingPointTy() || rhs->getType()->isFloatingPointTy());
    if (isFloat) {
      llvm::Type* fty = (lhs->getType()->isDoubleTy() || rhs->getType()->isDoubleTy())
                            ? builder.getDoubleTy()
                            : builder.getFloatTy();
      if (!lhs->getType()->isFloatingPointTy()) {
        lhs = lty->isSigned() ? builder.CreateSIToFP(lhs, fty) : builder.CreateUIToFP(lhs, fty);
      } else if (lhs->getType() != fty) {
        lhs = builder.CreateFPCast(lhs, fty);
      }
      if (!rhs->getType()->isFloatingPointTy()) {
        rhs = rty->isSigned() ? builder.CreateSIToFP(rhs, fty) : builder.CreateUIToFP(rhs, fty);
      } else if (rhs->getType() != fty) {
        rhs = builder.CreateFPCast(rhs, fty);
      }
      switch (op.op) {
      case ir::BinOpKind::Add:
        return builder.CreateFAdd(lhs, rhs);
      case ir::BinOpKind::Sub:
        return builder.CreateFSub(lhs, rhs);
      case ir::BinOpKind::Mul:
        return builder.CreateFMul(lhs, rhs);
      case ir::BinOpKind::Div:
        return builder.CreateFDiv(lhs, rhs);
      case ir::BinOpKind::Mod:
        return builder.CreateFRem(lhs, rhs);
      case ir::BinOpKind::Pow: {
        auto powFn =
            layout.runtimeFunc("pow", builder.getDoubleTy(),
                               {builder.getDoubleTy(), builder.getDoubleTy()});
        llvm::Value* r = builder.CreateCall(
            powFn, {builder.CreateFPCast(lhs, builder.getDoubleTy()),
                    builder.CreateFPCast(rhs, builder.getDoubleTy())});
        return fty->isFloatTy() ? builder.CreateFPTrunc(r, fty) : r;
      }
      case ir::BinOpKind::Eq:
        return builder.CreateFCmpOEQ(lhs, rhs);
      case ir::BinOpKind::Ne:
        return builder.CreateFCmpUNE(lhs, rhs); // `nan != nan`
      case ir::BinOpKind::Lt:
        return builder.CreateFCmpOLT(lhs, rhs);
      case ir::BinOpKind::Le:
        return builder.CreateFCmpOLE(lhs, rhs);
      case ir::BinOpKind::Gt:
        return builder.CreateFCmpOGT(lhs, rhs);
      case ir::BinOpKind::Ge:
        return builder.CreateFCmpOGE(lhs, rhs);
      default:
        notImplemented(cur.irFn->exprs[op.lhs].span, "this operator on floats");
      }
    }

    // Pointer / null equality
    if (lhs->getType()->isPointerTy() || rhs->getType()->isPointerTy()) {
      if (!lhs->getType()->isPointerTy()) {
        lhs = builder.CreateIntToPtr(lhs, builder.getPtrTy());
      }
      if (!rhs->getType()->isPointerTy()) {
        rhs = builder.CreateIntToPtr(rhs, builder.getPtrTy());
      }
      return op.op == ir::BinOpKind::Ne ? builder.CreateICmpNE(lhs, rhs)
                                        : builder.CreateICmpEQ(lhs, rhs);
    }

    // Integer / bool ops
    bool const isSigned = lty != nullptr && lty->isSigned();
    if (lhs->getType() != rhs->getType() && lhs->getType()->isIntegerTy() &&
        rhs->getType()->isIntegerTy()) {
      unsigned const w = std::max(lhs->getType()->getIntegerBitWidth(),
                                  rhs->getType()->getIntegerBitWidth());
      llvm::Type* wide = builder.getIntNTy(w);
      lhs = builder.CreateIntCast(lhs, wide, isSigned);
      rhs = builder.CreateIntCast(rhs, wide, rty != nullptr && rty->isSigned());
    }
    switch (op.op) {
    case ir::BinOpKind::Add:
      return builder.CreateAdd(lhs, rhs);
    case ir::BinOpKind::Sub:
      return builder.CreateSub(lhs, rhs);
    case ir::BinOpKind::Mul:
      return builder.CreateMul(lhs, rhs);
    case ir::BinOpKind::Div:
      return isSigned ? builder.CreateSDiv(lhs, rhs) : builder.CreateUDiv(lhs, rhs);
    case ir::BinOpKind::Mod:
      return isSigned ? builder.CreateSRem(lhs, rhs) : builder.CreateURem(lhs, rhs);
    case ir::BinOpKind::Pow:
      return builder.CreateCall(
          integerPowerFn(llvm::cast<llvm::IntegerType>(lhs->getType()), isSigned), {lhs, rhs});
    case ir::BinOpKind::BitAnd:
      return builder.CreateAnd(lhs, rhs);
    case ir::BinOpKind::BitOr:
      return builder.CreateOr(lhs, rhs);
    case ir::BinOpKind::BitXor:
      return builder.CreateXor(lhs, rhs);
    case ir::BinOpKind::Shl:
      return builder.CreateShl(lhs, rhs);
    case ir::BinOpKind::Shr:
      return isSigned ? builder.CreateAShr(lhs, rhs) : builder.CreateLShr(lhs, rhs);
    case ir::BinOpKind::Eq:
      return builder.CreateICmpEQ(lhs, rhs);
    case ir::BinOpKind::Ne:
      return builder.CreateICmpNE(lhs, rhs);
    case ir::BinOpKind::Lt:
      return isSigned ? builder.CreateICmpSLT(lhs, rhs) : builder.CreateICmpULT(lhs, rhs);
    case ir::BinOpKind::Le:
      return isSigned ? builder.CreateICmpSLE(lhs, rhs) : builder.CreateICmpULE(lhs, rhs);
    case ir::BinOpKind::Gt:
      return isSigned ? builder.CreateICmpSGT(lhs, rhs) : builder.CreateICmpUGT(lhs, rhs);
    case ir::BinOpKind::Ge:
      return isSigned ? builder.CreateICmpSGE(lhs, rhs) : builder.CreateICmpUGE(lhs, rhs);
    }
    notImplemented(cur.irFn->exprs[op.lhs].span, "this operator");
  }

  auto emitIntrinsic(const ir::CallIntrinsic& call, Type* resTy, llvm::SMRange span)
      -> llvm::Value* {
    llvm::SmallVector<llvm::Value*, 4> args;
    for (ir::ExprId a : call.args) {
      args.push_back(emitExpr(a));
    }
    llvm::Type* const i64 = builder.getInt64Ty();
    llvm::Type* const ptr = builder.getPtrTy();
    // A string the runtime builds: with the destroy function it is given, and counted.
    auto strDestroy = [&](Type* strType) { return layout.runtimeStrDestroyArg(strType); };
    auto builtStr = [&](llvm::Value* made) {
      layout.emitArcDebugCount(builder.getInt64(1));
      return made;
    };
    auto argType = [&](unsigned index) { return exprType(call.args[index]); };
    auto bufferData = [&](unsigned index) -> llvm::Value* {
      return builder.CreateLoad(
          ptr, builder.CreateStructGEP(layout.getBufferStructType(argType(index)), args[index], 0U));
    };
    auto bufferLength = [&](unsigned index) -> llvm::Value* {
      return builder.CreateLoad(
          i64, builder.CreateStructGEP(layout.getBufferStructType(argType(index)), args[index], 1U));
    };
    switch (call.id) {
    case IntrinsicId::StrRtIsNative:
      return builder.getInt1(!backend::targetIsWasm());
    case IntrinsicId::CstrByteAt: {
      auto* p = builder.CreateInBoundsGEP(builder.getInt8Ty(), args[0], args[1]);
      return builder.CreateLoad(builder.getInt8Ty(), p);
    }
    case IntrinsicId::CstrByteSet: {
      auto* p = builder.CreateInBoundsGEP(builder.getInt8Ty(), args[0], args[1]);
      builder.CreateStore(builder.CreateTruncOrBitCast(args[2], builder.getInt8Ty()), p);
      return nullptr;
    }
    case IntrinsicId::CstrOffset:
      return builder.CreateInBoundsGEP(builder.getInt8Ty(), args[0], args[1]);
    case IntrinsicId::BufferNew:
    case IntrinsicId::BufferZeroed:
    case IntrinsicId::BufferData:
    case IntrinsicId::BufferLen:
    case IntrinsicId::BufferCapacity:
    case IntrinsicId::BufferReserve:
    case IntrinsicId::BufferSetLen:
    case IntrinsicId::BufferGet:
    case IntrinsicId::BufferGetUnchecked:
    case IntrinsicId::BufferTakeUnchecked:
    case IntrinsicId::BufferSet:
    case IntrinsicId::BufferSetUnchecked:
    case IntrinsicId::BufferInitUnchecked:
    case IntrinsicId::BufferMoveUnchecked:
    case IntrinsicId::BufferPush:
    case IntrinsicId::BufferClear:
    case IntrinsicId::BufferCopy:
      return emitBufferIntrinsic(call, resTy, args, span);
    case IntrinsicId::CstrWordAt:
      return builder.CreateLoad(builder.getInt64Ty(),
                                builder.CreateInBoundsGEP(builder.getInt64Ty(), args[0], args[1]));
    case IntrinsicId::CstrWordSet:
      builder.CreateStore(args[2],
                          builder.CreateInBoundsGEP(builder.getInt64Ty(), args[0], args[1]));
      return nullptr;
    case IntrinsicId::StrRtSplit:
      if (targetIsWasm()) {
        return builder.getFalse();
      }
      // It answers how many strings it made.
      layout.emitArcDebugCount(builder.CreateCall(
          layout.runtimeFunc("__lesma_rt_str_split_into_buf", i64, {ptr, i64, ptr, i64, ptr, ptr}),
          {args[0], args[1], args[2], args[3], strDestroy(argType(4)->getElementType()),
           args[4]}));
      return builder.getTrue();
    case IntrinsicId::StrRtJoin:
      return builtStr(builder.CreateCall(
          layout.runtimeFunc("__lesma_rt_str_join", ptr, {ptr, i64, ptr, i64, ptr}),
          {bufferData(0), bufferLength(0), args[1], args[2], strDestroy(resTy)}));
    case IntrinsicId::StrRtConcat:
      return builtStr(builder.CreateCall(
          layout.runtimeFunc("__lesma_rt_str_concat2", ptr, {ptr, i64, ptr, i64, ptr}),
          {args[0], args[1], args[2], args[3], strDestroy(resTy)}));
    case IntrinsicId::StrRtNew:
      return builtStr(
          builder.CreateCall(layout.runtimeFunc("__lesma_rt_str_new", ptr, {ptr, i64, ptr}),
                             {args[0], args[1], strDestroy(resTy)}));
    case IntrinsicId::StrRtToLower:
    case IntrinsicId::StrRtToUpper:
      return builtStr(builder.CreateCall(
          layout.runtimeFunc(call.id == IntrinsicId::StrRtToLower ? "__lesma_rt_str_tolower"
                                                                  : "__lesma_rt_str_toupper",
                             ptr, {ptr, i64, ptr}),
          {args[0], args[1], strDestroy(resTy)}));
    case IntrinsicId::StrAppendInPlace:
      return builder.CreateICmpNE(
          builder.CreateCall(layout.runtimeFunc("__lesma_rt_str_append_in_place",
                                                builder.getInt32Ty(), {ptr, ptr}),
                             {args[0], args[1]}),
          builder.getInt32(0), "str.appended");
    case IntrinsicId::StrAppendBytes:
      return builder.CreateICmpNE(
          builder.CreateCall(layout.runtimeFunc("__lesma_rt_str_append_bytes",
                                                builder.getInt32Ty(), {ptr, ptr, i64}),
                             {args[0], args[1], args[2]}),
          builder.getInt32(0), "str.appended");
    case IntrinsicId::StrAppendByte:
      return emitStrAppendByte(args[0], argType(0), args[1]);
    case IntrinsicId::StrOfByte:
      return layout.emitStrOfByte(args[0], resTy);
    case IntrinsicId::StrIsUnique:
      return emitStrIsUnique(args[0]);
    case IntrinsicId::StrEqualsBytes:
      return emitStrEqualsBytes(args[0], argType(0), args[1],
                                llvm::cast<llvm::ConstantInt>(args[2])->getZExtValue());
    case IntrinsicId::ByteIs:
      return emitByteIs(
          args[0], static_cast<ByteClass>(llvm::cast<llvm::ConstantInt>(args[1])->getZExtValue()));
    case IntrinsicId::RegexRtReplace:
      return builtStr(builder.CreateCall(
          layout.runtimeFunc("__lesma_rt_regex_replace", ptr,
                             {ptr, ptr, i64, ptr, ptr, i64, i64, ptr, ptr}),
          {args[0], args[1], args[2], args[3], bufferData(4), bufferLength(4), args[5],
           bufferData(6), strDestroy(resTy)}));
    case IntrinsicId::FloatText: {
      llvm::Value* const x = args[1]->getType()->isFloatTy()
                                 ? builder.CreateFPExt(args[1], builder.getDoubleTy())
                                 : args[1];
      return builder.CreateCall(
          layout.runtimeFunc("__lesma_rt_float_text_len", i64, {ptr, builder.getDoubleTy()}),
          {args[0], x});
    }
    case IntrinsicId::CpuCount: {
      // sysconf(_SC_NPROCESSORS_ONLN): the name's value differs per OS. None in a WebAssembly
      // module, whose scheduler runs tasks on the one thread there is.
      if (targetIsWasm()) {
        return builder.getInt64(0);
      }
      llvm::Value* const count = builder.CreateCall(
          layout.runtimeFunc("sysconf", i64, {builder.getInt32Ty()}),
          {builder.getInt32(targetTriple().isOSDarwin() ? 58 : 84)});
      return builder.CreateSelect(builder.CreateICmpSGT(count, builder.getInt64(0)), count,
                                  builder.getInt64(1));
    }
    case IntrinsicId::AtomicLoad: {
      auto* value = builder.CreateLoad(i64, args[0]);
      value->setAtomic(llvm::AtomicOrdering::SequentiallyConsistent);
      value->setAlignment(llvm::Align(8));
      return value;
    }
    case IntrinsicId::AtomicStore: {
      auto* stored = builder.CreateStore(builder.CreateSExtOrTrunc(args[1], i64), args[0]);
      stored->setAtomic(llvm::AtomicOrdering::SequentiallyConsistent);
      stored->setAlignment(llvm::Align(8));
      return nullptr;
    }
    case IntrinsicId::AtomicAdd:
      return builder.CreateAtomicRMW(llvm::AtomicRMWInst::Add, args[0],
                                     builder.CreateSExtOrTrunc(args[1], i64), llvm::Align(8),
                                     llvm::AtomicOrdering::SequentiallyConsistent);
    case IntrinsicId::AtomicCas:
      return builder.CreateExtractValue(
          builder.CreateAtomicCmpXchg(args[0], builder.CreateSExtOrTrunc(args[1], i64),
                                      builder.CreateSExtOrTrunc(args[2], i64), llvm::Align(8),
                                      llvm::AtomicOrdering::SequentiallyConsistent,
                                      llvm::AtomicOrdering::SequentiallyConsistent),
          1U);
    case IntrinsicId::CoroResume:
      builder.CreateIntrinsic(llvm::Intrinsic::coro_resume, {},
                              {builder.CreateIntToPtr(args[0], ptr)});
      return nullptr;
    case IntrinsicId::ThreadDetach:
      builder.CreateCall(layout.runtimeFunc("pthread_detach", builder.getInt32Ty(), {i64}),
                         {args[0]});
      return nullptr;
    case IntrinsicId::ThreadAtExit:
      // Kept for the rest of the program: its environment is never released.
      layout.emitArcRetainPtr(builder.CreateExtractValue(args[0], 1U));
      builder.CreateStore(args[0], threadExitHook());
      return nullptr;
    case IntrinsicId::ThreadSpawn:
      return emitThreadSpawn(args[0]);
    case IntrinsicId::Hashable:
      return builder.getInt1(hashKind(argType(0)) != HashKind::None);
    case IntrinsicId::IsPlain:
      return builder.getInt1(!ir::isArcManagedType(argType(0)));
    case IntrinsicId::Hash:
      return emitHash(args[0], argType(0), span);
    case IntrinsicId::SwissCtz:
      return builder.CreateIntrinsic(llvm::Intrinsic::cttz, {i64}, {args[0], builder.getTrue()});
    case IntrinsicId::SwissHome:
    case IntrinsicId::SwissTag: {
      // The hash's top bits, as many as number the slots, and the seven below them (the runtime's
      // swissHome and swissTag).
      llvm::Value* const shift =
          builder.CreateIntrinsic(llvm::Intrinsic::ctlz, {i64}, {args[1], builder.getTrue()});
      if (call.id == IntrinsicId::SwissHome) {
        return builder.CreateLShr(args[0], shift);
      }
      return builder.CreateAnd(
          builder.CreateLShr(args[0], builder.CreateSub(shift, builder.getInt64(7))),
          builder.getInt64(0x7F));
    }
    case IntrinsicId::SwissInit:
      builder.CreateCall(
          layout.runtimeFunc("__lesma_rt_swiss_init", builder.getVoidTy(), {ptr, ptr, i64}),
          {args[0], args[1], args[2]});
      return nullptr;
    case IntrinsicId::SwissMatch: {
      // The lanes of the 16 control bytes at a position that hold a tag: the top bit of 4 bits
      // per lane. Narrowing 16-bit lanes is one NEON instruction; a bit per lane takes several.
      auto* group = llvm::FixedVectorType::get(builder.getInt8Ty(), 16);
      auto* halves = llvm::FixedVectorType::get(builder.getInt16Ty(), 8);
      auto* narrow = llvm::FixedVectorType::get(builder.getInt8Ty(), 8);
      auto* bytes = builder.CreateLoad(
          group, builder.CreateInBoundsGEP(builder.getInt8Ty(), bufferData(0), args[1]));
      bytes->setAlignment(llvm::Align(1));
      layout.attachListElemTbaa(bytes);
      llvm::Value* const equal = builder.CreateSExt(
          builder.CreateICmpEQ(
              bytes, builder.CreateVectorSplat(
                         16, builder.CreateTrunc(args[2], builder.getInt8Ty()))),
          group);
      llvm::Value* const packed = builder.CreateTrunc(
          builder.CreateLShr(builder.CreateBitCast(equal, halves),
                             builder.CreateVectorSplat(8, builder.getInt16(4))),
          narrow);
      return builder.CreateAnd(builder.CreateBitCast(packed, i64),
                               builder.getInt64(0x8888888888888888ULL));
    }
    case IntrinsicId::SwissSetSlot: {
      llvm::Value* const control = bufferData(0);
      llvm::Value* const slots = bufferData(1);
      llvm::Value* const position = args[3];
      llvm::Value* const tag = builder.CreateTrunc(args[4], builder.getInt8Ty());
      auto storeElem = [&](llvm::Value* value, llvm::Value* address) {
        layout.attachListElemTbaa(builder.CreateStore(value, address));
      };
      storeElem(tag, builder.CreateInBoundsGEP(builder.getInt8Ty(), control, position));
      // The first group is mirrored after the last, so a group read never wraps.
      llvm::Value* const mirror = builder.CreateAdd(
          builder.CreateAnd(builder.CreateSub(position, builder.getInt64(16)), args[2]),
          builder.getInt64(16));
      storeElem(tag, builder.CreateInBoundsGEP(builder.getInt8Ty(), control, mirror));
      storeElem(builder.CreateTrunc(args[5], builder.getInt32Ty()),
                builder.CreateInBoundsGEP(builder.getInt32Ty(), slots, position));
      return nullptr;
    }
    case IntrinsicId::SwissFindFast: {
      constexpr std::int64_t NOT_HANDLED = -9223372036854775807LL;
      Type* const keyType = argType(2)->getElementType();
      if (!targetIsWasm() && hashKind(keyType) == HashKind::String) {
        auto* found = builder.CreateCall(
            layout.runtimeFunc("__lesma_rt_swiss_find_str", i64, {ptr, ptr, ptr, i64, ptr}),
            {bufferData(0), bufferData(1), bufferData(2), args[3], args[4]});
        // Never "not handled", so the stdlib's own loop goes.
        llvm::APInt const none(64, static_cast<std::uint64_t>(NOT_HANDLED));
        found->addRangeRetAttr(llvm::ConstantRange(none + 1, none));
        return found;
      }
      // "Not handled": the stdlib's own loop runs.
      return builder.getInt64(static_cast<std::uint64_t>(NOT_HANDLED));
    }
    case IntrinsicId::SwissRebuildFast: {
      Type* const keyType = argType(2)->getElementType();
      const char* runtime = nullptr;
      if (!targetIsWasm() && keyType->is(BaseType::TY_INT) && keyType->isSigned() &&
          keyType->getIntWidth() == 64U) {
        runtime = "__lesma_rt_swiss_rebuild_i64";
      } else if (!targetIsWasm() && hashKind(keyType) == HashKind::String) {
        runtime = "__lesma_rt_swiss_rebuild_str";
      }
      if (runtime == nullptr) {
        return builder.getFalse();
      }
      builder.CreateCall(
          layout.runtimeFunc(runtime, builder.getVoidTy(), {ptr, ptr, ptr, i64, i64}),
          {args[0], args[1], bufferData(2), args[3], args[4]});
      return builder.getTrue();
    }
    case IntrinsicId::BufferSortNumeric: {
      Type* const element = argType(0)->getElementType();
      if (targetIsWasm()) {
        return builder.getFalse();
      }
      if (element->is(BaseType::TY_INT)) {
        builder.CreateCall(layout.runtimeFunc("__lesma_rt_sort_int", builder.getVoidTy(),
                                              {ptr, i64, i64, builder.getInt8Ty()}),
                           {bufferData(0), bufferLength(0),
                            builder.getInt64(element->getIntWidth() / 8U),
                            builder.getInt8(element->isSigned() ? 1U : 0U)});
        return builder.getTrue();
      }
      bool const isText = hashKind(element) == HashKind::String;
      if (!isText && !element->is(BaseType::TY_FLOAT)) {
        return builder.getFalse();
      }
      builder.CreateCall(
          layout.runtimeFunc(isText ? "__lesma_rt_sort_str" : "__lesma_rt_sort_f64",
                             builder.getVoidTy(), {ptr, i64}),
          {bufferData(0), bufferLength(0)});
      return builder.getTrue();
    }
    case IntrinsicId::BufferFindNumeric:
    case IntrinsicId::BufferCountNumeric: {
      Type* const element = argType(0)->getElementType();
      bool const find = call.id == IntrinsicId::BufferFindNumeric;
      if (!targetIsWasm() && element->is(BaseType::TY_INT) && element->isSigned() &&
          element->getIntWidth() == 64U) {
        return builder.CreateCall(
            layout.runtimeFunc(find ? "__lesma_rt_find_i64" : "__lesma_rt_count_i64", i64,
                               {ptr, i64, i64}),
            {bufferData(0), bufferLength(0), args[1]});
      }
      return builder.getInt64(find ? -2 : -1);
    }
    case IntrinsicId::ErrorTake: {
      llvm::Value* const slot = errorSlot();
      llvm::Value* const second = builder.CreateConstInBoundsGEP1_64(ptr, slot, 1U);
      llvm::Value* error = llvm::PoisonValue::get(layout.getTraitExistentialType());
      error = builder.CreateInsertValue(error, builder.CreateLoad(ptr, slot), 0U);
      error = builder.CreateInsertValue(error, builder.CreateLoad(ptr, second), 1U);
      builder.CreateStore(llvm::ConstantPointerNull::get(builder.getPtrTy()), slot);
      return error;
    }
    case IntrinsicId::ErrorTraceClear:
      errorTraceCall("__lesma_rt_error_trace_clear", {});
      return nullptr;
    case IntrinsicId::ErrorTracePrint:
      errorTraceCall("__lesma_rt_error_trace_print", {});
      return nullptr;
    case IntrinsicId::DestroyUnbuilt:
      builder.CreateCall(
          layout.getOrCreateDestroyFn(TypeUtils::classPointeeOrSelf(call.typeArgs.front()),
                                      /*neverBuilt=*/true),
          {args[0]});
      return nullptr;
    default:
      for (const IntrinsicSpec& spec : detail::INTRINSIC_SPECS) {
        if (spec.id == call.id) {
          notImplemented(span, "the intrinsic " + std::string(spec.name));
        }
      }
      notImplemented(span, "this intrinsic");
    }
  }

  // ── Threads ────────────────────────────────────────────────────────────────

  /// The closure the scheduler registered to run when the program ends (`__thread_at_exit`).
  auto threadExitHook() -> llvm::GlobalVariable* {
    std::string const name{codegen::runtime::THREAD_EXIT_HOOK};
    if (auto* existing = llvmMod->getGlobalVariable(name, true)) {
      return existing;
    }
    // One for the program: the object with `main` defines it.
    auto* hook = new llvm::GlobalVariable(
        *llvmMod, layout.getClosurePairType(), false, sharedLinkage(),
        hasMain ? llvm::Constant::getNullValue(layout.getClosurePairType()) : nullptr, name);
    hideShared(hook);
    return hook;
  }

  /// At the end of `main`: the scheduler stops its idle workers and waits for them; true when
  /// no task runs, is queued or waits any more (what the hook answers).
  auto emitThreadExitHookCall() -> llvm::Value* {
    // Null unless the program registers one (`main` is written before the code that does).
    llvm::Value* const pair = builder.CreateLoad(layout.getClosurePairType(), threadExitHook());
    llvm::Value* const code = builder.CreateExtractValue(pair, 0U);
    llvm::BasicBlock* const before = builder.GetInsertBlock();
    auto* call = newBlock("exit.hook");
    auto* done = newBlock("exit.done");
    builder.CreateCondBr(builder.CreateIsNull(code), done, call);
    builder.SetInsertPoint(call);
    llvm::Value* const answered = builder.CreateCall(
        llvm::FunctionType::get(builder.getInt1Ty(), {builder.getPtrTy()}, false), code,
        {builder.CreateExtractValue(pair, 1U)});
    builder.CreateBr(done);
    builder.SetInsertPoint(done);
    auto* quiet = builder.CreatePHI(builder.getInt1Ty(), 2U, "quiet");
    quiet->addIncoming(builder.getTrue(), before);
    quiet->addIncoming(answered, call);
    return quiet;
  }

  /// What a new thread runs: the closure it was given (boxed), which it then gives up.
  auto threadEntryFn() -> llvm::Function* {
    if (auto* existing = llvmMod->getFunction("__lesma_thread_entry")) {
      return existing;
    }
    auto* fn = llvm::Function::Create(
        llvm::FunctionType::get(builder.getPtrTy(), {builder.getPtrTy()}, false),
        llvm::GlobalValue::InternalLinkage, "__lesma_thread_entry", llvmMod.get());
    auto saved = builder.saveIP();
    builder.SetInsertPoint(llvm::BasicBlock::Create(llvmMod->getContext(), "entry", fn));
    llvm::Value* const pair = builder.CreateLoad(layout.getClosurePairType(), fn->getArg(0));
    llvm::Value* const environment = builder.CreateExtractValue(pair, 1U);
    builder.CreateCall(llvm::FunctionType::get(builder.getVoidTy(), {builder.getPtrTy()}, false),
                       builder.CreateExtractValue(pair, 0U), {environment});
    layout.emitArcReleasePtr(environment);
    builder.CreateCall(
        layout.runtimeFunc(codegen::runtime::FREE, builder.getVoidTy(), {builder.getPtrTy()}),
        {fn->getArg(0)});
    builder.CreateRet(llvm::ConstantPointerNull::get(builder.getPtrTy()));
    builder.restoreIP(saved);
    return fn;
  }

  auto emitThreadSpawn(llvm::Value* closure) -> llvm::Value* {
    llvm::Type* const ptr = builder.getPtrTy();
    llvm::Type* const i32 = builder.getInt32Ty();
    llvm::Type* const i64 = builder.getInt64Ty();
    // The new thread owns a reference to the environment; its entry function drops it.
    layout.emitArcRetainPtr(builder.CreateExtractValue(closure, 1U));
    llvm::Value* const box = builder.CreateCall(
        layout.runtimeFunc(codegen::runtime::MALLOC, ptr, {i64}),
        {builder.getInt64(layout.typeAllocSize(layout.getClosurePairType()))});
    builder.CreateStore(closure, box);
    // From here on objects may be shared between threads: counts are updated atomically. Set
    // while this thread may still be the only one; pthread_create orders it before the new one.
    auto* flag = builder.CreateStore(builder.getInt8(1), layout.getOrCreateArcThreadsActiveFlag());
    flag->setAtomic(llvm::AtomicOrdering::Monotonic);
    flag->setAlignment(llvm::Align(1));
    if (!targetIsWasm()) {
      builder.CreateCall(layout.runtimeFunc("__lesma_rt_enable_mt", builder.getVoidTy(), {}));
    }
    // pthread_attr_t is 64 bytes on macOS and 56 on Linux; pthread_t fits in 8 bytes on both.
    auto* attributes = layout.entryAlloca(llvm::ArrayType::get(builder.getInt8Ty(), 128));
    auto* handle = layout.entryAlloca(i64);
    builder.CreateCall(layout.runtimeFunc("pthread_attr_init", i32, {ptr}), {attributes});
    // Secondary threads get 512KB stacks on macOS by default; give them the main thread's 8MB.
    builder.CreateCall(layout.runtimeFunc("pthread_attr_setstacksize", i32, {ptr, i64}),
                       {attributes, builder.getInt64(8ULL * 1024ULL * 1024ULL)});
    llvm::Value* const failed = builder.CreateCall(
        layout.runtimeFunc("pthread_create", i32, {ptr, ptr, ptr, ptr}),
        {handle, attributes, threadEntryFn(), box});
    builder.CreateCall(layout.runtimeFunc("pthread_attr_destroy", i32, {ptr}), {attributes});
    auto* fail = newBlock("thread.fail");
    auto* ok = newBlock("thread.ok");
    builder.CreateCondBr(builder.CreateICmpNE(failed, builder.getInt32(0)), fail, ok);
    builder.SetInsertPoint(fail);
    emitRuntimeFailure("panic: could not start a thread\n");
    builder.SetInsertPoint(ok);
    return builder.CreateLoad(i64, handle);
  }

  // ── Hashing ────────────────────────────────────────────────────────────────

  enum class HashKind : std::uint8_t { None, Integer, Float, String };

  /// What `__hash` can hash: the key types a `dict` indexes.
  static auto hashKind(Type* type) -> HashKind {
    if (type == nullptr) {
      return HashKind::None;
    }
    if (type->is(BaseType::TY_INT) || type->is(BaseType::TY_BOOL)) {
      return HashKind::Integer;
    }
    if (type->isFloatingPoint()) {
      return HashKind::Float;
    }
    Type* const cls = TypeUtils::pointeeOrSelf(type);
    return cls->is(BaseType::TY_CLASS) && cls->isBuiltinStringClass() ? HashKind::String
                                                                      : HashKind::None;
  }

  auto emitHash(llvm::Value* value, Type* type, llvm::SMRange span) -> llvm::Value* {
    llvm::Type* const i64 = builder.getInt64Ty();
    llvm::Value* bits = nullptr;
    switch (hashKind(type)) {
    case HashKind::Integer:
      bits = builder.CreateZExtOrTrunc(value, i64);
      break;
    case HashKind::Float: {
      // -0.0 and 0.0 are equal, so they hash alike.
      llvm::Value* const asDouble = value->getType()->isDoubleTy()
                                        ? value
                                        : builder.CreateFPExt(value, builder.getDoubleTy());
      auto* zero = llvm::ConstantFP::get(builder.getDoubleTy(), 0.0);
      bits = builder.CreateBitCast(
          builder.CreateSelect(builder.CreateFCmpOEQ(asDouble, zero), zero, asDouble), i64);
      break;
    }
    case HashKind::String: {
      llvm::Value* const storage =
          builder.CreateLoad(builder.getPtrTy(), fieldAddress(value, type, 0U));
      llvm::Value* const length = builder.CreateLoad(i64, fieldAddress(value, type, 1U));
      return builder.CreateCall(
          layout.runtimeFunc("__lesma_rt_hash_bytes", i64, {builder.getPtrTy(), i64}),
          {storage, length});
    }
    case HashKind::None:
      return builder.getInt64(0);
    }
    // One multiply by the golden ratio (the runtime's swissIntHash); the index uses the top bits.
    return builder.CreateMul(bits, builder.getInt64(0x9e3779b97f4a7c15ULL));
  }

  // ── Buffers (`__buffer<T>`: a counted header of data pointer, length, capacity) ──

  /// Stops the program with \p message: what a failed check does.
  auto emitRuntimeFailure(const char* message) -> void { layout.emitRuntimeFailure(message); }

  /// `__lesma_list_grow(buffer, minCapacity, elementSize)`: makes room for minCapacity elements
  /// (8, or double the capacity, if that is more).
  auto bufferGrowFn() -> llvm::Function* {
    if (auto* existing = llvmMod->getFunction("__lesma_list_grow")) {
      return existing;
    }
    auto* fn = llvm::Function::Create(
        llvm::FunctionType::get(builder.getVoidTy(),
                                {builder.getPtrTy(), builder.getInt64Ty(), builder.getInt64Ty()},
                                false),
        llvm::GlobalValue::InternalLinkage, "__lesma_list_grow", llvmMod.get());
    fn->addFnAttr(llvm::Attribute::NoInline);
    fn->addFnAttr(llvm::Attribute::Cold);
    auto saved = builder.saveIP();
    builder.SetInsertPoint(llvm::BasicBlock::Create(llvmMod->getContext(), "entry", fn));
    auto* header = layout.getBufferStructType(nullptr);
    auto* dataSlot = builder.CreateStructGEP(header, fn->getArg(0), 0U);
    auto* capSlot = builder.CreateStructGEP(header, fn->getArg(0), 2U);
    auto* capacity = builder.CreateLoad(builder.getInt64Ty(), capSlot);
    auto* base = builder.CreateSelect(builder.CreateICmpEQ(capacity, builder.getInt64(0)),
                                      builder.getInt64(8),
                                      builder.CreateShl(capacity, builder.getInt64(1)));
    auto* newCap =
        builder.CreateSelect(builder.CreateICmpSGE(base, fn->getArg(1)), base, fn->getArg(1));
    // realloc(null, n) is malloc(n).
    auto* data = layout.emitHeapRealloc(builder.CreateLoad(builder.getPtrTy(), dataSlot),
                                        builder.CreateMul(newCap, fn->getArg(2)));
    builder.CreateStore(data, dataSlot);
    builder.CreateStore(newCap, capSlot);
    builder.CreateRetVoid();
    builder.restoreIP(saved);
    return fn;
  }

  auto emitBufferIntrinsic(const ir::CallIntrinsic& call, Type* resultType,
                           llvm::ArrayRef<llvm::Value*> args, llvm::SMRange span)
      -> llvm::Value* {
    bool const makes = call.id == IntrinsicId::BufferNew || call.id == IntrinsicId::BufferZeroed;
    Type* const bufferType = makes ? resultType : exprType(call.args[0]);
    if (bufferType == nullptr || !bufferType->is(BaseType::TY_ARRAY)) {
      notImplemented(span, "a buffer intrinsic on a value that is not a buffer");
    }
    Type* const elementType = bufferType->getElementType();
    auto* header = layout.getBufferStructType(bufferType);
    llvm::Type* const stored = layout.getStoredType(elementType);
    // No buffer allocates zero bytes: a `void` element still takes one.
    llvm::Value* const elementSize =
        builder.getInt64(std::max<std::uint64_t>(layout.typeAllocSize(stored), 1U));
    bool const counted = ir::isArcManagedType(elementType);
    llvm::Value* const buffer = makes ? nullptr : args[0];
    auto field = [&](llvm::Value* of, unsigned index) {
      return builder.CreateStructGEP(header, of, index);
    };
    auto load = [&](llvm::Value* of, unsigned index) -> llvm::Value* {
      auto* value = builder.CreateLoad(index == 0U ? static_cast<llvm::Type*>(builder.getPtrTy())
                                                   : builder.getInt64Ty(),
                                       field(of, index));
      layout.attachListHeaderTbaa(value);
      if (index == 1U) {
        llvm::MDBuilder mdb(llvmMod->getContext());
        value->setMetadata(llvm::LLVMContext::MD_range,
                           mdb.createRange(llvm::APInt(64, 0), llvm::APInt::getSignedMaxValue(64)));
      }
      return value;
    };
    auto store = [&](llvm::Value* of, unsigned index, llvm::Value* value) {
      layout.attachListHeaderTbaa(builder.CreateStore(value, field(of, index)));
    };
    auto elementAt = [&](llvm::Value* index) {
      return builder.CreateInBoundsGEP(stored, load(buffer, 0U), index);
    };
    auto checkedElementAt = [&](llvm::Value* index) {
      // One unsigned comparison checks 0 <= index < length.
      auto* length = load(buffer, 1U);
      auto* data = load(buffer, 0U);
      auto* ok = newBlock("bounds.ok");
      auto* failed = newBlock("bounds.fail");
      layout.emitLikelyBranch(builder.CreateICmpULT(index, length), ok, failed);
      builder.SetInsertPoint(failed);
      emitRuntimeFailure("Index out of range\n");
      builder.SetInsertPoint(ok);
      return builder.CreateInBoundsGEP(stored, data, index);
    };
    auto loadElement = [&](llvm::Value* address) -> llvm::Value* {
      auto* value = builder.CreateLoad(stored, address);
      layout.attachListElemTbaa(value);
      return value;
    };
    auto storeElement = [&](llvm::Value* address, llvm::Value* value) {
      layout.attachListElemTbaa(builder.CreateStore(value, address));
    };
    auto newBuffer = [&] {
      return layout.emitArcAlloc(builder.getInt64(layout.typeAllocSize(header)),
                                 layout.getOrCreateDestroyFn(bufferType), "buffer");
    };
    auto ensureCapacity = [&](llvm::Value* wanted) {
      auto* grow = newBlock("buffer.grow");
      auto* done = newBlock("buffer.grown");
      layout.emitLikelyBranch(builder.CreateICmpSGE(load(buffer, 2U), wanted), done, grow);
      builder.SetInsertPoint(grow);
      builder.CreateCall(bufferGrowFn(), {buffer, wanted, elementSize});
      // The field the buffer was read from still names it. Writing that down again tells LLVM,
      // for which the call may have changed any memory: a loop of pushes then keeps the
      // buffer's length and address in registers.
      if (auto* read = llvm::dyn_cast<llvm::LoadInst>(buffer);
          options.optimized && read != nullptr &&
          std::holds_alternative<ir::FieldGet>(cur.irFn->exprs[call.args[0]].payload)) {
        builder.CreateStore(buffer, read->getPointerOperand())
            ->setAAMetadata(read->getAAMetadata());
      }
      builder.CreateBr(done);
      builder.SetInsertPoint(done);
    };
    /// Runs \p body for each index below \p count.
    auto forEachIndex = [&](llvm::Value* count, auto&& body) {
      auto* index = layout.entryAlloca(builder.getInt64Ty());
      builder.CreateStore(builder.getInt64(0), index);
      auto* cond = newBlock("each.cond");
      auto* step = newBlock("each.body");
      auto* done = newBlock("each.done");
      builder.CreateBr(cond);
      builder.SetInsertPoint(cond);
      auto* at = builder.CreateLoad(builder.getInt64Ty(), index);
      builder.CreateCondBr(builder.CreateICmpSLT(at, count), step, done);
      builder.SetInsertPoint(step);
      body(at);
      builder.CreateStore(builder.CreateAdd(at, builder.getInt64(1)), index);
      builder.CreateBr(cond);
      builder.SetInsertPoint(done);
    };

    switch (call.id) {
    case IntrinsicId::BufferNew:
      return newBuffer();
    case IntrinsicId::BufferZeroed: {
      llvm::Value* const made = newBuffer();
      auto callocFn = layout.runtimeFunc(codegen::runtime::CALLOC, builder.getPtrTy(),
                                         {builder.getInt64Ty(), builder.getInt64Ty()});
      auto* atLeastOne = builder.CreateSelect(
          builder.CreateICmpSGT(args[0], builder.getInt64(0)), args[0], builder.getInt64(1));
      store(made, 0U, builder.CreateCall(callocFn, {atLeastOne, elementSize}));
      store(made, 1U, args[0]);
      store(made, 2U, args[0]);
      return made;
    }
    case IntrinsicId::BufferData:
      return load(buffer, 0U);
    case IntrinsicId::BufferLen:
      return load(buffer, 1U);
    case IntrinsicId::BufferCapacity:
      return load(buffer, 2U);
    case IntrinsicId::BufferReserve:
      ensureCapacity(args[1]);
      return nullptr;
    case IntrinsicId::BufferSetLen:
      store(buffer, 1U, args[1]);
      return nullptr;
    case IntrinsicId::BufferGet:
      return loadElement(checkedElementAt(args[1]));
    case IntrinsicId::BufferGetUnchecked:
    case IntrinsicId::BufferTakeUnchecked:
      return loadElement(elementAt(args[1]));
    case IntrinsicId::BufferSet:
    case IntrinsicId::BufferSetUnchecked: {
      llvm::Value* const address = call.id == IntrinsicId::BufferSet ? checkedElementAt(args[1])
                                                                     : elementAt(args[1]);
      llvm::Value* const old = counted ? loadElement(address) : nullptr;
      storeElement(address, args[2]);
      if (counted) {
        layout.emitArcReleaseValue(old, elementType);
      }
      return nullptr;
    }
    case IntrinsicId::BufferInitUnchecked:
      storeElement(elementAt(args[1]), args[2]);
      return nullptr;
    case IntrinsicId::BufferMoveUnchecked:
      storeElement(elementAt(args[1]), loadElement(elementAt(args[2])));
      return nullptr;
    case IntrinsicId::BufferPush: {
      auto* length = load(buffer, 1U);
      auto* next = builder.CreateAdd(length, builder.getInt64(1));
      ensureCapacity(next);
      storeElement(elementAt(length), args[1]);
      store(buffer, 1U, next);
      return nullptr;
    }
    case IntrinsicId::BufferClear: {
      if (counted) {
        forEachIndex(load(buffer, 1U), [&](llvm::Value* at) {
          layout.emitArcReleaseValue(loadElement(elementAt(at)), elementType);
        });
      }
      layout.emitHeapFree(load(buffer, 0U));
      store(buffer, 0U, llvm::ConstantPointerNull::get(builder.getPtrTy()));
      store(buffer, 1U, builder.getInt64(0));
      store(buffer, 2U, builder.getInt64(0));
      return nullptr;
    }
    case IntrinsicId::BufferCopy: {
      // The same elements, each with one more count (lowering copies elements that are
      // themselves copied: a list of lists).
      llvm::Value* const made = newBuffer();
      auto* length = load(buffer, 1U);
      auto* capacity = load(buffer, 2U);
      auto* atLeastOne = builder.CreateSelect(
          builder.CreateICmpSGT(capacity, builder.getInt64(0)), capacity, builder.getInt64(1));
      auto* data = layout.emitHeapAlloc(builder.CreateMul(atLeastOne, elementSize));
      builder.CreateMemCpy(data, llvm::MaybeAlign(), load(buffer, 0U), llvm::MaybeAlign(),
                           builder.CreateMul(length, elementSize));
      if (counted) {
        forEachIndex(length, [&](llvm::Value* at) {
          layout.emitArcRetainValue(loadElement(elementAt(at)), elementType);
        });
      }
      store(made, 0U, data);
      store(made, 1U, length);
      store(made, 2U, capacity);
      return made;
    }
    default:
      notImplemented(span, "this buffer intrinsic");
    }
  }

  // ── Unions and enums ───────────────────────────────────────────────────────

  /// A value of the tagged aggregate \p type (a union or an enum) with \p tag, holding \p payload
  /// (null for a member without a value).
  auto makeTagged(llvm::StructType* type, std::uint64_t tag, llvm::Value* payload) -> llvm::Value* {
    auto* slot = layout.entryAlloca(type);
    builder.CreateStore(llvm::Constant::getNullValue(type), slot);
    builder.CreateStore(llvm::ConstantInt::get(type->getElementType(0U), tag),
                        builder.CreateStructGEP(type, slot, 0U));
    if (payload != nullptr) {
      builder.CreateStore(payload, builder.CreateStructGEP(type, slot, 1U));
    }
    return builder.CreateLoad(type, slot);
  }

  /// The payload of the tagged aggregate \p value, read as a \p payloadType.
  auto taggedPayload(llvm::Value* value, llvm::Type* payloadType) -> llvm::Value* {
    auto* type = llvm::cast<llvm::StructType>(value->getType());
    auto* slot = layout.entryAlloca(type);
    builder.CreateStore(value, slot);
    return builder.CreateLoad(payloadType, builder.CreateStructGEP(type, slot, 1U));
  }

  static auto nullMemberIndex(Type* unionType) -> std::uint32_t {
    const auto& members = unionType->getUnionMembers();
    for (std::uint32_t i = 0; i < members.size(); ++i) {
      if (members[i]->is(BaseType::TY_NULL)) {
        return i;
      }
    }
    return 0;
  }

  // ── Expressions ────────────────────────────────────────────────────────────

  auto emitArgs(const llvm::SmallVector<ir::ExprId, 4>& ids) -> llvm::SmallVector<llvm::Value*, 8> {
    llvm::SmallVector<llvm::Value*, 8> values;
    for (ir::ExprId id : ids) {
      values.push_back(emitValue(id));
    }
    return values;
  }

  /// The value of \p id; for an expression without one (a call of a function without a
  /// result), the one `void` value.
  auto emitValue(ir::ExprId id) -> llvm::Value* {
    llvm::Value* const value = emitExpr(id);
    return value != nullptr
               ? value
               : llvm::ConstantStruct::get(llvm::StructType::get(llvmMod->getContext()));
  }

  auto checkedCall(llvm::FunctionCallee callee, llvm::ArrayRef<llvm::Value*> args,
                   llvm::SMRange span) -> llvm::Value* {
    llvm::FunctionType* const type = callee.getFunctionType();
    if (args.size() < type->getNumParams() ||
        (args.size() > type->getNumParams() && !type->isVarArg())) {
      notImplemented(span, "a call whose arguments do not match its callee's parameters (" +
                               callee.getCallee()->getName().str() + ")");
    }
    for (unsigned i = 0; i < type->getNumParams(); ++i) {
      if (args[i]->getType() != type->getParamType(i)) {
        notImplemented(span, "argument " + std::to_string(i + 1U) + " of " +
                                 callee.getCallee()->getName().str() +
                                 ", whose representation is not the parameter's");
      }
    }
    llvm::Value* const result = builder.CreateCall(callee, args);
    return type->getReturnType()->isVoidTy() ? nullptr : result;
  }

  auto emitExpr(ir::ExprId id) -> llvm::Value* {
    const ir::Expr& expr = cur.irFn->exprs[id];
    Type* const type = expr.type;
    llvm::SMRange const span = expr.span;
    atSource(span);
    return std::visit(
        [&](const auto& p) -> llvm::Value* {
          using T = std::decay_t<decltype(p)>;
          if constexpr (std::is_same_v<T, ir::ConstInt>) {
            // The low bits of the value: a negative constant of a narrow type has more set.
            auto* integer = llvm::cast<llvm::IntegerType>(layout.getValueType(type));
            return llvm::ConstantInt::get(
                integer, llvm::APInt(integer->getBitWidth(), p.bits, /*isSigned=*/false,
                                     /*implicitTrunc=*/true));
          } else if constexpr (std::is_same_v<T, ir::ConstFloat>) {
            return llvm::ConstantFP::get(layout.getValueType(type), p.value);
          } else if constexpr (std::is_same_v<T, ir::ConstBool>) {
            return builder.getInt1(p.value);
          } else if constexpr (std::is_same_v<T, ir::ConstNull>) {
            return llvm::Constant::getNullValue(layout.getValueType(type));
          } else if constexpr (std::is_same_v<T, ir::ConstVoid>) {
            return nullptr;
          } else if constexpr (std::is_same_v<T, ir::ConstCstr>) {
            return builder.CreateGlobalString(p.value);
          } else if constexpr (std::is_same_v<T, ir::ConstStr>) {
            return layout.getOrCreateStaticStr(p.value, type);
          } else if constexpr (std::is_same_v<T, ir::LocalRef>) {
            if (cur.isSsa[p.id]) {
              return cur.ssaValues[p.id];
            }
            return builder.CreateLoad(layout.getStoredType(cur.irFn->locals[p.id].type),
                                      localAddress(p.id), cur.irFn->locals[p.id].name);
          } else if constexpr (std::is_same_v<T, ir::TakeLocal>) {
            llvm::Type* const stored = layout.getStoredType(cur.irFn->locals[p.id].type);
            llvm::Value* const address = localAddress(p.id);
            llvm::Value* const value = builder.CreateLoad(stored, address);
            builder.CreateStore(llvm::Constant::getNullValue(stored), address);
            return value;
          } else if constexpr (std::is_same_v<T, ir::Temporary>) {
            llvm::Value* const value = emitExpr(p.value);
            if (p.retain) {
              layout.emitArcRetainValue(value, type);
            }
            if (cur.isSsa[p.slot]) {
              cur.ssaValues[p.slot] = value;
            } else {
              builder.CreateStore(value, cur.slots[p.slot]);
            }
            return value;
          } else if constexpr (std::is_same_v<T, ir::CoroHandle>) {
            return builder.CreatePtrToInt(cur.coroHandle, builder.getInt64Ty());
          } else if constexpr (std::is_same_v<T, ir::Retain>) {
            llvm::Value* const value = emitExpr(p.value);
            layout.emitArcRetainValue(value, type);
            return value;
          } else if constexpr (std::is_same_v<T, ir::GlobalRef>) {
            return builder.CreateLoad(layout.getStoredType(program.globals[p.id].type),
                                      globals[p.id], program.globals[p.id].name);
          } else if constexpr (std::is_same_v<T, ir::FuncRef>) {
            return closurePair(closureCode(p.callee, type, span),
                               llvm::ConstantPointerNull::get(builder.getPtrTy()));
          } else if constexpr (std::is_same_v<T, ir::FieldGet>) {
            Type* const cls = TypeUtils::classPointeeOrSelf(exprType(p.object));
            auto* loaded = builder.CreateLoad(
                layout.getStoredType(type),
                fieldAddress(emitExpr(p.object), exprType(p.object), p.fieldIndex));
            layout.attachFieldTbaa(loaded, type);
            layout.attachNonNullFacts(loaded, cls, p.fieldIndex);
            return loaded;
          } else if constexpr (std::is_same_v<T, ir::TupleGet>) {
            return builder.CreateExtractValue(emitExpr(p.tuple), p.index);
          } else if constexpr (std::is_same_v<T, ir::AddrOfLocal>) {
            return localAddress(p.id);
          } else if constexpr (std::is_same_v<T, ir::AddrOfGlobal>) {
            return globals[p.id];
          } else if constexpr (std::is_same_v<T, ir::AddrOfField>) {
            return fieldAddress(emitExpr(p.object), exprType(p.object), p.fieldIndex);
          } else if constexpr (std::is_same_v<T, ir::Deref>) {
            return builder.CreateLoad(layout.getStoredType(type), emitExpr(p.ptr));
          } else if constexpr (std::is_same_v<T, ir::BinOp>) {
            return emitBinOp(p);
          } else if constexpr (std::is_same_v<T, ir::UnaryOp>) {
            llvm::Value* const value = emitExpr(p.operand);
            switch (p.op) {
            case ir::UnaryOpKind::Neg:
              return value->getType()->isFloatingPointTy() ? builder.CreateFNeg(value)
                                                           : builder.CreateNeg(value);
            case ir::UnaryOpKind::Not:
              return builder.CreateXor(value, builder.getTrue());
            case ir::UnaryOpKind::BitNot:
              return builder.CreateNot(value);
            }
            notImplemented(span, "this unary operator");
          } else if constexpr (std::is_same_v<T, ir::Cast>) {
            llvm::Value* const value = emitExpr(p.value);
            llvm::Type* const target = layout.getValueType(type);
            Type* const source = exprType(p.value);
            switch (p.kind) {
            case ir::CastKind::IntToInt:
              return source->is(BaseType::TY_BOOL) ? builder.CreateZExt(value, target)
                                                   : builder.CreateIntCast(value, target,
                                                                           source->isSigned());
            case ir::CastKind::IntToFloat:
              return source->isSigned() ? builder.CreateSIToFP(value, target)
                                        : builder.CreateUIToFP(value, target);
            case ir::CastKind::FloatToInt:
              return type->isSigned() ? builder.CreateFPToSI(value, target)
                                      : builder.CreateFPToUI(value, target);
            case ir::CastKind::FloatToFloat:
              return builder.CreateFPCast(value, target);
            case ir::CastKind::PtrToInt:
              return builder.CreatePtrToInt(value, target);
            case ir::CastKind::IntToPtr:
              return builder.CreateIntToPtr(value, target);
            case ir::CastKind::Noop:
            case ir::CastKind::PtrToPtr:
            case ir::CastKind::ClassUpcast:
            case ir::CastKind::ClassDowncast:
              return value;
            }
            notImplemented(span, "this cast");
          } else if constexpr (std::is_same_v<T, ir::ShortCircuit>) {
            llvm::Value* const left = emitExpr(p.lhs);
            llvm::BasicBlock* const leftBB = builder.GetInsertBlock();
            auto* rightBB = newBlock(p.isAnd ? "and.rhs" : "or.rhs");
            auto* endBB = newBlock(p.isAnd ? "and.end" : "or.end");
            builder.CreateCondBr(left, p.isAnd ? rightBB : endBB, p.isAnd ? endBB : rightBB);
            builder.SetInsertPoint(rightBB);
            llvm::Value* const right = emitExpr(p.rhs);
            llvm::BasicBlock* const rightEnd = builder.GetInsertBlock();
            builder.CreateBr(endBB);
            builder.SetInsertPoint(endBB);
            auto* phi = builder.CreatePHI(builder.getInt1Ty(), 2U);
            phi->addIncoming(builder.getInt1(!p.isAnd), leftBB);
            phi->addIncoming(right, rightEnd);
            return phi;
          } else if constexpr (std::is_same_v<T, ir::AllocClass>) {
            Type* const cls = TypeUtils::classPointeeOrSelf(p.classType);
            auto* structType = layout.getNominalStructType(cls);
            llvm::Value* const object = layout.emitArcAlloc(
                builder.getInt64(std::max<std::uint64_t>(layout.typeAllocSize(structType), 1U)),
                layout.getOrCreateDestroyFn(cls), "object");
            if (llvm::Constant* vtable = vtableOf(cls, span)) {
              builder.CreateStore(vtable, builder.CreateStructGEP(structType, object, 0U));
            }
            return object;
          } else if constexpr (std::is_same_v<T, ir::TupleMake>) {
            llvm::Value* tuple = llvm::PoisonValue::get(layout.getValueType(type));
            for (unsigned i = 0; i < p.elements.size(); ++i) {
              tuple = builder.CreateInsertValue(tuple, emitValue(p.elements[i]), i);
            }
            return tuple;
          } else if constexpr (std::is_same_v<T, ir::UnionWrap>) {
            llvm::Value* const inner = emitExpr(p.value);
            if (layout.nullablePointerUnionMember(type) != nullptr) {
              return exprType(p.value)->is(BaseType::TY_NULL)
                         ? llvm::ConstantPointerNull::get(builder.getPtrTy())
                         : inner;
            }
            bool const holdsValue = !exprType(p.value)->is(BaseType::TY_NULL) &&
                                    !isVoid(exprType(p.value));
            return makeTagged(llvm::cast<llvm::StructType>(layout.getValueType(type)),
                              p.variantIndex, holdsValue ? inner : nullptr);
          } else if constexpr (std::is_same_v<T, ir::UnionTag>) {
            llvm::Value* const value = emitExpr(p.value);
            Type* const unionType = exprType(p.value);
            if (layout.nullablePointerUnionMember(unionType) != nullptr) {
              std::uint32_t const nullIndex = nullMemberIndex(unionType);
              return builder.CreateSelect(builder.CreateIsNull(value), builder.getInt32(nullIndex),
                                          builder.getInt32(1U - nullIndex));
            }
            return builder.CreateZExtOrTrunc(builder.CreateExtractValue(value, 0U),
                                             builder.getInt32Ty());
          } else if constexpr (std::is_same_v<T, ir::UnionExtract>) {
            llvm::Value* const value = emitExpr(p.value);
            if (layout.nullablePointerUnionMember(exprType(p.value)) != nullptr) {
              return value;
            }
            return taggedPayload(value, layout.getStoredType(type));
          } else if constexpr (std::is_same_v<T, ir::EnumMake>) {
            auto* enumType = layout.getNominalStructType(type);
            const EnumVariant* const variant = type->getEnumVariants()[p.variantIndex];
            llvm::Value* payload = nullptr;
            if (p.payloads.size() == 1U) {
              payload = emitExpr(p.payloads[0]);
            } else if (p.payloads.size() > 1U) {
              payload = llvm::PoisonValue::get(layout.getVariantPayloadType(variant));
              for (unsigned i = 0; i < p.payloads.size(); ++i) {
                payload = builder.CreateInsertValue(payload, emitExpr(p.payloads[i]), i);
              }
            }
            return makeTagged(enumType, p.variantIndex, payload);
          } else if constexpr (std::is_same_v<T, ir::EnumTag>) {
            return builder.CreateZExtOrTrunc(builder.CreateExtractValue(emitExpr(p.value), 0U),
                                             builder.getInt32Ty());
          } else if constexpr (std::is_same_v<T, ir::EnumPayload>) {
            const EnumVariant* const variant =
                exprType(p.value)->getEnumVariants()[p.variantIndex];
            llvm::Value* const payload =
                taggedPayload(emitExpr(p.value), layout.getVariantPayloadType(variant));
            return variant->payloadTypes.size() == 1U
                       ? payload
                       : builder.CreateExtractValue(payload, p.fieldIndex);
          } else if constexpr (std::is_same_v<T, ir::CallDirect>) {
            if (p.environment == ir::INVALID_ID) {
              return checkedCall(functionNamed(p.callee, span), emitArgs(p.args), span);
            }
            llvm::SmallVector<llvm::Value*, 8> args{
                builder.CreateExtractValue(emitExpr(p.environment), 1U)};
            for (llvm::Value* arg : emitArgs(p.args)) {
              args.push_back(arg);
            }
            return checkedCall(functionNamed(p.callee, span), args, span);
          } else if constexpr (std::is_same_v<T, ir::SelfClosure>) {
            return closurePair(cur.llvmFn, cur.environment);
          } else if constexpr (std::is_same_v<T, ir::CallVirtual>) {
            llvm::Value* const receiver = emitExpr(p.receiver);
            Type* const cls = TypeUtils::classPointeeOrSelf(exprType(p.receiver));
            llvm::Value* vtable = builder.CreateLoad(
                builder.getPtrTy(),
                builder.CreateStructGEP(layout.getNominalStructType(cls), receiver, 0U));
            // An object made outside this program's code (a string the runtime built) has none:
            // it is exactly of the class the receiver is declared as.
            if (llvm::Constant* own = vtableOf(cls, span)) {
              vtable = builder.CreateSelect(builder.CreateIsNull(vtable), own, vtable);
            }
            llvm::Value* const method = builder.CreateLoad(
                builder.getPtrTy(), builder.CreateInBoundsGEP(builder.getPtrTy(), vtable,
                                                              builder.getInt64(p.vtableSlot + 1U)));
            llvm::SmallVector<llvm::Value*, 8> args{receiver};
            for (llvm::Value* arg : emitArgs(p.args)) {
              args.push_back(arg);
            }
            return checkedCall(llvm::FunctionCallee(functionType(p.calleeType, false), method), args,
                               span);
          } else if constexpr (std::is_same_v<T, ir::AnyBox>) {
            // An `any` is what its value's type is, and a counted box holding the value.
            Type* const held = exprType(p.value);
            llvm::Type* const stored = layout.getStoredType(held);
            Type* types[] = {held};
            llvm::Type* storedTypes[] = {stored};
            llvm::Value* const box = layout.emitArcAlloc(
                builder.getInt64(std::max<std::uint64_t>(layout.typeAllocSize(stored), 1U)),
                destroyFnFor(types, storedTypes, "box"), "any.box");
            builder.CreateStore(emitExpr(p.value), box);
            llvm::Value* value = llvm::PoisonValue::get(layout.getAnyStructType());
            value = builder.CreateInsertValue(value, layout.getOrCreateTypeInfoGlobal(held), 0U);
            return builder.CreateInsertValue(value, box, 1U);
          } else if constexpr (std::is_same_v<T, ir::AnyUnbox>) {
            llvm::Value* const any = emitExpr(p.value);
            if (p.checked) {
              auto* holds = newBlock("any.holds");
              auto* other = newBlock("any.other");
              builder.CreateCondBr(builder.CreateICmpEQ(builder.CreateExtractValue(any, 0U),
                                                        layout.getOrCreateTypeInfoGlobal(type)),
                                   holds, other);
              builder.SetInsertPoint(other);
              emitRuntimeFailure("Runtime cast from any failed\n");
              builder.SetInsertPoint(holds);
            }
            return builder.CreateLoad(layout.getStoredType(type),
                                      builder.CreateExtractValue(any, 1U));
          } else if constexpr (std::is_same_v<T, ir::AnyIs>) {
            llvm::Value* const is = builder.CreateICmpEQ(
                builder.CreateExtractValue(emitExpr(p.value), 0U),
                layout.getOrCreateTypeInfoGlobal(p.testType));
            return p.negate ? builder.CreateXor(is, builder.getTrue()) : is;
          } else if constexpr (std::is_same_v<T, ir::TraitBox>) {
            llvm::Value* value = llvm::PoisonValue::get(layout.getTraitExistentialType());
            value = builder.CreateInsertValue(value, emitExpr(p.object), 0U);
            return builder.CreateInsertValue(value, witnessTable(p.witnessTable, span), 1U);
          } else if constexpr (std::is_same_v<T, ir::CallTrait>) {
            llvm::Value* const value = emitExpr(p.receiver);
            llvm::Value* const method = builder.CreateLoad(
                builder.getPtrTy(),
                builder.CreateInBoundsGEP(builder.getPtrTy(), builder.CreateExtractValue(value, 1U),
                                          builder.getInt64(p.witnessSlot + 1U)));
            llvm::SmallVector<llvm::Value*, 8> args{builder.CreateExtractValue(value, 0U)};
            llvm::SmallVector<llvm::Type*, 8> params{builder.getPtrTy()};
            for (llvm::Value* arg : emitArgs(p.args)) {
              args.push_back(arg);
              params.push_back(arg->getType());
            }
            auto* type = llvm::FunctionType::get(layout.getValueType(p.calleeType->getReturnType()),
                                                 params, false);
            return checkedCall(llvm::FunctionCallee(type, method), args, span);
          } else if constexpr (std::is_same_v<T, ir::CallExtern>) {
            llvm::FunctionType* const cType = externType(p.calleeType, p.isVarArgs);
            llvm::Type* const real = builder.getDoubleTy();
            if (p.cName == "fma" &&
                cType == llvm::FunctionType::get(real, {real, real, real}, false)) {
              // C's fma (`math.fma`): LLVM knows its meaning only as the intrinsic, which is one
              // instruction where the CPU has it and this same library call where it has not.
              return builder.CreateIntrinsic(llvm::Intrinsic::fma, {real}, emitArgs(p.args));
            }
            return checkedCall(llvm::FunctionCallee(externType(p.calleeType, p.isVarArgs),
                                                    externs[p.callee].getCallee()),
                               emitArgs(p.args), span);
          } else if constexpr (std::is_same_v<T, ir::FuncAddress>) {
            if (auto ext = program.externByName.find(p.callee); ext != program.externByName.end()) {
              return externs[ext->second].getCallee();
            }
            return functionNamed(p.callee, span);
          } else if constexpr (std::is_same_v<T, ir::CallClosure>) {
            llvm::Value* const pair = emitExpr(p.callee);
            llvm::SmallVector<llvm::Value*, 8> args{builder.CreateExtractValue(pair, 1U)};
            for (llvm::Value* arg : emitArgs(p.args)) {
              args.push_back(arg);
            }
            llvm::FunctionType* const codeType = functionType(exprType(p.callee), true);
            return checkedCall(
                llvm::FunctionCallee(codeType, builder.CreateExtractValue(pair, 0U)), args, span);
          } else if constexpr (std::is_same_v<T, ir::ClosureMake>) {
            llvm::Constant* code = llvm::ConstantPointerNull::get(builder.getPtrTy());
            if (!p.callee.empty()) {
              code = functionNamed(p.callee, span);
            }
            llvm::Value* environment = llvm::ConstantPointerNull::get(builder.getPtrTy());
            if (!p.captures.empty()) {
              // The layout the closure's function reads (environmentType): the captures in order.
              std::vector<Type*> types;
              std::vector<llvm::Type*> stored;
              for (ir::ExprId capture : p.captures) {
                const auto* local = std::get_if<ir::LocalRef>(&cur.irFn->exprs[capture].payload);
                bool const boxed = local != nullptr && cur.irFn->locals[local->id].isBoxed;
                types.push_back(boxed ? nullptr : exprType(capture));
                stored.push_back(boxed ? static_cast<llvm::Type*>(builder.getPtrTy())
                                       : layout.getStoredType(exprType(capture)));
              }
              llvm::StructType* const envType =
                  llvm::StructType::get(llvmMod->getContext(), stored);
              environment = layout.emitArcAlloc(
                  builder.getInt64(layout.typeAllocSize(envType)),
                  destroyFnFor(types, envType->elements(), "env"), "environment");
              for (unsigned i = 0; i < p.captures.size(); ++i) {
                llvm::Value* captured = nullptr;
                if (types[i] == nullptr) {
                  // A variable the closure shares with this function: both hold its box.
                  const auto& local = std::get<ir::LocalRef>(cur.irFn->exprs[p.captures[i]].payload);
                  captured = builder.CreateLoad(builder.getPtrTy(), cur.slots[local.id]);
                  layout.emitArcRetainPtr(captured);
                } else {
                  captured = emitExpr(p.captures[i]);
                }
                builder.CreateStore(captured, builder.CreateStructGEP(envType, environment, i));
              }
            }
            return closurePair(code, environment);
          } else if constexpr (std::is_same_v<T, ir::CallIntrinsic>) {
            return emitIntrinsic(p, type, span);
          } else if constexpr (std::is_same_v<T, ir::BlockExpr>) {
            emitBlock(p.block);
            if (builder.GetInsertBlock()->hasTerminator()) {
              builder.SetInsertPoint(newBlock("unreachable"));
            }
            return p.tail != ir::INVALID_ID ? emitExpr(p.tail) : nullptr;
          } else if constexpr (std::is_same_v<T, ir::FormatToStr>) {
            return emitText(emitExpr(p.value), exprType(p.value), type, span, p.prefix);
          } else if constexpr (std::is_same_v<T, ir::ErrorCheck>) {
            llvm::Value* const value = emitExpr(p.value);
            llvm::Value* const object = builder.CreateLoad(builder.getPtrTy(), errorSlot());
            auto* failed = newBlock("error");
            auto* ok = newBlock("no.error");
            llvm::MDBuilder weights(llvmMod->getContext());
            builder.CreateCondBr(builder.CreateIsNotNull(object), failed, ok,
                                 weights.createUnlikelyBranchWeights());
            builder.SetInsertPoint(failed);
            emitBlock(p.onError);
            if (!builder.GetInsertBlock()->hasTerminator()) {
              builder.CreateUnreachable();
            }
            builder.SetInsertPoint(ok);
            return value;
          } else if constexpr (std::is_same_v<T, ir::TraitIs>) {
            llvm::Value* const value = emitExpr(p.value);
            llvm::Value* const ancestry =
                builder.CreateLoad(builder.getPtrTy(), builder.CreateExtractValue(value, 1U));
            llvm::Value* const found =
                builder.CreateCall(layout.runtimeFunc("strstr", builder.getPtrTy(),
                                                      {builder.getPtrTy(), builder.getPtrTy()}),
                                   {ancestry, constantText(p.needle)});
            return builder.CreateIsNotNull(found);
          } else if constexpr (std::is_same_v<T, ir::TraitUnbox>) {
            return builder.CreateExtractValue(emitExpr(p.value), 0U);
          } else if constexpr (std::is_same_v<T, ir::ClassIs>) {
            llvm::Value* const object = emitExpr(p.value);
            Type* const cls = TypeUtils::classPointeeOrSelf(exprType(p.value));
            if (cls->isClassWithoutVtableSlot()) {
              return builder.getFalse(); // no subclass can exist
            }
            llvm::Value* const vtable = builder.CreateLoad(
                builder.getPtrTy(),
                builder.CreateStructGEP(layout.getNominalStructType(cls), object, 0U));
            auto* fromVtable = newBlock("is.vtable");
            auto* done = newBlock("is.done");
            llvm::BasicBlock* const before = builder.GetInsertBlock();
            builder.CreateCondBr(builder.CreateIsNull(vtable), done, fromVtable);
            builder.SetInsertPoint(fromVtable);
            llvm::Value* const listed = builder.CreateLoad(builder.getPtrTy(), vtable);
            builder.CreateBr(done);
            builder.SetInsertPoint(done);
            auto* ancestry = builder.CreatePHI(builder.getPtrTy(), 2U);
            ancestry->addIncoming(constantText(p.staticAncestry), before);
            ancestry->addIncoming(listed, fromVtable);
            llvm::Value* const found =
                builder.CreateCall(layout.runtimeFunc("strstr", builder.getPtrTy(),
                                                      {builder.getPtrTy(), builder.getPtrTy()}),
                                   {ancestry, constantText(p.needle)});
            return builder.CreateIsNotNull(found);
          } else {
            notImplemented(span, "this kind of expression (`any`, trait values, virtual calls, "
                                 "await)");
          }
        },
        expr.payload);
  }

  /// Whether the count of the string \p text is one: the place it was read from is all that
  /// holds it.
  auto emitStrIsUnique(llvm::Value* text) -> llvm::Value* {
    auto* const header = layout.getArcHeaderType();
    llvm::Value* const start = builder.CreateInBoundsGEP(
        builder.getInt8Ty(), text,
        builder.getInt64(-static_cast<std::int64_t>(layout.typeAllocSize(header))));
    llvm::Value* const count =
        builder.CreateLoad(builder.getInt64Ty(), builder.CreateStructGEP(header, start, 0U));
    return builder.CreateICmpEQ(count, builder.getInt64(1), "str.unique");
  }

  /// `text += c` for the one-byte string of \p byte, where `text`'s place holds the only reference
  /// (see `__lesma_rt_str_append_in_place`). A string that has a buffer with room for it gets the
  /// byte without a call.
  auto emitStrAppendByte(llvm::Value* text, Type* strType, llvm::Value* byte) -> llvm::Value* {
    auto* const ptr = builder.getPtrTy();
    auto* const i64 = builder.getInt64Ty();
    auto append = [&]() -> llvm::Value* {
      return builder.CreateICmpNE(
          builder.CreateCall(
              layout.runtimeFunc("__lesma_rt_str_append_in_place", builder.getInt32Ty(), {ptr, ptr}),
              {text, layout.emitStrOfByte(byte, strType)}),
          builder.getInt32(0), "str.appended");
    };
    if (targetIsWasm()) {
      return append();
    }
    Type* const cls = TypeUtils::classPointeeOrSelf(strType);
    auto* const object = layout.getNominalStructType(cls);
    unsigned const first = cls->isClassWithoutVtableSlot() ? 0U : 1U;
    auto* const header = layout.getArcHeaderType();
    llvm::Function* const parent = builder.GetInsertBlock()->getParent();
    auto block = [&](const char* name) {
      return llvm::BasicBlock::Create(builder.getContext(), name, parent);
    };
    auto* const ownsBuffer = block("str.owns.buffer");
    auto* const hasRoom = block("str.has.room");
    auto* const call = block("str.append.call");
    auto* const done = block("str.append.done");

    llvm::Value* const start = builder.CreateInBoundsGEP(
        builder.getInt8Ty(), text,
        builder.getInt64(-static_cast<std::int64_t>(layout.typeAllocSize(header))));
    llvm::Value* const destroy =
        builder.CreateLoad(ptr, builder.CreateStructGEP(header, start, 1U));
    llvm::Value* const grows = builder.CreateICmpEQ(
        destroy,
        layout.runtimeFunc("__lesma_rt_str_destroy_ext", builder.getVoidTy(), {ptr}).getCallee());
    layout.emitLikelyBranch(builder.CreateAnd(emitStrIsUnique(text), grows), ownsBuffer, call);

    builder.SetInsertPoint(ownsBuffer);
    llvm::Value* const lengthAt = builder.CreateStructGEP(object, text, first + 1U);
    llvm::Value* const length = builder.CreateLoad(i64, lengthAt);
    llvm::Value* const longer = builder.CreateAdd(length, builder.getInt64(1), "", true, true);
    // The capacity is where the object's own bytes were: behind it.
    llvm::Value* const capacity =
        builder.CreateLoad(i64, builder.CreateConstInBoundsGEP1_64(object, text, 1U));
    layout.emitLikelyBranch(builder.CreateICmpULT(longer, capacity), hasRoom, call);

    builder.SetInsertPoint(hasRoom);
    llvm::Value* const storage =
        builder.CreateLoad(ptr, builder.CreateStructGEP(object, text, first));
    builder.CreateStore(builder.CreateTrunc(byte, builder.getInt8Ty()),
                        builder.CreateInBoundsGEP(builder.getInt8Ty(), storage, length));
    builder.CreateStore(builder.getInt8(0),
                        builder.CreateInBoundsGEP(builder.getInt8Ty(), storage, longer));
    builder.CreateStore(longer, lengthAt);
    builder.CreateBr(done);

    builder.SetInsertPoint(call);
    llvm::Value* const appended = append();
    auto* const called = builder.GetInsertBlock();
    builder.CreateBr(done);

    builder.SetInsertPoint(done);
    auto* const result = builder.CreatePHI(builder.getInt1Ty(), 2U, "str.appended");
    result->addIncoming(builder.getTrue(), hasRoom);
    result->addIncoming(appended, called);
    return result;
  }

  /// `text == "literal"`: the lengths, then the bytes, which LLVM compares a word at a time.
  auto emitStrEqualsBytes(llvm::Value* text, Type* strType, llvm::Value* bytes,
                          std::uint64_t length) -> llvm::Value* {
    Type* const cls = TypeUtils::classPointeeOrSelf(strType);
    auto* const object = layout.getNominalStructType(cls);
    unsigned const first = cls->isClassWithoutVtableSlot() ? 0U : 1U;
    llvm::Value* const textLength =
        builder.CreateLoad(builder.getInt64Ty(), builder.CreateStructGEP(object, text, first + 1U));
    llvm::Value* const sameLength =
        builder.CreateICmpEQ(textLength, builder.getInt64(length), "str.same.length");
    if (length == 0U) {
      return sameLength;
    }
    llvm::BasicBlock* const start = builder.GetInsertBlock();
    llvm::Function* const parent = start->getParent();
    auto* const compare = llvm::BasicBlock::Create(builder.getContext(), "str.compare", parent);
    auto* const done = llvm::BasicBlock::Create(builder.getContext(), "str.compared", parent);
    builder.CreateCondBr(sameLength, compare, done);
    builder.SetInsertPoint(compare);
    llvm::Value* const storage =
        builder.CreateLoad(builder.getPtrTy(), builder.CreateStructGEP(object, text, first));
    llvm::Value* sameBytes = nullptr;
    if (length == 1U) {
      sameBytes = builder.CreateICmpEQ(builder.CreateLoad(builder.getInt8Ty(), storage),
                                       builder.CreateLoad(builder.getInt8Ty(), bytes));
    } else {
      sameBytes = builder.CreateICmpEQ(
          builder.CreateCall(
              layout.runtimeFunc("memcmp", builder.getInt32Ty(),
                                 {builder.getPtrTy(), builder.getPtrTy(), builder.getInt64Ty()}),
              {storage, bytes, builder.getInt64(length)}),
          builder.getInt32(0));
    }
    builder.CreateBr(done);
    builder.SetInsertPoint(done);
    auto* const equal = builder.CreatePHI(builder.getInt1Ty(), 2U, "str.equal");
    equal->addIncoming(builder.getFalse(), start);
    equal->addIncoming(sameBytes, compare);
    return equal;
  }

  /// Whether \p byte is of the class \p which, as `str.isDigit` and the like ask of each byte.
  auto emitByteIs(llvm::Value* byte, ByteClass which) -> llvm::Value* {
    auto within = [&](llvm::Value* value, char low, char high) {
      auto* const type = value->getType();
      return builder.CreateICmpULE(
          builder.CreateSub(value, llvm::ConstantInt::get(type, static_cast<unsigned char>(low))),
          llvm::ConstantInt::get(type, static_cast<std::uint64_t>(high - low)));
    };
    auto isLetter = [&] {
      return within(builder.CreateOr(byte, llvm::ConstantInt::get(byte->getType(), 0x20U)), 'a',
                    'z');
    };
    switch (which) {
    case ByteClass::Digit:
      return within(byte, '0', '9');
    case ByteClass::Alpha:
      return isLetter();
    case ByteClass::Alnum:
      return builder.CreateOr(isLetter(), within(byte, '0', '9'));
    case ByteClass::Space:
      return builder.CreateOr(
          within(byte, '\t', '\r'),
          builder.CreateICmpEQ(byte, llvm::ConstantInt::get(byte->getType(), ' ')));
    }
    llvm_unreachable("unknown byte class");
  }

  /// The text of a number, a bool or a C string as a new \p strType, as interpolation writes it.
  auto emitText(llvm::Value* value, Type* type, Type* strType, llvm::SMRange span,
                std::string_view prefix = {}) -> llvm::Value* {
    llvm::Type* const ptr = builder.getPtrTy();
    llvm::Type* const i64 = builder.getInt64Ty();
    llvm::Value* const destroy = layout.runtimeStrDestroyArg(strType);
    auto built = [&](llvm::Value* made) {
      layout.emitArcDebugCount(builder.getInt64(1));
      return made;
    };
    auto newStr = [&](llvm::Value* bytes, llvm::Value* length) -> llvm::Value* {
      if (targetIsWasm()) {
        return builder.CreateCall(layout.getOrCreateStrLiteralFn(strType), {bytes, length});
      }
      return built(builder.CreateCall(
          layout.runtimeFunc("__lesma_rt_str_new", ptr, {ptr, i64, ptr}), {bytes, length, destroy}));
    };
    auto lengthOf = [&](llvm::Value* text) {
      return builder.CreateCall(layout.runtimeFunc("strlen", i64, {ptr}), {text});
    };
    if (!prefix.empty() && type->is(BaseType::TY_INT)) {
      llvm::Value* const i64Val = builder.CreateIntCast(value, i64, type->isSigned());
      if (targetIsWasm()) {
        auto* buf = layout.entryAlloca(llvm::ArrayType::get(builder.getInt8Ty(), prefix.size() + 32U));
        auto snprintfFn = layout.runtimeFunc("snprintf", builder.getInt32Ty(), {ptr, i64, ptr}, true);
        // The prefix is copied by its length: a literal may hold 0 bytes.
        llvm::Value* const after =
            builder.CreateInBoundsGEP(builder.getInt8Ty(), buf, builder.getInt64(prefix.size()));
        builder.CreateMemCpy(buf, llvm::MaybeAlign(1U), builder.CreateGlobalString(prefix),
                             llvm::MaybeAlign(1U), builder.getInt64(prefix.size()));
        builder.CreateCall(snprintfFn,
                           {after, builder.getInt64(32), builder.CreateGlobalString("%lld"), i64Val});
        return newStr(buf, builder.CreateAdd(builder.getInt64(prefix.size()), lengthOf(after)));
      }
      return built(builder.CreateCall(
          layout.runtimeFunc("__lesma_rt_str_lit_i64", ptr, {ptr, i64, i64, ptr}),
          {builder.CreateGlobalString(prefix), builder.getInt64(prefix.size()), i64Val, destroy}));
    }
    if (type->is(BaseType::TY_INT) && !type->isSigned() && type->getIntWidth() == 64U) {
      if (targetIsWasm()) {
        auto* digits = layout.entryAlloca(llvm::ArrayType::get(builder.getInt8Ty(), 32));
        auto snprintfFn = layout.runtimeFunc("snprintf", builder.getInt32Ty(), {ptr, i64, ptr}, true);
        builder.CreateCall(snprintfFn, {digits, builder.getInt64(32),
                                        builder.CreateGlobalString("%llu"), value});
        return newStr(digits, lengthOf(digits));
      }
      return built(builder.CreateCall(
          layout.runtimeFunc("__lesma_rt_str_from_u64", ptr, {i64, ptr}), {value, destroy}));
    }
    if (type->is(BaseType::TY_INT)) {
      llvm::Value* const i64Val = builder.CreateIntCast(value, i64, type->isSigned());
      if (targetIsWasm()) {
        auto* digits = layout.entryAlloca(llvm::ArrayType::get(builder.getInt8Ty(), 32));
        auto snprintfFn = layout.runtimeFunc("snprintf", builder.getInt32Ty(), {ptr, i64, ptr}, true);
        builder.CreateCall(snprintfFn, {digits, builder.getInt64(32),
                                        builder.CreateGlobalString("%lld"), i64Val});
        return newStr(digits, lengthOf(digits));
      }
      return built(builder.CreateCall(
          layout.runtimeFunc("__lesma_rt_str_from_i64", ptr, {i64, ptr}), {i64Val, destroy}));
    }
    if (type->is(BaseType::TY_BOOL)) {
      return newStr(builder.CreateSelect(value, builder.CreateGlobalString("true"),
                                         builder.CreateGlobalString("false")),
                    builder.CreateSelect(value, builder.getInt64(4), builder.getInt64(5)));
    }
    if (type->isFloatingPoint()) {
      auto* buffer = layout.entryAlloca(llvm::ArrayType::get(builder.getInt8Ty(), 64));
      if (type->is(BaseType::TY_FLOAT32)) {
        // The shortest digits that read back as this float32, which are fewer than its double's.
        builder.CreateCall(layout.runtimeFunc("__lesma_rt_float32_text", builder.getVoidTy(),
                                              {ptr, builder.getDoubleTy()}),
                           {buffer, builder.CreateFPExt(value, builder.getDoubleTy())});
        return newStr(buffer, lengthOf(buffer));
      }
      return newStr(buffer, builder.CreateCall(layout.runtimeFunc("__lesma_rt_float_text_len", i64,
                                                                  {ptr, builder.getDoubleTy()}),
                                               {buffer, value}));
    }
    if (type->is(BaseType::TY_STRING)) {
      return newStr(value, lengthOf(value));
    }
    notImplemented(span, "the text of a " + type->toString());
  }
};

} // namespace

auto emitProgram(const ir::Program& program, llvm::LLVMContext& ctx,
                 const llvm::DataLayout& dataLayout, const llvm::Triple& triple,
                 const EmitOptions& options) -> std::unique_ptr<llvm::Module> {
  return ProgramEmitter(program, ctx, dataLayout, triple, options).emit();
}

} // namespace lesma::backend
