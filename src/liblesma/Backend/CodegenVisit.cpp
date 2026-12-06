#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <exception>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <ranges>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include <llvm/ADT/APFloat.h>
#include <llvm/ADT/ScopeExit.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/SmallVector.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/ExecutionEngine/Orc/ExecutionUtils.h>
#include <llvm/ExecutionEngine/Orc/JITTargetMachineBuilder.h>
#include <llvm/ExecutionEngine/Orc/LLJIT.h>
#include <llvm/ExecutionEngine/Orc/ThreadSafeModule.h>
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
#include <llvm/IR/Intrinsics.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Value.h>
#include <llvm/IR/Verifier.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/CodeGen.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/SourceMgr.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/Target/TargetOptions.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/Transforms/Utils/ModuleUtils.h>
#include <llvm/Transforms/Utils/ValueMapper.h>

#include "Codegen.h"
#include <nameof.hpp>

#include "liblesma/AST/AST.h"
#include "liblesma/Backend/CodegenError.h"
#include "liblesma/Backend/CodegenRuntimeNames.h"
#include "liblesma/Backend/CodegenTypeUtils.h"
#include "liblesma/Backend/MangleUtils.h"
#include "liblesma/Common/IntegerLiteralParse.h"
#include "liblesma/Common/OperatorUtils.h"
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
  InitializeNativeTarget();
  InitializeNativeTargetAsmPrinter();
  InitializeNativeTargetAsmParser();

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
  targetMachine = initializeTargetMachine();
  theModule = initializeModule();
  if (jit) {
    if (program->jit == nullptr) {
      program->jit = initializeJit();
    }
    theJit = program->jit.get();
  }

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
  specializationHomeScopes.push_back(specializationEnvs.contains(value) &&
                                             templateBodyScope != nullptr
                                         ? templateBodyScope->getParent()
                                         : nullptr);
  struct HomeScopeGuard {
    std::vector<SymbolTable*>& stack;
    ~HomeScopeGuard() { stack.pop_back(); }
  } const homeScopeGuard{specializationHomeScopes};
  if (scope != nullptr && specializationEnvs.contains(value)) {
    currentGenericTypes = specializationEnvs.at(value);
    std::unordered_map<SymbolTable*, SymbolTable*> clonedScopeMap;
    auto clonedRoot = templateBodyScope->cloneSubtreeForCodegen(savedScope, clonedScopeMap);
    clonedRoot->remapValueBodyScopesForCodegenClone(clonedScopeMap);
    scope = savedScope->attachClonedChild(node->getName() + ".specialized", std::move(clonedRoot));
    codegenTemplateBodyScopeRemap = std::move(clonedScopeMap);
    for (const auto& [genericName, genericType] : currentGenericTypes) {
      if (genericType == nullptr) {
        continue;
      }
      bool alreadySeeded = false;
      for (auto* symbol : scope->getSymbols()) {
        if (symbol != nullptr && symbol->getName() == genericName) {
          alreadySeeded = true;
          break;
        }
      }
      if (alreadySeeded) {
        continue;
      }
      auto typeSymbol = std::make_unique<Value>(genericName, genericType);
      typeSymbol->setCategory(ValueCategory::TYPE_SYMBOL);
      typeSymbol->setDeclarationKind(ValueDeclarationKind::TYPE_PARAMETER);
      scope->insertSymbol(std::move(typeSymbol));
    }
  }
  if (scope == nullptr) {
    scope = savedScope->createChildBlock(node->getName());
  }
  auto lookupInCurrentScope = [this](const std::string& name) -> Value* {
    for (auto* symbol : scope->getSymbols()) {
      if (symbol->getName() == name) {
        return symbol;
      }
    }
    return nullptr;
  };
  currentFunction = value;
  deferStack.emplace_back();
  pushDeferBaseline();
  pushArcOwnedSlotFrame();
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

  BasicBlock* entry = BasicBlock::Create(theModule->getContext(), "entry", f);
  builder->SetInsertPoint(entry);
  setDebugLoc(node->getBody()->getSpan());

  llvm::DIFile* declFile = moduleDiFile;
  unsigned declLine = 1U;
  if (node->getSpan().isValid() && node->getSpan().Start.isValid()) {
    unsigned const bid = sourceManager->FindBufferContainingLoc(node->getSpan().Start);
    if (bid != 0U) {
      declFile = getOrCreateDiFileForBuffer(bid);
    }
    declLine = sourceManager->getLineAndColumn(node->getSpan().Start).first;
  }

  int fieldIndex = 0;
  for (const auto& field : value->getType()->getFields()) {
    auto* param = f->getArg(fieldIndex);
    std::string paramName;

    if (field->name == "self") {
      paramName = "self";
    } else {
      size_t const paramIndex = param->getArgNo() - (usesImplicitSelfParam ? 1U : 0U);
      if (paramIndex < node->getParameters().size()) {
        paramName = node->getParameters()[paramIndex]->name;
      } else {
        paramName = field->name;
      }
    }
    param->setName(paramName);

    Value* existingParam = lookupInCurrentScope(paramName);
    if (field->type != nullptr && field->type->is(BaseType::TY_FUNCTION) &&
        existingParam != nullptr && existingParam->getStoresFuncValuePair()) {
      existingParam->setType(field->type);
      existingParam->setLlvmValue(param);
      existingParam->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
      emitParameterDebugDeclare(f, param, paramName, static_cast<unsigned>(fieldIndex + 1),
                                declFile, declLine, param->getType(), nullptr);
      if (coroutine.has_value()) {
        ownCoroutineParameter(f, existingParam);
      }
      fieldIndex++;
      continue;
    }

    llvm::Value* ptr = builder->CreateAlloca(param->getType(), nullptr, param->getName() + "_ptr");
    llvm::Instruction* storeParam = builder->CreateStore(param, ptr);
    emitParameterDebugDeclare(f, ptr, paramName, static_cast<unsigned>(fieldIndex + 1), declFile,
                              declLine, param->getType(), storeParam);

    Value* paramSymbol = existingParam;
    if (existingParam != nullptr && existingParam->getLlvmValue() == nullptr) {
      existingParam->setType(field->type);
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

    fieldIndex++;
  }

  // Vtable pointer is set at the allocation site (`ClassName(...)` / malloc) for the concrete
  // class. Do not re-emit here: a base `super.new(self)` would otherwise overwrite a derived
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

  deferStack.pop_back();
  deferBaselineStack.pop();
  finishCoroutine();

  // Check for well-formness of all BBs. In particular, look for
  // any unterminated BB and try to add a Return to it.
  for (BasicBlock& bb : *f) {
    if (bb.hasTerminator()) {
      continue; // Well-formed
    }
    if (&bb != &f->getEntryBlock() && llvm::pred_empty(&bb)) {
      builder->SetInsertPoint(&bb); // dead code after every path returned or broke out
      builder->CreateUnreachable();
      continue;
    }

    if (value->getType()->getReturnType()->is(BaseType::TY_VOID)) {
      // Make implicit return of void Function explicit.
      builder->SetInsertPoint(&bb);
      emitReleaseCurrentArcOwnedSlots();
      builder->CreateRetVoid();
    } else {
      throw CodegenError(node->getSpan(), "Function {} does not always return a result",
                         node->getName());
    }
  }

  isReturn = false;

  verifyFunctionOrThrow(*f, node->getSpan(), "Invalid function " + node->getName());

  // Insert Function to Symbol Table
  codegenTemplateBodyScopeRemap.clear();
  scope = savedScope;
  currentGenericTypes = std::move(savedGenerics);
  popArcOwnedSlotFrame(false);

  currentFunction = nullptr;

  // Reset Insert Point to Top Level
  builder->SetInsertPoint(&topLevelFunc->back());
  // Clear stale DILocation so top-level IR does not inherit the last function's DISubprogram.
  builder->SetCurrentDebugLocation(llvm::DebugLoc());
}

auto Codegen::remapCodegenTemplateBodyScope(SymbolTable* t) const -> SymbolTable* {
  if (t == nullptr) {
    return nullptr;
  }
  if (auto it = codegenTemplateBodyScopeRemap.find(t); it != codegenTemplateBodyScopeRemap.end()) {
    return it->second;
  }
  return t;
}

auto Codegen::defineLambdaFunction(std::unique_ptr<lesma::Value>& result, lesma::Value* value,
                                   const LambdaExpr* node) -> void {
  SymbolTable* savedScope = scope;
  scope = value->getBodyScope();
  if (scope != nullptr) {
    scope = remapCodegenTemplateBodyScope(scope);
  }
  if (scope == nullptr) {
    scope = savedScope->createChildBlock("lambda_spec");
  }
  auto lookupInCurrentScope = [this](const std::string& name) -> Value* {
    for (auto* symbol : scope->getSymbols()) {
      if (symbol->getName() == name) {
        return symbol;
      }
    }
    return nullptr;
  };
  currentFunction = value;
  deferStack.emplace_back();
  pushDeferBaseline();
  pushArcOwnedSlotFrame();
  // A lambda inside an async function is an ordinary function.
  std::optional<CoroutineState> enclosingCoroutine = std::move(coroutine);
  coroutine.reset();
  llvm::scope_exit restoreCoroutine(
      [this, &enclosingCoroutine] { coroutine = std::move(enclosingCoroutine); });

  if (value->getLlvmValue() == nullptr) {
    throw CodegenError(node->getSpan(), "Lambda specialization has no LLVM function");
  }
  auto* f = llvm::cast<Function>(value->getLlvmValue());

  BasicBlock* entry = BasicBlock::Create(theModule->getContext(), "entry", f);
  builder->SetInsertPoint(entry);
  llvm::SMRange const bodySpan = node->isExpressionBody() ? node->getExpressionBody()->getSpan()
                                                          : node->getBlockBody()->getSpan();
  setDebugLoc(bodySpan);

  llvm::DIFile* declFile = moduleDiFile;
  unsigned declLine = 1U;
  if (node->getSpan().isValid() && node->getSpan().Start.isValid()) {
    unsigned const bid = sourceManager->FindBufferContainingLoc(node->getSpan().Start);
    if (bid != 0U) {
      declFile = getOrCreateDiFileForBuffer(bid);
    }
    declLine = sourceManager->getLineAndColumn(node->getSpan().Start).first;
  }

  int fieldIndex = 0;
  for (const auto& field : value->getType()->getFields()) {
    auto* param = f->getArg(fieldIndex);
    std::string paramName = field->name;
    if (fieldIndex < static_cast<int>(node->getParameters().size())) {
      paramName = node->getParameters()[static_cast<size_t>(fieldIndex)]->name;
    }
    param->setName(paramName);

    Value* existingParam = lookupInCurrentScope(paramName);
    if (field->type != nullptr && field->type->is(BaseType::TY_FUNCTION) &&
        existingParam != nullptr && existingParam->getStoresFuncValuePair()) {
      existingParam->setLlvmValue(param);
      existingParam->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
      emitParameterDebugDeclare(f, param, paramName, static_cast<unsigned>(fieldIndex + 1),
                                declFile, declLine, param->getType(), nullptr);
      fieldIndex++;
      continue;
    }

    llvm::Value* ptr = builder->CreateAlloca(param->getType(), nullptr, param->getName() + "_ptr");
    llvm::Instruction* storeParam = builder->CreateStore(param, ptr);
    emitParameterDebugDeclare(f, ptr, paramName, static_cast<unsigned>(fieldIndex + 1), declFile,
                              declLine, param->getType(), storeParam);

    if (existingParam != nullptr && existingParam->getLlvmValue() == nullptr) {
      existingParam->setLlvmValue(ptr);
      existingParam->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
    } else {
      auto sym = std::make_unique<Value>(field->name, field->type, ptr);
      sym->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
      scope->insertSymbol(std::move(sym));
    }

    fieldIndex++;
  }

  if (node->isExpressionBody()) {
    result = node->getExpressionBody()->accept(*this);
    llvm::Value* rv = result != nullptr ? result->getLlvmValue() : nullptr;
    Type* rt = value->getType()->getReturnType();
    flushDeferredFramesForReturn();
    if (rt != nullptr && rt->is(BaseType::TY_VOID)) {
      emitReleaseCurrentArcOwnedSlots();
      builder->CreateRetVoid();
    } else {
      if (rv == nullptr) {
        throw CodegenError(node->getSpan(), "Lambda body did not produce a value");
      }
      if (!result->getArcOwnedValue() && TypeUtils::containsArcManagedValue(rt)) {
        emitRetainLoadedValue(rt, rv, result->getStoresFuncValuePair());
      }
      emitReleaseCurrentArcOwnedSlots();
      builder->CreateRet(rv);
    }
  } else if (node->getBlockBody() != nullptr) {
    result = node->getBlockBody()->accept(*this);
    if (!builder->GetInsertBlock()->hasTerminator()) {
      Type* rt = value->getType()->getReturnType();
      if (rt != nullptr && rt->is(BaseType::TY_VOID)) {
        flushDeferredFramesForReturn();
        emitReleaseCurrentArcOwnedSlots();
        builder->CreateRetVoid();
      } else {
        throw CodegenError(node->getSpan(), "Non-void lambda may reach end without returning");
      }
    }
  }

  deferStack.pop_back();
  deferBaselineStack.pop();

  for (BasicBlock& bb : *f) {
    if (bb.hasTerminator()) {
      continue;
    }
    if (value->getType()->getReturnType()->is(BaseType::TY_VOID)) {
      builder->SetInsertPoint(&bb);
      emitReleaseCurrentArcOwnedSlots();
      builder->CreateRetVoid();
    } else {
      throw CodegenError(node->getSpan(), "Lambda does not always return a result");
    }
  }

  popArcOwnedSlotFrame(false);

  isReturn = false;
  verifyFunctionOrThrow(*f, node->getSpan(), "Invalid specialized lambda");

  scope = savedScope;
  currentFunction = nullptr;
  builder->SetInsertPoint(&topLevelFunc->back());
  builder->SetCurrentDebugLocation(llvm::DebugLoc());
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
    result = elem->accept(*this);
  }
  // Names this block re-declared mean the outer declaration again after it.
  while (blockRebindings.size() > rebindingDepth) {
    BlockRebinding const& rebinding = blockRebindings.back();
    rebinding.symbol->setLlvmValue(rebinding.storage);
    rebinding.symbol->setType(rebinding.type);
    rebinding.symbol->setMutable(rebinding.isMutable);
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
  if (type->is(BaseType::TY_GENERIC)) {
    return true;
  }
  if (type->isOneOf({BaseType::TY_PTR, BaseType::TY_ARRAY})) {
    return typeContainsUnboundGenericImpl(type->getElementType(), active);
  }
  if (type->is(BaseType::TY_CLASS)) {
    if (active.contains(type)) {
      return false;
    }
    active.insert(type);
    bool any = false;
    for (Field* f : type->getFields()) {
      if (typeContainsUnboundGenericImpl(f->type, active)) {
        any = true;
        break;
      }
    }
    if (!any) {
      for (Field* f : type->getStaticFields()) {
        if (typeContainsUnboundGenericImpl(f->type, active)) {
          any = true;
          break;
        }
      }
    }
    active.erase(type);
    return any;
  }
  if (type->is(BaseType::TY_FUNCTION)) {
    for (Field* f : type->getFields()) {
      if (typeContainsUnboundGenericImpl(f->type, active)) {
        return true;
      }
    }
    return typeContainsUnboundGenericImpl(type->getReturnType(), active);
  }
  if (type->is(BaseType::TY_TUPLE)) {
    for (Field* f : type->getFields()) {
      if (typeContainsUnboundGenericImpl(f->type, active)) {
        return true;
      }
    }
    return false;
  }
  if (type->is(BaseType::TY_UNION)) {
    for (lesma::Type* m : type->getUnionMembers()) {
      if (typeContainsUnboundGenericImpl(m, active)) {
        return true;
      }
    }
    return false;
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

auto Codegen::isLesmaPtrToClass(lesma::Type* t) -> bool {
  return t != nullptr && t->is(BaseType::TY_PTR) && t->getElementType() != nullptr &&
         t->getElementType()->is(BaseType::TY_CLASS);
}

auto Codegen::llvmStorageTypeForVarSlot(lesma::Type* storedType, lesma::Value* existing)
    -> llvm::Type* {
  const bool ptrToClass = isLesmaPtrToClass(storedType);
  llvm::Type* storageLlvmTy = (storedType->is(BaseType::TY_CLASS) || ptrToClass)
                                  ? builder->getPtrTy()
                                  : storedType->getLlvmType();
  if (existing != nullptr && storedType->is(BaseType::TY_FUNCTION) &&
      existing->getStoresFuncValuePair()) {
    storageLlvmTy = getFuncValuePairLlvmType();
  }
  return storageLlvmTy;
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
  llvm::Value* storedValue = nullptr;
  bool storedOwnsArcValue = valueForStore->getArcOwnedValue();
  const bool ptrToClass = isLesmaPtrToClass(storedType);
  if (ptrToClass && valueForStore->getType() != nullptr &&
      valueForStore->getType()->is(BaseType::TY_PTR)) {
    storedValue = valueForStore->getLlvmValue();
  } else {
    lesma::Type* castTarget = ptrToClass ? storedType->getElementType() : storedType;
    auto castVal = cast(result, span, valueForStore, castTarget);
    storedValue = castVal->getLlvmValue();
    storedOwnsArcValue = castVal->getArcOwnedValue();
  }
  if (!storedOwnsArcValue && TypeUtils::containsArcManagedValue(storedType)) {
    if (!releasePrevious) {
      if (llvm::Function* retainFn = getOrCreateArcStorageRetainFunction(storedType);
          retainFn != nullptr) {
        llvm::Instruction* storeInst = builder->CreateStore(storedValue, destPtr);
        auto* retainTy =
            llvm::FunctionType::get(builder->getVoidTy(), {builder->getPtrTy()}, false);
        builder->CreateCall(retainTy, retainFn, {destPtr});
        return storeInst;
      }
    }
    emitRetainLoadedValue(storedType, storedValue, destStoresFuncValuePair);
  }
  if (releasePrevious && TypeUtils::containsArcManagedValue(storedType)) {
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
  const bool ptrToClass = isLesmaPtrToClass(storedType);
  llvm::Value* storedValue = nullptr;
  bool storedOwnsArcValue = valueResult->getArcOwnedValue();
  if (valueResult->getLlvmValue() == nullptr && storedType->is(BaseType::TY_FUNCTION) &&
      !storedType->getGenericParams().empty()) {
    storedValue = llvm::ConstantAggregateZero::get(getFuncValuePairLlvmType());
  } else if (storedType->is(BaseType::TY_FUNCTION) && valueResult->getLlvmValue() != nullptr &&
             valueResult->getLlvmValue()->getType() == getFuncValuePairLlvmType()) {
    storedValue = valueResult->getLlvmValue();
  } else if (valueResult->getStoresFuncValuePair() && storedType->is(BaseType::TY_FUNCTION)) {
    llvm::StructType* pt = getFuncValuePairLlvmType();
    storedValue = builder->CreateLoad(pt, valueResult->getLlvmValue(), dbgName + ".fnpair.load");
  } else if (ptrToClass && valueResult->getType() != nullptr &&
             valueResult->getType()->is(BaseType::TY_PTR)) {
    storedValue = valueResult->getLlvmValue();
  } else {
    lesma::Type* castTarget = ptrToClass ? storedType->getElementType() : storedType;
    auto castVal = cast(result, node->getSpan(), valueResult.get(), castTarget);
    storedValue = castVal->getLlvmValue();
    storedOwnsArcValue = castVal->getArcOwnedValue();
  }
  if (!storedOwnsArcValue && TypeUtils::containsArcManagedValue(storedType)) {
    if (llvm::Function* retainFn = getOrCreateArcStorageRetainFunction(storedType);
        retainFn != nullptr) {
      llvm::Instruction* storeInst = builder->CreateStore(storedValue, destPtr);
      auto* retainTy = llvm::FunctionType::get(builder->getVoidTy(), {builder->getPtrTy()}, false);
      builder->CreateCall(retainTy, retainFn, {destPtr});
      return storeInst;
    }
    emitRetainLoadedValue(storedType, storedValue, destStoresFuncValuePair);
  }
  return builder->CreateStore(storedValue, destPtr);
}

auto Codegen::visit(const VarDecl* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  setDebugLoc(node->getSpan());
  std::vector<Literal*> const unpackNames = node->getVarLiterals();
  if (unpackNames.size() > 1U) {
    std::unique_ptr<lesma::Value> valueResult;
    if (node->getValue() != nullptr) {
      result = node->getValue()->accept(*this);
      valueResult = std::move(result);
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
      lesma::Value* existing = nullptr;
      for (Value* symbol : scope->getSymbols()) {
        if (symbol->getName() == elemName &&
            (symbol->getType() == nullptr || !symbol->getType()->is(BaseType::TY_IMPORT))) {
          existing = symbol;
          break;
        }
      }
      if (existing == nullptr && currentGenericTypes.empty() && i < resolvedUnpack.size()) {
        existing = resolvedUnpack[i];
      }
      if (existing == nullptr) {
        auto binding = std::make_unique<Value>(elemName, elemTy);
        binding->setDeclarationKind(ValueDeclarationKind::VARIABLE);
        existing = binding.get();
        scope->insertSymbol(std::move(binding));
      }
      llvm::Type* allocaTy = llvmStorageTypeForVarSlot(elemTy, existing);
      llvm::AllocaInst* ptr = createAllocaInEntry(parentFct, allocaTy, elemName);
      emitEntryNullInit(ptr, allocaTy);
      lesma::Type* storedType = elemTy;
      if (elemTy->is(BaseType::TY_CLASS)) {
        lesma::Type* ptrType = types.pointerTo(elemTy, builder->getPtrTy());
        storedType = ptrType;
        if (existing != nullptr) {
          existing->setType(ptrType);
        }
      }
      registerArcOwnedSlot(ptr, storedType,
                           existing != nullptr && existing->getStoresFuncValuePair());
      releaseLoopSlotBeforeReinit(ptr, storedType,
                                  existing != nullptr && existing->getStoresFuncValuePair());
      auto unpacked = std::make_unique<Value>("", storedType, ev);
      // Destructuring an owned tuple (a call's +1 result) moves each element into its binding;
      // a borrowed one (a variable) is retained by the store.
      unpacked->setArcOwnedValue(valueResult->getArcOwnedValue() &&
                                 TypeUtils::containsArcManagedValue(elemTy));
      llvm::Instruction* st =
          emitSimpleClassPtrOrCastStore(result, node->getSpan(), ptr, unpacked, storedType, false,
                                        existing != nullptr && existing->getStoresFuncValuePair());
      emitAutoVarDebugDeclare(llvm::cast<llvm::AllocaInst>(ptr), elemName, node->getSpan(), st);
      if (existing != nullptr) {
        existing->setLlvmValue(ptr);
        existing->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
        existing->setMutable(node->getMutability());
      }
    }
    return result;
  }

  const std::string name = node->getIdentifier()->getValue();
  auto* existing = [&]() -> Value* {
    for (auto* symbol : scope->getSymbols()) {
      // A module scope also names what its imports export (the prelude's `list.len` makes a
      // `len` import symbol): `let len = 3` declares a variable, not that.
      if (symbol->getName() == name &&
          (symbol->getType() == nullptr || !symbol->getType()->is(BaseType::TY_IMPORT))) {
        return symbol;
      }
    }
    return nullptr;
  }();

  if (existing != nullptr && existing->getLlvmValue() == nullptr) {
    // Reuse symbol from typecheck; fill in LLVM value
    lesma::Type* type = existing->getType();
    std::unique_ptr<lesma::Value> valueResult;
    if (node->getValue() != nullptr) {
      result = node->getValue()->accept(*this);
      valueResult = std::move(result);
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
    if (type != nullptr && !currentGenericTypes.empty() && typeContainsUnboundGeneric(type)) {
      type = substituteTypeForSpecializationEnv(type, currentGenericTypes);
    }
    if (type != nullptr && existing->getType() != type &&
        !(type->is(BaseType::TY_CLASS) ||
          (type->is(BaseType::TY_PTR) && type->getElementType() != nullptr &&
           type->getElementType()->is(BaseType::TY_CLASS)))) {
      existing->setType(type);
    }
    const bool polyFuncStoredAsPair =
        type->is(BaseType::TY_FUNCTION) && existing->getStoresFuncValuePair() &&
        (!type->getGenericParams().empty() || typeContainsUnboundGeneric(type));
    if (!polyFuncStoredAsPair) {
      getOrCreateLlvmType(type);
    }
    if (type->is(BaseType::TY_CLASS)) {
      lesma::Type* ptrType = types.pointerTo(type, builder->getPtrTy());
      existing->setType(ptrType);
    } else if (type->is(BaseType::TY_PTR) && type->getElementType() != nullptr &&
               type->getElementType()->is(BaseType::TY_CLASS)) {
      // Value was e.g. *Foo<int> while typecheck left *Foo<T> on the symbol.
      existing->setType(type);
    }
    lesma::Type* storedType = existing->getType();
    llvm::Type* storageLlvmTy = llvmStorageTypeForVarSlot(storedType, existing);

    // Exported variables, and top-level ones functions use, live in module globals: a slot in
    // the top-level code is not reachable from other functions.
    bool const needsModuleStorage = existing->isReferencedFromFunction() &&
                                    builder->GetInsertBlock() != nullptr &&
                                    builder->GetInsertBlock()->getParent() == topLevelFunc;
    if (node->isExported() || needsModuleStorage) {
      std::string const mangled = MangleUtils::getGlobalVariableSymbolName(
          filename.empty() ? std::string() : normalizeResolvedFilesystemPath(filename), name);
      llvm::GlobalVariable* gv = theModule->getGlobalVariable(mangled, true);
      if (gv == nullptr) {
        gv = new llvm::GlobalVariable(*theModule, storageLlvmTy, false,
                                      node->isExported() ? llvm::GlobalValue::ExternalLinkage
                                                         : llvm::GlobalValue::InternalLinkage,
                                      llvm::Constant::getNullValue(storageLlvmTy), mangled);
      }
      existing->setLlvmValue(gv);
      existing->setMangledName(mangled);
      existing->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
      existing->setMutable(node->getMutability());
      registerModuleArcRoot(gv, storedType, filename + "::" + name,
                            existing->getStoresFuncValuePair());
      if (valueResult != nullptr) {
        emitSimpleClassPtrOrCastStore(result, node->getSpan(), gv, valueResult, storedType, false,
                                      existing->getStoresFuncValuePair());
      }
      return result;
    }

    llvm::Function* parentFct = builder->GetInsertBlock()->getParent();
    llvm::AllocaInst* ptr = createAllocaInEntry(parentFct, storageLlvmTy, name);
    emitEntryNullInit(ptr, storageLlvmTy);
    existing->setLlvmValue(ptr);
    existing->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
    existing->setMutable(node->getMutability());
    registerArcOwnedSlot(ptr, storedType, existing->getStoresFuncValuePair());
    releaseLoopSlotBeforeReinit(ptr, storedType, existing->getStoresFuncValuePair());
    if (valueResult != nullptr) {
      llvm::Instruction* const st = emitExistingVarSlotInitializerStore(
          result, node, ptr, valueResult, storedType, name, existing->getStoresFuncValuePair());
      emitAutoVarDebugDeclare(llvm::cast<llvm::AllocaInst>(ptr), name, node->getSpan(), st);
    } else {
      builder->CreateStore(llvm::Constant::getNullValue(storageLlvmTy), ptr);
      emitAutoVarDebugDeclare(llvm::cast<llvm::AllocaInst>(ptr), name, node->getSpan(), nullptr);
    }
    if (node->getValue() != nullptr) {
      if (valueResult != nullptr && storedType->is(BaseType::TY_FUNCTION) &&
          valueResult->getStoresFuncValuePair() &&
          valueResult->getClosureCalleeUsesEnvParameter()) {
        existing->setClosureCalleeUsesEnvParameter(valueResult->getClosureCalleeUsesEnvParameter());
      } else if (auto* le = llvm::dyn_cast_if_present<LambdaExpr>(node->getValue())) {
        if (Value* rs = le->getResolvedSymbol(); rs != nullptr) {
          existing->setClosureCalleeUsesEnvParameter(rs->getClosureCalleeUsesEnvParameter());
        }
      } else if (llvm::dyn_cast_if_present<FuncCall>(node->getValue()) != nullptr &&
                 storedType->is(BaseType::TY_FUNCTION)) {
        existing->setClosureCalleeUsesEnvParameter(true);
      }
    }
    return result;
  }

  lesma::Type* type = nullptr;
  std::unique_ptr<lesma::Value> val;

  if (node->getValue() != nullptr) {
    result = node->getValue()->accept(*this);
    val = std::move(result);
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
  llvm::AllocaInst* ptr = createAllocaInEntry(parentFct, type->getLlvmType(), name);
  emitEntryNullInit(ptr, type->getLlvmType());

  if (type->is(BaseType::TY_CLASS)) {
    type = types.pointerTo(type, builder->getPtrTy());
  }
  if (existing != nullptr && existing->getCategory() == ValueCategory::ADDRESSABLE_STORAGE &&
      !existing->getStoresFuncValuePair()) {
    // `var e` again in a sibling or inner block of the same scope (blocks share their function's
    // scope): name lookups find the first symbol, so point it at the new storage until this
    // block ends (visit(Compound) restores it). A second symbol would never be found.
    blockRebindings.push_back(
        {existing, existing->getLlvmValue(), existing->getType(), existing->getMutability()});
    existing->setLlvmValue(ptr);
    existing->setType(type);
    existing->setMutable(node->getMutability());
    registerArcOwnedSlot(ptr, type, false);
    releaseLoopSlotBeforeReinit(ptr, type, false);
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

  if (node->getValue() != nullptr) {
    llvm::Instruction* const st =
        emitSimpleClassPtrOrCastStore(result, node->getSpan(), ptr, val, type, false, false);
    emitAutoVarDebugDeclare(llvm::cast<llvm::AllocaInst>(ptr), name, node->getSpan(), st);
  } else {
    builder->CreateStore(llvm::Constant::getNullValue(type->getLlvmType()), ptr);
    emitAutoVarDebugDeclare(llvm::cast<llvm::AllocaInst>(ptr), name, node->getSpan(), nullptr);
  }
  return result;
}

auto Codegen::visit(const FuncDecl* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  setDebugLoc(node->getSpan());
  if (!node->getGenericParams().empty()) {
    auto savedGenerics = currentGenericTypes;
    for (const auto& name : node->getGenericParams()) {
      currentGenericTypes[name] = cacheType(std::make_unique<Type>(name));
    }
    if (selfSymbol != nullptr) {
      genericMethods[selfSymbol->getName()][node->getName()] = node;
    } else {
      std::string genericKey = makeResolvedCallableKey(node->getResolvedSymbol());
      if (genericKey.empty()) {
        genericKey = node->getName();
      }
      genericFunctions[genericKey] = node;
    }
    currentGenericTypes = std::move(savedGenerics);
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

  std::vector<std::unique_ptr<Field>> fields;
  std::vector<lesma::Type*> paramTypes;
  std::vector<llvm::Type*> paramLLVMTypes;
  bool shouldExport = node->isExported();

  if (selfSymbol != nullptr) {
    shouldExport = selfSymbol->isExported();
    if (!shouldExport && selfSymbol->getType() != nullptr) {
      Type* ownerType = selfSymbol->getType();
      if (ownerType->is(BaseType::TY_PTR) && ownerType->getElementType() != nullptr) {
        ownerType = ownerType->getElementType();
      }
      if (ownerType->is(BaseType::TY_CLASS)) {
        if (Value* ownerSym = lookupClassStructSymbol(result, ownerType); ownerSym != nullptr) {
          shouldExport = ownerSym->isExported();
        }
      }
    }
    if (!node->getIsStatic()) {
      paramTypes.push_back(selfSymbol->getType());
      getOrCreateLlvmType(selfSymbol->getType());
      paramLLVMTypes.push_back(selfSymbol->getType()->getLlvmType());
      fields.push_back(std::make_unique<Field>("self", selfSymbol->getType()));
    }
  }

  for (auto* param : node->getParameters()) {
    auto field = lowerParameterField(result, node->getSpan(), param);
    lesma::Type* paramType = field->type;
    paramTypes.push_back(paramType);
    paramLLVMTypes.push_back(paramType->getLlvmType());
    fields.push_back(std::move(field));
  }

  result = node->getReturnType()->accept(*this);
  lesma::Type* returnType = wrapNominalReturnAsPointer(result->getType());
  getOrCreateLlvmType(returnType);

  // A function of another owner can have this name and parameter types: a free
  // `func split(a: str, b: str)` and the method `str.split` (its `self` is a str), or a free
  // `make(v: int)`, `R.make(v: int)` and `S.make(v: int)` when those are static. That is not this
  // declaration's symbol.
  Type* declaringClass = nullptr;
  if (selfSymbol != nullptr && selfSymbol->getType() != nullptr) {
    declaringClass = selfSymbol->getType();
    if (declaringClass->is(BaseType::TY_PTR) && declaringClass->getElementType() != nullptr) {
      declaringClass = declaringClass->getElementType();
    }
  }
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
    auto normalizeFunctionParamType = [](lesma::Type* type) -> lesma::Type* {
      if (type != nullptr && type->is(BaseType::TY_PTR) && type->getElementType() != nullptr &&
          type->getElementType()->is(BaseType::TY_CLASS)) {
        return type->getElementType();
      }
      return type;
    };
    for (auto* candidate : scope->getSymbols()) {
      if (candidate == nullptr || candidate->getName() != node->getName() ||
          !candidate->getType()->is(BaseType::TY_FUNCTION) ||
          candidate->getLlvmValue() != nullptr || declaredByAnotherOwner(candidate)) {
        continue;
      }
      auto candidateFields = candidate->getType()->getFields();
      if (candidateFields.size() != paramTypes.size()) {
        continue;
      }
      bool compatible = true;
      for (size_t i = 0; i < candidateFields.size(); ++i) {
        lesma::Type* formalType = normalizeFunctionParamType(candidateFields[i]->type);
        lesma::Type* actualType = normalizeFunctionParamType(paramTypes[i]);
        if ((formalType == nullptr) != (actualType == nullptr) ||
            (formalType != nullptr && !formalType->isEqual(actualType))) {
          compatible = false;
          break;
        }
      }
      if (compatible) {
        existingFunc = candidate;
        break;
      }
    }
  }
  if (selfSymbol != nullptr && !currentGenericTypes.empty()) {
    existingFunc = nullptr;
  }
  if (existingFunc != nullptr && existingFunc->getLlvmValue() != nullptr) {
    result = std::make_unique<Value>(*existingFunc);
    return result;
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
  }
  if (selfSymbol != nullptr && !currentGenericTypes.empty()) {
    if (auto it = specializedFunctions.find(mangledName); it != specializedFunctions.end() &&
                                                          it->second != nullptr &&
                                                          it->second->getLlvmValue() != nullptr) {
      result = std::make_unique<Value>(*it->second);
      return result;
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

  llvm::Type* llvmReturnType = nullptr;
  if (returnType->is(BaseType::TY_FUNCTION)) {
    llvmReturnType = getFuncValuePairLlvmType();
  } else if (returnType->is(BaseType::TY_PTR) || returnType->is(BaseType::TY_CLASS)) {
    llvmReturnType = builder->getPtrTy();
  } else {
    llvmReturnType = returnType->getLlvmType();
  }
  llvm::FunctionType* funcType =
      FunctionType::get(llvmReturnType, paramLLVMTypes, node->getVarArgs());
  Function* f = Function::Create(funcType, linkage, mangledName, *theModule);
  if (calledFromGenericCode) {
    f->setVisibility(llvm::GlobalValue::HiddenVisibility);
  }
  attachFunctionDebugInfo(f, node->getName(), mangledName, node->getSpan(), linkage, false);
  auto loweredType = std::make_unique<Type>(BaseType::TY_FUNCTION, funcType, std::move(fields));
  loweredType->setReturnType(returnType);
  loweredType->setGenericParams(node->getGenericParams());
  {
    std::vector<std::vector<std::string>> tb;
    tb.reserve(node->getGenericParamDecls().size());
    for (const auto& p : node->getGenericParamDecls()) {
      tb.push_back(p.traitBounds);
    }
    loweredType->setGenericParamTraitBounds(std::move(tb));
  }
  loweredType->setVarArgs(node->getVarArgs());
  if (existingFunc != nullptr) {
    existingFunc->setType(cacheType(std::move(loweredType)));
    existingFunc->setLlvmValue(f);
    existingFunc->setCategory(ValueCategory::CALLABLE_SYMBOL);
    existingFunc->setMangledName(mangledName);
    existingFunc->setDeclarationKind(selfSymbol != nullptr ? ValueDeclarationKind::METHOD
                                                           : ValueDeclarationKind::FUNCTION);
    existingFunc->setStaticMethod(node->getIsStatic());
    existingFunc->setExported(shouldExport);
    if (selfSymbol != nullptr && selfSymbol->getType() != nullptr) {
      Type* declaredInClass = selfSymbol->getType();
      if (declaredInClass->is(BaseType::TY_PTR) && declaredInClass->getElementType() != nullptr) {
        declaredInClass = declaredInClass->getElementType();
      }
      if (declaredInClass->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM})) {
        existingFunc->setMemberDeclaredInClass(declaredInClass);
      }
    }
    if (templateFuncSymbol != nullptr && existingFunc->getBodyScope() == nullptr) {
      existingFunc->setBodyScope(templateFuncSymbol->getBodyScope());
    }
    specializedFunctions[mangledName] = existingFunc;
    specializedFunctions[signatureKey] = existingFunc;
    prototypes.emplace_back(existingFunc, node, selfSymbol);
    if (!currentGenericTypes.empty()) {
      specializationEnvs[existingFunc] = currentGenericTypes;
    }
    result = std::make_unique<Value>(*existingFunc);
    return result;
  }

  auto funcSymbol = std::make_unique<Value>(node->getName(), cacheType(std::move(loweredType)), f);
  funcSymbol->setCategory(ValueCategory::CALLABLE_SYMBOL);
  funcSymbol->setDeclarationKind(selfSymbol != nullptr ? ValueDeclarationKind::METHOD
                                                       : ValueDeclarationKind::FUNCTION);
  funcSymbol->setStaticMethod(node->getIsStatic());
  funcSymbol->setExported(shouldExport);
  funcSymbol->setMangledName(mangledName);
  if (selfSymbol != nullptr && selfSymbol->getType() != nullptr) {
    Type* declaredInClass = selfSymbol->getType();
    if (declaredInClass->is(BaseType::TY_PTR) && declaredInClass->getElementType() != nullptr) {
      declaredInClass = declaredInClass->getElementType();
    }
    if (declaredInClass->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM})) {
      funcSymbol->setMemberDeclaredInClass(declaredInClass);
    }
  }
  if (templateFuncSymbol != nullptr) {
    funcSymbol->setBodyScope(templateFuncSymbol->getBodyScope());
  }
  auto* funcSymbolPtr = funcSymbol.get();
  scope->insertSymbol(std::move(funcSymbol));
  specializedFunctions[mangledName] = funcSymbolPtr;
  specializedFunctions[signatureKey] = funcSymbolPtr;
  prototypes.emplace_back(funcSymbolPtr, node, selfSymbol);
  if (!currentGenericTypes.empty()) {
    specializationEnvs[funcSymbolPtr] = currentGenericTypes;
  }
  result = std::make_unique<Value>(*funcSymbolPtr);
  return result;
}

auto Codegen::lowerParameterField(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                                  const Parameter* param) -> std::unique_ptr<Field> {
  std::unique_ptr<lesma::Value> typeResult;
  if (param->type) {
    result = param->type->accept(*this);
    typeResult = std::move(result);
  }
  // Evaluating an allocating default here would emit it once, into whatever block this
  // declaration is lowered in; it is evaluated at each call site instead. So is any default that
  // is not a constant: a call (`n: int = defaultScale()`) may name a function declared later.
  bool const deferDefault = param->defaultVal != nullptr && typeResult != nullptr &&
                            (TypeUtils::containsArcManagedValue(typeResult->getType()) ||
                             !isConstantDefaultValue(param->defaultVal.get()));
  std::unique_ptr<lesma::Value> defaultValResult;
  if (param->defaultVal != nullptr && !deferDefault) {
    result = param->defaultVal->accept(*this);
    defaultValResult = std::move(result);
    if (!typeResult) {
      // Default value determines type - make a copy
      typeResult = std::make_unique<Value>(*defaultValResult);
    }
  }

  // If it's a class type, we mean to pass a pointer to a class
  if (typeResult->getType()->is(BaseType::TY_CLASS)) {
    // Cache the pointer type to prevent dangling pointers
    auto* ptrType = types.pointerTo(typeResult->getType(), builder->getPtrTy());
    typeResult = std::make_unique<Value>("", ptrType);
  }

  if (defaultValResult && !typeResult->getType()->isEqual(defaultValResult->getType())) {
    throw CodegenError(span, "Declared parameter type and default value do not match for {}",
                       param->name);
  }

  lesma::Type* paramType = typeResult->getType();
  getOrCreateLlvmType(paramType);
  if (deferDefault) {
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
  auto value = field->defaultExpression->accept(*this);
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
    if (std::ranges::find(symbols, node->getName()) == symbols.end()) {
      symbols.push_back(node->getName());
    }
    useExternLibrary(node->getSpan(), node->getLibrary());
  }
  std::vector<std::unique_ptr<Field>> fields;
  std::vector<lesma::Type*> paramTypes;
  std::vector<llvm::Type*> paramLLVMTypes;

  for (auto* param : node->getParameters()) {
    auto field = lowerParameterField(result, node->getSpan(), param);
    lesma::Type* paramType = field->type;
    paramTypes.push_back(paramType);
    paramLLVMTypes.push_back(paramType->getLlvmType());
    fields.push_back(std::move(field));
  }

  result = node->getReturnType()->accept(*this);
  lesma::Type* retType = nullptr;
  if (!result) {
    retType = types.primitive(BaseType::TY_VOID, builder->getVoidTy());
  } else {
    retType = result->getType();
    getOrCreateLlvmType(retType);
  }

  lesma::Value* existingFunc =
      scope->lookupFunction(node->getName(), paramTypes, FunctionLookupKind::OVERLOAD_IDENTITY);
  if (existingFunc == nullptr) {
    throw CodegenError(node->getSpan(), "Missing typechecked extern symbol for {}",
                       node->getName());
  }
  if (existingFunc->getLlvmValue() != nullptr) {
    return result;
  }

  Function* f = nullptr;
  if (theModule->getFunction(node->getName()) != nullptr) {
    f = theModule->getFunction(node->getName());
  } else {
    llvm::Type* llvmReturnType =
        retType->is(BaseType::TY_CLASS) ? builder->getPtrTy() : retType->getLlvmType();
    FunctionType* ft = FunctionType::get(llvmReturnType, paramLLVMTypes, node->getVarArgs());
    f = llvm::cast<Function>(theModule->getOrInsertFunction(node->getName(), ft).getCallee());
    if (node->isExported()) {
      f->setLinkage(llvm::GlobalValue::ExternalLinkage);
    }
  }

  auto loweredType =
      std::make_unique<Type>(BaseType::TY_FUNCTION, f->getFunctionType(), std::move(fields));
  loweredType->setReturnType(retType);
  loweredType->setGenericParams(node->getGenericParams());
  {
    std::vector<std::vector<std::string>> tb;
    tb.reserve(node->getGenericParamDecls().size());
    for (const auto& p : node->getGenericParamDecls()) {
      tb.push_back(p.traitBounds);
    }
    loweredType->setGenericParamTraitBounds(std::move(tb));
  }
  loweredType->setVarArgs(node->getVarArgs());
  existingFunc->setType(cacheType(std::move(loweredType)));
  existingFunc->setLlvmValue(f);
  existingFunc->setCategory(ValueCategory::CALLABLE_SYMBOL);
  existingFunc->setMangledName(node->getName());
  return result;
}

auto Codegen::visit(const Assignment* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  setDebugLoc(node->getSpan());
  if (auto* subscript = llvm::dyn_cast_if_present<SubscriptOp>(node->getLeftHandSide())) {
    auto baseValue = subscript->getLeft()->accept(*this);
    if (baseValue != nullptr && baseValue->getType() != nullptr) {
      const TokenType assignOp = node->getOperator();
      if (assignOp == TokenType::EQUAL) {
        auto indexValue = subscript->getIndex()->accept(*this);
        auto rhsValue = node->getRightHandSide()->accept(*this);
        result = callMethodByName(result, node->getSpan(), baseValue.get(),
                                  std::string{OperatorUtils::SUBSCRIPT_SET_NAME},
                                  {indexValue.get(), rhsValue.get()});
        return result;
      }
      if (assignOp == TokenType::PLUS_EQUAL || assignOp == TokenType::MINUS_EQUAL ||
          assignOp == TokenType::SLASH_EQUAL || assignOp == TokenType::STAR_EQUAL ||
          assignOp == TokenType::MOD_EQUAL || assignOp == TokenType::POWER_EQUAL ||
          assignOp == TokenType::AMPERSAND_EQUAL || assignOp == TokenType::PIPE_EQUAL ||
          assignOp == TokenType::XOR_EQUAL || assignOp == TokenType::SHIFT_LEFT_EQUAL ||
          assignOp == TokenType::SHIFT_RIGHT_EQUAL) {
        auto indexValue = subscript->getIndex()->accept(*this);
        result =
            callMethodByName(result, node->getSpan(), baseValue.get(),
                             std::string{OperatorUtils::SUBSCRIPT_GET_NAME}, {indexValue.get()});
        auto currentElem = std::move(result);
        auto rhsValue = node->getRightHandSide()->accept(*this);
        auto newValue = emitCompoundSubscriptNewValue(result, node->getSpan(), assignOp,
                                                      currentElem.get(), rhsValue.get());
        result = callMethodByName(result, node->getSpan(), baseValue.get(),
                                  std::string{OperatorUtils::SUBSCRIPT_SET_NAME},
                                  {indexValue.get(), newValue.get()});
        return result;
      }
      if (assignOp == TokenType::NULL_COALESCE_EQUAL) {
        auto indexValue = subscript->getIndex()->accept(*this);
        result =
            callMethodByName(result, node->getSpan(), baseValue.get(),
                             std::string{OperatorUtils::SUBSCRIPT_GET_NAME}, {indexValue.get()});
        auto currentElem = std::move(result);
        lesma::Type* optionalType = currentElem != nullptr ? currentElem->getType() : nullptr;
        lesma::Type* payloadType = getOptionalPayloadType(optionalType);
        if (optionalType == nullptr || payloadType == nullptr ||
            currentElem->getLlvmValue() == nullptr) {
          throw CodegenError(node->getSpan(),
                             "Null-coalescing assignment requires an optional subscript target");
        }

        lesma::Type* nullType = nullptr;
        for (lesma::Type* member : optionalType->getUnionMembers()) {
          if (member != nullptr && member->is(BaseType::TY_NULL)) {
            nullType = member;
            break;
          }
        }
        auto nullIndex = unionVariantIndexOf(optionalType, nullType);
        if (nullIndex == std::nullopt) {
          throw CodegenError(node->getSpan(),
                             "Null-coalescing assignment could not resolve null union arm");
        }

        getOrCreateLlvmType(optionalType);
        llvm::Value* currentAgg = currentElem->getLlvmValue();
        if (llvm::isa<llvm::PointerType>(currentAgg->getType())) {
          currentAgg = builder->CreateLoad(optionalType->getLlvmType(), currentAgg,
                                           "assign.coalesce.current");
        }
        llvm::Value* tagVal = builder->CreateExtractValue(currentAgg, {0U}, "assign.coalesce.tag");
        llvm::Value* isNull =
            builder->CreateICmpEQ(tagVal, llvm::ConstantInt::get(tagVal->getType(), *nullIndex));

        llvm::Function* parentFunction = builder->GetInsertBlock()->getParent();
        auto* assignBlock = llvm::BasicBlock::Create(theModule->getContext(), "assign.coalesce.set",
                                                     parentFunction);
        auto* mergeBlock = llvm::BasicBlock::Create(theModule->getContext(),
                                                    "assign.coalesce.merge", parentFunction);
        builder->CreateCondBr(isNull, assignBlock, mergeBlock);

        builder->SetInsertPoint(assignBlock);
        auto rhsValue = node->getRightHandSide()->accept(*this);
        auto valueToSet = cast(result, node->getSpan(), rhsValue.get(), optionalType);
        result = callMethodByName(result, node->getSpan(), baseValue.get(),
                                  std::string{OperatorUtils::SUBSCRIPT_SET_NAME},
                                  {indexValue.get(), valueToSet.get()});
        builder->CreateBr(mergeBlock);

        builder->SetInsertPoint(mergeBlock);
        result = std::make_unique<Value>(
            "", types.primitive(BaseType::TY_VOID, builder->getVoidTy()), nullptr);
        return result;
      }
    }
  }

  lesma::Value* lhs = nullptr;
  std::unique_ptr<lesma::Value> lhsOwner; // Holds owned lhs if from result
  isAssignment = true;
  bool isPtr = false;
  if (llvm::dyn_cast_if_present<Literal>(node->getLeftHandSide()) != nullptr) {
    auto* lit = llvm::dyn_cast_if_present<Literal>(node->getLeftHandSide());
    auto* symbol = scope->lookup(lit->getValue());
    if (symbol == nullptr) {
      throw CodegenError(node->getSpan(), "Variable not found: {}", lit->getValue());
    }
    if (!symbol->getMutability()) {
      throw CodegenError(node->getSpan(), "Assigning immutable variable a new value");
    }

    lhs = symbol;
  } else if (auto* deref = llvm::dyn_cast_if_present<UnaryOp>(node->getLeftHandSide());
             deref != nullptr && deref->getOperator() == TokenType::STAR) {
    // `*p = v`: the pointer's value is the address to store to (the typechecker allows only
    // plain pointee types, so there is nothing to retain or release).
    isAssignment = false;
    result = deref->getExpression()->accept(*this);
    lhsOwner = std::move(result);
    lhs = lhsOwner.get();
    isPtr = true;
  } else if (llvm::dyn_cast_if_present<DotOp>(node->getLeftHandSide()) != nullptr ||
             llvm::dyn_cast_if_present<SubscriptOp>(node->getLeftHandSide()) != nullptr) {
    result = node->getLeftHandSide()->accept(*this);
    lhsOwner = std::move(result);
    lhs = lhsOwner.get();
    isPtr = true;
  } else {
    throw CodegenError(node->getSpan(), "Unable to assign {} to {}",
                       node->getRightHandSide()->toString(sourceManager.get(), "", true),
                       node->getLeftHandSide()->toString(sourceManager.get(), "", true));
  }
  isAssignment = false;

  if (node->getOperator() == TokenType::NULL_COALESCE_EQUAL) {
    lesma::Type* targetType = isPtr ? lhs->getType()->getElementType() : lhs->getType();
    lesma::Type* payloadType = getOptionalPayloadType(targetType);
    if (targetType == nullptr || payloadType == nullptr) {
      throw CodegenError(node->getSpan(),
                         "Null-coalescing assignment requires an optional assignment target");
    }

    lesma::Type* nullType = nullptr;
    for (lesma::Type* member : targetType->getUnionMembers()) {
      if (member != nullptr && member->is(BaseType::TY_NULL)) {
        nullType = member;
        break;
      }
    }
    auto nullIndex = unionVariantIndexOf(targetType, nullType);
    if (nullIndex == std::nullopt) {
      throw CodegenError(node->getSpan(),
                         "Null-coalescing assignment could not resolve null union arm");
    }

    getOrCreateLlvmType(targetType);
    llvm::Value* currentAgg =
        builder->CreateLoad(targetType->getLlvmType(), lhs->getLlvmValue(), "assign.coalesce.cur");
    llvm::Value* tagVal = builder->CreateExtractValue(currentAgg, {0U}, "assign.coalesce.tag");
    llvm::Value* isNull =
        builder->CreateICmpEQ(tagVal, llvm::ConstantInt::get(tagVal->getType(), *nullIndex));

    llvm::Function* parentFunction = builder->GetInsertBlock()->getParent();
    auto* assignBlock =
        llvm::BasicBlock::Create(theModule->getContext(), "assign.coalesce.store", parentFunction);
    auto* mergeBlock =
        llvm::BasicBlock::Create(theModule->getContext(), "assign.coalesce.merge", parentFunction);
    builder->CreateCondBr(isNull, assignBlock, mergeBlock);

    builder->SetInsertPoint(assignBlock);
    result = node->getRightHandSide()->accept(*this);
    auto storedValue = cast(result, node->getSpan(), result.get(), targetType);
    if (!storedValue->getArcOwnedValue() && TypeUtils::containsArcManagedValue(targetType)) {
      emitRetainLoadedValue(targetType, storedValue->getLlvmValue(), lhs->getStoresFuncValuePair());
    }
    if (TypeUtils::containsArcManagedValue(targetType)) {
      llvm::Type* oldStorageTy = lhs->getStoresFuncValuePair()
                                     ? static_cast<llvm::Type*>(getFuncValuePairLlvmType())
                                     : getStoredAggregateFieldLlvmType(targetType);
      emitReleaseLoadedValue(
          targetType, builder->CreateLoad(oldStorageTy, lhs->getLlvmValue(), "assign.coalesce.old"),
          lhs->getStoresFuncValuePair());
    }
    builder->CreateStore(storedValue->getLlvmValue(), lhs->getLlvmValue());
    builder->CreateBr(mergeBlock);

    builder->SetInsertPoint(mergeBlock);
    result = std::make_unique<Value>("", types.primitive(BaseType::TY_VOID, builder->getVoidTy()),
                                     nullptr);
    return result;
  }

  result = node->getRightHandSide()->accept(*this);
  if (lhs->getStoresFuncValuePair() && result != nullptr && result->getStoresFuncValuePair()) {
    llvm::StructType* pt = getFuncValuePairLlvmType();
    llvm::Value* rhsAgg = result->getLlvmValue();
    if (rhsAgg->getType()->isPointerTy()) {
      rhsAgg = builder->CreateLoad(pt, rhsAgg, "fnval.assign");
    }
    // Field lvalues are typed as pointer-to-function; ARC needs the function type itself,
    // otherwise the retain/release below are silently skipped (double free at teardown).
    lesma::Type* fnTy = lhs->getType();
    if (fnTy != nullptr && fnTy->is(BaseType::TY_PTR) && fnTy->getElementType() != nullptr) {
      fnTy = fnTy->getElementType();
    }
    if (!result->getArcOwnedValue()) {
      emitRetainLoadedValue(fnTy, rhsAgg, true);
    }
    emitReleaseLoadedValue(fnTy, builder->CreateLoad(pt, lhs->getLlvmValue(), "fnval.old"), true);
    builder->CreateStore(rhsAgg, lhs->getLlvmValue());
    lhs->setClosureCalleeUsesEnvParameter(result->getClosureCalleeUsesEnvParameter());
    return result;
  }

  setDebugLoc(node->getSpan());
  switch (node->getOperator()) {
  case TokenType::EQUAL: {
    auto value = cast(result, node->getSpan(), result.get(),
                      isPtr ? lhs->getType()->getElementType() : lhs->getType());
    lesma::Type* storeType = isPtr ? lhs->getType()->getElementType() : lhs->getType();
    if (!value->getArcOwnedValue() && TypeUtils::containsArcManagedValue(storeType)) {
      emitRetainLoadedValue(storeType, value->getLlvmValue(), lhs->getStoresFuncValuePair());
    }
    if (TypeUtils::containsArcManagedValue(storeType)) {
      llvm::Type* oldStorageTy = lhs->getStoresFuncValuePair()
                                     ? static_cast<llvm::Type*>(getFuncValuePairLlvmType())
                                     : getStoredAggregateFieldLlvmType(storeType);
      emitReleaseLoadedValue(storeType,
                             builder->CreateLoad(oldStorageTy, lhs->getLlvmValue(), "assign.old"),
                             lhs->getStoresFuncValuePair());
    }
    builder->CreateStore(value->getLlvmValue(), lhs->getLlvmValue());
    break;
  }
  case TokenType::PLUS_EQUAL:
  case TokenType::MINUS_EQUAL:
  case TokenType::SLASH_EQUAL:
  case TokenType::STAR_EQUAL:
  case TokenType::MOD_EQUAL:
  case TokenType::POWER_EQUAL:
  case TokenType::AMPERSAND_EQUAL:
  case TokenType::PIPE_EQUAL:
  case TokenType::XOR_EQUAL:
  case TokenType::SHIFT_LEFT_EQUAL:
  case TokenType::SHIFT_RIGHT_EQUAL:
    emitCompoundAssign(result, node->getSpan(), node->getOperator(), lhs, result.get());
    break;
  case TokenType::NULL_COALESCE_EQUAL:
    throw CodegenError(node->getSpan(),
                       "Null-coalescing assignment should have been lowered earlier");
  default:
    throw CodegenError(node->getSpan(), "Invalid operator: {}", NAMEOF_ENUM(node->getOperator()));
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
  result = std::make_unique<Value>("", types.primitive(BaseType::TY_VOID, builder->getVoidTy()),
                                   nullptr);
  return result;
}

auto Codegen::visit(const Import* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  setDebugLoc(node->getSpan());
  compileModule(node->getSpan(), node->getFilePath(), node->isStd(), node->getAlias(),
                node->getImportAll(), node->getImportScope(), node->getImportedNames());
  return result;
}

auto Codegen::visit(const TypeAlias* /*node*/) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  // Type aliases are compile-time only.
  return result;
}

auto Codegen::visit(const LambdaExpr* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  setDebugLoc(node->getSpan());
  Value* resolved = node->getResolvedSymbol();
  if (resolved == nullptr || resolved->getType() == nullptr ||
      !resolved->getType()->is(BaseType::TY_FUNCTION)) {
    throw CodegenError(node->getSpan(), "Lambda has no resolved function type");
  }
  if (!resolved->getType()->getGenericParams().empty()) {
    genericLambdas[resolved->getName()] = node;
    resolved->setLlvmValue(nullptr);
    result = std::make_unique<Value>(*resolved);
    return result;
  }

  Type* fnType = resolved->getType();
  std::vector<Field*> fields = fnType->getFields();
  const std::vector<Value*>& caps = resolved->getClosureCaptureOuters();
  // The typechecker records the template's symbols as captures. While emitting a specialization
  // of a generic function or class, the captured variables are this emission's (cloned) symbols,
  // found by name at the lambda site, and their types are the template's with the bindings
  // substituted (`Slot<T>` -> `Slot<int>`).
  bool const specializing = !currentGenericTypes.empty();
  std::vector<Value*> capSites;
  std::vector<Type*> capTypes;
  capSites.reserve(caps.size());
  capTypes.reserve(caps.size());
  for (Value* cap : caps) {
    Value* site = cap;
    // `self` too: the typechecker's symbol for it is not the one the method body binds.
    if (specializing || cap->getLlvmValue() == nullptr) {
      if (Value* found = scope->lookup(cap->getName()); found != nullptr) {
        site = found;
      }
    }
    Type* capType = site->getType();
    if (specializing) {
      capType = substituteTypeForSpecializationEnv(capType, currentGenericTypes);
    }
    capSites.push_back(site);
    capTypes.push_back(capType);
  }

  llvm::StructType* envStructTy = nullptr;
  if (!caps.empty()) {
    std::vector<llvm::Type*> envFields;
    envFields.reserve(caps.size());
    for (Type* t : capTypes) {
      getOrCreateLlvmType(t);
      // Captured closures keep their own environment: the slot holds the whole pair.
      envFields.push_back(t->is(BaseType::TY_FUNCTION) ? getFuncValuePairLlvmType()
                                                       : t->getLlvmType());
    }
    envStructTy = llvm::StructType::create(theModule->getContext(), envFields,
                                           resolved->getName() + std::string{".env"});
  }

  std::vector<llvm::Type*> paramLLVMTypes;
  paramLLVMTypes.reserve(fields.size() + 1U);
  if (!caps.empty()) {
    paramLLVMTypes.push_back(builder->getPtrTy());
  }
  if (specializing) {
    // Same for the lambda's own signature (`func() -> T` inside `lazy<T>`).
    fnType = substituteTypeForSpecializationEnv(fnType, currentGenericTypes);
    fields = fnType->getFields();
  }
  for (Field* field : fields) {
    getOrCreateLlvmType(field->type);
    paramLLVMTypes.push_back(field->type->getLlvmType());
  }
  Type* retType = fnType->getReturnType();
  if (retType == nullptr) {
    retType = types.primitive(BaseType::TY_VOID, builder->getVoidTy());
    fnType->setReturnType(retType);
  }
  getOrCreateLlvmType(retType);
  llvm::Type* llvmReturnType = retType->is(BaseType::TY_CLASS) || retType->is(BaseType::TY_PTR)
                                   ? builder->getPtrTy()
                                   : retType->getLlvmType();
  std::string const lambdaName = resolved->getName();
  llvm::FunctionType* llvmFnType = FunctionType::get(llvmReturnType, paramLLVMTypes, false);
  Function* f =
      Function::Create(llvmFnType, llvm::GlobalValue::PrivateLinkage, lambdaName, *theModule);
  resolved->setLlvmValue(f);
  resolved->setMangledName(lambdaName);
  resolved->setClosureCalleeUsesEnvParameter(!caps.empty());

  llvm::BasicBlock* resumeBlock = builder->GetInsertBlock();
  SymbolTable* savedScope = scope;
  Value* savedCurrentFunction = currentFunction;
  // A lambda inside an async function is an ordinary function.
  std::optional<CoroutineState> enclosingCoroutine = std::move(coroutine);
  coroutine.reset();
  llvm::scope_exit restoreCoroutine(
      [this, &enclosingCoroutine] { coroutine = std::move(enclosingCoroutine); });
  scope = resolved->getBodyScope() != nullptr
              ? remapCodegenTemplateBodyScope(resolved->getBodyScope())
              : savedScope;
  currentFunction = resolved;
  deferStack.emplace_back();
  pushDeferBaseline();
  pushArcOwnedSlotFrame();
  BasicBlock* entry = BasicBlock::Create(theModule->getContext(), "entry", f);
  builder->SetInsertPoint(entry);
  setDebugLoc(node->getSpan());

  unsigned argIdx = 0U;
  if (!caps.empty()) {
    llvm::Argument* envArg = f->getArg(argIdx++);
    envArg->setName("__env");
    llvm::Value* typedEnv = builder->CreateBitCast(
        envArg, llvm::PointerType::get(envStructTy->getContext(), 0U), "env.ptr");
    SymbolTable* body = resolved->getBodyScope() != nullptr
                            ? remapCodegenTemplateBodyScope(resolved->getBodyScope())
                            : nullptr;
    for (size_t i = 0; i < caps.size(); ++i) {
      Value* outer = caps[i];
      if (body == nullptr) {
        throw CodegenError(node->getSpan(), "Lambda missing body scope for captures");
      }
      Value* shadow = body->lookupShallow(outer->getName());
      if (shadow == nullptr || shadow->getClosureSlotOuter() != outer) {
        throw CodegenError(node->getSpan(), "Internal error: missing capture shadow for {}",
                           outer->getName());
      }
      llvm::Value* slot = builder->CreateStructGEP(envStructTy, typedEnv, static_cast<unsigned>(i),
                                                   outer->getName());
      Type* outerTy = capTypes[i];
      getOrCreateLlvmType(outerTy);
      // The slot holds what the outer symbol holds: a class local is a pointer to the object
      // (codegen retypes it so), while the typechecker gave the shadow the class type.
      bool const outerIsClassReference = outerTy->is(BaseType::TY_PTR) &&
                                         outerTy->getElementType() != nullptr &&
                                         outerTy->getElementType()->is(BaseType::TY_CLASS);
      if (specializing || outerIsClassReference) {
        shadow->setType(outerTy);
      }
      bool const capturesClosure = outerTy->is(BaseType::TY_FUNCTION);
      llvm::Value* loaded = builder->CreateLoad(
          capturesClosure ? getFuncValuePairLlvmType() : outerTy->getLlvmType(), slot);
      if (capturesClosure) {
        shadow->setStoresFuncValuePair(true);
      }
      llvm::Function* parentFct = builder->GetInsertBlock()->getParent();
      llvm::AllocaInst* capAlloca =
          createAllocaInEntry(parentFct, loaded->getType(), outer->getName() + ".cap");
      builder->CreateStore(loaded, capAlloca);
      shadow->setLlvmValue(capAlloca);
      shadow->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
    }
  }

  for (size_t i = 0; i < fields.size(); ++i) {
    Field* field = fields[i];
    auto* arg = f->getArg(argIdx++);
    Value* paramSymbol = scope->lookup(field->name);
    if (paramSymbol == nullptr) {
      continue;
    }
    if (field->type != nullptr && field->type->is(BaseType::TY_FUNCTION) &&
        arg->getType()->isPointerTy()) {
      // A function argument arrives as a pointer to its closure pair: that is the parameter's
      // storage, as in a named function (defineFunction).
      paramSymbol->setStoresFuncValuePair(true);
      paramSymbol->setLlvmValue(arg);
      paramSymbol->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
      if (specializing) {
        paramSymbol->setType(field->type);
      }
      continue;
    }
    llvm::Function* parentFct = builder->GetInsertBlock()->getParent();
    llvm::AllocaInst* alloca = createAllocaInEntry(parentFct, arg->getType(), field->name);
    builder->CreateStore(arg, alloca);
    paramSymbol->setLlvmValue(alloca);
    if (specializing) {
      // The cloned symbol has the template's type (`T`); the signature has the specialized one
      // (`*V`, so `x < y` finds V's operator, rather than comparing V by value).
      paramSymbol->setType(field->type);
    }
  }

  if (node->isExpressionBody()) {
    result = node->getExpressionBody()->accept(*this);
    llvm::Value* rv = result != nullptr ? result->getLlvmValue() : nullptr;
    flushDeferredFramesForReturn();
    if (retType->is(BaseType::TY_VOID)) {
      emitReleaseCurrentArcOwnedSlots();
      builder->CreateRetVoid();
    } else {
      if (rv == nullptr) {
        throw CodegenError(node->getSpan(), "Lambda expression body did not produce a value");
      }
      if (!result->getArcOwnedValue() && TypeUtils::containsArcManagedValue(retType)) {
        emitRetainLoadedValue(retType, rv, result->getStoresFuncValuePair());
      }
      emitReleaseCurrentArcOwnedSlots();
      builder->CreateRet(rv);
    }
  } else if (node->getBlockBody() != nullptr) {
    result = node->getBlockBody()->accept(*this);
    if (!builder->GetInsertBlock()->hasTerminator()) {
      flushDeferredFramesForReturn();
      if (retType->is(BaseType::TY_VOID)) {
        emitReleaseCurrentArcOwnedSlots();
        builder->CreateRetVoid();
      } else {
        throw CodegenError(node->getSpan(), "Non-void lambda may reach end without returning");
      }
    }
  }

  verifyFunctionOrThrow(*f, node->getSpan(), "Invalid lambda function " + lambdaName);
  scope = savedScope;
  currentFunction = savedCurrentFunction;
  deferStack.pop_back();
  deferBaselineStack.pop();
  popArcOwnedSlotFrame(false);
  builder->SetInsertPoint(resumeBlock);
  builder->SetCurrentDebugLocation(llvm::DebugLoc());

  llvm::Function* resumeFn = resumeBlock->getParent();
  llvm::StructType* pairTy = getFuncValuePairLlvmType();
  llvm::AllocaInst* pairSlot = createAllocaInEntry(resumeFn, pairTy, lambdaName + ".pair");
  llvm::Value* codePtr = builder->CreateBitCast(f, builder->getPtrTy());
  llvm::Value* envStoreVal = llvm::ConstantPointerNull::get(builder->getPtrTy());
  if (!caps.empty()) {
    llvm::Type* i64Ty = builder->getInt64Ty();
    std::vector<lesma::Type*> captureTypes;
    captureTypes.reserve(caps.size());
    for (Type* capType : capTypes) {
      captureTypes.push_back(capType);
    }
    llvm::Value* envSize = llvm::ConstantInt::get(
        i64Ty, theModule->getDataLayout().getTypeAllocSize(envStructTy).getFixedValue());
    // Keyed by the emitted function (unique per specialization), not the lambda's source name.
    envStoreVal = emitArcAlloc(
        envSize,
        getOrCreateArcClosureDestroyFunction(f->getName().str(), envStructTy, captureTypes),
        lambdaName + ".env");
    llvm::Value* typedEnv =
        builder->CreateBitCast(envStoreVal, llvm::PointerType::get(envStructTy->getContext(), 0U));
    for (size_t i = 0; i < caps.size(); ++i) {
      Value* outer = capSites[i];
      if (outer->getLlvmValue() == nullptr) {
        throw CodegenError(node->getSpan(), "Capture '{}' has no LLVM slot at lambda site",
                           outer->getName());
      }
      Type* outerTy = capTypes[i];
      getOrCreateLlvmType(outerTy);
      llvm::Value* v = nullptr;
      if (outer->getCategory() == ValueCategory::DIRECT_VALUE &&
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
      llvm::Value* slot =
          builder->CreateStructGEP(envStructTy, typedEnv, static_cast<unsigned>(i), "cap.slot");
      builder->CreateStore(v, slot);
    }
  }
  builder->CreateStore(codePtr, builder->CreateStructGEP(pairTy, pairSlot, 0U));
  builder->CreateStore(envStoreVal, builder->CreateStructGEP(pairTy, pairSlot, 1U));
  builder->CreateStore(
      llvm::ConstantInt::get(builder->getInt1Ty(), static_cast<uint64_t>(!caps.empty())),
      builder->CreateStructGEP(pairTy, pairSlot, 2U));

  auto out = std::make_unique<Value>("", fnType, pairSlot);
  out->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
  out->setStoresFuncValuePair(true);
  out->setClosureCalleeUsesEnvParameter(!caps.empty());
  out->setArcOwnedValue(!caps.empty());
  result = std::move(out);
  return result;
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
  if (lesmaTy != nullptr && !currentGenericTypes.empty() && typeContainsUnboundGeneric(lesmaTy)) {
    lesmaTy = substituteTypeForSpecializationEnv(lesmaTy, currentGenericTypes);
  }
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

  llvm::Type* llvmTy = lesmaTy->getLlvmType();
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
  bool first = true;

  for (auto* paramType : paramTypes) {
    if (!first) {
      name += ",";
    } else {
      first = false;
    }
    name += MangleUtils::getTypeMangledName(span, paramType);
  }

  return name;
}
