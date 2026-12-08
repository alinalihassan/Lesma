#include <algorithm>
#include <array>
#include <cstddef>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <llvm/ADT/STLExtras.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/CFG.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DIBuilder.h>
#include <llvm/IR/DebugLoc.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalValue.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Value.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/SourceMgr.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Target/TargetMachine.h>

#include "Codegen.h"
#include <nameof.hpp>

#include "liblesma/AST/AST.h"
#include "liblesma/Backend/CodegenError.h"
#include "liblesma/Backend/MangleUtils.h"
#include "liblesma/Common/OperatorUtils.h"
#include "liblesma/Common/Stdlib.h"
#include "liblesma/Common/Utils.h"
#include "liblesma/Frontend/Parser.h"
#include "liblesma/Symbol/Type.h"
#include "liblesma/Symbol/TypeUtils.h"
#include "liblesma/Symbol/Value.h"
#include "liblesma/Token/TokenType.h"
#include "liblesma/Typecheck/Typechecker.h"

using namespace lesma;

Codegen::Codegen(std::unique_ptr<Parser> parser, std::shared_ptr<SourceMgr> srcMgr,
                 const std::string& filename, std::vector<std::string> imports, bool jit, bool main,
                 std::string alias, CodegenProgramState* program,
                 std::unique_ptr<SymbolTable> preScope,
                 std::vector<std::unique_ptr<lesma::Type>> preTypeCache,
                 std::unordered_map<lesma::Type*, std::unordered_map<std::string, lesma::Type*>>
                     preSpecializedClassTypeEnvs,
                 std::unordered_map<lesma::Type*, lesma::Type*> preSpecializedClassTemplateOf,
                 std::unordered_map<std::string, lesma::Type*> preSpecializedClassTypesByKey,
                 std::unordered_map<std::string, std::shared_ptr<ImportedModuleAnalysis>>
                     preImportedModuleAnalyses,
                 Timer* performanceTimer, bool emitDebug, bool emitArcDebugArg,
                 bool emitArcTraceArg, BuildProfile profileArg) {
  initializeLlvmTargets();

  if (program == nullptr) {
    ownedProgramState = std::make_unique<CodegenProgramState>(std::move(imports));
    program = ownedProgramState.get();
  }
  programState = program;
  theContext = &program->context;
  pendingModuleInits = &program->pendingModuleInits;
  pendingModuleFinis = &program->pendingModuleFinis;
  importedModules = &program->importedModules;
  importedScopes = &program->importedScopes;
  importedSpecializationStates = &program->importedSpecializationStates;
  sharedStructTypes = &program->structTypes;
  if (program->targetMachine == nullptr) {
    program->targetMachine = initializeTargetMachine();
  }
  targetMachine = program->targetMachine.get();
  theModule = initializeModule();
  // LLJIT is initialized lazily inside prepareJit() so compiles, AOT builds, and benchmarks that
  // never execute JIT code pay zero JIT setup cost.
  theJit = program->jit.get();

  builder = std::make_unique<IRBuilder<>>(theModule->getContext());
  this->parser = std::move(parser);
  sourceManager = std::move(srcMgr);
  this->performanceTimer = performanceTimer;
  if (preScope == nullptr) {
    throw CodegenError({}, "Codegen requires a precomputed typecheck scope");
  }
  rootScope = std::move(preScope);
  scope = rootScope.get();
  for (auto& t : preTypeCache) {
    typeCache.push_back(std::move(t));
  }
  specializedClassTypeEnvs.merge(std::move(preSpecializedClassTypeEnvs));
  specializedClassTemplateOf.merge(std::move(preSpecializedClassTemplateOf));
  specializedClassTypesByKey.merge(std::move(preSpecializedClassTypesByKey));
  importedModuleAnalyses.merge(std::move(preImportedModuleAnalyses));

  this->alias = std::move(alias);
  this->filename = filename;
  isMain = main;
  isJit = jit;

  emitDebugInfo = emitDebug;
  if (ownedProgramState != nullptr) {
    // The stdlib's objects are built with the compiler for both profiles; a release program
    // inlines small stdlib functions from the optimized IR shipped with them.
    ownedProgramState->programProfile = profileArg;
    // They are built without debug info or ARC diagnostics (whose live-object counter is per
    // module, so the stdlib's allocations would go uncounted in a separately compiled stdlib).
    if (!emitDebug && !emitArcDebugArg && !emitArcTraceArg) {
      ownedProgramState->stdlibObjectDir = prebuiltStdlibObjectDir();
    }
  }
  emitArcDebug = emitArcDebugArg || emitArcTraceArg;
  emitArcTrace = emitArcTraceArg;
  profile = profileArg;
  targetMachine->setOptLevel(codegenOptLevelFor(profile, emitArcDebug));
  initializeDebugMetadata();
  topLevelFunc = initializeTopLevel();
  // base.les is loaded at the start of run() so we don't load it during
  // constructor re-entrancy when creating Codegens for imported modules.
}

auto Codegen::findScopeSymbol(const std::string& name, bool skipImports) -> Value* {
  for (Value* symbol : scope->allSymbolsNamed(name)) {
    // A module scope also names what its imports export (the prelude's `list.len` makes a
    // `len` import symbol): `let len = 3` declares a variable, not that. Nor is a method
    // (`Shape.area`) what a bare name declares.
    if (SymbolTable::isReachableByBareName(symbol) &&
        (!skipImports || symbol->getType() == nullptr ||
         !symbol->getType()->is(BaseType::TY_IMPORT))) {
      return symbol;
    }
  }
  return nullptr;
}

auto Codegen::beginFunctionBody(lesma::Value* value, llvm::Function* f) -> void {
  currentFunction = value;
  deferStack.emplace_back();
  pushDeferBaseline();
  pushArcOwnedSlotFrame();
  builder->SetInsertPoint(createBlock("entry", f));
}

auto Codegen::endFunctionBody(llvm::BasicBlock* resumeBlock) -> void {
  deferStack.pop_back();
  deferBaselineStack.pop();
  popArcOwnedSlotFrame(false);
  builder->SetInsertPoint(resumeBlock);
  // Clear stale DILocation so the code resumed does not inherit the function's DISubprogram.
  builder->SetCurrentDebugLocation(llvm::DebugLoc());
}

auto Codegen::bindFunctionParameters(llvm::Function* f, lesma::Value* value, llvm::SMRange declSpan,
                                     const std::vector<Parameter*>& params, unsigned firstParamArg,
                                     bool retypeExisting, unsigned leadingArgs) -> void {
  llvm::DIFile* declFile = moduleDiFile;
  unsigned declLine = 1U;
  if (emitDebugInfo && declSpan.isValid() && declSpan.Start.isValid()) {
    unsigned const bid = sourceManager->FindBufferContainingLoc(declSpan.Start);
    if (bid != 0U) {
      declFile = getOrCreateDiFileForBuffer(bid);
    }
    declLine = sourceManager->getLineAndColumn(declSpan.Start).first;
  }
  unsigned argNo = 0U;
  for (Field* field : value->getType()->getFields()) {
    llvm::Argument* param = f->getArg(leadingArgs + argNo++);
    std::string paramName = field->name;
    if (field->name != "self" && argNo - 1U >= firstParamArg &&
        argNo - 1U - firstParamArg < params.size()) {
      paramName = params[argNo - 1U - firstParamArg]->name;
    }
    param->setName(paramName);

    Value* existingParam = findScopeSymbol(paramName, false);
    // A function argument arrives as a pointer to its closure pair: that is the parameter's
    // storage. A specialization's `T` parameter bound to a function type too.
    if (field->type != nullptr && field->type->is(BaseType::TY_FUNCTION) &&
        existingParam != nullptr &&
        (existingParam->getStoresFuncValuePair() ||
         (retypeExisting && param->getType()->isPointerTy()))) {
      existingParam->setStoresFuncValuePair(true);
      if (retypeExisting) {
        existingParam->setType(field->type);
      }
      existingParam->setLlvmValue(param);
      existingParam->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
      emitParameterDebugDeclare(f, param, paramName, argNo, declFile, declLine, param->getType(),
                                nullptr);
      if (coroutine.has_value()) {
        ownCoroutineParameter(f, existingParam);
      }
      continue;
    }

    llvm::Value* ptr = builder->CreateAlloca(param->getType(), nullptr, param->getName() + "_ptr");
    llvm::Instruction* storeParam = builder->CreateStore(param, ptr);
    emitParameterDebugDeclare(f, ptr, paramName, argNo, declFile, declLine, param->getType(),
                              storeParam);
    Value* paramSymbol = existingParam;
    if (existingParam != nullptr && existingParam->getLlvmValue() == nullptr) {
      if (retypeExisting) {
        existingParam->setType(field->type);
      }
      existingParam->setLlvmValue(ptr);
      existingParam->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
    } else {
      auto symbol = std::make_unique<Value>(field->name, field->type, ptr);
      symbol->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
      paramSymbol = symbol.get();
      scope->insertSymbol(std::move(symbol));
    }
    if (coroutine.has_value()) {
      ownCoroutineParameter(f, paramSymbol);
    }
  }
}

auto Codegen::emitLambdaBody(std::unique_ptr<lesma::Value>& result, const LambdaExpr* node,
                             lesma::Type* retType, const char* noValueMessage) -> void {
  if (node->isExpressionBody()) {
    size_t const temporaries = statementTemporaryMark();
    result = node->getExpressionBody()->accept(*this);
    // As `return` converts: `func(e: str) -> JsonValue => e` returns the union, not the `str`.
    if (result != nullptr && result->getType() != nullptr && retType != nullptr &&
        !result->getType()->isEqual(retType) &&
        (retType->isOneOf({BaseType::TY_UNION, BaseType::TY_TRAIT_EXISTENTIAL}) ||
         (retType->isOneOf({BaseType::TY_INT, BaseType::TY_FLOAT, BaseType::TY_FLOAT32}) &&
          result->getType()->isOneOf(
              {BaseType::TY_INT, BaseType::TY_FLOAT, BaseType::TY_FLOAT32})))) {
      result = cast(result, node->getSpan(), result.get(), retType);
    }
    llvm::Value* rv = result != nullptr ? result->getLlvmValue() : nullptr;
    finishReturnTemporaries(temporaries, retType);
    flushDeferredFramesForReturn();
    if (retType != nullptr && retType->is(BaseType::TY_VOID)) {
      emitReleaseCurrentArcOwnedSlots();
      builder->CreateRetVoid();
      return;
    }
    if (rv == nullptr) {
      throw CodegenError(node->getSpan(), "{}", noValueMessage);
    }
    if (!result->getArcOwnedValue() && TypeUtils::containsArcManagedValue(retType)) {
      emitRetainLoadedValue(retType, rv, result->getStoresFuncValuePair());
    }
    emitReleaseCurrentArcOwnedSlots();
    builder->CreateRet(rv);
  } else if (node->getBlockBody() != nullptr) {
    result = node->getBlockBody()->accept(*this);
    if (!builder->GetInsertBlock()->hasTerminator()) {
      if (retType == nullptr || !retType->is(BaseType::TY_VOID)) {
        throw CodegenError(node->getSpan(), "Non-void lambda may reach end without returning");
      }
      flushDeferredFramesForReturn();
      emitReleaseCurrentArcOwnedSlots();
      builder->CreateRetVoid();
    }
  }
}

auto Codegen::defineFunction(std::unique_ptr<lesma::Value>& result, lesma::Value* value,
                             const FuncDecl* node) -> void {
  bool const isMethod = value->getDeclarationKind() == ValueDeclarationKind::METHOD;
  auto const fieldsForParams = value->getType()->getFields();
  bool const usesImplicitSelfParam = isMethod && !value->isStaticMethod() &&
                                     !fieldsForParams.empty() &&
                                     fieldsForParams.front()->name == "self";
  SymbolTable* savedScope = scope;
  SymbolTable* templateBodyScope = value->getBodyScope();
  auto savedGenerics = currentGenericTypes;
  scope = templateBodyScope;
  // Names in a specialized body that the cloned scopes do not resolve are looked up where the
  // template was declared (see specializationHomeScopes).
  bool const specialized = specializationEnvs.contains(value);
  specializationHomeScopes.push_back(
      specialized && templateBodyScope != nullptr ? templateBodyScope->getParent() : nullptr);
  struct HomeScopeGuard {
    std::vector<SymbolTable*>& stack;
    ~HomeScopeGuard() { stack.pop_back(); }
  } const homeScopeGuard{specializationHomeScopes};
  if (scope != nullptr && specialized) {
    currentGenericTypes = specializationEnvs.at(value);
    std::unordered_map<SymbolTable*, SymbolTable*> clonedScopeMap;
    auto clonedRoot = templateBodyScope->cloneSubtreeForCodegen(savedScope, clonedScopeMap);
    clonedRoot->remapValueBodyScopesForCodegenClone(clonedScopeMap);
    scope = savedScope->attachClonedChild(std::move(clonedRoot));
    codegenTemplateBodyScopeRemap = std::move(clonedScopeMap);
    for (const auto& [genericName, genericType] : currentGenericTypes) {
      if (genericType == nullptr || findScopeSymbol(genericName, false) != nullptr) {
        continue;
      }
      auto typeSymbol = std::make_unique<Value>(genericName, genericType);
      typeSymbol->setCategory(ValueCategory::TYPE_SYMBOL);
      typeSymbol->setDeclarationKind(ValueDeclarationKind::TYPE_PARAMETER);
      scope->insertSymbol(std::move(typeSymbol));
    }
  }
  if (scope == nullptr) {
    scope = savedScope->createChildBlock();
  }
  std::optional<CoroutineState> enclosingCoroutine = std::move(coroutine);
  coroutine.reset();
  if (node->isCoroutine()) {
    coroutine.emplace();
  }
  llvm::scope_exit restoreCoroutine(
      [this, &enclosingCoroutine] { coroutine = std::move(enclosingCoroutine); });
  if (value->getLlvmValue() == nullptr) {
    throw CodegenError(node->getSpan(), "Function {} is declared but has no LLVM body",
                       node->getName());
  }
  auto* f = llvm::cast<Function>(value->getLlvmValue());
  // `@inline` / `@noinline`
  if (const auto& attributes = node->getAttributes(); attributes != nullptr) {
    if (attributes->inlineHint == InlineHint::ALWAYS) {
      f->addFnAttr(llvm::Attribute::AlwaysInline);
    } else if (attributes->inlineHint == InlineHint::NEVER) {
      f->addFnAttr(llvm::Attribute::NoInline);
    }
  }
  beginFunctionBody(value, f);
  setDebugLoc(node->getBody()->getSpan());
  bindFunctionParameters(f, value, node->getSpan(), node->getParameters(),
                         usesImplicitSelfParam ? 1U : 0U, true);

  // Vtable pointer is set at the allocation site (`ClassName(...)` / malloc) for the concrete
  // class. Do not re-emit here: a base `super.new()` would otherwise overwrite a derived
  // object's vtable and break dynamic dispatch (traits / overrides).

  if (usesImplicitSelfParam && node->getName() == "new") {
    emitExplicitConstructorFieldDefaults(result, value, node);
  }
  result = node->getBody()->accept(*this);

  // Falling off the end of the body: run the defers there too (an earlier `return` elsewhere in the
  // body ran them only on its own path).
  if (llvm::BasicBlock* cur = builder->GetInsertBlock(); cur != nullptr && !cur->hasTerminator()) {
    lesma::Type* rt = value->getType()->getReturnType();
    bool const reachable = cur == &f->getEntryBlock() || !llvm::pred_empty(cur);
    if (rt != nullptr && rt->is(BaseType::TY_VOID)) {
      if (reachable) {
        flushDeferredFramesForReturn();
      }
      if (!builder->GetInsertBlock()->hasTerminator()) {
        emitReleaseCurrentArcOwnedSlots();
        builder->CreateRetVoid();
      }
    } else if (cur->empty() || !reachable) {
      builder->CreateUnreachable();
    }
  }

  finishCoroutine();

  // Terminate every block: dead code after every path returned or broke out is unreachable, a
  // void function returns implicitly.
  for (BasicBlock& bb : *f) {
    if (bb.hasTerminator()) {
      continue;
    }
    builder->SetInsertPoint(&bb);
    if (&bb != &f->getEntryBlock() && llvm::pred_empty(&bb)) {
      builder->CreateUnreachable();
    } else if (value->getType()->getReturnType()->is(BaseType::TY_VOID)) {
      emitReleaseCurrentArcOwnedSlots();
      builder->CreateRetVoid();
    } else {
      throw CodegenError(node->getSpan(), "Function {} does not always return a result",
                         node->getName());
    }
  }

  isReturn = false;
  verifyFunctionOrThrow(*f, node->getSpan(), "Invalid function " + node->getName());
  codegenTemplateBodyScopeRemap.clear();
  scope = savedScope;
  currentGenericTypes = std::move(savedGenerics);
  currentFunction = nullptr;
  endFunctionBody(&topLevelFunc->back());
}

auto Codegen::remapCodegenTemplateBodyScope(SymbolTable* t) const -> SymbolTable* {
  if (auto it = codegenTemplateBodyScopeRemap.find(t); it != codegenTemplateBodyScopeRemap.end()) {
    return it->second;
  }
  return t;
}

auto Codegen::defineLambdaFunction(std::unique_ptr<lesma::Value>& result, lesma::Value* value,
                                   const LambdaExpr* node) -> void {
  SymbolTable* savedScope = scope;
  auto savedRemap = std::move(codegenTemplateBodyScopeRemap);
  codegenTemplateBodyScopeRemap.clear();
  llvm::scope_exit restoreRemap(
      [this, &savedRemap] { codegenTemplateBodyScopeRemap = std::move(savedRemap); });
  if (SymbolTable* templateBody = savedRemap.contains(value->getBodyScope())
                                      ? savedRemap.at(value->getBodyScope())
                                      : value->getBodyScope();
      templateBody != nullptr) {
    // Every specialization binds the body's names (parameters, locals, captures) to its own
    // storage: it gets its own copy of the template's scopes, as a generic function does.
    SymbolTable* home =
        templateBody->getParent() != nullptr ? templateBody->getParent() : savedScope;
    std::unordered_map<SymbolTable*, SymbolTable*> clonedScopeMap;
    auto clonedRoot = templateBody->cloneSubtreeForCodegen(home, clonedScopeMap);
    clonedRoot->remapValueBodyScopesForCodegenClone(clonedScopeMap);
    scope = home->attachClonedChild(std::move(clonedRoot));
    codegenTemplateBodyScopeRemap = std::move(clonedScopeMap);
  } else {
    scope = savedScope->createChildBlock();
  }
  // A lambda inside an async function is an ordinary function.
  std::optional<CoroutineState> enclosingCoroutine = std::move(coroutine);
  coroutine.reset();
  llvm::scope_exit restoreCoroutine(
      [this, &enclosingCoroutine] { coroutine = std::move(enclosingCoroutine); });
  if (value->getLlvmValue() == nullptr) {
    throw CodegenError(node->getSpan(), "Lambda specialization has no LLVM function");
  }
  auto* f = llvm::cast<Function>(value->getLlvmValue());
  beginFunctionBody(value, f);
  setDebugLoc(node->isExpressionBody() ? node->getExpressionBody()->getSpan()
                                       : node->getBlockBody()->getSpan());
  auto captures = specializedLambdaCaptures.find(value);
  bool const takesEnvironment = captures != specializedLambdaCaptures.end();
  if (takesEnvironment) {
    bindLambdaCaptureShadows(f, scope, captures->second, true, node->getSpan());
  }
  bindFunctionParameters(f, value, node->getSpan(), node->getParameters(), 0U, true,
                         takesEnvironment ? 1U : 0U);
  bindLambdaSelfName(node, scope, f, value->getType(), takesEnvironment);
  emitLambdaBody(result, node, value->getType()->getReturnType(),
                 "Lambda body did not produce a value");

  for (BasicBlock& bb : *f) {
    if (bb.hasTerminator()) {
      continue;
    }
    if (!value->getType()->getReturnType()->is(BaseType::TY_VOID)) {
      throw CodegenError(node->getSpan(), "Lambda does not always return a result");
    }
    builder->SetInsertPoint(&bb);
    emitReleaseCurrentArcOwnedSlots();
    builder->CreateRetVoid();
  }

  isReturn = false;
  verifyFunctionOrThrow(*f, node->getSpan(), "Invalid specialized lambda");
  scope = savedScope;
  currentFunction = nullptr;
  endFunctionBody(&topLevelFunc->back());
}

auto Codegen::getFuncValuePairLlvmType() -> llvm::StructType* {
  if (funcValuePairLlvmType == nullptr) {
    funcValuePairLlvmType = getOrCreateSharedStruct(
        "lesma.funcval",
        std::array<llvm::Type*, 3>{builder->getPtrTy(), builder->getPtrTy(), builder->getInt1Ty()});
  }
  return funcValuePairLlvmType;
}

auto Codegen::visit(const Statement* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  lesma::print("Visited a blank statement\n{}", node->toString(sourceManager.get(), "", true));
  return result;
}

auto Codegen::visit(const Expression* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  lesma::print("Visited a blank expression\n{}", node->toString(sourceManager.get(), "", true));
  return result;
}

auto Codegen::visit(const Compound* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  setDebugLoc(node->getSpan());
  size_t const rebindingDepth = blockRebindings.size();
  bool const loopBody = node == loopBodyStarting;
  loopBodyStarting = nullptr;
  std::vector<Statement*> const children = node->getChildren();
  // Top-level declarations a statement above them uses, emitted ahead of that statement.
  std::unordered_set<const Statement*> declaredEarly;
  for (size_t i = 0; i < children.size(); ++i) {
    Statement* elem = children[i];
    if (declaredEarly.contains(elem)) {
      continue;
    }
    if (elem != nullptr && elem->getUsesLaterDeclarations()) {
      for (size_t j = i + 1; j < children.size(); ++j) {
        if (isHoistableTopLevelDeclaration(children[j]) &&
            declaredEarly.insert(children[j]).second) {
          result = children[j]->accept(*this);
        }
      }
      setDebugLoc(elem->getSpan());
    }
    size_t const temporaries = statementTemporaryMark();
    result = elem->accept(*this);
    finishStatementTemporaries(temporaries, elem);
  }
  if (loopBody && builder->GetInsertBlock() != nullptr &&
      !builder->GetInsertBlock()->hasTerminator()) {
    // The end of a pass: the loop's defers run here, where the loop variable and the body's own
    // names still mean this pass's.
    finishLoopDeferFrameIfAny();
  }
  // Names this block re-declared mean the outer declaration again after it.
  while (blockRebindings.size() > rebindingDepth) {
    BlockRebinding const& rebinding = blockRebindings.back();
    rebinding.symbol->setLlvmValue(rebinding.storage);
    rebinding.symbol->setType(rebinding.type);
    rebinding.symbol->setMutable(rebinding.isMutable);
    rebinding.symbol->setStoredInBox(rebinding.storedInBox);
    rebinding.symbol->setStoresFuncValuePair(rebinding.storesPair);
    rebinding.symbol->setClosureCalleeUsesEnvParameter(rebinding.closureUsesEnvParameter);
    blockRebindings.pop_back();
  }
  return result;
}

auto Codegen::isHoistableTopLevelDeclaration(const Statement* stmt) -> bool {
  return llvm::isa_and_present<FuncDecl, ExternFuncDecl, Class, Enum>(stmt);
}

auto Codegen::typeContainsUnboundGenericImpl(lesma::Type* type,
                                             std::unordered_set<lesma::Type*>& active) -> bool {
  if (type == nullptr) {
    return false;
  }
  auto anyField = [&](const std::vector<Field*>& fields) -> bool {
    return llvm::any_of(fields,
                        [&](Field* f) { return typeContainsUnboundGenericImpl(f->type, active); });
  };
  if (type->is(BaseType::TY_GENERIC)) {
    return true;
  }
  if (type->isOneOf({BaseType::TY_PTR, BaseType::TY_ARRAY})) {
    return typeContainsUnboundGenericImpl(type->getElementType(), active);
  }
  if (type->is(BaseType::TY_CLASS)) {
    if (!active.insert(type).second) {
      return false;
    }
    bool const any = anyField(type->getFields()) || anyField(type->getStaticFields());
    active.erase(type);
    return any;
  }
  if (type->is(BaseType::TY_FUNCTION)) {
    return anyField(type->getFields()) ||
           typeContainsUnboundGenericImpl(type->getReturnType(), active);
  }
  if (type->is(BaseType::TY_TUPLE)) {
    return anyField(type->getFields());
  }
  if (type->is(BaseType::TY_UNION)) {
    return llvm::any_of(type->getUnionMembers(),
                        [&](lesma::Type* m) { return typeContainsUnboundGenericImpl(m, active); });
  }
  return false;
}

auto Codegen::classDerivesFrom(lesma::Type* sub, lesma::Type* base) -> bool {
  for (lesma::Type* t = sub; t != nullptr; t = t->getClassSuperclass()) {
    if (t->isEqual(base)) {
      return true;
    }
  }
  return false;
}

auto Codegen::typeContainsUnboundGeneric(lesma::Type* type) -> bool {
  std::unordered_set<lesma::Type*> active;
  return typeContainsUnboundGenericImpl(type, active);
}

auto Codegen::pointeeOrSelf(lesma::Type* t) -> lesma::Type* {
  return t != nullptr && t->is(BaseType::TY_PTR) && t->getElementType() != nullptr
             ? t->getElementType()
             : t;
}

auto Codegen::isLesmaPtrToClass(lesma::Type* t) -> bool {
  return t != nullptr && t->is(BaseType::TY_PTR) && t->getElementType() != nullptr &&
         t->getElementType()->is(BaseType::TY_CLASS);
}

auto Codegen::llvmStorageTypeForVarSlot(lesma::Type* storedType, lesma::Value* existing)
    -> llvm::Type* {
  if (existing != nullptr && storedType->is(BaseType::TY_FUNCTION) &&
      existing->getStoresFuncValuePair()) {
    return getFuncValuePairLlvmType();
  }
  return storedType->is(BaseType::TY_CLASS) || isLesmaPtrToClass(storedType)
             ? builder->getPtrTy()
             : getValueLlvmType(storedType);
}

auto Codegen::castForStore(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                           lesma::Value* value, lesma::Type* storedType, bool& ownsValue)
    -> llvm::Value* {
  ownsValue = value->getArcOwnedValue();
  bool const ptrToClass = isLesmaPtrToClass(storedType);
  if (ptrToClass && value->getType() != nullptr && value->getType()->is(BaseType::TY_PTR)) {
    return value->getLlvmValue();
  }
  auto castVal = cast(result, span, value, ptrToClass ? storedType->getElementType() : storedType);
  ownsValue = castVal->getArcOwnedValue();
  return castVal->getLlvmValue();
}

auto Codegen::emitStoreRetainedByStorage(llvm::Value* storedValue, llvm::Value* destPtr,
                                         lesma::Type* storedType) -> llvm::Instruction* {
  llvm::Function* retainFn = getOrCreateArcStorageRetainFunction(storedType);
  if (retainFn == nullptr) {
    return nullptr;
  }
  llvm::Instruction* storeInst = builder->CreateStore(storedValue, destPtr);
  auto* retainTy = llvm::FunctionType::get(builder->getVoidTy(), {builder->getPtrTy()}, false);
  builder->CreateCall(retainTy, retainFn, {destPtr});
  return storeInst;
}

auto Codegen::emitSimpleClassPtrOrCastStore(std::unique_ptr<lesma::Value>& result,
                                            llvm::SMRange span, llvm::Value* destPtr,
                                            std::unique_ptr<lesma::Value>& valueResult,
                                            lesma::Type* storedType, bool releasePrevious,
                                            bool destStoresFuncValuePair) -> llvm::Instruction* {
  std::unique_ptr<lesma::Value> unwrappedFnPair;
  lesma::Value* valueForStore = valueResult.get();
  if (valueResult->getStoresFuncValuePair()) {
    llvm::StructType* pairTy = getFuncValuePairLlvmType();
    llvm::Value* lv = valueResult->getLlvmValue();
    llvm::Value* payload = nullptr;
    if (lv == nullptr) {
      payload = llvm::ConstantAggregateZero::get(pairTy);
    } else if (lv->getType()->isPointerTy()) {
      payload = builder->CreateLoad(pairTy, lv, "fnpair.simplestore.unwrap");
    } else if (lv->getType() == pairTy) {
      payload = lv;
    }
    if (payload != nullptr) {
      unwrappedFnPair = std::make_unique<Value>("", valueResult->getType(), payload);
      unwrappedFnPair->setStoresFuncValuePair(false);
      unwrappedFnPair->setCategory(valueResult->getCategory());
      unwrappedFnPair->setArcOwnedValue(valueResult->getArcOwnedValue());
      valueForStore = unwrappedFnPair.get();
    }
  }
  bool storedOwnsArcValue = false;
  llvm::Value* storedValue =
      castForStore(result, span, valueForStore, storedType, storedOwnsArcValue);
  bool const arcManaged = TypeUtils::containsArcManagedValue(storedType);
  if (!storedOwnsArcValue && arcManaged) {
    if (!releasePrevious) {
      if (llvm::Instruction* storeInst =
              emitStoreRetainedByStorage(storedValue, destPtr, storedType)) {
        return storeInst;
      }
    }
    emitRetainLoadedValue(storedType, storedValue, destStoresFuncValuePair);
  }
  if (releasePrevious && arcManaged) {
    llvm::Type* oldStorageTy = destStoresFuncValuePair
                                   ? static_cast<llvm::Type*>(getFuncValuePairLlvmType())
                                   : getStoredAggregateFieldLlvmType(storedType);
    emitReleaseLoadedValue(storedType, builder->CreateLoad(oldStorageTy, destPtr, "arc.store.old"),
                           destStoresFuncValuePair);
  }
  return builder->CreateStore(storedValue, destPtr);
}

auto Codegen::emitExistingVarSlotInitializerStore(
    std::unique_ptr<lesma::Value>& result, const VarDecl* node, llvm::Value* destPtr,
    std::unique_ptr<lesma::Value>& valueResult, lesma::Type* storedType, const std::string& dbgName,
    bool destStoresFuncValuePair) -> llvm::Instruction* {
  llvm::Value* storedValue = nullptr;
  bool storedOwnsArcValue = valueResult->getArcOwnedValue();
  bool const isFunction = storedType->is(BaseType::TY_FUNCTION);
  if (valueResult->getLlvmValue() == nullptr && isFunction &&
      !storedType->getGenericParams().empty()) {
    storedValue = llvm::ConstantAggregateZero::get(getFuncValuePairLlvmType());
  } else if (isFunction && valueResult->getLlvmValue() != nullptr &&
             valueResult->getLlvmValue()->getType() == getFuncValuePairLlvmType()) {
    storedValue = valueResult->getLlvmValue();
  } else if (isFunction && valueResult->getStoresFuncValuePair()) {
    storedValue = builder->CreateLoad(getFuncValuePairLlvmType(), valueResult->getLlvmValue(),
                                      dbgName + ".fnpair.load");
  } else {
    storedValue =
        castForStore(result, node->getSpan(), valueResult.get(), storedType, storedOwnsArcValue);
  }
  if (!storedOwnsArcValue && TypeUtils::containsArcManagedValue(storedType)) {
    if (llvm::Instruction* storeInst =
            emitStoreRetainedByStorage(storedValue, destPtr, storedType)) {
      return storeInst;
    }
    emitRetainLoadedValue(storedType, storedValue, destStoresFuncValuePair);
  }
  return builder->CreateStore(storedValue, destPtr);
}

auto Codegen::needsModuleStorage(const Value* variable) const -> bool {
  // Top-level variables functions use live in module globals: a slot in the top-level code is
  // not reachable from other functions.
  return variable->isReferencedFromFunction() && builder->GetInsertBlock() != nullptr &&
         builder->GetInsertBlock()->getParent() == topLevelFunc;
}

auto Codegen::bindModuleVariableStorage(Value* variable, const VarDecl* node,
                                        const std::string& name, llvm::Type* storageLlvmTy)
    -> llvm::GlobalVariable* {
  std::string const mangled = MangleUtils::getGlobalVariableSymbolName(
      filename.empty() ? std::string() : normalizeResolvedFilesystemPath(filename), name,
      packageGraph());
  llvm::GlobalVariable* gv = theModule->getGlobalVariable(mangled, true);
  if (gv == nullptr) {
    gv = new llvm::GlobalVariable(*theModule, storageLlvmTy, false,
                                  node->isExported() ? llvm::GlobalValue::ExternalLinkage
                                                     : llvm::GlobalValue::InternalLinkage,
                                  llvm::Constant::getNullValue(storageLlvmTy), mangled);
  }
  variable->setLlvmValue(gv);
  variable->setMangledName(mangled);
  variable->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
  variable->setMutable(node->getMutability());
  registerModuleArcRoot(gv, variable->getType(), filename + "::" + name,
                        variable->getStoresFuncValuePair());
  return gv;
}

auto Codegen::declaresSharedBoxVariable(const VarDecl* node, size_t index,
                                        const lesma::Value* symbol) -> bool {
  // The typechecker's symbol for the declaration decides (codegen's may be another declaration's
  // of the same name, rebound to this block, or a specialization's copy).
  std::vector<Value*> const& resolved = node->getResolvedSymbols();
  if (index < resolved.size() && resolved[index] != nullptr) {
    return resolved[index]->needsSharedBox();
  }
  return symbol != nullptr && symbol->needsSharedBox();
}

auto Codegen::emitSharedVariableBox(llvm::Type* storageTy, lesma::Type* storedType,
                                    bool storesFuncValuePair, const std::string& name,
                                    llvm::SMRange span) -> llvm::Value* {
  llvm::Function* parentFct = builder->GetInsertBlock()->getParent();
  llvm::AllocaInst* boxSlot = createAllocaInEntry(parentFct, builder->getPtrTy(), name + ".box");
  registerArcObjectPointerSlot(boxSlot);
  if (!breakBlocks.empty()) {
    // In a loop: the previous iteration's box (closures made then keep it alive).
    emitReleaseTrackedSlot(ArcTrackedSlot{.slot = boxSlot, .arcObjectPointer = true});
  }
  llvm::Value* box = emitArcAlloc(
      builder->getInt64(theModule->getDataLayout().getTypeAllocSize(storageTy).getFixedValue()),
      getOrCreateArcBoxDestroyFunction(storedType, storesFuncValuePair), name + ".box");
  builder->CreateStore(box, boxSlot);
  emitAutoVarDebugDeclare(boxSlot, name, span, nullptr, storageTy);
  return box;
}

auto Codegen::visit(const VarDecl* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  setDebugLoc(node->getSpan());
  std::vector<Literal*> const unpackNames = node->getVarLiterals();
  if (unpackNames.size() > 1U) {
    std::unique_ptr<lesma::Value> valueResult;
    if (node->getValue() != nullptr) {
      valueResult = node->getValue()->accept(*this);
    }
    if (valueResult == nullptr || valueResult->getType() == nullptr ||
        !valueResult->getType()->is(BaseType::TY_TUPLE)) {
      throw CodegenError(node->getSpan(), "Destructuring requires a tuple value");
    }
    getOrCreateLlvmType(valueResult->getType());
    llvm::Value* agg = valueResult->getLlvmValue();
    std::vector<Field*> const tf = valueResult->getType()->getFields();
    std::vector<Value*> const& resolvedUnpack = node->getResolvedSymbols();
    llvm::Function* parentFct = builder->GetInsertBlock()->getParent();
    for (size_t i = 0; i < unpackNames.size(); ++i) {
      std::string const elemName = unpackNames[i]->getValue();
      lesma::Type* elemTy = tf[i]->type;
      getOrCreateLlvmType(elemTy);
      llvm::Value* ev =
          builder->CreateExtractValue(agg, static_cast<unsigned>(i), elemName + ".tup");
      // As for a single name (below): the binding of the scope being generated, which for a
      // generic function's specialization is not the template's resolved symbol.
      lesma::Value* existing = findScopeSymbol(elemName, true);
      if (existing == nullptr && currentGenericTypes.empty() && i < resolvedUnpack.size()) {
        existing = resolvedUnpack[i];
      }
      if (existing == nullptr) {
        auto binding = std::make_unique<Value>(elemName, elemTy);
        binding->setDeclarationKind(ValueDeclarationKind::VARIABLE);
        existing = binding.get();
        scope->insertSymbol(std::move(binding));
      }
      bool const storesPair = existing->getStoresFuncValuePair();
      llvm::Type* allocaTy = llvmStorageTypeForVarSlot(elemTy, existing);
      if (node->isExported() || needsModuleStorage(existing)) {
        // As for a single name: a module global, which importers and functions can reach.
        lesma::Type* storedType = classAsPointerType(elemTy);
        if (storedType != elemTy) {
          existing->setType(storedType);
        }
        llvm::GlobalVariable* gv = bindModuleVariableStorage(existing, node, elemName, allocaTy);
        auto unpacked = std::make_unique<Value>("", storedType, ev);
        unpacked->setArcOwnedValue(valueResult->getArcOwnedValue() &&
                                   TypeUtils::containsArcManagedValue(elemTy));
        emitSimpleClassPtrOrCastStore(result, node->getSpan(), gv, unpacked, storedType, false,
                                      storesPair);
        continue;
      }
      lesma::Type* storedType = classAsPointerType(elemTy);
      if (storedType != elemTy) {
        existing->setType(storedType);
      }
      bool const boxed = declaresSharedBoxVariable(node, i, existing);
      llvm::Value* ptr = nullptr;
      if (boxed) {
        ptr = emitSharedVariableBox(allocaTy, storedType, storesPair, elemName, node->getSpan());
      } else {
        llvm::AllocaInst* slot = createAllocaInEntry(parentFct, allocaTy, elemName);
        emitEntryNullInit(slot, allocaTy);
        registerArcOwnedSlot(slot, storedType, storesPair);
        releaseLoopSlotBeforeReinit(slot, storedType, storesPair);
        ptr = slot;
      }
      existing->setStoredInBox(boxed);
      auto unpacked = std::make_unique<Value>("", storedType, ev);
      // Destructuring an owned tuple (a call's +1 result) moves each element into its binding;
      // a borrowed one (a variable) is retained by the store.
      unpacked->setArcOwnedValue(valueResult->getArcOwnedValue() &&
                                 TypeUtils::containsArcManagedValue(elemTy));
      llvm::Instruction* st = emitSimpleClassPtrOrCastStore(result, node->getSpan(), ptr, unpacked,
                                                            storedType, false, storesPair);
      if (auto* slot = llvm::dyn_cast<llvm::AllocaInst>(ptr); slot != nullptr && !boxed) {
        emitAutoVarDebugDeclare(slot, elemName, node->getSpan(), st);
      }
      existing->setLlvmValue(ptr);
      existing->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
      existing->setMutable(node->getMutability());
    }
    return result;
  }

  const std::string name = node->getIdentifier()->getValue();
  Value* existing = findScopeSymbol(name, true);
  if (existing != nullptr && existing->getLlvmValue() == nullptr) {
    // Reuse symbol from typecheck; fill in LLVM value
    lesma::Type* type = existing->getType();
    std::unique_ptr<lesma::Value> valueResult;
    if (node->getValue() != nullptr) {
      valueResult = node->getValue()->accept(*this);
      // The value's class refines the symbol's (`Box<int>` for typecheck's `Box<T>`), except
      // that a variable declared as a base class (`var x: Base = Derived()`) stays one, so a
      // `Base` can be stored in it later.
      lesma::Type* valueClass = valueResult->getType();
      if (valueClass != nullptr && valueClass->is(BaseType::TY_PTR)) {
        valueClass = valueClass->getElementType();
      }
      if (type->is(BaseType::TY_CLASS) && valueClass != nullptr &&
          valueClass->is(BaseType::TY_CLASS) &&
          (valueClass->isEqual(type) || !classDerivesFrom(valueClass, type))) {
        type = valueClass;
      }
    }
    if (valueResult != nullptr && valueResult->getType() != nullptr &&
        typeContainsUnboundGeneric(type) && !typeContainsUnboundGeneric(valueResult->getType())) {
      type = valueResult->getType();
    }
    type = substituteCurrentGenerics(type);
    bool const isClassReference = type->is(BaseType::TY_CLASS) || isLesmaPtrToClass(type);
    if (existing->getType() != type && !isClassReference) {
      existing->setType(type);
    }
    const bool polyFuncStoredAsPair =
        type->is(BaseType::TY_FUNCTION) && existing->getStoresFuncValuePair() &&
        (!type->getGenericParams().empty() || typeContainsUnboundGeneric(type));
    if (!polyFuncStoredAsPair) {
      getOrCreateLlvmType(type);
    }
    if (isClassReference) {
      // A pointer value (`*Foo<int>`) also replaces the `*Foo<T>` typecheck left on the symbol.
      existing->setType(classAsPointerType(type));
    }
    lesma::Type* storedType = existing->getType();
    llvm::Type* storageLlvmTy = llvmStorageTypeForVarSlot(storedType, existing);
    bool const storesPair = existing->getStoresFuncValuePair();

    // Exported variables, and top-level ones functions use, live in module globals: a slot in
    // the top-level code is not reachable from other functions.
    if (node->isExported() || needsModuleStorage(existing)) {
      llvm::GlobalVariable* gv = bindModuleVariableStorage(existing, node, name, storageLlvmTy);
      if (llvm::Constant* platformValue = targetPlatformValue(filename, name, storedType)) {
        // The `platform` module's values are the target's, whatever their initializer says.
        gv->setInitializer(platformValue);
        gv->setConstant(true);
        return result;
      }
      if (valueResult != nullptr) {
        emitSimpleClassPtrOrCastStore(result, node->getSpan(), gv, valueResult, storedType, false,
                                      storesPair);
      }
      return result;
    }

    llvm::Function* parentFct = builder->GetInsertBlock()->getParent();
    bool const boxed = declaresSharedBoxVariable(node, 0, existing);
    llvm::AllocaInst* slot = nullptr;
    llvm::Value* ptr = nullptr;
    if (boxed) {
      ptr = emitSharedVariableBox(storageLlvmTy, storedType, storesPair, name, node->getSpan());
    } else {
      slot = createAllocaInEntry(parentFct, storageLlvmTy, name);
      emitEntryNullInit(slot, storageLlvmTy);
      registerArcOwnedSlot(slot, storedType, storesPair);
      releaseLoopSlotBeforeReinit(slot, storedType, storesPair);
      ptr = slot;
    }
    existing->setLlvmValue(ptr);
    existing->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
    existing->setMutable(node->getMutability());
    existing->setStoredInBox(boxed);
    llvm::Instruction* st = nullptr;
    if (valueResult != nullptr) {
      st = emitExistingVarSlotInitializerStore(result, node, ptr, valueResult, storedType, name,
                                               storesPair);
    } else {
      builder->CreateStore(llvm::Constant::getNullValue(storageLlvmTy), ptr);
    }
    if (slot != nullptr) {
      emitAutoVarDebugDeclare(slot, name, node->getSpan(), st);
    }
    if (valueResult != nullptr && storedType->is(BaseType::TY_FUNCTION) &&
        valueResult->getStoresFuncValuePair() && valueResult->getClosureCalleeUsesEnvParameter()) {
      existing->setClosureCalleeUsesEnvParameter(true);
    } else if (auto* le = llvm::dyn_cast_if_present<LambdaExpr>(node->getValue())) {
      if (Value* rs = le->getResolvedSymbol(); rs != nullptr) {
        existing->setClosureCalleeUsesEnvParameter(rs->getClosureCalleeUsesEnvParameter());
      }
    } else if (llvm::isa_and_present<FuncCall>(node->getValue()) &&
               storedType->is(BaseType::TY_FUNCTION)) {
      existing->setClosureCalleeUsesEnvParameter(true);
    }
    return result;
  }

  lesma::Type* type = nullptr;
  std::unique_ptr<lesma::Value> val;
  if (node->getValue() != nullptr) {
    val = node->getValue()->accept(*this);
    type = val->getType();
  }
  if (node->getType() != nullptr) {
    type = (result = node->getType()->accept(*this))->getType();
  }
  if (type == nullptr) {
    throw CodegenError(node->getSpan(), "Cannot determine the type of '{}'", name);
  }

  getOrCreateLlvmType(type);
  llvm::Function* parentFct = builder->GetInsertBlock()->getParent();
  type = classAsPointerType(type);
  bool const reboundExisting =
      existing != nullptr && existing->getCategory() == ValueCategory::ADDRESSABLE_STORAGE;
  // As the typechecker's local symbols: a variable holding a function stores its closure pair.
  bool const storesPair = reboundExisting && type->is(BaseType::TY_FUNCTION);
  // The slot holds what the first declaration's would (a class as its pointer, a function as
  // its pair): its storage was typed `%C`, so the release at an early `return` read a whole
  // struct as the object pointer.
  llvm::Type* const storageLlvmTy =
      storesPair ? getFuncValuePairLlvmType() : llvmStorageTypeForVarSlot(type, nullptr);
  bool const boxed = reboundExisting && declaresSharedBoxVariable(node, 0, nullptr);
  llvm::AllocaInst* slot = nullptr;
  llvm::Value* ptr = nullptr;
  if (boxed) {
    ptr = emitSharedVariableBox(storageLlvmTy, type, storesPair, name, node->getSpan());
  } else {
    slot = createAllocaInEntry(parentFct, storageLlvmTy, name);
    emitEntryNullInit(slot, storageLlvmTy);
    ptr = slot;
  }
  if (reboundExisting) {
    // `var e` again in a sibling or inner block of the same scope (blocks share their function's
    // scope): name lookups find the first symbol, so point it at the new storage until this
    // block ends (visit(Compound) restores it). A second symbol would never be found.
    blockRebindings.push_back({existing, existing->getLlvmValue(), existing->getType(),
                               existing->getMutability(), existing->isStoredInBox(),
                               existing->getStoresFuncValuePair(),
                               existing->getClosureCalleeUsesEnvParameter()});
    existing->setLlvmValue(ptr);
    existing->setType(type);
    existing->setMutable(node->getMutability());
    existing->setStoredInBox(boxed);
    existing->setStoresFuncValuePair(storesPair);
    existing->setClosureCalleeUsesEnvParameter(false);
    if (!boxed) {
      registerArcOwnedSlot(ptr, type, storesPair);
      releaseLoopSlotBeforeReinit(ptr, type, storesPair);
    }
  } else {
    auto symbol = std::make_unique<Value>(
        name, type, node->getType() != nullptr ? SymbolState::INITIALIZED : SymbolState::DECLARED);
    symbol->setLlvmValue(ptr);
    symbol->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
    symbol->setMutable(node->getMutability());
    registerArcOwnedSlot(ptr, type, symbol->getStoresFuncValuePair());
    releaseLoopSlotBeforeReinit(ptr, type, symbol->getStoresFuncValuePair());
    scope->insertSymbol(std::move(symbol));
  }

  llvm::Instruction* st = nullptr;
  if (node->getValue() != nullptr) {
    st = emitSimpleClassPtrOrCastStore(result, node->getSpan(), ptr, val, type, false, storesPair);
    if (storesPair && val->getStoresFuncValuePair() && val->getClosureCalleeUsesEnvParameter()) {
      existing->setClosureCalleeUsesEnvParameter(true);
    } else if (auto* le = llvm::dyn_cast_if_present<LambdaExpr>(node->getValue());
               storesPair && le != nullptr && le->getResolvedSymbol() != nullptr) {
      existing->setClosureCalleeUsesEnvParameter(
          le->getResolvedSymbol()->getClosureCalleeUsesEnvParameter());
    } else if (storesPair && llvm::isa_and_present<FuncCall>(node->getValue())) {
      existing->setClosureCalleeUsesEnvParameter(true);
    }
  } else {
    builder->CreateStore(llvm::Constant::getNullValue(storageLlvmTy), ptr);
  }
  if (slot != nullptr) {
    emitAutoVarDebugDeclare(slot, name, node->getSpan(), st);
  }
  return result;
}

auto Codegen::matchSignature(const std::vector<Field*>& formals,
                             const std::vector<lesma::Type*>& actuals, bool allowAny)
    -> SignatureMatch {
  if (formals.size() != actuals.size()) {
    return SignatureMatch::NONE;
  }
  // A class value and a pointer to it are passed alike.
  auto normalize = [](lesma::Type* type) -> lesma::Type* {
    return isLesmaPtrToClass(type) ? type->getElementType() : type;
  };
  SignatureMatch match = SignatureMatch::EXACT;
  for (size_t i = 0; i < formals.size(); ++i) {
    lesma::Type* formalType = normalize(formals[i]->type);
    lesma::Type* actualType = normalize(actuals[i]);
    if ((formalType == nullptr) != (actualType == nullptr)) {
      return SignatureMatch::NONE;
    }
    if (formalType == nullptr) {
      continue;
    }
    if (allowAny && formalType->is(BaseType::TY_ANY)) {
      if (actualType->is(BaseType::TY_NULL)) {
        return SignatureMatch::NONE;
      }
      match = SignatureMatch::VIA_ANY;
    } else if (!formalType->isEqual(actualType)) {
      return SignatureMatch::NONE;
    }
  }
  return match;
}

auto Codegen::lowerParameters(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                              const std::vector<Parameter*>& params, LoweredSignature& signature)
    -> void {
  for (auto* param : params) {
    auto field = lowerParameterField(result, span, param);
    signature.paramTypes.push_back(field->type);
    signature.paramLlvmTypes.push_back(getValueLlvmType(field->type));
    signature.fields.push_back(std::move(field));
  }
}

auto Codegen::cacheLoweredFunctionType(llvm::FunctionType* llvmType,
                                       std::vector<std::unique_ptr<Field>> fields,
                                       lesma::Type* returnType,
                                       const std::vector<GenericParamDecl>& genericParams,
                                       bool varArgs) -> lesma::Type* {
  auto loweredType = std::make_unique<Type>(BaseType::TY_FUNCTION, llvmType, std::move(fields));
  loweredType->setReturnType(returnType);
  std::vector<std::string> names;
  std::vector<std::vector<std::string>> traitBounds;
  names.reserve(genericParams.size());
  traitBounds.reserve(genericParams.size());
  for (const auto& param : genericParams) {
    names.push_back(param.name);
    traitBounds.push_back(param.traitBounds);
  }
  loweredType->setGenericParams(std::move(names));
  loweredType->setGenericParamTraitBounds(std::move(traitBounds));
  loweredType->setVarArgs(varArgs);
  return cacheType(std::move(loweredType));
}

auto Codegen::llvmReturnTypeFor(lesma::Type* returnType) -> llvm::Type* {
  if (returnType->is(BaseType::TY_FUNCTION)) {
    return getFuncValuePairLlvmType();
  }
  return returnType->isOneOf({BaseType::TY_PTR, BaseType::TY_CLASS}) ? builder->getPtrTy()
                                                                     : returnType->getLlvmType();
}

auto Codegen::visit(const FuncDecl* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  setDebugLoc(node->getSpan());
  if (!node->getGenericParams().empty()) {
    if (selfSymbol != nullptr) {
      genericMethods[selfSymbol->getName()][node->getName()] = node;
    } else {
      std::string genericKey = makeResolvedCallableKey(node->getResolvedSymbol());
      genericFunctions[genericKey.empty() ? node->getName() : genericKey] = node;
    }
    return result;
  }
  if (selfSymbol != nullptr && node->getName() == "new" &&
      node->getReturnType()->getType() != TokenType::VOID_TYPE) {
    throw CodegenError(node->getSpan(), "Cannot create class method new with return type {}",
                       node->getReturnType()->getName());
  }
  if (!node->hasBody()) {
    return result;
  }

  // The class (or enum) a method is declared in.
  Type* declaringClass = nullptr;
  if (selfSymbol != nullptr && selfSymbol->getType() != nullptr) {
    declaringClass = selfSymbol->getType();
    declaringClass = pointeeOrSelf(declaringClass);
  }
  LoweredSignature signature;
  std::vector<lesma::Type*>& paramTypes = signature.paramTypes;
  bool shouldExport = node->isExported();
  if (selfSymbol != nullptr) {
    shouldExport = selfSymbol->isExported();
    if (!shouldExport && declaringClass != nullptr && declaringClass->is(BaseType::TY_CLASS)) {
      if (Value* ownerSym = lookupClassStructSymbol(result, declaringClass); ownerSym != nullptr) {
        shouldExport = ownerSym->isExported();
      }
    }
    if (!node->getIsStatic()) {
      paramTypes.push_back(selfSymbol->getType());
      getOrCreateLlvmType(selfSymbol->getType());
      signature.paramLlvmTypes.push_back(selfSymbol->getType()->getLlvmType());
      signature.fields.push_back(std::make_unique<Field>("self", selfSymbol->getType()));
    }
  }
  lowerParameters(result, node->getSpan(), node->getParameters(), signature);

  result = node->getReturnType()->accept(*this);
  lesma::Type* returnType = wrapNominalReturnAsPointer(result->getType());
  getOrCreateLlvmType(returnType);

  // A function of another owner can have this name and parameter types: a free
  // `func split(a: str, b: str)` and the method `str.split` (its `self` is a str), or a free
  // `make(v: int)`, `R.make(v: int)` and `S.make(v: int)` when those are static. That is not this
  // declaration's symbol.
  auto declaredByAnotherOwner = [this, declaringClass](const Value* candidate) -> bool {
    if (selfSymbol == nullptr) {
      return candidate->getDeclarationKind() == ValueDeclarationKind::METHOD;
    }
    if (declaringClass == nullptr) {
      return false;
    }
    Type* candidateOwner = candidate->getMemberDeclaredInClass();
    if (candidateOwner == nullptr) {
      return candidate->getDeclarationKind() == ValueDeclarationKind::FUNCTION;
    }
    return !candidateOwner->isEqual(declaringClass);
  };
  lesma::Value* existingFunc =
      scope->lookupFunction(node->getName(), paramTypes, FunctionLookupKind::OVERLOAD_IDENTITY,
                            nullptr, nullptr, node->getGenericParams().size());
  if (existingFunc != nullptr && declaredByAnotherOwner(existingFunc)) {
    existingFunc = nullptr;
  }
  if (existingFunc == nullptr) {
    for (auto* candidate : scope->allSymbolsNamed(node->getName())) {
      if (candidate != nullptr && candidate->getType()->is(BaseType::TY_FUNCTION) &&
          candidate->getLlvmValue() == nullptr && !declaredByAnotherOwner(candidate) &&
          matchSignature(candidate->getType()->getFields(), paramTypes, false) ==
              SignatureMatch::EXACT) {
        existingFunc = candidate;
        break;
      }
    }
  }
  if (selfSymbol != nullptr && !currentGenericTypes.empty()) {
    existingFunc = nullptr;
  }
  if (existingFunc != nullptr && existingFunc->getLlvmValue() != nullptr) {
    return std::make_unique<Value>(*existingFunc);
  }

  auto mangledName =
      getMangledName(node->getSpan(), node->getName(), paramTypes, selfSymbol != nullptr);
  std::string signatureKey = makeCallableSignatureKey(node->getName(), paramTypes);
  if (!currentGenericTypes.empty()) {
    std::vector<std::string> bindingOrder;
    if (selfSymbol != nullptr && selfSymbol->getType() != nullptr &&
        selfSymbol->getType()->getElementType() != nullptr) {
      bindingOrder = selfSymbol->getType()->getElementType()->getGenericParams();
    }
    if (bindingOrder.empty()) {
      bindingOrder.reserve(currentGenericTypes.size());
      for (const auto& kv : currentGenericTypes) {
        bindingOrder.push_back(kv.first);
      }
      std::sort(bindingOrder.begin(), bindingOrder.end());
    }
    appendGenericBindingSuffix(node->getSpan(), mangledName, bindingOrder, currentGenericTypes);
    appendGenericBindingSuffix(node->getSpan(), signatureKey, bindingOrder, currentGenericTypes);
    if (selfSymbol != nullptr) {
      if (auto it = specializedFunctions.find(mangledName); it != specializedFunctions.end() &&
                                                            it->second != nullptr &&
                                                            it->second->getLlvmValue() != nullptr) {
        return std::make_unique<Value>(*it->second);
      }
    }
  }
  Value* templateFuncSymbol = node->getResolvedSymbol();
  // A private helper that this module's generic code calls is called from every module that
  // instantiates that code: linkable across the program (hidden), though still not exported.
  bool const calledFromGenericCode = !shouldExport && selfSymbol == nullptr &&
                                     templateFuncSymbol != nullptr &&
                                     templateFuncSymbol->isCalledFromGenericCode();
  auto linkage =
      shouldExport || calledFromGenericCode ? Function::ExternalLinkage : Function::PrivateLinkage;

  llvm::FunctionType* funcType = FunctionType::get(llvmReturnTypeFor(returnType),
                                                   signature.paramLlvmTypes, node->getVarArgs());
  Function* f = Function::Create(funcType, linkage, mangledName, *theModule);
  // Rust/Swift-inspired LLVM attributes: Lesma never unwinds via DWARF exceptions, scalars are
  // always initialized (`noundef`), and class instance `self` pointers are non-null, 8-byte
  // aligned, and dereferenceable for the full class struct size.
  f->addFnAttr(llvm::Attribute::NoUnwind);
  if (node->getName() == "runtimeError" && Stdlib::contains(filename)) {
    f->addFnAttr(llvm::Attribute::Cold);
    f->addFnAttr(llvm::Attribute::NoReturn);
  }
  if (returnType != nullptr && !funcType->getReturnType()->isVoidTy()) {
    if (returnType->isOneOf({BaseType::TY_INT, BaseType::TY_FLOAT, BaseType::TY_BOOL})) {
      f->addRetAttr(llvm::Attribute::NoUndef);
    } else if (funcType->getReturnType()->isPointerTy() &&
               node->getReturnType()->getType() != TokenType::PTR_TYPE) {
      lesma::Type* retClsTy =
          returnType->is(BaseType::TY_PTR) ? returnType->getElementType() : returnType;
      if (retClsTy != nullptr && retClsTy->is(BaseType::TY_CLASS)) {
        f->addRetAttr(llvm::Attribute::NonNull);
        f->addRetAttr(llvm::Attribute::NoUndef);
        f->addRetAttr(llvm::Attribute::getWithAlignment(theModule->getContext(), llvm::Align(8)));
        if (llvm::Type* clsLlvm = getOrCreateLlvmType(retClsTy);
            clsLlvm != nullptr && clsLlvm->isSized()) {
          uint64_t const sz = theModule->getDataLayout().getTypeAllocSize(clsLlvm).getFixedValue();
          if (sz > 0U) {
            f->addRetAttr(
                llvm::Attribute::getWithDereferenceableBytes(theModule->getContext(), sz));
          }
        }
      }
    }
  }
  bool const hasSelfParam = selfSymbol != nullptr && !node->getIsStatic();
  const auto& astParams = node->getParameters();
  for (unsigned pi = 0U; pi < signature.fields.size() && pi < f->arg_size(); ++pi) {
    lesma::Type* pty = signature.fields[pi] != nullptr ? signature.fields[pi]->type : nullptr;
    if (pty == nullptr) {
      continue;
    }
    if (pty->isOneOf({BaseType::TY_INT, BaseType::TY_FLOAT, BaseType::TY_BOOL})) {
      f->addParamAttr(pi, llvm::Attribute::NoUndef);
    } else if (f->getArg(pi)->getType()->isPointerTy()) {
      bool isExplicitRawPtr = false;
      if (!(hasSelfParam && pi == 0U)) {
        size_t const astIdx = hasSelfParam ? static_cast<size_t>(pi - 1U) : static_cast<size_t>(pi);
        if (astIdx < astParams.size() && astParams[astIdx] != nullptr &&
            astParams[astIdx]->type != nullptr &&
            astParams[astIdx]->type->getType() == TokenType::PTR_TYPE) {
          isExplicitRawPtr = true;
        }
      }
      if (!isExplicitRawPtr) {
        lesma::Type* clsTy = pty->is(BaseType::TY_PTR) ? pty->getElementType() : pty;
        if (clsTy != nullptr && clsTy->is(BaseType::TY_CLASS)) {
          f->addParamAttr(pi, llvm::Attribute::NonNull);
          f->addParamAttr(pi, llvm::Attribute::NoUndef);
          f->addParamAttr(pi, llvm::Attribute::getWithAlignment(theModule->getContext(),
                                                                llvm::Align(8)));
          if (llvm::Type* clsLlvm = getOrCreateLlvmType(clsTy);
              clsLlvm != nullptr && clsLlvm->isSized()) {
            uint64_t const sz =
                theModule->getDataLayout().getTypeAllocSize(clsLlvm).getFixedValue();
            if (sz > 0U) {
              f->addParamAttr(
                  pi, llvm::Attribute::getWithDereferenceableBytes(theModule->getContext(), sz));
            }
          }
        }
      }
    }
  }
  if (calledFromGenericCode) {
    f->setVisibility(llvm::GlobalValue::HiddenVisibility);
  }
  attachFunctionDebugInfo(f, node->getName(), mangledName, node->getSpan(), linkage, false);
  lesma::Type* loweredType =
      cacheLoweredFunctionType(funcType, std::move(signature.fields), returnType,
                               node->getGenericParamDecls(), node->getVarArgs());
  loweredType->setVariadic(node->takesVariadic());
  std::unique_ptr<Value> newSymbol;
  Value* funcSymbol = existingFunc;
  if (funcSymbol == nullptr) {
    newSymbol = std::make_unique<Value>(node->getName(), loweredType, f);
    funcSymbol = newSymbol.get();
  } else {
    funcSymbol->setType(loweredType);
    funcSymbol->setLlvmValue(f);
  }
  funcSymbol->setCategory(ValueCategory::CALLABLE_SYMBOL);
  funcSymbol->setMangledName(mangledName);
  funcSymbol->setDeclarationKind(selfSymbol != nullptr ? ValueDeclarationKind::METHOD
                                                       : ValueDeclarationKind::FUNCTION);
  funcSymbol->setStaticMethod(node->getIsStatic());
  funcSymbol->setExported(shouldExport);
  if (declaringClass != nullptr &&
      declaringClass->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM})) {
    funcSymbol->setMemberDeclaredInClass(declaringClass);
  }
  if (templateFuncSymbol != nullptr && funcSymbol->getBodyScope() == nullptr) {
    funcSymbol->setBodyScope(templateFuncSymbol->getBodyScope());
  }
  if (newSymbol != nullptr) {
    scope->insertSymbol(std::move(newSymbol));
  }
  specializedFunctions[mangledName] = funcSymbol;
  specializedFunctions[signatureKey] = funcSymbol;
  prototypes.emplace_back(funcSymbol, node, selfSymbol);
  if (!currentGenericTypes.empty()) {
    specializationEnvs[funcSymbol] = currentGenericTypes;
  }
  return std::make_unique<Value>(*funcSymbol);
}

auto Codegen::lowerParameterField(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                                  const Parameter* param) -> std::unique_ptr<Field> {
  lesma::Type* paramType = nullptr;
  if (param->type) {
    result = param->type->accept(*this);
    paramType = result->getType();
  }
  // Evaluating an allocating default here would emit it once, into whatever block this
  // declaration is lowered in; it is evaluated at each call site instead. So is any default that
  // is not a constant: a call (`n: int = defaultScale()`) may name a function declared later.
  bool const deferDefault = param->defaultVal != nullptr && paramType != nullptr &&
                            (TypeUtils::containsArcManagedValue(paramType) ||
                             !isConstantDefaultValue(param->defaultVal.get()));
  std::unique_ptr<lesma::Value> defaultValResult;
  if (param->defaultVal != nullptr && !deferDefault) {
    defaultValResult = param->defaultVal->accept(*this);
    if (paramType == nullptr) {
      paramType = defaultValResult->getType(); // the default value determines the type
    }
  }
  // A class parameter takes a pointer to the object.
  paramType = classAsPointerType(paramType);
  // A constant of another type than the parameter's (`p: int? = null`, which the typechecker
  // accepted) is converted where it is passed, like the defaults evaluated there.
  bool const convertAtCall =
      defaultValResult != nullptr && !paramType->isEqual(defaultValResult->getType());
  getOrCreateLlvmType(paramType);
  if (deferDefault || convertAtCall) {
    auto field =
        std::make_unique<Field>(param->name, paramType, std::make_unique<Value>("", paramType));
    field->defaultExpression = param->defaultVal.get();
    return field;
  }
  return std::make_unique<Field>(param->name, paramType, std::move(defaultValResult));
}

auto Codegen::isConstantDefaultValue(const Expression* value) -> bool {
  if (const auto* unary = llvm::dyn_cast_if_present<UnaryOp>(value);
      unary != nullptr && unary->getOperator() == TokenType::MINUS) {
    value = unary->getExpression();
  }
  if (const auto* literal = llvm::dyn_cast_if_present<Literal>(value)) {
    return literal->getType() != TokenType::IDENTIFIER;
  }
  // `Color.Red`: an enum member.
  return llvm::isa_and_present<DotOp>(value);
}

auto Codegen::emitDefaultArgument(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                                  Field* field, const std::string& calleeName,
                                  std::vector<std::unique_ptr<Value>>& ownedTemps) -> llvm::Value* {
  if (field == nullptr || field->defaultValue == nullptr) {
    throw CodegenError(span, "Missing argument for parameter {} of {}",
                       field != nullptr ? field->name : std::string("?"), calleeName);
  }
  if (field->defaultExpression == nullptr) {
    return field->defaultValue->getLlvmValue();
  }
  // `location: str = __caller_location()`: where this call is, not where the default is written.
  std::unique_ptr<Value> value;
  if (const auto* call = llvm::dyn_cast<FuncCall>(field->defaultExpression);
      call != nullptr && call->getName() == "__caller_location" && call->getArguments().empty()) {
    value = emitSourceLocationText(span);
  } else {
    value = field->defaultExpression->accept(*this);
  }
  auto casted = cast(result, span, value.get(), field->type);
  llvm::Value* out = casted->getLlvmValue();
  if (out != value->getLlvmValue() && casted->getArcOwnedValue()) {
    ownedTemps.push_back(std::move(casted)); // retained by the conversion
  }
  ownedTemps.push_back(std::move(value));
  return out;
}

auto Codegen::visit(const ExternFuncDecl* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  if (!node->getLibrary().empty()) {
    auto& symbols = programState->externLibrarySymbols[node->getLibrary()];
    if (!llvm::is_contained(symbols, node->getName())) {
      symbols.push_back(node->getName());
    }
    useExternLibrary(node->getSpan(), node->getLibrary());
  }
  LoweredSignature signature;
  lowerParameters(result, node->getSpan(), node->getParameters(), signature);

  result = node->getReturnType()->accept(*this);
  lesma::Type* retType = types.primitive(BaseType::TY_VOID, builder->getVoidTy());
  if (result) {
    retType = result->getType();
    getOrCreateLlvmType(retType);
  }

  lesma::Value* existingFunc = scope->lookupFunction(node->getName(), signature.paramTypes,
                                                     FunctionLookupKind::OVERLOAD_IDENTITY);
  if (existingFunc == nullptr) {
    throw CodegenError(node->getSpan(), "Missing typechecked extern symbol for {}",
                       node->getName());
  }
  if (existingFunc->getLlvmValue() != nullptr) {
    return result;
  }

  Function* f = theModule->getFunction(node->getName());
  if (f == nullptr) {
    llvm::Type* llvmReturnType =
        retType->is(BaseType::TY_CLASS) ? builder->getPtrTy() : retType->getLlvmType();
    FunctionType* ft =
        FunctionType::get(llvmReturnType, signature.paramLlvmTypes, node->getVarArgs());
    f = llvm::cast<Function>(theModule->getOrInsertFunction(node->getName(), ft).getCallee());
    if (node->isExported()) {
      f->setLinkage(llvm::GlobalValue::ExternalLinkage);
    }
    if (node->getName() == "exit" || node->getName() == "abort" || node->getName() == "_exit") {
      f->addFnAttr(llvm::Attribute::NoReturn);
      f->addFnAttr(llvm::Attribute::NoUnwind);
      f->addFnAttr(llvm::Attribute::Cold);
    }
  }
  existingFunc->setType(cacheLoweredFunctionType(f->getFunctionType(), std::move(signature.fields),
                                                 retType, node->getGenericParamDecls(),
                                                 node->getVarArgs()));
  existingFunc->setLlvmValue(f);
  existingFunc->setCategory(ValueCategory::CALLABLE_SYMBOL);
  existingFunc->setMangledName(node->getName());
  return result;
}

auto Codegen::emitOptionalIsNullTag(llvm::SMRange span, lesma::Type* optionalType,
                                    llvm::Value* value, const char* loadName, const char* tagName,
                                    const char* noNullArmMessage) -> llvm::Value* {
  auto nullIndex = unionNullMemberIndex(optionalType);
  if (nullIndex == std::nullopt) {
    throw CodegenError(span, "{}", noNullArmMessage);
  }
  getOrCreateLlvmType(optionalType);
  if (value->getType()->isPointerTy()) {
    value = builder->CreateLoad(getOrCreateLlvmType(optionalType), value, loadName);
  }
  llvm::Value* tagVal = emitUnionTagFromValue(optionalType, value, tagName);
  return builder->CreateICmpEQ(tagVal, llvm::ConstantInt::get(tagVal->getType(), *nullIndex));
}

auto Codegen::emitReplaceStoredValue(lesma::Value* lhs, lesma::Type* storeType, lesma::Value* value,
                                     const char* oldName) -> void {
  bool const pair = lhs->getStoresFuncValuePair();
  if (TypeUtils::containsArcManagedValue(storeType)) {
    if (!value->getArcOwnedValue()) {
      emitRetainLoadedValue(storeType, value->getLlvmValue(), pair);
    }
    llvm::Type* oldStorageTy = pair ? static_cast<llvm::Type*>(getFuncValuePairLlvmType())
                                    : getStoredAggregateFieldLlvmType(storeType);
    emitReleaseLoadedValue(storeType,
                           builder->CreateLoad(oldStorageTy, lhs->getLlvmValue(), oldName), pair);
  }
  builder->CreateStore(value->getLlvmValue(), lhs->getLlvmValue());
}

auto Codegen::visit(const Assignment* node) -> std::unique_ptr<lesma::Value> {
  if (node->assignsSeveral()) {
    return emitParallelAssignment(node);
  }
  return emitAssignment(node, node->getLeftHandSide(), node->getRightHandSide());
}

auto Codegen::emitParallelAssignment(const Assignment* node) -> std::unique_ptr<lesma::Value> {
  // `a, b = b, a`: every value is evaluated (into a tuple) before any target is assigned. Each
  // target is then assigned from a hidden variable holding its value, which this statement
  // holds a reference to until every target has its own.
  setDebugLoc(node->getSpan());
  std::unique_ptr<lesma::Value> values = node->getRightHandSide()->accept(*this);
  lesma::Type* valuesType = substituteCurrentGenerics(values->getType());
  if (valuesType == nullptr || !valuesType->is(BaseType::TY_TUPLE)) {
    throw CodegenError(node->getSpan(), "Assigning to several targets needs a tuple of values");
  }
  llvm::Value* tuple = values->getLlvmValue();
  if (tuple->getType()->isPointerTy()) {
    tuple = builder->CreateLoad(getOrCreateLlvmType(valuesType), tuple, "assign.values");
  }
  std::vector<Expression*> const targets = node->getTargets();
  std::vector<Literal*> const valueNames = node->getValueNames();
  std::vector<Field*> const fields = valuesType->getFields();
  llvm::Function* parentFct = builder->GetInsertBlock()->getParent();
  SymbolTable* savedScope = scope;
  SymbolTable* valueScope = scope->createChildBlock();
  std::vector<lesma::Value*> held;
  for (unsigned i = 0; i < targets.size(); ++i) {
    lesma::Type* elementType = substituteCurrentGenerics(fields[i]->type);
    getOrCreateLlvmType(elementType);
    lesma::Type* storedType = classAsPointerType(elementType);
    auto value = std::make_unique<Value>(valueNames[i]->getValue(), storedType);
    value->setStoresFuncValuePair(elementType->is(BaseType::TY_FUNCTION));
    llvm::Type* slotType = llvmStorageTypeForVarSlot(storedType, value.get());
    llvm::AllocaInst* slot = createAllocaInEntry(parentFct, slotType, valueNames[i]->getValue());
    llvm::Value* element = builder->CreateExtractValue(tuple, {i}, "assign.value");
    if (!values->getArcOwnedValue() && TypeUtils::containsArcManagedValue(elementType)) {
      emitRetainLoadedValue(storedType, element, value->getStoresFuncValuePair());
    }
    builder->CreateStore(element, slot);
    value->setLlvmValue(slot);
    value->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
    value->setMutable(false);
    held.push_back(value.get());
    valueScope->insertSymbol(std::move(value));
  }
  scope = valueScope;
  std::unique_ptr<lesma::Value> result;
  for (size_t i = 0; i < targets.size(); ++i) {
    result = emitAssignment(node, targets[i], valueNames[i]);
  }
  scope = savedScope;
  for (lesma::Value* value : held) {
    if (TypeUtils::containsArcManagedValue(value->getType())) {
      bool const pair = value->getStoresFuncValuePair();
      llvm::Type* slotType = llvmStorageTypeForVarSlot(value->getType(), value);
      emitReleaseLoadedValue(value->getType(),
                             builder->CreateLoad(slotType, value->getLlvmValue(), "assign.held"),
                             pair);
    }
  }
  return makeVoidValue();
}

auto Codegen::emitAssignment(const Assignment* node, const Expression* lhsTarget,
                             const Expression* rhs) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  setDebugLoc(node->getSpan());
  const TokenType assignOp = node->getOperator();
  bool const isCompound = compoundAssignBinaryOperator(assignOp) != TokenType::NULL_TOKEN;
  if (const auto* subscript = llvm::dyn_cast_if_present<SubscriptOp>(lhsTarget)) {
    auto baseValue = subscript->getLeft()->accept(*this);
    if (baseValue != nullptr && baseValue->getType() != nullptr &&
        (assignOp == TokenType::EQUAL || isCompound ||
         assignOp == TokenType::NULL_COALESCE_EQUAL)) {
      auto indexValue = subscript->getIndex()->accept(*this);
      auto setElement = [&](lesma::Value* element) {
        return callMethodByName(result, node->getSpan(), baseValue.get(),
                                std::string{OperatorUtils::SUBSCRIPT_SET_NAME},
                                {indexValue.get(), element});
      };
      if (assignOp == TokenType::EQUAL) {
        auto rhsValue = rhs->accept(*this);
        if (rhsValue != nullptr && TypeUtils::mayBorrowRawStorage(rhsValue->getType())) {
          statementBorrowedStore = BorrowedStore::Escaping; // into the container
        }
        return setElement(rhsValue.get());
      }
      // The read only borrows the index: the write below uses it again (a `str` key released
      // by the read was freed before `d["k"] += 1` stored through it).
      Value borrowedIndex(*indexValue);
      borrowedIndex.setArcOwnedValue(false);
      auto currentElem =
          callMethodByName(result, node->getSpan(), baseValue.get(),
                           std::string{OperatorUtils::SUBSCRIPT_GET_NAME}, {&borrowedIndex});
      if (isCompound) {
        auto rhsValue = rhs->accept(*this);
        auto newValue = emitCompoundSubscriptNewValue(result, node->getSpan(), assignOp,
                                                      currentElem.get(), rhsValue.get());
        return setElement(newValue.get());
      }
      lesma::Type* optionalType = currentElem != nullptr ? currentElem->getType() : nullptr;
      if (optionalType == nullptr || getOptionalPayloadType(optionalType) == nullptr ||
          currentElem->getLlvmValue() == nullptr) {
        throw CodegenError(node->getSpan(),
                           "Null-coalescing assignment requires an optional subscript target");
      }
      llvm::Value* isNull = emitOptionalIsNullTag(
          node->getSpan(), optionalType, currentElem->getLlvmValue(), "assign.coalesce.current",
          "assign.coalesce.tag", "Null-coalescing assignment could not resolve null union arm");
      llvm::Function* parentFunction = builder->GetInsertBlock()->getParent();
      auto* assignBlock = createBlock("assign.coalesce.set", parentFunction);
      auto* mergeBlock = createBlock("assign.coalesce.merge", parentFunction);
      builder->CreateCondBr(isNull, assignBlock, mergeBlock);
      builder->SetInsertPoint(assignBlock);
      auto rhsValue = rhs->accept(*this);
      auto valueToSet = cast(result, node->getSpan(), rhsValue.get(), optionalType);
      // Only this branch writes, so the index is released after the branches meet.
      result = callMethodByName(result, node->getSpan(), baseValue.get(),
                                std::string{OperatorUtils::SUBSCRIPT_SET_NAME},
                                {&borrowedIndex, valueToSet.get()});
      builder->CreateBr(mergeBlock);
      builder->SetInsertPoint(mergeBlock);
      releaseOwnedTemporary(indexValue.get());
      return makeVoidValue();
    }
  }

  lesma::Value* lhs = nullptr;
  std::unique_ptr<lesma::Value> lhsOwner;
  isAssignment = true;
  bool isPtr = true;
  const Expression* target = lhsTarget;
  const auto* deref = llvm::dyn_cast_if_present<UnaryOp>(target);
  if (const auto* lit = llvm::dyn_cast_if_present<Literal>(target)) {
    lhs = scope->lookup(lit->getValue());
    if (lhs == nullptr) {
      throw CodegenError(node->getSpan(), "Variable not found: {}", lit->getValue());
    }
    if (!lhs->getMutability()) {
      throw CodegenError(node->getSpan(), "Assigning immutable variable a new value");
    }
    isPtr = false;
  } else if (deref != nullptr && deref->getOperator() == TokenType::STAR) {
    // `*p = v`: the pointer's value is the address to store to (the typechecker allows only
    // plain pointee types, so there is nothing to retain or release).
    isAssignment = false;
    lhsOwner = deref->getExpression()->accept(*this);
  } else if (llvm::isa_and_present<DotOp, SubscriptOp>(target)) {
    lhsOwner = target->accept(*this);
  } else {
    throw CodegenError(node->getSpan(), "Unable to assign {} to {}",
                       rhs->toString(sourceManager.get(), "", true),
                       target->toString(sourceManager.get(), "", true));
  }
  if (lhsOwner != nullptr) {
    lhs = lhsOwner.get();
  }
  isAssignment = false;
  lesma::Type* const storeType = isPtr ? lhs->getType()->getElementType() : lhs->getType();
  if (TypeUtils::mayBorrowRawStorage(storeType)) {
    bool const local =
        !isPtr && (llvm::isa<llvm::AllocaInst>(lhs->getLlvmValue()) ||
                   (isMain && builder->GetInsertBlock()->getParent() == topLevelFunc));
    statementBorrowedStore = std::max(statementBorrowedStore, local ? BorrowedStore::LocalVariable
                                                                    : BorrowedStore::Escaping);
  }

  if (assignOp == TokenType::NULL_COALESCE_EQUAL) {
    if (storeType == nullptr || getOptionalPayloadType(storeType) == nullptr) {
      throw CodegenError(node->getSpan(),
                         "Null-coalescing assignment requires an optional assignment target");
    }
    llvm::Value* isNull = emitOptionalIsNullTag(
        node->getSpan(), storeType, lhs->getLlvmValue(), "assign.coalesce.cur",
        "assign.coalesce.tag", "Null-coalescing assignment could not resolve null union arm");
    llvm::Function* parentFunction = builder->GetInsertBlock()->getParent();
    auto* assignBlock = createBlock("assign.coalesce.store", parentFunction);
    auto* mergeBlock = createBlock("assign.coalesce.merge", parentFunction);
    builder->CreateCondBr(isNull, assignBlock, mergeBlock);
    builder->SetInsertPoint(assignBlock);
    result = rhs->accept(*this);
    auto storedValue = cast(result, node->getSpan(), result.get(), storeType);
    emitReplaceStoredValue(lhs, storeType, storedValue.get(), "assign.coalesce.old");
    builder->CreateBr(mergeBlock);
    builder->SetInsertPoint(mergeBlock);
    return makeVoidValue();
  }

  result = rhs->accept(*this);
  if (lhs->getStoresFuncValuePair() && result != nullptr && result->getStoresFuncValuePair()) {
    llvm::StructType* pt = getFuncValuePairLlvmType();
    llvm::Value* rhsAgg = result->getLlvmValue();
    if (rhsAgg->getType()->isPointerTy()) {
      rhsAgg = builder->CreateLoad(pt, rhsAgg, "fnval.assign");
    }
    // Field lvalues are typed as pointer-to-function; ARC needs the function type itself,
    // otherwise the retain/release below are silently skipped (double free at teardown).
    lesma::Type* fnTy = lhs->getType();
    fnTy = pointeeOrSelf(fnTy);
    if (!result->getArcOwnedValue()) {
      emitRetainLoadedValue(fnTy, rhsAgg, true);
    }
    emitReleaseLoadedValue(fnTy, builder->CreateLoad(pt, lhs->getLlvmValue(), "fnval.old"), true);
    builder->CreateStore(rhsAgg, lhs->getLlvmValue());
    lhs->setClosureCalleeUsesEnvParameter(result->getClosureCalleeUsesEnvParameter());
    return result;
  }

  setDebugLoc(node->getSpan());
  if (assignOp == TokenType::EQUAL) {
    auto value = cast(result, node->getSpan(), result.get(), storeType);
    emitReplaceStoredValue(lhs, storeType, value.get(), "assign.old");
  } else if (isCompound) {
    emitCompoundAssign(result, node->getSpan(), assignOp, lhs, result.get());
  } else {
    throw CodegenError(node->getSpan(), "Invalid operator: {}", NAMEOF_ENUM(assignOp));
  }
  return result;
}

auto Codegen::visit(const UnimplementedStatement* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  throw CodegenError(node->getSpan(), "{}", node->getMessage());
}

auto Codegen::visit(const ExpressionStatement* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  setDebugLoc(node->getSpan());
  result = node->getExpression()->accept(*this);
  if (node->isProgramResult()) {
    storeProgramExitCode(result.get());
    return makeVoidValue();
  }
  releaseDiscardedCallResult(result, node->getExpression());
  if (expressionCallsStdlibBaseLesExit(node->getExpression()) && currentFunction != nullptr) {
    isReturn = true;
    setDebugLoc(node->getSpan());
    // Terminate this BB so LLVM is satisfied; further stmts in the same compound emit into a new
    // dead block (stdlib exit does not return).
    lesma::Type* declaredReturnType = currentFunction->getType()->getReturnType();
    if (declaredReturnType == nullptr || declaredReturnType->is(BaseType::TY_VOID)) {
      builder->CreateRetVoid();
    } else {
      // The function's own return type: a function-typed result is a closure pair.
      builder->CreateRet(llvm::UndefValue::get(builder->getCurrentFunctionReturnType()));
    }
    llvm::Function* parent = builder->GetInsertBlock()->getParent();
    llvm::BasicBlock* dead = BasicBlock::Create(theModule->getContext(), "dead", parent);
    builder->SetInsertPoint(dead);
  }
  return makeVoidValue();
}

auto Codegen::storeProgramExitCode(const lesma::Value* value) -> void {
  // The `@main` function's result; `main` returns it after the end-of-program work.
  if (value == nullptr || value->getType() == nullptr || !value->getType()->is(BaseType::TY_INT)) {
    return;
  }
  if (programExitCode == nullptr) {
    programExitCode = createAllocaInEntry(builder->GetInsertBlock()->getParent(),
                                          builder->getInt64Ty(), "program.exit.code");
    emitEntryNullInit(programExitCode, builder->getInt64Ty());
  }
  builder->CreateStore(value->getLlvmValue(), programExitCode);
}

auto Codegen::visit(const Import* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  setDebugLoc(node->getSpan());
  // The typechecker resolved what the import names (a dependency, the stdlib or a file).
  if (node->getResolvedPath().empty()) {
    throw CodegenError(node->getSpan(), "Import of `{}` was not resolved", node->getTarget());
  }
  compileModule(node->getSpan(), node->getResolvedPath(), node->getAlias(), node->getImportAll(),
                node->getImportScope(), node->getImportedNames());
  return result;
}

auto Codegen::visit(const ReExport* node) -> std::unique_ptr<lesma::Value> {
  // The imports above put the names in this module's scope (exposeImportedSymbols); exported,
  // the modules importing this one see them as its own (same mangled names, same types).
  // Renamed copies join the scope after the walk: inserting moves the symbols being walked.
  std::vector<std::unique_ptr<Value>> renamedSymbols;
  for (const ImportedNameBinding& binding : node->getNames()) {
    for (Value* symbol : scope->getSymbols()) {
      // A class's methods (its constructor too) go with it.
      if (symbol != nullptr && symbol->getType() != nullptr &&
          symbol->getType()->is(BaseType::TY_FUNCTION) &&
          MangleUtils::isMethod(symbol->getMangledName()) &&
          methodClassName(symbol->getMangledName()) == binding.name) {
        symbol->setExported(true);
        continue;
      }
      if (symbol == nullptr || symbol->getName() != binding.name ||
          symbol->getCategory() == ValueCategory::MODULE_SYMBOL) {
        continue;
      }
      // A variable is exported as the symbol exposeImportedSymbols bound to the declaring
      // module's global; the typechecker's alias of it (exported for the typechecker, no storage)
      // must not be exposed to importers too.
      if (symbol->getDeclarationKind() == ValueDeclarationKind::VARIABLE &&
          symbol->getLlvmValue() == nullptr) {
        symbol->setExported(false);
        continue;
      }
      if (binding.alias.empty()) {
        symbol->setExported(true);
        continue;
      }
      auto renamed = std::make_unique<Value>(*symbol);
      renamed->renameAsReExport(binding.alias);
      renamed->setExported(true);
      renamedSymbols.push_back(std::move(renamed));
    }
  }
  for (std::unique_ptr<Value>& renamed : renamedSymbols) {
    if (renamed->getCategory() == ValueCategory::TYPE_SYMBOL && renamed->getType() != nullptr) {
      scope->insertTypeRef(renamed->getName(), renamed->getType());
    }
    scope->insertSymbol(std::move(renamed));
  }
  return nullptr;
}

auto Codegen::visit(const TypeAlias* /*node*/) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  // Type aliases are compile-time only.
  return result;
}

auto Codegen::emitStoreFuncValuePair(llvm::Value* pairSlot, llvm::Value* code, llvm::Value* env,
                                     bool usesEnv) -> void {
  llvm::StructType* pairTy = getFuncValuePairLlvmType();
  builder->CreateStore(code, builder->CreateStructGEP(pairTy, pairSlot, 0U));
  builder->CreateStore(env, builder->CreateStructGEP(pairTy, pairSlot, 1U));
  builder->CreateStore(builder->getInt1(usesEnv), builder->CreateStructGEP(pairTy, pairSlot, 2U));
}

auto Codegen::lambdaCaptureLayout(lesma::Value* lambda, bool specializing, llvm::SMRange span)
    -> LambdaCaptureLayout {
  LambdaCaptureLayout layout;
  layout.outers = lambda->getClosureCaptureOuters();
  if (layout.outers.empty()) {
    return layout;
  }
  // The typechecker records the template's symbols as captures. While emitting a specialization
  // of a generic function or class, the captured variables are this emission's (cloned) symbols,
  // found by name at the lambda site, and their types are the template's with the bindings
  // substituted (`Slot<T>` -> `Slot<int>`).
  std::vector<llvm::Type*> envFields;
  for (Value* cap : layout.outers) {
    Value* site = cap;
    // `self` too: the typechecker's symbol for it is not the one the method body binds.
    if (specializing || cap->getLlvmValue() == nullptr) {
      if (Value* found = scope->lookup(cap->getName()); found != nullptr) {
        site = found;
      }
    }
    if (site->getLlvmValue() == nullptr) {
      throw CodegenError(span, "Capture '{}' has no LLVM slot at lambda site", site->getName());
    }
    Type* type = specializing
                     ? substituteTypeForSpecializationEnv(site->getType(), currentGenericTypes)
                     : site->getType();
    getOrCreateLlvmType(type);
    // A variable someone assigns is shared: the environment holds (a reference to) its box.
    // Captured closures keep their own environment: the slot holds the whole pair.
    bool const boxed = site->isStoredInBox();
    envFields.push_back(boxed                             ? builder->getPtrTy()
                        : type->is(BaseType::TY_FUNCTION) ? getFuncValuePairLlvmType()
                                                          : type->getLlvmType());
    layout.sites.push_back(site);
    layout.types.push_back(type);
    layout.boxed.push_back(boxed);
  }
  layout.envStructTy = llvm::StructType::create(theModule->getContext(), envFields,
                                                lambda->getName() + std::string{".env"});
  return layout;
}

auto Codegen::bindLambdaCaptureShadows(llvm::Function* f, SymbolTable* body,
                                       const LambdaCaptureLayout& layout, bool retypeShadows,
                                       llvm::SMRange span) -> void {
  if (layout.empty()) {
    return;
  }
  if (body == nullptr) {
    throw CodegenError(span, "Lambda missing body scope for captures");
  }
  llvm::Argument* envArg = f->getArg(0U);
  envArg->setName("__env");
  for (size_t i = 0; i < layout.outers.size(); ++i) {
    Value* outer = layout.outers[i];
    Value* shadow = body->lookupShallow(outer->getName());
    if (shadow == nullptr || shadow->getClosureSlotOuter() != outer) {
      throw CodegenError(span, "Internal error: missing capture shadow for {}", outer->getName());
    }
    llvm::Value* slot = builder->CreateStructGEP(layout.envStructTy, envArg,
                                                 static_cast<unsigned>(i), outer->getName());
    Type* outerTy = layout.types[i];
    // The slot holds what the outer symbol holds: a class local is a pointer to the object
    // (codegen retypes it so), while the typechecker gave the shadow the class type.
    if (retypeShadows || isLesmaPtrToClass(outerTy)) {
      shadow->setType(outerTy);
    }
    shadow->setStoredInBox(layout.boxed[i]);
    shadow->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
    if (layout.boxed[i]) {
      // The variable itself, in the box the enclosing function shares.
      shadow->setStoresFuncValuePair(layout.sites[i]->getStoresFuncValuePair());
      shadow->setLlvmValue(builder->CreateLoad(builder->getPtrTy(), slot, outer->getName()));
      continue;
    }
    bool const capturesClosure = outerTy->is(BaseType::TY_FUNCTION);
    llvm::Value* loaded = builder->CreateLoad(
        capturesClosure ? getFuncValuePairLlvmType() : outerTy->getLlvmType(), slot);
    if (capturesClosure) {
      shadow->setStoresFuncValuePair(true);
    }
    llvm::AllocaInst* capAlloca =
        createAllocaInEntry(f, loaded->getType(), outer->getName() + ".cap");
    builder->CreateStore(loaded, capAlloca);
    shadow->setLlvmValue(capAlloca);
  }
}

auto Codegen::emitLambdaEnvironment(const LambdaCaptureLayout& layout,
                                    const std::string& destroyKey, const std::string& lambdaName)
    -> llvm::Value* {
  llvm::Value* envSize = builder->getInt64(
      theModule->getDataLayout().getTypeAllocSize(layout.envStructTy).getFixedValue());
  llvm::Value* env = emitArcAlloc(envSize,
                                  getOrCreateArcClosureDestroyFunction(
                                      destroyKey, layout.envStructTy, layout.types, layout.boxed),
                                  lambdaName + ".env");
  for (size_t i = 0; i < layout.sites.size(); ++i) {
    Value* outer = layout.sites[i];
    Type* outerTy = layout.types[i];
    llvm::Value* v = nullptr;
    if (layout.boxed[i]) {
      v = outer->getLlvmValue();
      emitArcRefcount(v, /*release=*/false);
    } else if (outer->getCategory() == ValueCategory::DIRECT_VALUE &&
               !outerTy->is(BaseType::TY_FUNCTION)) {
      // A match binding is the payload value itself, not a slot holding it (every slot-backed
      // local, parameter or global is ADDRESSABLE_STORAGE; a closure binding points at its
      // pair, handled below).
      v = outer->getLlvmValue();
      if (TypeUtils::containsArcManagedValue(outerTy)) {
        emitRetainLoadedValue(outerTy, v, false);
      }
    } else if (outerTy->is(BaseType::TY_FUNCTION)) {
      if (outer->getStoresFuncValuePair()) {
        v = emitFuncValuePairAggregate(outer->getLlvmValue(), outer->getName() + ".v");
      } else {
        // A plain function pointer (named function): no environment.
        llvm::Value* code = outer->getLlvmValue();
        if (!llvm::isa<llvm::Function>(code)) {
          code = builder->CreateLoad(builder->getPtrTy(), code, outer->getName() + ".fn");
        }
        v = emitClosurePairValue(code);
      }
      emitRetainLoadedValue(outerTy, v, true);
    } else {
      v = builder->CreateLoad(outerTy->getLlvmType(), outer->getLlvmValue(),
                              outer->getName() + ".v");
      if (TypeUtils::containsArcManagedValue(outerTy)) {
        emitRetainLoadedValue(outerTy, v, outer->getStoresFuncValuePair());
      }
    }
    builder->CreateStore(
        v, builder->CreateStructGEP(layout.envStructTy, env, static_cast<unsigned>(i), "cap.slot"));
  }
  return env;
}

auto Codegen::bindLambdaSelfName(const LambdaExpr* node, SymbolTable* body, llvm::Function* f,
                                 lesma::Type* fnType, bool takesEnvironment) -> void {
  Value* self = body != nullptr && !node->getSelfName().empty()
                    ? body->lookupShallow(node->getSelfName())
                    : nullptr;
  if (self == nullptr || !self->isLambdaSelfReference() || self->getMutability()) {
    return;
  }
  // Borrowed like a parameter. (A generic lambda's calls to itself specialize the template
  // again; they only take the environment from here.)
  llvm::AllocaInst* selfSlot =
      createAllocaInEntry(f, getFuncValuePairLlvmType(), node->getSelfName() + ".self");
  emitStoreFuncValuePair(selfSlot, f,
                         takesEnvironment ? static_cast<llvm::Value*>(f->getArg(0U))
                                          : llvm::ConstantPointerNull::get(builder->getPtrTy()),
                         takesEnvironment);
  if (fnType->getGenericParams().empty()) {
    self->setType(fnType);
  }
  self->setLlvmValue(selfSlot);
  self->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
  self->setStoresFuncValuePair(true);
  self->setClosureCalleeUsesEnvParameter(takesEnvironment);
}

auto Codegen::visit(const LambdaExpr* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  setDebugLoc(node->getSpan());
  Value* resolved = node->getResolvedSymbol();
  if (resolved == nullptr || resolved->getType() == nullptr ||
      !resolved->getType()->is(BaseType::TY_FUNCTION)) {
    throw CodegenError(node->getSpan(), "Lambda has no resolved function type");
  }
  bool const specializing = !currentGenericTypes.empty();
  if (!resolved->getType()->getGenericParams().empty()) {
    // Compiled per use (specializeLambda), called directly; what it captures is an environment
    // made here, which the variable it initializes holds.
    resolved->setLlvmValue(nullptr);
    LambdaCaptureLayout layout = lambdaCaptureLayout(resolved, specializing, node->getSpan());
    if (layout.empty()) {
      genericLambdaCaptures.erase(resolved);
      return std::make_unique<Value>(*resolved);
    }
    std::string const destroyKey = layout.envStructTy->getName().str();
    llvm::Value* env = emitLambdaEnvironment(layout, destroyKey, resolved->getName());
    genericLambdaCaptures[resolved] = std::move(layout);
    llvm::AllocaInst* pairSlot =
        createAllocaInEntry(builder->GetInsertBlock()->getParent(), getFuncValuePairLlvmType(),
                            resolved->getName() + ".pair");
    emitStoreFuncValuePair(pairSlot, llvm::ConstantPointerNull::get(builder->getPtrTy()), env,
                           true);
    auto out = std::make_unique<Value>(*resolved);
    out->setLlvmValue(pairSlot);
    out->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
    out->setStoresFuncValuePair(true);
    out->setClosureCalleeUsesEnvParameter(true);
    out->setArcOwnedValue(true);
    return out;
  }

  Type* fnType = resolved->getType();
  LambdaCaptureLayout const layout = lambdaCaptureLayout(resolved, specializing, node->getSpan());
  bool const hasCaptures = !layout.empty();
  std::vector<llvm::Type*> paramLLVMTypes;
  if (hasCaptures) {
    paramLLVMTypes.push_back(builder->getPtrTy());
  }
  if (specializing) {
    // Same for the lambda's own signature (`func() -> T` inside `lazy<T>`).
    fnType = substituteTypeForSpecializationEnv(fnType, currentGenericTypes);
  }
  std::vector<Field*> const fields = fnType->getFields();
  for (Field* field : fields) {
    paramLLVMTypes.push_back(getValueLlvmType(field->type));
  }
  Type* retType = fnType->getReturnType();
  if (retType == nullptr) {
    retType = types.primitive(BaseType::TY_VOID, builder->getVoidTy());
    fnType->setReturnType(retType);
  }
  getOrCreateLlvmType(retType);
  // Closures are returned as (code, env) pairs, as from a named function
  // (makeSpecializedFunctionSymbol).
  llvm::Type* llvmReturnType = retType->isOneOf({BaseType::TY_CLASS, BaseType::TY_PTR})
                                   ? builder->getPtrTy()
                               : retType->is(BaseType::TY_FUNCTION) ? getFuncValuePairLlvmType()
                                                                    : retType->getLlvmType();
  // An import's private functions become hidden externals (compileModule), so the name carries
  // the module's prefix: two imported modules each have a `__lambda_0`.
  std::string const lambdaName =
      alias.empty() ? resolved->getName() : fmt::format("{}:{}", alias, resolved->getName());
  llvm::FunctionType* llvmFnType = FunctionType::get(llvmReturnType, paramLLVMTypes, false);
  Function* f =
      Function::Create(llvmFnType, llvm::GlobalValue::PrivateLinkage, lambdaName, *theModule);
  f->addFnAttr(llvm::Attribute::NoUnwind);
  resolved->setLlvmValue(f);
  resolved->setMangledName(lambdaName);
  resolved->setClosureCalleeUsesEnvParameter(hasCaptures);

  llvm::BasicBlock* resumeBlock = builder->GetInsertBlock();
  SymbolTable* savedScope = scope;
  Value* savedCurrentFunction = currentFunction;
  // A lambda inside an async function is an ordinary function.
  std::optional<CoroutineState> enclosingCoroutine = std::move(coroutine);
  coroutine.reset();
  llvm::scope_exit restoreCoroutine(
      [this, &enclosingCoroutine] { coroutine = std::move(enclosingCoroutine); });
  SymbolTable* body = remapCodegenTemplateBodyScope(resolved->getBodyScope());
  scope = body != nullptr ? body : savedScope;
  beginFunctionBody(resolved, f);
  setDebugLoc(node->getSpan());

  bindLambdaCaptureShadows(f, body, layout, specializing, node->getSpan());
  // `args: A...`: the parameters from the pack's on are gathered into the tuple `args` is.
  Field const* packField =
      specializing && resolved->getType()->endsInPackSpread()
          ? resolved->getType()->getField(resolved->getType()->getFieldCount() - 1U)
          : nullptr;
  size_t const packStart =
      packField != nullptr ? resolved->getType()->getFieldCount() - 1U : fields.size();
  std::vector<llvm::Argument*> packArgs;
  unsigned argIdx = hasCaptures ? 1U : 0U;
  for (size_t fieldIndex = 0; fieldIndex < fields.size(); ++fieldIndex) {
    Field* field = fields[fieldIndex];
    auto* arg = f->getArg(argIdx++);
    if (fieldIndex >= packStart) {
      packArgs.push_back(arg);
      continue;
    }
    Value* paramSymbol = scope->lookup(field->name);
    if (paramSymbol == nullptr) {
      continue;
    }
    if (specializing) {
      // The cloned symbol has the template's type (`T`); the signature has the specialized one
      // (`*V`, so `x < y` finds V's operator, rather than comparing V by value).
      paramSymbol->setType(field->type);
    }
    if (field->type != nullptr && field->type->is(BaseType::TY_FUNCTION) &&
        arg->getType()->isPointerTy()) {
      // A function argument arrives as a pointer to its closure pair: that is the parameter's
      // storage, as in a named function (defineFunction).
      paramSymbol->setStoresFuncValuePair(true);
      paramSymbol->setLlvmValue(arg);
      paramSymbol->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
      continue;
    }
    llvm::AllocaInst* alloca = createAllocaInEntry(f, arg->getType(), field->name);
    builder->CreateStore(arg, alloca);
    paramSymbol->setLlvmValue(alloca);
  }
  if (packField != nullptr) {
    bindLambdaPackParameter(f, node->getSpan(), packField, packArgs);
  }
  bindLambdaSelfName(node, body, f, fnType, hasCaptures);

  emitLambdaBody(result, node, retType, "Lambda expression body did not produce a value");
  verifyFunctionOrThrow(*f, node->getSpan(), "Invalid lambda function " + lambdaName);
  scope = savedScope;
  currentFunction = savedCurrentFunction;
  endFunctionBody(resumeBlock);

  llvm::AllocaInst* pairSlot = createAllocaInEntry(
      resumeBlock->getParent(), getFuncValuePairLlvmType(), lambdaName + ".pair");
  llvm::Value* envStoreVal = llvm::ConstantPointerNull::get(builder->getPtrTy());
  if (hasCaptures) {
    // Keyed by the emitted function (unique per specialization), not the lambda's source name.
    envStoreVal = emitLambdaEnvironment(layout, f->getName().str(), lambdaName);
  }
  emitStoreFuncValuePair(pairSlot, f, envStoreVal, hasCaptures);

  auto out = std::make_unique<Value>("", fnType, pairSlot);
  out->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
  out->setStoresFuncValuePair(true);
  out->setClosureCalleeUsesEnvParameter(hasCaptures);
  out->setArcOwnedValue(hasCaptures);
  return out;
}

auto Codegen::bindLambdaPackParameter(llvm::Function* f, llvm::SMRange span, const Field* packField,
                                      const std::vector<llvm::Argument*>& packArgs) -> void {
  auto bound = currentGenericTypes.find(packField->type->getGenericName());
  if (bound == currentGenericTypes.end() || bound->second == nullptr ||
      !bound->second->is(BaseType::TY_TUPLE) || bound->second->getFieldCount() != packArgs.size()) {
    throw CodegenError(span, "The pack {} has no tuple in this specialization",
                       packField->type->getGenericName());
  }
  lesma::Type* tuple = bound->second;
  auto* structTy = llvm::cast<llvm::StructType>(getOrCreateLlvmType(tuple));
  llvm::Value* aggregate = llvm::UndefValue::get(structTy);
  for (size_t i = 0; i < packArgs.size(); ++i) {
    llvm::Value* element = packArgs[i];
    lesma::Type* elementType = tuple->getField(i)->type;
    if (elementType != nullptr && elementType->is(BaseType::TY_FUNCTION) &&
        element->getType()->isPointerTy()) {
      // A function argument arrives as a pointer to its closure pair; the tuple holds the pair.
      element = builder->CreateLoad(getFuncValuePairLlvmType(), element, packField->name + ".fn");
    }
    aggregate =
        builder->CreateInsertValue(aggregate, element, static_cast<unsigned>(i), packField->name);
  }
  // Like the parameters it is made of, the tuple is borrowed from the caller: no retains.
  llvm::AllocaInst* slot = createAllocaInEntry(f, structTy, packField->name);
  builder->CreateStore(aggregate, slot);
  Value* symbol = scope->lookup(packField->name);
  if (symbol == nullptr) {
    return;
  }
  symbol->setType(tuple);
  symbol->setLlvmValue(slot);
  symbol->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
}

auto Codegen::symbolUsesDirectLlvmValue(const lesma::Value* symbol) const -> bool {
  return symbol != nullptr && symbol->usesDirectLlvmValue();
}

auto Codegen::materializeSymbolValue(lesma::Value* symbol) -> std::unique_ptr<lesma::Value> {
  if (symbol == nullptr) {
    return nullptr;
  }

  if (symbol->getStoresFuncValuePair()) {
    return std::make_unique<Value>(*symbol);
  }

  Type* lesmaTy = symbol->getType();
  lesmaTy = substituteCurrentGenerics(lesmaTy);
  if (lesmaTy == nullptr) {
    throw CodegenError({}, "Symbol {} has no type for materialization", symbol->getName());
  }
  getOrCreateLlvmType(lesmaTy);
  if (lesmaTy->is(BaseType::TY_UNION)) {
    if (std::optional<unsigned> const idx = lookupUnionNarrowVariant(symbol)) {
      Type* memTy = lesmaTy->getUnionMembers().at(*idx);
      getOrCreateLlvmType(memTy);
      llvm::Value* v = emitUnionPayloadLoadFromSlot(symbol->getLlvmValue(), lesmaTy, memTy);
      return std::make_unique<Value>("", memTy, v);
    }
  }
  if (symbolUsesDirectLlvmValue(symbol)) {
    auto out = std::make_unique<Value>(*symbol);
    out->setType(lesmaTy);
    return out;
  }
  // `platform.os` and the like, imported by name or read in their own module: the target's value.
  if (llvm::isa_and_present<llvm::GlobalVariable>(symbol->getLlvmValue())) {
    if (llvm::Constant* platformValue =
            targetPlatformValue(symbol->getDeclarationFilePath(), symbol->getName(), lesmaTy)) {
      return std::make_unique<Value>("", lesmaTy, platformValue);
    }
  }

  llvm::Type* llvmTy =
      lesmaTy->is(BaseType::TY_VOID) ? getVoidValueLlvmType() : lesmaTy->getLlvmType();
  if (llvmTy == nullptr) {
    throw CodegenError({}, "No LLVM type for symbol {} after specialization", symbol->getName());
  }
  llvm::Value* llvmVal = builder->CreateLoad(llvmTy, symbol->getLlvmValue());
  return std::make_unique<Value>("", lesmaTy, llvmVal);
}

auto Codegen::getMangledName(llvm::SMRange span, std::string funcName,
                             const std::vector<lesma::Type*>& paramTypes, bool isMethodFlag,
                             std::string alias) -> std::string {
  alias = alias.empty() ? this->alias : alias;
  std::string name = (alias.empty() ? "" : "&" + alias + "=>") +
                     (selfSymbol != nullptr && isMethodFlag
                          ? selfSymbol->getName() + "::" + std::move(funcName) + ":"
                          : "." + std::move(funcName) + ":");
  llvm::ListSeparator separator(",");
  for (auto* paramType : paramTypes) {
    name += separator;
    name += MangleUtils::getTypeMangledName(span, paramType);
  }
  return name;
}
