// Codegen: classes and enums (layout, constructors, vtables, static and instance fields).
#include <algorithm>
#include <memory>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <llvm/ADT/STLExtras.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/Instructions.h>
#include <llvm/Support/Casting.h>

#include "Codegen.h"

#include "liblesma/AST/AST.h"
#include "liblesma/Backend/CodegenError.h"
#include "liblesma/Backend/MangleUtils.h"
#include "liblesma/Symbol/Type.h"
#include "liblesma/Symbol/TypeUtils.h"
#include "liblesma/Symbol/Value.h"
#include "liblesma/Token/TokenType.h"

using namespace lesma;

auto lesma::Codegen::declareFunctionIn(llvm::Module* mod, llvm::Function* fn) -> llvm::Function* {
  llvm::Function* local = mod->getFunction(fn->getName());
  if (local == nullptr) {
    local = llvm::Function::Create(fn->getFunctionType(), llvm::GlobalValue::ExternalLinkage,
                                   fn->getName(), *mod);
    local->setVisibility(llvm::GlobalValue::HiddenVisibility);
  }
  return local;
}

auto lesma::Codegen::materializeVtableFunctionPointer(llvm::Module* mod, lesma::Value* rs)
    -> llvm::Constant* {
  if (rs == nullptr) {
    return nullptr;
  }
  if (std::string const& mangled = rs->getMangledName(); !mangled.empty()) {
    if (llvm::Function* fn = mod->getFunction(mangled); fn != nullptr) {
      return fn;
    }
  }
  auto* fn = llvm::dyn_cast_if_present<llvm::Function>(rs->getLlvmValue());
  if (fn == nullptr || fn->getParent() == mod) {
    return fn;
  }
  return fn->getName().empty() ? nullptr : declareFunctionIn(mod, fn);
}

auto Codegen::classAsPointerType(lesma::Type* type) -> lesma::Type* {
  return type != nullptr && type->is(BaseType::TY_CLASS)
             ? types.pointerTo(type, builder->getPtrTy())
             : type;
}

auto Codegen::pushMethodSelfSymbol(const std::string& name, lesma::Type* type, bool exported)
    -> void {
  methodSelfSymbols.push_back(std::make_unique<Value>(name, type));
  methodSelfSymbols.back()->setExported(exported);
  selfSymbol = methodSelfSymbols.back().get();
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
  return classTy != nullptr && classTy->is(BaseType::TY_CLASS) &&
         llvm::is_contained(classTy->getImplTraitNames(), "Iterable");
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
    Type* storageTy = typeFields[ti++]->type;
    if (v->getValue() != nullptr) {
      continue;
    }
    Type* paramType = classAsPointerType(storageTy);
    getOrCreateLlvmType(paramType);
    paramTypes.push_back(paramType);
    fields.push_back(std::make_unique<Field>(v->getIdentifier()->getValue(), paramType));
  }
  Type* returnType = types.primitive(BaseType::TY_VOID, builder->getVoidTy());
  getOrCreateLlvmType(returnType);

  Value* savedSelfSym = selfSymbol;
  selfSymbol = classStructSym;

  auto mangledName = getMangledName(astNode->getSpan(), "new", paramTypes, true);
  std::string signatureKey = makeCallableSignatureKey("new", paramTypes);
  if (!currentGenericTypes.empty()) {
    std::vector<std::string> bindingOrder;
    if (selfSymbol->getType() != nullptr && selfSymbol->getType()->getElementType() != nullptr) {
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
    paramLLVMTypes.push_back(getValueLlvmType(pt));
  }
  llvm::FunctionType* llvmFnTy = FunctionType::get(builder->getVoidTy(), paramLLVMTypes, false);
  Function* f = Function::Create(llvmFnTy, linkage, mangledName, *theModule);
  attachFunctionDebugInfo(f, "new", mangledName, astNode->getNameSpan(), linkage, false);
  auto loweredType = std::make_unique<Type>(BaseType::TY_FUNCTION, llvmFnTy, std::move(fields));
  loweredType->setReturnType(returnType);
  loweredType->setVarArgs(false);
  Type* loweredTypePtr = cacheType(std::move(loweredType));

  lesma::Value* ctor = nullptr;
  if (specializedClassSymbolsByType.contains(classType)) {
    // A specialization has no typechecked symbol: declare one, with a scope for its body.
    SymbolTable* bodyScope = scope->createChildBlock();
    for (Field* param : loweredTypePtr->getFields()) {
      auto ps = std::make_unique<Value>(param->name, param->type);
      ps->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
      ps->setDeclarationKind(ValueDeclarationKind::PARAMETER);
      bodyScope->insertSymbol(std::move(ps));
    }
    auto funcSymbol = std::make_unique<Value>("new", loweredTypePtr, f);
    funcSymbol->setCategory(ValueCategory::CALLABLE_SYMBOL);
    funcSymbol->setDeclarationKind(ValueDeclarationKind::METHOD);
    funcSymbol->setExported(shouldExport);
    funcSymbol->setMangledName(mangledName);
    funcSymbol->setBodyScope(bodyScope);
    ctor = funcSymbol.get();
    scope->insertSymbol(std::move(funcSymbol));
    specializationEnvs[ctor] = currentGenericTypes;
  } else {
    ctor = scope->lookupFunction("new", paramTypes, FunctionLookupKind::OVERLOAD_IDENTITY);
    if (ctor == nullptr) {
      // The typechecker's symbol, not lowered yet, whose parameters name classes with or
      // without their pointer.
      auto classOf = [](lesma::Type* type) -> lesma::Type* {
        return isLesmaPtrToClass(type) ? type->getElementType() : type;
      };
      auto sameParameter = [&classOf](Field* formal, lesma::Type* actual) -> bool {
        lesma::Type* formalType = classOf(formal->type);
        lesma::Type* actualType = classOf(actual);
        return formalType == nullptr ? actualType == nullptr
                                     : actualType != nullptr && formalType->isEqual(actualType);
      };
      for (auto* candidate : scope->allSymbolsNamed("new")) {
        if (candidate != nullptr && candidate->getType()->is(BaseType::TY_FUNCTION) &&
            candidate->getLlvmValue() == nullptr &&
            std::ranges::equal(candidate->getType()->getFields(), paramTypes, sameParameter)) {
          ctor = candidate;
          break;
        }
      }
    }
    if (ctor == nullptr) {
      throw CodegenError(astNode->getSpan(),
                         "Missing typechecked symbol for synthesized constructor");
    }
    ctor->setType(loweredTypePtr);
    ctor->setLlvmValue(f);
    ctor->setCategory(ValueCategory::CALLABLE_SYMBOL);
    ctor->setMangledName(mangledName);
  }
  specializedFunctions[mangledName] = ctor;
  specializedFunctions[signatureKey] = ctor;
  syntheticConstructorBodies.emplace_back(ctor, astNode);
  selfSymbol = savedSelfSym;
  return ctor;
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
  llvm::Value* selfPtr =
      builder->CreateLoad(builder->getPtrTy(), selfSym->getLlvmValue(), "self.ptr");
  forEachDefaultedClassField(classType, classNode, selfPtr,
                             [&](const VarDecl* field, Type* storageTy, llvm::Value* slotPtr) {
                               emitFieldDefaultStore(result, field, storageTy, slotPtr);
                             });
}

auto Codegen::forEachDefaultedClassField(
    Type* classType, const Class* classNode, llvm::Value* selfPtr,
    llvm::function_ref<void(const VarDecl*, Type*, llvm::Value*)> callback) -> void {
  auto* structTy = llvm::cast<llvm::StructType>(getOrCreateLlvmType(classType));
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
    callback(v, (*layoutIt)->type, slotPtr);
  }
}

auto Codegen::loadFieldDefaultsBeforeDelegation(const DotOp* node, const FuncCall* method)
    -> std::vector<std::pair<Type*, llvm::Value*>> {
  // `self.new(...)` in a constructor: the constructor it calls stores the field defaults again
  // (emitExplicitConstructorFieldDefaults), over the ones this constructor stored. The values
  // stored here are read before the call and released after it (they leaked).
  std::vector<std::pair<Type*, llvm::Value*>> stored;
  const auto* receiver = llvm::dyn_cast_if_present<Literal>(node->getLeft());
  if (method->getName() != "new" || receiver == nullptr ||
      receiver->getType() != TokenType::IDENTIFIER || receiver->getValue() != "self" ||
      currentFunction == nullptr || currentFunction->getName() != "new") {
    return stored;
  }
  auto const params = currentFunction->getType()->getFields();
  if (params.empty() || params.front()->type == nullptr ||
      !params.front()->type->is(BaseType::TY_PTR)) {
    return stored;
  }
  Type* classType = params.front()->type->getElementType();
  auto astIt =
      classType != nullptr ? codegenClassAstByType.find(classType) : codegenClassAstByType.end();
  Value* selfSym = scope->lookup("self");
  if (astIt == codegenClassAstByType.end() || selfSym == nullptr ||
      selfSym->getLlvmValue() == nullptr) {
    return stored;
  }
  llvm::Value* selfPtr =
      builder->CreateLoad(builder->getPtrTy(), selfSym->getLlvmValue(), "self.ptr");
  forEachDefaultedClassField(
      classType, astIt->second, selfPtr,
      [&](const VarDecl* field, Type* storageTy, llvm::Value* slotPtr) {
        if (TypeUtils::containsArcManagedValue(storageTy)) {
          stored.emplace_back(storageTy, loadStoredAggregateFieldValue(
                                             slotPtr, storageTy,
                                             field->getIdentifier()->getValue() + ".overwritten"));
        }
      });
  return stored;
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
  if (emitDebugInfo && astNode->getNameSpan().isValid() && astNode->getNameSpan().Start.isValid()) {
    unsigned const bid = sourceManager->FindBufferContainingLoc(astNode->getNameSpan().Start);
    if (bid != 0U) {
      declFile = getOrCreateDiFileForBuffer(bid);
    }
    declLine = sourceManager->getLineAndColumn(astNode->getNameSpan().Start).first;
  }

  auto lookupInCurrentScope = [this](const std::string& name) -> Value* {
    auto candidates = scope->allSymbolsNamed(name);
    return candidates.empty() ? nullptr : candidates.front();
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
      const std::string& fieldName = v->getIdentifier()->getValue();
      Value* ps = scope->lookup(fieldName);
      if (ps == nullptr) {
        throw CodegenError(astNode->getSpan(), "Missing parameter for field {}", fieldName);
      }
      getOrCreateLlvmType(storageTy);
      bool const isFunction = storageTy->is(BaseType::TY_FUNCTION);
      llvm::Value* argument = nullptr;
      if (isFunction) {
        // The parameter slot is either the pair itself or holds a pointer to one.
        llvm::Value* pairSrc =
            ps->getStoresFuncValuePair()
                ? ps->getLlvmValue()
                : builder->CreateLoad(builder->getPtrTy(), ps->getLlvmValue(), fieldName + ".arg");
        argument = emitFuncValuePairAggregate(pairSrc, fieldName + ".fnpair");
      } else {
        argument = loadStoredAggregateFieldValue(ps->getLlvmValue(), storageTy, fieldName + ".arg");
      }
      if (TypeUtils::containsArcManagedValue(storageTy)) {
        emitRetainLoadedValue(storageTy, argument, isFunction || ps->getStoresFuncValuePair());
      }
      builder->CreateStore(argument, slotPtr);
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
  if (auto it = classVtableGlobals.find(classTy); it != classVtableGlobals.end()) {
    return it->second;
  }
  if (astNode == nullptr && !classTy->getDisplayName().empty()) {
    if (auto dit = codegenClassAstByDisplayName.find(classTy->getDisplayName());
        dit != codegenClassAstByDisplayName.end()) {
      astNode = dit->second;
    }
  }
  const auto& order = classTy->getClassVtableMethodOrder();
  if (order.empty()) {
    classVtableGlobals[classTy] = nullptr;
    return nullptr;
  }

  // Reached for a superclass too, which the program may never name (it constructs an imported
  // subclass only): lower the type before mangling its name.
  getOrCreateLlvmType(classTy);
  std::string const vn = "lesma.vt." + MangleUtils::getTypeMangledName({}, classTy);
  if (llvm::GlobalVariable* existing = theModule->getGlobalVariable(vn, true)) {
    classVtableGlobals[classTy] = existing;
    return existing;
  }

  std::vector<llvm::Constant*> elems(order.size(),
                                     llvm::ConstantPointerNull::get(builder->getPtrTy()));
  if (Type* sup = classTy->getClassSuperclass()) {
    auto sit = codegenClassAstByType.find(sup);
    llvm::GlobalVariable* pg =
        getOrEmitClassVtableGlobal(sup, sit != codegenClassAstByType.end() ? sit->second : nullptr);
    if (pg != nullptr && pg->hasInitializer()) {
      if (auto* carr = llvm::dyn_cast<llvm::ConstantArray>(pg->getInitializer())) {
        // Inherited slots: the superclass's methods, declared in this module when it is
        // another module's (its Codegen may hold functions of a module already handed on).
        for (unsigned i = 0; i < carr->getNumOperands() && i < elems.size(); ++i) {
          auto* inherited = llvm::dyn_cast<llvm::Function>(carr->getOperand(i));
          elems[i] = inherited != nullptr ? declareFunctionIn(theModule.get(), inherited)
                                          : carr->getOperand(i);
        }
      }
    }
  }

  if (astNode != nullptr) {
    for (FuncDecl* m : astNode->getMethods()) {
      Value* rs = m->getName() == "new" ? nullptr : m->getResolvedSymbol();
      llvm::Constant* fnConst = materializeVtableFunctionPointer(theModule.get(), rs);
      if (fnConst == nullptr) {
        continue;
      }
      if (auto slot = llvm::find(order, makeResolvedCallableKey(rs)); slot != order.end()) {
        elems[slot - order.begin()] = fnConst;
      }
    }
  }

  auto* arrTy = llvm::ArrayType::get(builder->getPtrTy(), order.size());
  // LinkOnceODR + hidden keeps one definition when several modules emit the same class; they are
  // all linked into the program module. Not pinned in llvm.compiler.used: a class that is never
  // constructed never stores its vtable, so GlobalDCE can drop it together with its methods.
  auto* gv =
      new llvm::GlobalVariable(*theModule, arrTy, true, llvm::GlobalValue::LinkOnceODRLinkage,
                               llvm::ConstantArray::get(arrTy, elems), vn);
  gv->setVisibility(llvm::GlobalValue::HiddenVisibility);
  classVtableGlobals[classTy] = gv;
  return gv;
}

auto Codegen::emitInitClassVtablePointer(lesma::Type* classTy, llvm::Value* objectPtr) -> void {
  if (classTy == nullptr || !classTy->is(BaseType::TY_CLASS) || objectPtr == nullptr ||
      classTy->isClassWithoutVtableSlot()) {
    return;
  }
  auto* st = llvm::cast<llvm::StructType>(getOrCreateLlvmType(classTy));
  // Nothing dispatches through the vtable of a class outside any hierarchy (see
  // callMethodByName), and referencing it would keep every method of the class alive: `str`'s
  // vtable alone kept all of its methods in every program. Such a class stores null; a subclass
  // declared later, in a module that imports this one, dispatches through the static type's
  // vtable when it finds none.
  llvm::Constant* vtable = llvm::ConstantPointerNull::get(builder->getPtrTy());
  if (classTy->getClassSuperclass() != nullptr || classTy->getClassHasDerivedClass()) {
    auto ait = codegenClassAstByType.find(classTy);
    if (llvm::GlobalVariable* vtGlobal = getOrEmitClassVtableGlobal(
            classTy, ait != codegenClassAstByType.end() ? ait->second : nullptr);
        vtGlobal != nullptr) {
      vtable = vtGlobal;
    }
  }
  builder->CreateStore(vtable, builder->CreateStructGEP(st, objectPtr, 0, "vptr.slot"));
}

auto Codegen::visit(const TraitDecl* /*node*/) -> std::unique_ptr<lesma::Value> {
  // Trait declarations are typechecking-only; witnesses are emitted per impl site when used.
  return nullptr;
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
  getOrCreateLlvmType(type);

  pushMethodSelfSymbol(node->getIdentifier(), types.pointerTo(type, builder->getPtrTy()),
                       node->isExported());
  auto const methods = node->getMethods();
  auto hasConstructor = false;
  for (auto* func : methods) {
    result = func->accept(*this);
    if (func->getName() == "new") {
      hasConstructor = true;
      existingStruct->setConstructor(
          scope->lookupFunction("new", buildClassMethodParamTypesForLookup(result, func)));
    }
  }

  // Default methods of the implemented traits that the class does not define itself.
  for (const std::string& traitName : node->getImplTraitNames()) {
    auto trIt = traitDeclByName.find(traitName);
    if (trIt == traitDeclByName.end()) {
      continue;
    }
    for (FuncDecl* req : trIt->second->getRequirements()) {
      if (req->getBody() != nullptr && llvm::none_of(methods, [req](FuncDecl* func) -> bool {
            return func->getName() == req->getName();
          })) {
        result = req->accept(*this);
      }
    }
  }

  if (!hasConstructor) {
    existingStruct->setConstructor(declareSynthesizedClassConstructor(node, type, existingStruct));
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
    Value* sym = vd->getIsStatic() ? vd->getResolvedSymbol() : nullptr;
    if (sym == nullptr) {
      continue;
    }
    lesma::Type* fieldTy = sym->getType();
    getOrCreateLlvmType(fieldTy);
    const bool funcPairStorage =
        fieldTy->is(BaseType::TY_FUNCTION) && sym->getStoresFuncValuePair();
    llvm::Type* storageTy = fieldTy->getLlvmType();
    if (fieldTy->is(BaseType::TY_CLASS) || isLesmaPtrToClass(fieldTy)) {
      storageTy = builder->getPtrTy();
    } else if (funcPairStorage) {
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
    std::string const symbolName =
        MangleUtils::getGlobalVariableSymbolName(filename, gvName, packageGraph());
    if (theModule->getGlobalVariable(symbolName, true) != nullptr) {
      continue;
    }
    // With declarations only, the stdlib's shipped object defines (and initializes) it.
    auto* gv = new llvm::GlobalVariable(
        *theModule, storageTy, false, llvm::GlobalValue::ExternalLinkage,
        declarationsOnly ? nullptr : llvm::Constant::getNullValue(storageTy), symbolName);
    gv->setVisibility(llvm::GlobalValue::HiddenVisibility);
    sym->setLlvmValue(gv);
    sym->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
    if (declarationsOnly) {
      continue;
    }
    registerModuleArcRoot(gv, fieldTy, gvName, sym->getStoresFuncValuePair());
    if (vd->getValue() == nullptr) {
      continue;
    }
    result = vd->getValue()->accept(*this);
    auto* valueResult = result.get();
    llvm::Value* value = valueResult->getLlvmValue();
    llvm::Value* pair = nullptr; // a closure pair, stored as it is
    if (funcPairStorage && value == nullptr && !fieldTy->getGenericParams().empty()) {
      builder->CreateStore(llvm::ConstantAggregateZero::get(getFuncValuePairLlvmType()), gv);
    } else if (funcPairStorage && value != nullptr &&
               value->getType() == getFuncValuePairLlvmType()) {
      pair = value;
    } else if (funcPairStorage && valueResult->getStoresFuncValuePair()) {
      pair =
          builder->CreateLoad(getFuncValuePairLlvmType(), value, sym->getName() + ".sfnpair.init");
    } else {
      auto rhs = cast(result, vd->getValue()->getSpan(), valueResult, fieldTy);
      if (!valueResult->getArcOwnedValue() && TypeUtils::containsArcManagedValue(fieldTy)) {
        emitRetainLoadedValue(fieldTy, rhs->getLlvmValue(), false);
      }
      builder->CreateStore(rhs->getLlvmValue(), gv);
    }
    if (pair != nullptr) {
      if (!valueResult->getArcOwnedValue()) {
        emitRetainLoadedValue(fieldTy, pair, true);
      }
      builder->CreateStore(pair, gv);
    }
    if (!funcPairStorage) {
      continue;
    }
    if (valueResult->getStoresFuncValuePair() && valueResult->getClosureCalleeUsesEnvParameter()) {
      sym->setClosureCalleeUsesEnvParameter(true);
    } else if (auto* le = llvm::dyn_cast_if_present<LambdaExpr>(vd->getValue())) {
      if (Value* rs = le->getResolvedSymbol(); rs != nullptr) {
        sym->setClosureCalleeUsesEnvParameter(rs->getClosureCalleeUsesEnvParameter());
      }
    } else if (llvm::isa_and_present<FuncCall>(vd->getValue())) {
      sym->setClosureCalleeUsesEnvParameter(true);
    }
  }
}

auto Codegen::llvmGlobalForClassStaticField(lesma::Type* classTy, const std::string& fieldName)
    -> llvm::Value* {
  // Globals are emitted once on the class template; specialized codegen shells may omit static
  // Field entries, so always resolve storage from the template type.
  Type* templateTy = templateOfSpecialization(classTy);
  Field* tf = TypeUtils::findStaticFieldInClass(templateTy, fieldName);
  if (tf == nullptr || tf->getDeclarationSymbol() == nullptr) {
    return nullptr;
  }
  return tf->getDeclarationSymbol()->getLlvmValue();
}

auto Codegen::emitEnumMembers(lesma::Type* type, const Enum* node, const std::string& selfName)
    -> void {
  codegenEnumAstByType[type] = node;
  if (!type->getDisplayName().empty()) {
    codegenEnumAstByDisplayName.insert({type->getDisplayName(), node});
  }
  getOrCreateLlvmType(type);
  pushMethodSelfSymbol(selfName, type, node->isExported());
  for (FuncDecl* method : node->getMethods()) {
    method->accept(*this);
  }
  auto variants = type->getEnumVariants();
  for (unsigned i = 0; i < variants.size(); ++i) {
    if (variants[i] != nullptr) {
      declareOrDefineSyntheticEnumMethod(type, node, variants[i], i,
                                         SyntheticEnumMethodKind::CONSTRUCTOR);
    }
  }
}

auto Codegen::visit(const Enum* node) -> std::unique_ptr<lesma::Value> {
  setDebugLoc(node->getSpan());
  if (!node->getGenericParams().empty()) {
    genericEnums[node->getIdentifier()] = node;
    codegenEnumAstByDisplayName[node->getIdentifier() + "<" +
                                llvm::join(node->getGenericParams(), ", ") + ">"] = node;
    lesma::Value* templateEnumSym = scope->lookupStruct(node->getIdentifier());
    if (templateEnumSym != nullptr && templateEnumSym->getType() != nullptr) {
      pushMethodSelfSymbol(node->getIdentifier() + ".enum", templateEnumSym->getType(),
                           node->isExported());
      for (FuncDecl* func : node->getMethods()) {
        if (!func->getGenericParams().empty()) {
          func->accept(*this);
        }
      }
      selfSymbol = nullptr;
    }
    return nullptr;
  }
  lesma::Value* existingEnum = scope->lookupStruct(node->getIdentifier());
  if (existingEnum == nullptr) {
    throw CodegenError(node->getSpan(), "Missing typechecked enum symbol for {}",
                       node->getIdentifier());
  }
  emitEnumMembers(existingEnum->getType(), node, node->getIdentifier());
  selfSymbol = nullptr;
  return nullptr;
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
  SpecializationScope const specialization{*this, envIt->second};
  emitEnumMembers(specialized, templateAst, templateAst->getIdentifier() + ".enum");
  return scope->lookupStruct(templateAst->getIdentifier());
}

auto Codegen::declareOrDefineSyntheticEnumMethod(lesma::Type* enumType, const Enum* astNode,
                                                 EnumVariant* variant, unsigned variantIndex,
                                                 SyntheticEnumMethodKind kind) -> lesma::Value* {
  if (enumType == nullptr || astNode == nullptr || variant == nullptr) {
    return nullptr;
  }
  const std::string& name = variant->name;
  std::vector<lesma::Type*> lookupParamTypes;
  lookupParamTypes.reserve(variant->payloadTypes.size());
  for (Type* payloadType : variant->payloadTypes) {
    lookupParamTypes.push_back(classAsPointerType(payloadType));
  }
  Value* existing = scope->lookupFunction(name, lookupParamTypes,
                                          FunctionLookupKind::OVERLOAD_IDENTITY, nullptr, enumType);
  if (existing == nullptr) {
    std::vector<std::unique_ptr<Field>> loweredFields;
    for (size_t i = 0; i < lookupParamTypes.size(); ++i) {
      loweredFields.push_back(
          std::make_unique<Field>("arg" + std::to_string(i), lookupParamTypes[i]));
    }
    auto syntheticType =
        std::make_unique<Type>(BaseType::TY_FUNCTION, nullptr, std::move(loweredFields));
    syntheticType->setReturnType(enumType);
    auto syntheticSymbol = std::make_unique<Value>(name, cacheType(std::move(syntheticType)));
    syntheticSymbol->setCategory(ValueCategory::CALLABLE_SYMBOL);
    syntheticSymbol->setDeclarationKind(ValueDeclarationKind::METHOD);
    syntheticSymbol->setExported(astNode->isExported());
    syntheticSymbol->setStaticMethod(true);
    syntheticSymbol->setEnumVariantConstructor(true);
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
  Type* returnType = existing->getType()->getReturnType();
  if (returnType == nullptr) {
    throw CodegenError(astNode->getSpan(), "Enum helper '{}' is missing a return type", name);
  }
  llvm::Type* llvmReturnType = getOrCreateLlvmType(returnType);
  std::vector<llvm::Type*> paramLLVMTypes;
  std::vector<std::unique_ptr<Field>> loweredTypeFields;
  for (Field* field : existing->getType()->getFields()) {
    paramLLVMTypes.push_back(getValueLlvmType(field->type));
    loweredTypeFields.push_back(std::make_unique<Field>(field->name, field->type));
  }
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
  auto loweredType =
      std::make_unique<Type>(BaseType::TY_FUNCTION, functionType, std::move(loweredTypeFields));
  loweredType->setReturnType(returnType);
  existing->setType(cacheType(std::move(loweredType)));
  existing->setLlvmValue(function);
  existing->setCategory(ValueCategory::CALLABLE_SYMBOL);
  existing->setMangledName(mangledName);
  existing->setStaticMethod(true);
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
  builder->SetInsertPoint(BasicBlock::Create(theModule->getContext(), "entry", function));
  setDebugLoc(variant->getDeclarationSpan());
  // The only synthetic method: the variant's constructor, which wraps its arguments.
  std::vector<std::unique_ptr<lesma::Value>> payloadStorage;
  std::vector<lesma::Value*> payloadValues;
  payloadStorage.reserve(variant->payloadTypes.size());
  for (unsigned i = 0; i < variant->payloadTypes.size(); ++i) {
    payloadStorage.push_back(std::make_unique<Value>(
        "", classAsPointerType(variant->payloadTypes[i]), function->getArg(i)));
    payloadValues.push_back(payloadStorage.back().get());
  }
  auto constructed = emitEnumConstructValue(result, variant->getDeclarationSpan(), body.enumType,
                                            body.variantIndex, payloadValues);
  builder->CreateRet(constructed->getLlvmValue());
}

auto Codegen::superMethodReceiverMatchesFormalCodegen(Type* formalReceiverClass,
                                                      Type* staticSuperType) const -> bool {
  return formalReceiverClass != nullptr && staticSuperType != nullptr &&
         (formalReceiverClass->isEqual(staticSuperType) ||
          formalReceiverClass->isEqual(templateOfSpecialization(staticSuperType)));
}

auto Codegen::emitClassStaticFieldValue(Type* classTy, const std::string& field,
                                        llvm::SMRange unknownFieldSpan,
                                        llvm::SMRange storageDiagSpan)
    -> std::unique_ptr<lesma::Value> {
  Field* sf = TypeUtils::findStaticFieldInClass(classTy, field);
  if (sf == nullptr) {
    sf = TypeUtils::findStaticFieldInClass(templateOfSpecialization(classTy), field);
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
  Value* declSym = sf->getDeclarationSymbol();
  bool const isPairSlot =
      ft->is(BaseType::TY_FUNCTION) && declSym != nullptr && declSym->getStoresFuncValuePair();
  bool const holdsClass = ft->is(BaseType::TY_CLASS) || isLesmaPtrToClass(ft);
  if (!isAssignment && !isPairSlot) {
    return std::make_unique<Value>(
        "", ft, builder->CreateLoad(holdsClass ? builder->getPtrTy() : ft->getLlvmType(), gv));
  }
  // The slot itself: an assignment's target (typed as a pointer to the field), or a function
  // field's stored pair.
  auto slot =
      std::make_unique<Value>("", isAssignment ? types.pointerTo(ft, builder->getPtrTy()) : ft, gv);
  if (!isAssignment) {
    slot->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
  }
  if (isPairSlot) {
    slot->setStoresFuncValuePair(true);
    slot->setClosureCalleeUsesEnvParameter(declSym->getClosureCalleeUsesEnvParameter());
  }
  return slot;
}

auto Codegen::emitClassInstanceDataField(Value* classStructSym, llvm::Value* objectBase,
                                         const std::string& field, llvm::SMRange span,
                                         bool baseMayBeNonPointer)
    -> std::unique_ptr<lesma::Value> {
  lesma::Type* structTy = classStructSym->getType();
  // A class of a module imported under an alias (`let h = m.C()`): its type may not have been
  // lowered in this module yet.
  if (structTy->getLlvmType() == nullptr) {
    getOrCreateLlvmType(structTy);
  }
  auto const fields = structTy->getFields();
  auto fieldIt = llvm::find_if(fields, [&field](Field* f) -> bool { return f->name == field; });
  if (fieldIt == fields.end()) {
    throw CodegenError(span, "Could not find field {} in {}", field,
                       structTy->getLlvmType()->getStructName().str());
  }
  Field* dataField = *fieldIt;
  lesma::Type* type = dataField->type;
  llvm::Value* fieldBasePtr =
      baseMayBeNonPointer ? spillToSlot(objectBase, structTy->getLlvmType(), field + ".field.tmp")
                          : objectBase;
  unsigned const structIdx = TypeUtils::classDataFieldStructIndex(
      structTy, static_cast<unsigned>(fieldIt - fields.begin()));
  auto* ptr = builder->CreateStructGEP(structTy->getLlvmType(), fieldBasePtr, structIdx);
  bool const isFunctionField = type->is(BaseType::TY_FUNCTION);
  if (!isAssignment && !isFunctionField) {
    llvm::Value* loaded = loadStoredAggregateFieldValue(ptr, type);
    if (type->is(BaseType::TY_CLASS)) {
      if (auto* loadInst = llvm::dyn_cast<llvm::LoadInst>(loaded);
          loadInst != nullptr && loadInst->getType()->isPointerTy()) {
        llvm::LLVMContext& ctx = theModule->getContext();
        loadInst->setMetadata(llvm::LLVMContext::MD_nonnull, llvm::MDNode::get(ctx, {}));
        loadInst->setMetadata(llvm::LLVMContext::MD_noundef, llvm::MDNode::get(ctx, {}));
        loadInst->setMetadata(
            llvm::LLVMContext::MD_align,
            llvm::MDNode::get(ctx, {llvm::ConstantAsMetadata::get(builder->getInt64(8))}));
        if (llvm::Type* clsLlvm = getOrCreateLlvmType(type);
            clsLlvm != nullptr && clsLlvm->isSized()) {
          uint64_t const sz = theModule->getDataLayout().getTypeAllocSize(clsLlvm).getFixedValue();
          if (sz > 0U) {
            loadInst->setMetadata(
                llvm::LLVMContext::MD_dereferenceable,
                llvm::MDNode::get(ctx, {llvm::ConstantAsMetadata::get(builder->getInt64(sz))}));
          }
        }
      }
    }
    return std::make_unique<Value>("", type, loaded);
  }
  auto out = std::make_unique<Value>(
      "", isAssignment ? types.pointerTo(type, builder->getPtrTy()) : type, ptr);
  if (isFunctionField) {
    // Function fields store the closure pair inline (see getStoredAggregateFieldLlvmType): like a
    // local function variable, the value is the address of its pair storage.
    if (!isAssignment) {
      out->setCategory(ValueCategory::ADDRESSABLE_STORAGE);
    }
    out->setStoresFuncValuePair(true);
    out->setClosureCalleeUsesEnvParameter(
        dataField->getDeclarationSymbol() != nullptr &&
        dataField->getDeclarationSymbol()->getClosureCalleeUsesEnvParameter());
  }
  return out;
}
