// Codegen: classes and enums (layout, constructors, vtables, static and instance fields).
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

auto lesma::Codegen::materializeVtableFunctionPointer(llvm::Module* mod,
                                                      llvm::PointerType* ptrTyTyped,
                                                      lesma::Value* rs) -> llvm::Constant* {
  if (rs == nullptr) {
    return nullptr;
  }
  llvm::Function* fn = nullptr;
  std::string const& mangled = rs->getMangledName();
  if (!mangled.empty()) {
    fn = mod->getFunction(mangled);
  }
  if (fn == nullptr) {
    llvm::Value* lv = rs->getLlvmValue();
    if (llvm::isa_and_present<llvm::Function>(lv)) {
      auto* maybe = llvm::cast<llvm::Function>(lv);
      if (maybe->getParent() == mod) {
        fn = maybe;
      } else if (!maybe->getName().empty()) {
        fn = mod->getFunction(maybe->getName());
        if (fn == nullptr) {
          fn = llvm::Function::Create(maybe->getFunctionType(), llvm::GlobalValue::ExternalLinkage,
                                      maybe->getName(), *mod);
          fn->setVisibility(llvm::GlobalValue::HiddenVisibility);
        }
      }
    }
  }
  if (fn == nullptr) {
    return nullptr;
  }
  return llvm::ConstantExpr::getBitCast(fn, ptrTyTyped);
}

auto lesma::Codegen::remapVtableSlotConstant(llvm::Module* mod, llvm::PointerType* ptrTyTyped,
                                             llvm::Constant* c) -> llvm::Constant* {
  if (c == nullptr || llvm::isa<llvm::ConstantPointerNull>(c)) {
    return c;
  }
  llvm::SmallPtrSet<llvm::Value*, 8> visited;
  llvm::Value* strip = c;
  while (auto* ce = llvm::dyn_cast<llvm::ConstantExpr>(strip)) {
    if (!visited.insert(strip).second) {
      return c;
    }
    unsigned const op = ce->getOpcode();
    if (op == llvm::Instruction::BitCast || op == llvm::Instruction::AddrSpaceCast) {
      llvm::Value* next = ce->getOperand(0);
      if (!llvm::isa_and_present<llvm::Value>(next)) {
        return c;
      }
      strip = next;
      continue;
    }
    break;
  }
  if (!llvm::isa_and_present<llvm::Function>(strip)) {
    return c;
  }
  auto* fn = llvm::cast<llvm::Function>(strip);
  llvm::Function* local = mod->getFunction(fn->getName());
  if (local == nullptr) {
    local = llvm::Function::Create(fn->getFunctionType(), llvm::GlobalValue::ExternalLinkage,
                                   fn->getName(), *mod);
    local->setVisibility(llvm::GlobalValue::HiddenVisibility);
  }
  return llvm::ConstantExpr::getBitCast(local, ptrTyTyped);
}

auto Codegen::genericMethodMapForSelf(
    std::unordered_map<std::string, std::unordered_map<std::string, const FuncDecl*>>&
        genericMethods,
    lesma::Value* selfSymbol) -> std::unordered_map<std::string, const FuncDecl*>* {
  if (selfSymbol == nullptr) {
    return nullptr;
  }
  if (auto it = genericMethods.find(selfSymbol->getName()); it != genericMethods.end()) {
    return &it->second;
  }
  lesma::Type* selfTy = selfSymbol->getType();
  if (selfTy != nullptr && selfTy->is(BaseType::TY_PTR) && selfTy->getElementType() != nullptr) {
    selfTy = selfTy->getElementType();
  }
  if (selfTy != nullptr && !selfTy->getDisplayName().empty()) {
    if (auto it = genericMethods.find(selfTy->getDisplayName()); it != genericMethods.end()) {
      return &it->second;
    }
  }
  return nullptr;
}

auto Codegen::classTypeDeclaresIterable(lesma::Type* classTy) const -> bool {
  if (classTy == nullptr || !classTy->is(BaseType::TY_CLASS)) {
    return false;
  }
  return std::ranges::any_of(classTy->getImplTraitNames(),
                             [](const std::string& n) -> bool { return n == "Iterable"; });
}

auto Codegen::buildClassMethodParamTypesForLookup(std::unique_ptr<lesma::Value>& result,
                                                  const FuncDecl* node)
    -> std::vector<lesma::Type*> {
  std::vector<lesma::Type*> paramTypes;
  if (selfSymbol != nullptr && !node->getIsStatic()) {
    paramTypes.push_back(selfSymbol->getType());
  }
  for (auto* param : node->getParameters()) {
    paramTypes.push_back(lowerParameterField(result, node->getSpan(), param)->type);
  }
  return paramTypes;
}

auto Codegen::declareSynthesizedClassConstructor(const Class* astNode, lesma::Type* classType,
                                                 lesma::Value* classStructSym) -> lesma::Value* {
  Type* selfPtrType = types.pointerTo(classType, builder->getPtrTy());
  std::vector<lesma::Type*> paramTypes = {selfPtrType};
  std::vector<std::unique_ptr<Field>> fields;
  fields.push_back(std::make_unique<Field>("self", selfPtrType));
  std::vector<Field*> const typeFields = classType->getFields();
  size_t ti = 0;
  for (VarDecl* v : astNode->getFields()) {
    if (v->getIsStatic()) {
      continue;
    }
    if (ti >= typeFields.size()) {
      break;
    }
    Type* storageTy = typeFields[ti]->type;
    ti++;
    if (v->getValue() != nullptr) {
      continue;
    }
    Type* paramType = storageTy;
    if (paramType->is(BaseType::TY_CLASS)) {
      paramType = types.pointerTo(paramType, builder->getPtrTy());
    }
    getOrCreateLlvmType(paramType);
    paramTypes.push_back(paramType);
    fields.push_back(std::make_unique<Field>(v->getIdentifier()->getValue(), paramType));
  }
  Type* returnType = types.primitive(BaseType::TY_VOID, builder->getVoidTy());
  getOrCreateLlvmType(returnType);

  Value* savedSelfSym = selfSymbol;
  selfSymbol = classStructSym;

  auto mangledName = getMangledName(astNode->getSpan(), "new", paramTypes, selfSymbol != nullptr);
  std::string signatureKey = makeCallableSignatureKey("new", paramTypes);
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
    appendGenericBindingSuffix(astNode->getSpan(), mangledName, bindingOrder, currentGenericTypes);
    appendGenericBindingSuffix(astNode->getSpan(), signatureKey, bindingOrder, currentGenericTypes);
  }
  const bool shouldExport = classStructSym->isExported();
  auto linkage = shouldExport ? Function::ExternalLinkage : Function::PrivateLinkage;

  std::vector<llvm::Type*> paramLLVMTypes;
  paramLLVMTypes.reserve(paramTypes.size());
  for (auto* pt : paramTypes) {
    paramLLVMTypes.push_back(pt->getLlvmType());
  }
  llvm::FunctionType* llvmFnTy = FunctionType::get(builder->getVoidTy(), paramLLVMTypes, false);
  Function* f = Function::Create(llvmFnTy, linkage, mangledName, *theModule);
  attachFunctionDebugInfo(f, "new", mangledName, astNode->getNameSpan(), linkage, false);
  auto loweredType = std::make_unique<Type>(BaseType::TY_FUNCTION, llvmFnTy, std::move(fields));
  loweredType->setReturnType(returnType);
  loweredType->setVarArgs(false);
  Type* loweredTypePtr = cacheType(std::move(loweredType));

  const bool isSpecializedInstance = specializedClassSymbolsByType.contains(classType);

  if (isSpecializedInstance) {
    SymbolTable* bodyScope = scope->createChildBlock("synthetic_ctor");
    auto selfPs = std::make_unique<Value>("self", paramTypes[0]);
    selfPs->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
    selfPs->setDeclarationKind(ValueDeclarationKind::PARAMETER);
    bodyScope->insertSymbol(std::move(selfPs));
    unsigned reqIdx = 0;
    for (VarDecl* v : astNode->getFields()) {
      if (v->getIsStatic()) {
        continue;
      }
      if (v->getValue() != nullptr) {
        continue;
      }
      auto ps = std::make_unique<Value>(v->getIdentifier()->getValue(), paramTypes[1U + reqIdx]);
      ps->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
      ps->setDeclarationKind(ValueDeclarationKind::PARAMETER);
      bodyScope->insertSymbol(std::move(ps));
      reqIdx++;
    }
    auto funcSymbol = std::make_unique<Value>("new", loweredTypePtr, f);
    funcSymbol->setCategory(ValueCategory::CALLABLE_SYMBOL);
    funcSymbol->setDeclarationKind(ValueDeclarationKind::METHOD);
    funcSymbol->setExported(shouldExport);
    funcSymbol->setMangledName(mangledName);
    funcSymbol->setBodyScope(bodyScope);
    auto* funcSymbolPtr = funcSymbol.get();
    scope->insertSymbol(std::move(funcSymbol));
    specializedFunctions[mangledName] = funcSymbolPtr;
    specializedFunctions[signatureKey] = funcSymbolPtr;
    specializationEnvs[funcSymbolPtr] = currentGenericTypes;
    syntheticConstructorBodies.emplace_back(funcSymbolPtr, astNode);
    selfSymbol = savedSelfSym;
    return funcSymbolPtr;
  }

  lesma::Value* existingFunc =
      scope->lookupFunction("new", paramTypes, FunctionLookupKind::OVERLOAD_IDENTITY);
  if (existingFunc == nullptr) {
    auto normalizeFunctionParamType = [](lesma::Type* type) -> lesma::Type* {
      if (type != nullptr && type->is(BaseType::TY_PTR) && type->getElementType() != nullptr &&
          type->getElementType()->is(BaseType::TY_CLASS)) {
        return type->getElementType();
      }
      return type;
    };
    for (auto* candidate : scope->getSymbols()) {
      if (candidate == nullptr || candidate->getName() != "new" ||
          !candidate->getType()->is(BaseType::TY_FUNCTION) ||
          candidate->getLlvmValue() != nullptr) {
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

  if (existingFunc == nullptr) {
    throw CodegenError(astNode->getSpan(),
                       "Missing typechecked symbol for synthesized constructor");
  }
  existingFunc->setType(loweredTypePtr);
  existingFunc->setLlvmValue(f);
  existingFunc->setCategory(ValueCategory::CALLABLE_SYMBOL);
  existingFunc->setMangledName(mangledName);
  specializedFunctions[mangledName] = existingFunc;
  specializedFunctions[signatureKey] = existingFunc;
  syntheticConstructorBodies.emplace_back(existingFunc, astNode);
  selfSymbol = savedSelfSym;
  return existingFunc;
}

auto Codegen::emitFieldDefaultStore(std::unique_ptr<lesma::Value>& result, const VarDecl* field,
                                    lesma::Type* storageTy, llvm::Value* slotPtr) -> void {
  result = field->getValue()->accept(*this);
  if (storageTy->is(BaseType::TY_FUNCTION)) {
    llvm::Value* pair = emitFuncValuePairAggregate(result->getLlvmValue(),
                                                   field->getIdentifier()->getValue() + ".fnpair");
    if (!result->getArcOwnedValue() && TypeUtils::containsArcManagedValue(storageTy)) {
      emitRetainLoadedValue(storageTy, pair, true);
    }
    builder->CreateStore(pair, slotPtr);
    return;
  }
  auto rhs = cast(result, field->getValue()->getSpan(), result.get(), storageTy);
  if (!result->getArcOwnedValue() && TypeUtils::containsArcManagedValue(storageTy)) {
    emitRetainLoadedValue(storageTy, rhs->getLlvmValue(), result->getStoresFuncValuePair());
  }
  builder->CreateStore(rhs->getLlvmValue(), slotPtr);
}

auto Codegen::emitExplicitConstructorFieldDefaults(std::unique_ptr<lesma::Value>& result,
                                                   lesma::Value* ctorSym, const FuncDecl* node)
    -> void {
  // `var label: str = "x"` initializes the field before an explicit `func new` body runs (as
  // property initializers do in Swift and TypeScript); without this only synthesized
  // constructors stored defaults, and explicit ones left the zeroed slot (a null `str`).
  auto const params = ctorSym->getType()->getFields();
  if (params.empty() || params.front()->type == nullptr ||
      !params.front()->type->is(BaseType::TY_PTR)) {
    return;
  }
  Type* classType = params.front()->type->getElementType();
  if (classType == nullptr || !classType->is(BaseType::TY_CLASS)) {
    return;
  }
  auto astIt = codegenClassAstByType.find(classType);
  if (astIt == codegenClassAstByType.end()) {
    return;
  }
  const Class* classNode = astIt->second;
  if (std::ranges::none_of(classNode->getFields(), [](const VarDecl* v) -> bool {
        return !v->getIsStatic() && v->getValue() != nullptr;
      })) {
    return;
  }
  Value* selfSym = scope->lookup("self");
  if (selfSym == nullptr || selfSym->getLlvmValue() == nullptr) {
    throw CodegenError(node->getSpan(), "Constructor missing self parameter");
  }
  auto* structTy = llvm::cast<llvm::StructType>(getOrCreateLlvmType(classType));
  llvm::Value* selfPtr =
      builder->CreateLoad(builder->getPtrTy(), selfSym->getLlvmValue(), "self.ptr");
  std::vector<Field*> const layoutFields = classType->getFields();
  for (VarDecl* v : classNode->getFields()) {
    if (v->getIsStatic() || v->getValue() == nullptr) {
      continue;
    }
    std::string const& name = v->getIdentifier()->getValue();
    // Inherited fields come first in the layout; field names are unique across the chain.
    auto layoutIt = std::ranges::find_if(
        layoutFields, [&name](const Field* f) -> bool { return f->name == name; });
    if (layoutIt == layoutFields.end()) {
      continue;
    }
    auto const layoutIdx = static_cast<unsigned>(layoutIt - layoutFields.begin());
    unsigned const structIdx = TypeUtils::classDataFieldStructIndex(classType, layoutIdx);
    llvm::Value* slotPtr = builder->CreateStructGEP(structTy, selfPtr, structIdx, name + ".ptr");
    emitFieldDefaultStore(result, v, (*layoutIt)->type, slotPtr);
  }
}

auto Codegen::defineSynthesizedClassConstructor(std::unique_ptr<lesma::Value>& result,
                                                lesma::Value* ctorSym, const Class* astNode)
    -> void {
  SymbolTable* savedScope = scope;
  scope = ctorSym->getBodyScope();
  if (scope == nullptr) {
    throw CodegenError(astNode->getSpan(), "Synthesized constructor has no body scope");
  }
  currentFunction = ctorSym;
  deferStack.emplace_back();
  pushDeferBaseline();
  pushArcOwnedSlotFrame();

  if (ctorSym->getLlvmValue() == nullptr) {
    throw CodegenError(astNode->getSpan(), "Synthesized constructor has no LLVM function");
  }
  auto* f = llvm::cast<Function>(ctorSym->getLlvmValue());

  BasicBlock* entry = BasicBlock::Create(theModule->getContext(), "entry", f);
  builder->SetInsertPoint(entry);
  setDebugLoc(astNode->getSpan());

  llvm::DIFile* declFile = moduleDiFile;
  unsigned declLine = 1U;
  if (astNode->getNameSpan().isValid() && astNode->getNameSpan().Start.isValid()) {
    unsigned const bid = sourceManager->FindBufferContainingLoc(astNode->getNameSpan().Start);
    if (bid != 0U) {
      declFile = getOrCreateDiFileForBuffer(bid);
    }
    declLine = sourceManager->getLineAndColumn(astNode->getNameSpan().Start).first;
  }

  auto lookupInCurrentScope = [this](const std::string& name) -> Value* {
    for (auto* symbol : scope->getSymbols()) {
      if (symbol->getName() == name) {
        return symbol;
      }
    }
    return nullptr;
  };

  int fieldIndex = 0;
  for (const auto& field : ctorSym->getType()->getFields()) {
    auto* param = f->getArg(fieldIndex);
    std::string const paramName = field->name;

    param->setName(paramName);

    llvm::Value* ptr = builder->CreateAlloca(param->getType(), nullptr, param->getName() + "_ptr");
    llvm::Instruction* storeParam = builder->CreateStore(param, ptr);
    emitParameterDebugDeclare(f, ptr, paramName, static_cast<unsigned>(fieldIndex + 1), declFile,
                              declLine, param->getType(), storeParam);

    if (auto* existingParam = lookupInCurrentScope(paramName);
        existingParam != nullptr && existingParam->getLlvmValue() == nullptr) {
      existingParam->setLlvmValue(ptr);
      existingParam->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
    } else {
      auto symbol = std::make_unique<Value>(field->name, field->type, ptr);
      symbol->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
      scope->insertSymbol(std::move(symbol));
    }

    fieldIndex++;
  }

  Type* classType = ctorSym->getType()->getFields()[0]->type->getElementType();
  getOrCreateLlvmType(classType);
  auto* structTy = llvm::cast<llvm::StructType>(getOrCreateLlvmType(classType));
  Value* selfSym = scope->lookup("self");
  if (selfSym == nullptr) {
    throw CodegenError(astNode->getSpan(), "Synthesized constructor missing self parameter");
  }
  llvm::Value* selfAlloca = selfSym->getLlvmValue();
  llvm::Value* selfPtr = builder->CreateLoad(builder->getPtrTy(), selfAlloca, "self.ptr");
  // Vtable pointer is initialized at the allocation site for the concrete class. Re-emitting it
  // here would let synthesized base constructors overwrite a derived object's vtable.

  std::vector<Field*> const layoutFields = classType->getFields();
  size_t layoutIdx = 0;
  for (VarDecl* v : astNode->getFields()) {
    if (v->getIsStatic()) {
      continue;
    }
    if (layoutIdx >= layoutFields.size()) {
      break;
    }
    Type* storageTy = layoutFields[layoutIdx]->type;
    unsigned const structIdx =
        TypeUtils::classDataFieldStructIndex(classType, static_cast<unsigned>(layoutIdx));
    llvm::Value* slotPtr = builder->CreateStructGEP(structTy, selfPtr, structIdx,
                                                    v->getIdentifier()->getValue() + ".ptr");
    layoutIdx++;
    if (v->getValue() != nullptr) {
      emitFieldDefaultStore(result, v, storageTy, slotPtr);
    } else {
      Value* ps = scope->lookup(v->getIdentifier()->getValue());
      if (ps == nullptr) {
        throw CodegenError(astNode->getSpan(), "Missing parameter for field {}",
                           v->getIdentifier()->getValue());
      }
      getOrCreateLlvmType(storageTy);
      if (storageTy->is(BaseType::TY_FUNCTION)) {
        // The parameter slot is either the pair itself or holds a pointer to one.
        llvm::Value* pairSrc = ps->getStoresFuncValuePair()
                                   ? ps->getLlvmValue()
                                   : builder->CreateLoad(builder->getPtrTy(), ps->getLlvmValue(),
                                                         v->getIdentifier()->getValue() + ".arg");
        llvm::Value* pair =
            emitFuncValuePairAggregate(pairSrc, v->getIdentifier()->getValue() + ".fnpair");
        if (TypeUtils::containsArcManagedValue(storageTy)) {
          emitRetainLoadedValue(storageTy, pair, true);
        }
        builder->CreateStore(pair, slotPtr);
        continue;
      }
      llvm::Value* loaded =
          loadStoredAggregateFieldValue(ps->getLlvmValue(), storageTy,
                                        llvm::Twine(v->getIdentifier()->getValue()).concat(".arg"));
      if (TypeUtils::containsArcManagedValue(storageTy)) {
        emitRetainLoadedValue(storageTy, loaded, ps->getStoresFuncValuePair());
      }
      builder->CreateStore(loaded, slotPtr);
    }
  }

  flushDeferredFramesForReturn();
  emitReleaseCurrentArcOwnedSlots();
  builder->CreateRetVoid();

  deferStack.pop_back();
  deferBaselineStack.pop();

  for (BasicBlock& bb : *f) {
    if (bb.hasTerminator()) {
      continue;
    }
    builder->SetInsertPoint(&bb);
    emitReleaseCurrentArcOwnedSlots();
    builder->CreateRetVoid();
  }

  popArcOwnedSlotFrame(false);

  isReturn = false;
  verifyFunctionOrThrow(*f, astNode->getSpan(), "Invalid synthesized constructor");

  scope = savedScope;
  currentFunction = nullptr;
  builder->SetInsertPoint(&topLevelFunc->back());
  builder->SetCurrentDebugLocation(llvm::DebugLoc());
}

auto Codegen::getOrEmitClassVtableGlobal(lesma::Type* classTy, const Class* astNode)
    -> llvm::GlobalVariable* {
  auto it = classVtableGlobals.find(classTy);
  if (it != classVtableGlobals.end()) {
    return it->second;
  }
  if (astNode == nullptr && classTy != nullptr && !classTy->getDisplayName().empty()) {
    if (auto dit = codegenClassAstByDisplayName.find(classTy->getDisplayName());
        dit != codegenClassAstByDisplayName.end()) {
      astNode = dit->second;
    }
  }
  const auto& order = classTy->getClassVtableMethodOrder();
  llvm::Type* const ptrTy = builder->getPtrTy();
  auto* ptrTyTyped = llvm::cast<llvm::PointerType>(ptrTy);
  if (order.empty()) {
    classVtableGlobals[classTy] = nullptr;
    return nullptr;
  }

  // Reached for a superclass too, which the program may never name (it constructs an imported
  // subclass only): lower the type before mangling its name.
  getOrCreateLlvmType(classTy);
  llvm::SMRange const emptySpan{};
  std::string const vn = "lesma.vt." + MangleUtils::getTypeMangledName(emptySpan, classTy);
  if (llvm::GlobalVariable* existing = theModule->getGlobalVariable(vn, true)) {
    classVtableGlobals[classTy] = existing;
    return existing;
  }

  auto* arrTy = llvm::ArrayType::get(ptrTy, order.size());
  std::vector<llvm::Constant*> elems(order.size(), llvm::ConstantPointerNull::get(ptrTyTyped));

  if (Type* sup = classTy->getClassSuperclass()) {
    const Class* supAst = nullptr;
    if (auto sit = codegenClassAstByType.find(sup); sit != codegenClassAstByType.end()) {
      supAst = sit->second;
    }
    llvm::GlobalVariable* pg = getOrEmitClassVtableGlobal(sup, supAst);
    if (pg != nullptr && pg->hasInitializer()) {
      if (auto* carr = llvm::dyn_cast<llvm::ConstantArray>(pg->getInitializer())) {
        for (unsigned i = 0; i < carr->getNumOperands() && i < elems.size(); ++i) {
          elems[i] = remapVtableSlotConstant(theModule.get(), ptrTyTyped,
                                             llvm::cast<llvm::Constant>(carr->getOperand(i)));
        }
      }
    }
  }

  if (astNode != nullptr) {
    for (FuncDecl* m : astNode->getMethods()) {
      if (m->getName() == "new") {
        continue;
      }
      Value* rs = m->getResolvedSymbol();
      if (rs == nullptr) {
        continue;
      }
      std::string const methodKey = makeResolvedCallableKey(rs);
      llvm::Constant* fnConst = materializeVtableFunctionPointer(theModule.get(), ptrTyTyped, rs);
      if (fnConst == nullptr) {
        continue;
      }
      for (size_t i = 0; i < order.size(); ++i) {
        if (order[i] == methodKey) {
          elems[i] = fnConst;
          break;
        }
      }
    }
  }

  llvm::Constant* init = llvm::ConstantArray::get(arrTy, elems);
  // LinkOnceODR + hidden keeps one definition when several modules emit the same class; they are
  // all linked into the program module. Not pinned in llvm.compiler.used: a class that is never
  // constructed never stores its vtable, so GlobalDCE can drop it together with its methods.
  auto* gv = new llvm::GlobalVariable(*theModule, arrTy, true,
                                      llvm::GlobalValue::LinkOnceODRLinkage, init, vn);
  gv->setVisibility(llvm::GlobalValue::HiddenVisibility);
  classVtableGlobals[classTy] = gv;
  return gv;
}

auto Codegen::emitInitClassVtablePointer(lesma::Type* classTy, llvm::Value* objectPtr) -> void {
  if (classTy == nullptr || !classTy->is(BaseType::TY_CLASS) || objectPtr == nullptr) {
    return;
  }
  auto* st = llvm::cast<llvm::StructType>(getOrCreateLlvmType(classTy));
  if (classTy->getClassSuperclass() == nullptr && !classTy->getClassHasDerivedClass()) {
    // Nothing dispatches through the vtable of a class outside any hierarchy (see
    // callMethodByName), and referencing it would keep every method of the class alive: `str`'s
    // vtable alone kept all of its methods in every program. A subclass declared later, in a
    // module that imports this one, dispatches through the static type's vtable when it finds
    // none.
    builder->CreateStore(llvm::ConstantPointerNull::get(builder->getPtrTy()),
                         builder->CreateStructGEP(st, objectPtr, 0, "vptr.slot"));
    return;
  }
  const Class* ast = nullptr;
  if (auto ait = codegenClassAstByType.find(classTy); ait != codegenClassAstByType.end()) {
    ast = ait->second;
  }
  if (ast == nullptr && !classTy->getDisplayName().empty()) {
    if (auto dit = codegenClassAstByDisplayName.find(classTy->getDisplayName());
        dit != codegenClassAstByDisplayName.end()) {
      ast = dit->second;
    }
  }
  llvm::GlobalVariable* vtGlobal = getOrEmitClassVtableGlobal(classTy, ast);
  llvm::Value* slot = builder->CreateStructGEP(st, objectPtr, 0, "vptr.slot");
  if (vtGlobal != nullptr) {
    builder->CreateStore(vtGlobal, slot);
  } else {
    builder->CreateStore(llvm::ConstantPointerNull::get(builder->getPtrTy()), slot);
  }
}

auto Codegen::visit(const TraitDecl* /*node*/) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  // Trait declarations are typechecking-only; witnesses are emitted per impl site when used.
  return result;
}

auto Codegen::visit(const Class* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  setDebugLoc(node->getSpan());
  if (!node->getGenericParams().empty()) {
    genericClasses[node->getIdentifier()] = node;
    auto* genericSymbol = scope->lookupStruct(node->getIdentifier());
    if (genericSymbol != nullptr) {
      genericSymbol->setGenericClassTemplate(node);
      // Globals must exist before `Box.tag`-style use that precedes any specialization.
      if (genericSymbol->getType() != nullptr) {
        emitClassStaticFieldGlobals(result, genericSymbol->getType(), node);
      }
    }
    return result;
  }

  lesma::Value* existingStruct = scope->lookupStruct(node->getIdentifier());
  if (existingStruct == nullptr) {
    throw CodegenError(node->getSpan(), "Missing typechecked class symbol for {}",
                       node->getIdentifier());
  }

  // A concrete subclass of a generic one (`class Child : Base<int>`) needs that specialization's
  // methods (`super.new`, inherited and overridden methods): lowering the base type emits them,
  // as a `Base<int>` written anywhere else in the program would.
  if (TypeExpr* baseTypeExpr = node->getBaseType();
      baseTypeExpr != nullptr && !baseTypeExpr->getTypeArgs().empty()) {
    result = baseTypeExpr->accept(*this);
  }

  lesma::Type* type = existingStruct->getType();
  codegenClassAstByType[type] = node;
  if (!type->getDisplayName().empty()) {
    codegenClassAstByDisplayName.insert({type->getDisplayName(), node});
  }
  if (type->getLlvmType() == nullptr) {
    getOrCreateLlvmType(type);
  }

  auto* selfType = types.pointerTo(type, builder->getPtrTy());
  methodSelfSymbols.push_back(std::make_unique<Value>(node->getIdentifier(), selfType));
  methodSelfSymbols.back()->setExported(node->isExported());
  selfSymbol = methodSelfSymbols.back().get();
  auto hasConstructor = false;
  for (auto* func : node->getMethods()) {
    result = func->accept(*this);
    if (func->getName() == "new") {
      hasConstructor = true;
      std::vector<lesma::Type*> constructorParams =
          buildClassMethodParamTypesForLookup(result, func);
      auto* constructor = scope->lookupFunction("new", constructorParams);
      existingStruct->setConstructor(constructor);
    }
  }

  {
    std::unordered_set<std::string> explicitMethodNames;
    for (FuncDecl* func : node->getMethods()) {
      explicitMethodNames.insert(func->getName());
    }
    for (const std::string& traitName : node->getImplTraitNames()) {
      auto trIt = traitDeclByName.find(traitName);
      if (trIt == traitDeclByName.end()) {
        continue;
      }
      for (FuncDecl* req : trIt->second->getRequirements()) {
        if (req->getBody() == nullptr) {
          continue;
        }
        if (explicitMethodNames.contains(req->getName())) {
          continue;
        }
        result = req->accept(*this);
      }
    }
  }

  if (!hasConstructor) {
    lesma::Value* synthCtor = declareSynthesizedClassConstructor(node, type, existingStruct);
    existingStruct->setConstructor(synthCtor);
  }

  emitClassStaticFieldGlobals(result, type, node);

  getOrEmitClassVtableGlobal(type, node);

  selfSymbol = nullptr;
  return result;
}

auto Codegen::emitClassStaticFieldGlobals(std::unique_ptr<lesma::Value>& result,
                                          lesma::Type* classTy, const Class* astNode) -> void {
  if (classTy == nullptr || astNode == nullptr) {
    return;
  }
  llvm::SMRange const span = astNode->getSpan();
  for (VarDecl* vd : astNode->getFields()) {
    if (!vd->getIsStatic()) {
      continue;
    }
    Value* sym = vd->getResolvedSymbol();
    if (sym == nullptr) {
      continue;
    }
    lesma::Type* fieldTy = sym->getType();
    getOrCreateLlvmType(fieldTy);
    llvm::Type* storageTy = fieldTy->getLlvmType();
    if (fieldTy->is(BaseType::TY_CLASS)) {
      storageTy = builder->getPtrTy();
    } else if (fieldTy->is(BaseType::TY_PTR) && fieldTy->getElementType() != nullptr &&
               fieldTy->getElementType()->is(BaseType::TY_CLASS)) {
      storageTy = builder->getPtrTy();
    } else if (fieldTy->is(BaseType::TY_FUNCTION) && sym->getStoresFuncValuePair()) {
      storageTy = getFuncValuePairLlvmType();
    }
    std::string classManglePart;
    if (classTy->is(BaseType::TY_CLASS) && !classTy->getGenericParams().empty()) {
      std::string const& dn = classTy->getDisplayName();
      if (dn.empty()) {
        throw CodegenError(span, "Internal error: generic class template missing display name");
      }
      classManglePart = "(tmpl_" + dn + ")";
    } else {
      classManglePart = MangleUtils::getTypeMangledName(span, classTy);
    }
    std::string const gvName = std::string{"lesma.sfs."} + classManglePart + "." + sym->getName();
    // Other modules read and write the field through a declaration of this symbol (see
    // emitClassStaticFieldValue), so it is named after this module and not private.
    std::string const symbolName = MangleUtils::getGlobalVariableSymbolName(filename, gvName);
    if (theModule->getGlobalVariable(symbolName, true) != nullptr) {
      continue;
    }
    llvm::GlobalVariable* gv = nullptr;
    if (declarationsOnly) {
      // The stdlib's shipped object defines (and initializes) it.
      gv = new llvm::GlobalVariable(*theModule, storageTy, false,
                                    llvm::GlobalValue::ExternalLinkage, nullptr, symbolName);
      gv->setVisibility(llvm::GlobalValue::HiddenVisibility);
      sym->setLlvmValue(gv);
      sym->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
      continue;
    }
    llvm::Constant* init = llvm::Constant::getNullValue(storageTy);
    gv = new llvm::GlobalVariable(*theModule, storageTy, false, llvm::GlobalValue::ExternalLinkage,
                                  init, symbolName);
    gv->setVisibility(llvm::GlobalValue::HiddenVisibility);
    sym->setLlvmValue(gv);
    sym->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
    registerModuleArcRoot(gv, fieldTy, gvName, sym->getStoresFuncValuePair());
    if (vd->getValue() != nullptr) {
      result = vd->getValue()->accept(*this);
      auto* valueResult = result.get();
      const bool funcPairStorage =
          fieldTy->is(BaseType::TY_FUNCTION) && sym->getStoresFuncValuePair();
      if (funcPairStorage) {
        if (valueResult->getLlvmValue() == nullptr && !fieldTy->getGenericParams().empty()) {
          builder->CreateStore(llvm::ConstantAggregateZero::get(getFuncValuePairLlvmType()), gv);
        } else if (valueResult->getLlvmValue() != nullptr &&
                   valueResult->getLlvmValue()->getType() == getFuncValuePairLlvmType()) {
          if (!valueResult->getArcOwnedValue()) {
            emitRetainLoadedValue(fieldTy, valueResult->getLlvmValue(), true);
          }
          builder->CreateStore(valueResult->getLlvmValue(), gv);
        } else if (valueResult->getStoresFuncValuePair()) {
          llvm::StructType* pt = getFuncValuePairLlvmType();
          llvm::Value* loaded = builder->CreateLoad(pt, valueResult->getLlvmValue(),
                                                    sym->getName() + ".sfnpair.init");
          if (!valueResult->getArcOwnedValue()) {
            emitRetainLoadedValue(fieldTy, loaded, true);
          }
          builder->CreateStore(loaded, gv);
        } else {
          auto rhs = cast(result, vd->getValue()->getSpan(), valueResult, fieldTy);
          if (!valueResult->getArcOwnedValue() && TypeUtils::containsArcManagedValue(fieldTy)) {
            emitRetainLoadedValue(fieldTy, rhs->getLlvmValue(), false);
          }
          builder->CreateStore(rhs->getLlvmValue(), gv);
        }
        if (valueResult->getStoresFuncValuePair() &&
            valueResult->getClosureCalleeUsesEnvParameter()) {
          sym->setClosureCalleeUsesEnvParameter(valueResult->getClosureCalleeUsesEnvParameter());
        } else if (auto* le = llvm::dyn_cast_if_present<LambdaExpr>(vd->getValue())) {
          if (Value* rs = le->getResolvedSymbol(); rs != nullptr) {
            sym->setClosureCalleeUsesEnvParameter(rs->getClosureCalleeUsesEnvParameter());
          }
        } else if (llvm::dyn_cast_if_present<FuncCall>(vd->getValue()) != nullptr &&
                   fieldTy->is(BaseType::TY_FUNCTION)) {
          sym->setClosureCalleeUsesEnvParameter(true);
        }
      } else {
        auto rhs = cast(result, vd->getValue()->getSpan(), valueResult, fieldTy);
        if (!valueResult->getArcOwnedValue() && TypeUtils::containsArcManagedValue(fieldTy)) {
          emitRetainLoadedValue(fieldTy, rhs->getLlvmValue(), false);
        }
        builder->CreateStore(rhs->getLlvmValue(), gv);
      }
    }
  }
}

auto Codegen::llvmGlobalForClassStaticField(lesma::Type* classTy, const std::string& fieldName)
    -> llvm::Value* {
  // Globals are emitted once on the class template; specialized codegen shells may omit static
  // Field entries, so always resolve storage from the template type.
  Type* templateTy = classTy;
  if (auto it = specializedClassTemplateOf.find(classTy); it != specializedClassTemplateOf.end()) {
    templateTy = it->second;
  }
  Field* tf = TypeUtils::findStaticFieldInClass(templateTy, fieldName);
  if (tf == nullptr || tf->getDeclarationSymbol() == nullptr) {
    return nullptr;
  }
  return tf->getDeclarationSymbol()->getLlvmValue();
}

auto Codegen::visit(const Enum* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  setDebugLoc(node->getSpan());
  if (!node->getGenericParams().empty()) {
    genericEnums[node->getIdentifier()] = node;
    std::string displayName = node->getIdentifier();
    displayName += "<";
    for (size_t i = 0; i < node->getGenericParams().size(); ++i) {
      if (i > 0U) {
        displayName += ", ";
      }
      displayName += node->getGenericParams()[i];
    }
    displayName += ">";
    codegenEnumAstByDisplayName[displayName] = node;
    lesma::Value* templateEnumSym = scope->lookupStruct(node->getIdentifier());
    if (templateEnumSym != nullptr && templateEnumSym->getType() != nullptr) {
      methodSelfSymbols.push_back(
          std::make_unique<Value>(node->getIdentifier() + ".enum", templateEnumSym->getType()));
      methodSelfSymbols.back()->setExported(node->isExported());
      selfSymbol = methodSelfSymbols.back().get();
      for (FuncDecl* func : node->getMethods()) {
        if (!func->getGenericParams().empty()) {
          result = func->accept(*this);
        }
      }
      selfSymbol = nullptr;
    }
    return result;
  }
  lesma::Value* existingEnum = scope->lookupStruct(node->getIdentifier());
  if (existingEnum == nullptr) {
    throw CodegenError(node->getSpan(), "Missing typechecked enum symbol for {}",
                       node->getIdentifier());
  }
  lesma::Type* type = existingEnum->getType();
  codegenEnumAstByType[type] = node;
  if (!type->getDisplayName().empty()) {
    codegenEnumAstByDisplayName.insert({type->getDisplayName(), node});
  }
  getOrCreateLlvmType(type);
  methodSelfSymbols.push_back(std::make_unique<Value>(node->getIdentifier(), type));
  methodSelfSymbols.back()->setExported(node->isExported());
  selfSymbol = methodSelfSymbols.back().get();
  for (FuncDecl* func : node->getMethods()) {
    result = func->accept(*this);
  }
  auto variants = type->getEnumVariants();
  for (unsigned i = 0; i < variants.size(); ++i) {
    if (variants[i] == nullptr) {
      continue;
    }
    declareOrDefineSyntheticEnumMethod(type, node, variants[i], i,
                                       SyntheticEnumMethodKind::CONSTRUCTOR);
  }
  selfSymbol = nullptr;
  return result;
}

auto Codegen::emitEnumMonomorph(lesma::Type* specialized, const Enum* templateAst)
    -> lesma::Value* {
  if (specialized == nullptr || templateAst == nullptr) {
    throw CodegenError({}, "Internal error: emitEnumMonomorph requires specialized enum input");
  }
  if (codegenEnumAstByType.contains(specialized) && specialized->getLlvmType() != nullptr) {
    return scope->lookupStruct(templateAst->getIdentifier());
  }
  auto envIt = specializedClassTypeEnvs.find(specialized);
  if (envIt == specializedClassTypeEnvs.end()) {
    throw CodegenError(templateAst->getSpan(), "Missing specialization env for enum {}",
                       specialized->getDisplayName());
  }
  auto saved = currentGenericTypes;
  auto* savedSelfSymbol = selfSymbol;
  currentGenericTypes = envIt->second;
  getOrCreateLlvmType(specialized);
  codegenEnumAstByType[specialized] = templateAst;
  if (!specialized->getDisplayName().empty()) {
    codegenEnumAstByDisplayName.insert({specialized->getDisplayName(), templateAst});
  }
  methodSelfSymbols.push_back(
      std::make_unique<Value>(templateAst->getIdentifier() + ".enum", specialized));
  methodSelfSymbols.back()->setExported(templateAst->isExported());
  selfSymbol = methodSelfSymbols.back().get();
  for (FuncDecl* method : templateAst->getMethods()) {
    method->accept(*this);
  }
  auto variants = specialized->getEnumVariants();
  for (unsigned i = 0; i < variants.size(); ++i) {
    if (variants[i] == nullptr) {
      continue;
    }
    declareOrDefineSyntheticEnumMethod(specialized, templateAst, variants[i], i,
                                       SyntheticEnumMethodKind::CONSTRUCTOR);
  }
  selfSymbol = savedSelfSymbol;
  currentGenericTypes = std::move(saved);
  return scope->lookupStruct(templateAst->getIdentifier());
}

auto Codegen::declareOrDefineSyntheticEnumMethod(lesma::Type* enumType, const Enum* astNode,
                                                 EnumVariant* variant, unsigned variantIndex,
                                                 SyntheticEnumMethodKind kind) -> lesma::Value* {
  if (enumType == nullptr || astNode == nullptr || variant == nullptr) {
    return nullptr;
  }
  if (kind != SyntheticEnumMethodKind::CONSTRUCTOR) {
    return nullptr;
  }
  std::string name = variant->name;
  bool isStaticMethod = true;
  std::vector<lesma::Type*> lookupParamTypes;
  std::vector<std::unique_ptr<Field>> loweredFields;
  for (size_t i = 0; i < variant->payloadTypes.size(); ++i) {
    Type* payloadType = variant->payloadTypes[i];
    Type* loweredParam = payloadType;
    if (payloadType != nullptr && payloadType->is(BaseType::TY_CLASS)) {
      loweredParam = types.pointerTo(payloadType, builder->getPtrTy());
    }
    lookupParamTypes.push_back(loweredParam);
    loweredFields.push_back(std::make_unique<Field>("arg" + std::to_string(i), loweredParam));
  }
  Value* existing = scope->lookupFunction(name, lookupParamTypes,
                                          FunctionLookupKind::OVERLOAD_IDENTITY, nullptr, enumType);
  Type* returnType = enumType;
  if (existing == nullptr) {
    auto syntheticType =
        std::make_unique<Type>(BaseType::TY_FUNCTION, nullptr, std::move(loweredFields));
    syntheticType->setReturnType(returnType);
    Type* syntheticTypePtr = cacheType(std::move(syntheticType));
    auto syntheticSymbol = std::make_unique<Value>(name, syntheticTypePtr);
    syntheticSymbol->setCategory(ValueCategory::CALLABLE_SYMBOL);
    syntheticSymbol->setDeclarationKind(ValueDeclarationKind::METHOD);
    syntheticSymbol->setExported(astNode->isExported());
    syntheticSymbol->setStaticMethod(isStaticMethod);
    syntheticSymbol->setMemberDeclaredInClass(enumType);
    syntheticSymbol->setDeclarationSpan(variant->getDeclarationSpan());
    syntheticSymbol->setDeclarationFilePath(filename);
    scope->insertSymbol(std::move(syntheticSymbol));
    existing = scope->lookupFunction(name, lookupParamTypes, FunctionLookupKind::OVERLOAD_IDENTITY,
                                     nullptr, enumType);
    if (existing == nullptr) {
      throw CodegenError(astNode->getSpan(), "Failed to synthesize enum helper '{}'", name);
    }
  }
  if (existing->getLlvmValue() != nullptr) {
    return existing;
  }
  returnType = existing->getType()->getReturnType();
  if (returnType == nullptr) {
    throw CodegenError(astNode->getSpan(), "Enum helper '{}' is missing a return type", name);
  }
  getOrCreateLlvmType(returnType);
  std::vector<llvm::Type*> paramLLVMTypes;
  auto functionFields = existing->getType()->getFields();
  paramLLVMTypes.reserve(functionFields.size());
  for (Field* field : functionFields) {
    getOrCreateLlvmType(field->type);
    paramLLVMTypes.push_back(field->type->getLlvmType());
  }
  llvm::Type* llvmReturnType =
      returnType->is(BaseType::TY_PTR) ? builder->getPtrTy() : returnType->getLlvmType();
  std::string mangledName =
      getMangledName(astNode->getSpan(), name, lookupParamTypes, selfSymbol != nullptr);
  if (specializedClassTemplateOf.contains(enumType)) {
    // A generic enum's constructors are emitted by every module that uses the instantiation
    // (json and requests both build `Result<JsonRoot, JsonErr>`): the binding suffix marks them
    // as one ODR definition (see markOdrDefinitions), as for generic methods.
    mangledName += "|" + MangleUtils::getTypeMangledName(astNode->getSpan(), enumType);
  }
  llvm::FunctionType* functionType = FunctionType::get(llvmReturnType, paramLLVMTypes, false);
  llvm::Function* function = llvm::Function::Create(functionType, llvm::GlobalValue::PrivateLinkage,
                                                    mangledName, *theModule);
  attachFunctionDebugInfo(function, name, mangledName, variant->getDeclarationSpan(),
                          llvm::GlobalValue::PrivateLinkage, false);
  std::vector<std::unique_ptr<Field>> loweredTypeFields;
  loweredTypeFields.reserve(functionFields.size());
  for (Field* field : functionFields) {
    loweredTypeFields.push_back(std::make_unique<Field>(field->name, field->type));
  }
  auto loweredType =
      std::make_unique<Type>(BaseType::TY_FUNCTION, functionType, std::move(loweredTypeFields));
  loweredType->setReturnType(returnType);
  existing->setType(cacheType(std::move(loweredType)));
  existing->setLlvmValue(function);
  existing->setCategory(ValueCategory::CALLABLE_SYMBOL);
  existing->setMangledName(mangledName);
  existing->setStaticMethod(isStaticMethod);
  syntheticEnumMethodBodies.push_back(
      SyntheticEnumMethodBody{existing, enumType, variantIndex, kind});
  return existing;
}

auto Codegen::defineSyntheticEnumMethod(std::unique_ptr<lesma::Value>& result,
                                        const SyntheticEnumMethodBody& body) -> void {
  if (body.symbol == nullptr || body.enumType == nullptr ||
      body.symbol->getLlvmValue() == nullptr) {
    return;
  }
  auto variants = body.enumType->getEnumVariants();
  if (body.variantIndex >= variants.size() || variants[body.variantIndex] == nullptr) {
    throw CodegenError(body.enumType->getDeclarationSpan(), "Invalid synthetic enum method body");
  }
  EnumVariant* variant = variants[body.variantIndex];
  llvm::Function* function = llvm::cast<llvm::Function>(body.symbol->getLlvmValue());
  if (!function->empty()) {
    return;
  }
  BasicBlock* entry = BasicBlock::Create(theModule->getContext(), "entry", function);
  builder->SetInsertPoint(entry);
  setDebugLoc(variant->getDeclarationSpan());
  std::vector<llvm::Value*> args;
  args.reserve(function->arg_size());
  for (llvm::Argument& arg : function->args()) {
    args.push_back(&arg);
  }
  switch (body.kind) {
  case SyntheticEnumMethodKind::CONSTRUCTOR: {
    std::vector<std::unique_ptr<lesma::Value>> payloadStorage;
    std::vector<lesma::Value*> payloadValues;
    payloadStorage.reserve(variant->payloadTypes.size());
    for (size_t i = 0; i < variant->payloadTypes.size(); ++i) {
      Type* payloadType = variant->payloadTypes[i];
      Type* loweredParam = payloadType;
      if (payloadType != nullptr && payloadType->is(BaseType::TY_CLASS)) {
        loweredParam = types.pointerTo(payloadType, builder->getPtrTy());
      }
      payloadStorage.push_back(std::make_unique<Value>("", loweredParam, args[i]));
      payloadValues.push_back(payloadStorage.back().get());
    }
    auto constructed = emitEnumConstructValue(result, variant->getDeclarationSpan(), body.enumType,
                                              body.variantIndex, payloadValues);
    builder->CreateRet(constructed->getLlvmValue());
    break;
  }
  }
}

auto Codegen::superMethodReceiverMatchesFormalCodegen(Type* formalReceiverClass,
                                                      Type* staticSuperType) const -> bool {
  if (formalReceiverClass == nullptr || staticSuperType == nullptr) {
    return false;
  }
  if (formalReceiverClass->isEqual(staticSuperType)) {
    return true;
  }
  if (auto specIt = specializedClassTemplateOf.find(staticSuperType);
      specIt != specializedClassTemplateOf.end() && formalReceiverClass->isEqual(specIt->second)) {
    return true;
  }
  return false;
}

auto Codegen::emitClassStaticFieldValue(Type* classTy, const std::string& field,
                                        llvm::SMRange unknownFieldSpan,
                                        llvm::SMRange storageDiagSpan)
    -> std::unique_ptr<lesma::Value> {
  Field* sf = TypeUtils::findStaticFieldInClass(classTy, field);
  if (sf == nullptr) {
    if (auto it = specializedClassTemplateOf.find(classTy);
        it != specializedClassTemplateOf.end()) {
      sf = TypeUtils::findStaticFieldInClass(it->second, field);
    }
  }
  if (sf == nullptr) {
    throw CodegenError(unknownFieldSpan, "Unknown static field {} for class {}", field,
                       classTy->getDisplayName().empty() ? "(unknown)" : classTy->getDisplayName());
  }
  llvm::Value* gv = llvmGlobalForClassStaticField(classTy, field);
  if (gv == nullptr) {
    throw CodegenError(storageDiagSpan, "Static field {} has no lowered storage", field);
  }
  if (auto* gvVar = llvm::dyn_cast<llvm::GlobalVariable>(gv);
      gvVar != nullptr && gvVar->getParent() != theModule.get()) {
    llvm::StringRef const gname = gvVar->getName();
    llvm::GlobalVariable* localGv = theModule->getGlobalVariable(gname, true);
    if (localGv == nullptr) {
      // Defined by the class's module (emitClassStaticFieldGlobals): use that one storage
      // through a declaration. A copy here would read the zero it starts as, never the value the
      // defining module initializes or the writes it makes.
      localGv = new llvm::GlobalVariable(*theModule, gvVar->getValueType(), gvVar->isConstant(),
                                         llvm::GlobalValue::ExternalLinkage, nullptr, gname);
      localGv->setVisibility(gvVar->getVisibility());
      localGv->setThreadLocalMode(gvVar->getThreadLocalMode());
      localGv->copyAttributesFrom(gvVar);
      localGv->setAlignment(gvVar->getAlign());
      localGv->setDSOLocal(gvVar->isDSOLocal());
      localGv->setUnnamedAddr(gvVar->getUnnamedAddr());
    }
    gv = localGv;
  }
  lesma::Type* ft = sf->type;
  getOrCreateLlvmType(ft);
  if (isAssignment) {
    lesma::Type* ptrToVal = ft;
    if (ft->is(BaseType::TY_CLASS)) {
      ptrToVal = types.pointerTo(ft, builder->getPtrTy());
    } else if (ft->is(BaseType::TY_PTR) && ft->getElementType() != nullptr &&
               ft->getElementType()->is(BaseType::TY_CLASS)) {
      ptrToVal = types.pointerTo(ft, builder->getPtrTy());
    } else if (!ft->is(BaseType::TY_PTR)) {
      ptrToVal = types.pointerTo(ft, builder->getPtrTy());
    }
    auto out = std::make_unique<Value>("", ptrToVal, gv);
    if (ft->is(BaseType::TY_FUNCTION) && sf->getDeclarationSymbol() != nullptr &&
        sf->getDeclarationSymbol()->getStoresFuncValuePair()) {
      out->setStoresFuncValuePair(true);
      out->setClosureCalleeUsesEnvParameter(
          sf->getDeclarationSymbol()->getClosureCalleeUsesEnvParameter());
    }
    return out;
  }
  if (ft->is(BaseType::TY_FUNCTION) && sf->getDeclarationSymbol() != nullptr &&
      sf->getDeclarationSymbol()->getStoresFuncValuePair()) {
    auto slot = std::make_unique<Value>("", ft, gv);
    slot->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
    slot->setStoresFuncValuePair(true);
    slot->setClosureCalleeUsesEnvParameter(
        sf->getDeclarationSymbol()->getClosureCalleeUsesEnvParameter());
    return slot;
  }
  llvm::Type* storageTy = ft->getLlvmType();
  if (ft->is(BaseType::TY_CLASS)) {
    storageTy = builder->getPtrTy();
  } else if (ft->is(BaseType::TY_PTR) && ft->getElementType() != nullptr &&
             ft->getElementType()->is(BaseType::TY_CLASS)) {
    storageTy = builder->getPtrTy();
  }
  return std::make_unique<Value>("", ft, builder->CreateLoad(storageTy, gv));
}

auto Codegen::emitClassInstanceDataField(Value* classStructSym, llvm::Value* objectBase,
                                         const std::string& field, llvm::SMRange span,
                                         bool baseMayBeNonPointer)
    -> std::unique_ptr<lesma::Value> {
  lesma::Type* structTy = classStructSym->getType();
  auto index = TypeUtils::findIndexInFields(structTy, field);
  auto* type = TypeUtils::findTypeInFields(structTy, field);
  Field* dataField = TypeUtils::findFieldInFields(structTy, field);
  if (index == -1) {
    throw CodegenError(span, "Could not find field {} in {}", field,
                       structTy->getLlvmType()->getStructName().str());
  }
  llvm::Value* fieldBasePtr = objectBase;
  if (baseMayBeNonPointer && !fieldBasePtr->getType()->isPointerTy()) {
    auto* parentFn = builder->GetInsertBlock()->getParent();
    auto* tempAlloca = createAllocaInEntry(parentFn, structTy->getLlvmType(), field + ".field.tmp");
    builder->CreateStore(fieldBasePtr, tempAlloca);
    fieldBasePtr = tempAlloca;
  }
  unsigned const structIdx =
      TypeUtils::classDataFieldStructIndex(structTy, static_cast<unsigned>(index));
  auto* ptr = builder->CreateStructGEP(structTy->getLlvmType(), fieldBasePtr, structIdx);
  // Function fields store the closure pair inline (see getClassFieldStorageLlvmType).
  bool const isFunctionField = type->is(BaseType::TY_FUNCTION);
  bool const usesEnv = isFunctionField && dataField != nullptr &&
                       dataField->getDeclarationSymbol() != nullptr &&
                       dataField->getDeclarationSymbol()->getClosureCalleeUsesEnvParameter();
  if (isAssignment) {
    lesma::Type* ptrToField = types.pointerTo(type, builder->getPtrTy());
    auto out = std::make_unique<Value>("", ptrToField, ptr);
    if (isFunctionField) {
      out->setStoresFuncValuePair(true);
      out->setClosureCalleeUsesEnvParameter(usesEnv);
    }
    return out;
  }
  if (isFunctionField) {
    // Like a local function variable: the value is the address of its pair storage.
    auto out = std::make_unique<Value>("", type, ptr);
    out->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
    out->setStoresFuncValuePair(true);
    out->setClosureCalleeUsesEnvParameter(usesEnv);
    return out;
  }
  return std::make_unique<Value>("", type, loadStoredAggregateFieldValue(ptr, type));
}
