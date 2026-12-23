#include "liblesma/Backend/LlvmTypeLayout.h"

#include <fmt/format.h>

#include <algorithm>
#include <string>
#include <vector>

#include <llvm/ADT/StringMap.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/MDBuilder.h>
#include <llvm/Support/Casting.h>

#include "liblesma/Backend/BackendSupport.h"
#include "liblesma/Backend/CodegenRuntimeNames.h"
#include "liblesma/Backend/MangleUtils.h"
#include "liblesma/IR/ArcLower.h"
#include "liblesma/Symbol/TypeUtils.h"
#include "runtime/LesmaRuntime.h"

namespace lesma::backend {

namespace {

auto roundTagBits(unsigned minBits) -> unsigned {
  if (minBits <= 8U) {
    return 8U;
  }
  if (minBits <= 16U) {
    return 16U;
  }
  if (minBits <= 32U) {
    return 32U;
  }
  return 64U;
}

auto minBitsForCount(std::size_t count) -> unsigned {
  if (count <= 1U) {
    return 8U;
  }
  unsigned bits = 0;
  std::size_t v = count - 1U;
  while (v > 0U) {
    ++bits;
    v >>= 1U;
  }
  return bits;
}

} // namespace

LlvmTypeLayout::LlvmTypeLayout(llvm::Module& mod, llvm::IRBuilder<>& builder, bool arcDebug,
                               bool arcTrace, bool singleThreaded, bool isProgramModule)
    : mod(mod), builder(builder), arcDebug(arcDebug), arcTrace(arcTrace),
      singleThreaded(singleThreaded), isProgramModule(isProgramModule) {
  initTbaa();
}

auto LlvmTypeLayout::initTbaa() -> void {
  llvm::MDBuilder mdb(mod.getContext());
  tbaaRoot = mdb.createTBAARoot("lesma.tbaa");
  auto* listHeaderNode = mdb.createTBAAScalarTypeNode("lesma.list.header", tbaaRoot);
  auto* listElemNode = mdb.createTBAAScalarTypeNode("lesma.list.elem", tbaaRoot);
  auto* fieldNode = mdb.createTBAAScalarTypeNode("lesma.field", tbaaRoot);
  auto* storageNode = mdb.createTBAAScalarTypeNode("lesma.list.storage", tbaaRoot);
  auto* arcHeaderNode = mdb.createTBAAScalarTypeNode("lesma.arc.header", tbaaRoot);
  tbaaStorage = mdb.createTBAAStructTagNode(storageNode, storageNode, 0);
  tbaaListHeader = mdb.createTBAAStructTagNode(listHeaderNode, listHeaderNode, 0);
  tbaaListElem = mdb.createTBAAStructTagNode(listElemNode, listElemNode, 0);
  tbaaField = mdb.createTBAAStructTagNode(fieldNode, fieldNode, 0);
  tbaaArcHeader = mdb.createTBAAStructTagNode(arcHeaderNode, arcHeaderNode, 0);
}

auto LlvmTypeLayout::attachFieldTbaa(llvm::Instruction* inst, Type* fieldType) -> void {
  if (inst == nullptr || tbaaField == nullptr) {
    return;
  }
  bool const isBuffer = fieldType != nullptr && fieldType->is(BaseType::TY_ARRAY);
  inst->setMetadata(llvm::LLVMContext::MD_tbaa, isBuffer ? tbaaStorage : tbaaField);
}

auto LlvmTypeLayout::entryAlloca(llvm::Type* type) -> llvm::AllocaInst* {
  llvm::BasicBlock& entry = builder.GetInsertBlock()->getParent()->getEntryBlock();
  llvm::IRBuilder<> atEntry(&entry, entry.getFirstInsertionPt());
  return atEntry.CreateAlloca(type);
}

auto LlvmTypeLayout::dereferenceableBytes(Type* type) -> std::uint64_t {
  if (type == nullptr) {
    return 0U;
  }
  // An object, not a `*C` the program wrote (which may be null).
  return type->is(BaseType::TY_CLASS) ? typeAllocSize(getNominalStructType(type)) : 0U;
}

auto LlvmTypeLayout::attachNonNullFacts(llvm::LoadInst* load, Type* cls, unsigned index) -> void {
  const auto& fields = cls->getFields();
  Type* const type = fields[index]->type;
  std::uint64_t bytes = dereferenceableBytes(type);
  if (type != nullptr && type->is(BaseType::TY_ARRAY) && fields.size() == 1U) {
    bytes = typeAllocSize(getBufferStructType(type));
  }
  attachObjectFacts(load, bytes);
}

auto LlvmTypeLayout::attachObjectFacts(llvm::LoadInst* load, std::uint64_t bytes) -> void {
  if (load == nullptr || bytes == 0U || !load->getType()->isPointerTy()) {
    return;
  }
  llvm::LLVMContext& context = mod.getContext();
  auto constant = [&](std::uint64_t value) {
    return llvm::MDNode::get(context, {llvm::ConstantAsMetadata::get(builder.getInt64(value))});
  };
  load->setMetadata(llvm::LLVMContext::MD_nonnull, llvm::MDNode::get(context, {}));
  load->setMetadata(llvm::LLVMContext::MD_noundef, llvm::MDNode::get(context, {}));
  load->setMetadata(llvm::LLVMContext::MD_align, constant(8));
  load->setMetadata(llvm::LLVMContext::MD_dereferenceable, constant(bytes));
}

auto LlvmTypeLayout::attachListHeaderTbaa(llvm::Instruction* inst) -> void {
  if (inst != nullptr && tbaaListHeader != nullptr) {
    inst->setMetadata(llvm::LLVMContext::MD_tbaa, tbaaListHeader);
  }
}

auto LlvmTypeLayout::attachListElemTbaa(llvm::Instruction* inst) -> void {
  if (inst != nullptr && tbaaListElem != nullptr) {
    inst->setMetadata(llvm::LLVMContext::MD_tbaa, tbaaListElem);
  }
}

auto LlvmTypeLayout::getOrCreateSharedStruct(const std::string& name,
                                             llvm::ArrayRef<llvm::Type*> fields)
    -> llvm::StructType* {
  if (auto it = namedStructs.find(name); it != namedStructs.end()) {
    return it->second;
  }
  llvm::StructType* st = llvm::StructType::getTypeByName(mod.getContext(), name);
  if (st == nullptr) {
    st = llvm::StructType::create(mod.getContext(), fields, name);
  } else if (st->isOpaque()) {
    st->setBody(fields);
  }
  namedStructs[name] = st;
  return st;
}

auto LlvmTypeLayout::getArcHeaderType() -> llvm::StructType* {
  if (arcHeaderTy == nullptr) {
    arcHeaderTy = getOrCreateSharedStruct("lesma.arc.header",
                                          {builder.getInt64Ty(), builder.getPtrTy()});
  }
  return arcHeaderTy;
}

auto LlvmTypeLayout::getClosurePairType() -> llvm::StructType* {
  if (closurePairTy == nullptr) {
    closurePairTy = getOrCreateSharedStruct("lesma.closure",
                                            {builder.getPtrTy(), builder.getPtrTy()});
  }
  return closurePairTy;
}

auto LlvmTypeLayout::getAnyStructType() -> llvm::StructType* {
  if (anyStructTy == nullptr) {
    anyStructTy = getOrCreateSharedStruct("lesma.any",
                                          {builder.getPtrTy(), builder.getPtrTy()});
  }
  return anyStructTy;
}

auto LlvmTypeLayout::getTraitExistentialType() -> llvm::StructType* {
  if (traitExistentialTy == nullptr) {
    traitExistentialTy =
        llvm::StructType::get(mod.getContext(), {builder.getPtrTy(), builder.getPtrTy()});
  }
  return traitExistentialTy;
}

auto LlvmTypeLayout::getBufferStructType(Type* arrayType) -> llvm::StructType* {
  std::string name = "lesma.list";
  if (arrayType != nullptr && arrayType->getElementType() != nullptr) {
    name += "." + MangleUtils::getTypeMangledName({}, arrayType->getElementType());
  }
  return getOrCreateSharedStruct(name,
                                 {builder.getPtrTy(), builder.getInt64Ty(), builder.getInt64Ty()});
}

auto LlvmTypeLayout::typeAllocSize(llvm::Type* ty) const -> std::uint64_t {
  if (ty == nullptr || ty->isVoidTy()) {
    return 0U;
  }
  return mod.getDataLayout().getTypeAllocSize(ty).getFixedValue();
}

auto LlvmTypeLayout::nullablePointerUnionMember(Type* unionTy) const -> Type* {
  if (unionTy == nullptr || !unionTy->is(BaseType::TY_UNION)) {
    return nullptr;
  }
  const auto& members = unionTy->getUnionMembers();
  if (members.size() != 2U) {
    return nullptr;
  }
  Type* nonNull = nullptr;
  bool hasNull = false;
  for (Type* m : members) {
    if (m->is(BaseType::TY_NULL)) {
      hasNull = true;
    } else {
      nonNull = m;
    }
  }
  if (!hasNull || nonNull == nullptr) {
    return nullptr;
  }
  // Only a reference that is never null leaves null free to mean `null`: an object or a
  // buffer, not a raw pointer.
  bool const isReference =
      nonNull->isOneOf({BaseType::TY_CLASS, BaseType::TY_ARRAY}) ||
      (nonNull->is(BaseType::TY_PTR) && !nonNull->isRawPointer() &&
       nonNull->getElementType() != nullptr && nonNull->getElementType()->is(BaseType::TY_CLASS));
  return isReference ? nonNull : nullptr;
}

auto LlvmTypeLayout::taggedUnionLayout(std::size_t variantCount,
                                       llvm::ArrayRef<llvm::Type*> memberTypes)
    -> std::pair<llvm::Type*, llvm::Type*> {
  std::uint64_t maxBytes = 0U;
  for (llvm::Type* mt : memberTypes) {
    if (mt != nullptr && !mt->isVoidTy()) {
      maxBytes = std::max(maxBytes, typeAllocSize(mt));
    }
  }
  std::uint64_t const numI64 = (maxBytes + 7U) / 8U;
  unsigned const tagBits = roundTagBits(minBitsForCount(variantCount));
  return {builder.getIntNTy(tagBits), llvm::ArrayType::get(builder.getInt64Ty(), numI64)};
}

auto LlvmTypeLayout::getNominalStructType(Type* type) -> llvm::StructType* {
  if (type == nullptr) {
    return nullptr;
  }
  if (auto it = llvmTypeCache.find(type); it != llvmTypeCache.end()) {
    if (auto* st = llvm::dyn_cast<llvm::StructType>(it->second)) {
      return st;
    }
  }
  std::string const mangledName = MangleUtils::getTypeMangledName({}, type);
  llvm::StructType* st = llvm::StructType::getTypeByName(mod.getContext(), mangledName);
  bool const needsBody = (st == nullptr || st->isOpaque());
  if (st == nullptr) {
    st = llvm::StructType::create(mod.getContext(), mangledName);
  }
  // Cache BEFORE recursing into fields to break self-referential class cycles.
  llvmTypeCache[type] = st;
  if (needsBody) {
    if (type->is(BaseType::TY_CLASS)) {
      std::vector<llvm::Type*> elems;
      if (!type->isClassWithoutVtableSlot()) {
        elems.push_back(builder.getPtrTy());
      }
      for (Field* f : type->getFields()) {
        elems.push_back(getStoredType(f->type));
      }
      if (elems.size() == (type->isClassWithoutVtableSlot() ? 0U : 1U)) {
        elems.push_back(builder.getInt8Ty());
      }
      st->setBody(elems);
    } else if (type->is(BaseType::TY_ENUM)) {
      const auto& variants = type->getEnumVariants();
      if (variants.empty()) {
        st->setBody({builder.getInt8Ty()});
      } else {
        llvm::SmallVector<llvm::Type*, 8> payloadTypes;
        for (EnumVariant* v : variants) {
          if (v == nullptr || v->payloadTypes.empty()) {
            continue;
          }
          payloadTypes.push_back(getVariantPayloadType(v));
        }
        auto [tagTy, payloadTy] = taggedUnionLayout(variants.size(), payloadTypes);
        st->setBody({tagTy, payloadTy});
      }
    }
  }
  return st;
}

auto LlvmTypeLayout::getVariantPayloadType(const EnumVariant* variant) -> llvm::Type* {
  if (variant->payloadTypes.size() == 1U) {
    return getStoredType(variant->payloadTypes[0]);
  }
  llvm::SmallVector<llvm::Type*, 4> fields;
  for (Type* payload : variant->payloadTypes) {
    fields.push_back(getStoredType(payload));
  }
  return llvm::StructType::get(mod.getContext(), fields);
}

auto LlvmTypeLayout::getValueType(Type* type) -> llvm::Type* {
  if (type == nullptr) {
    return builder.getVoidTy();
  }
  switch (type->getBaseType()) {
  case BaseType::TY_VOID:
    return builder.getVoidTy();
  case BaseType::TY_BOOL:
    return builder.getInt1Ty();
  case BaseType::TY_INT: {
    unsigned const w = type->getIntWidth();
    return builder.getIntNTy(w == 8U || w == 16U || w == 32U ? w : 64U);
  }
  case BaseType::TY_FLOAT32:
    return builder.getFloatTy();
  case BaseType::TY_FLOAT:
    return builder.getDoubleTy();
  case BaseType::TY_STRING:
  case BaseType::TY_NULL:
  case BaseType::TY_PTR:
  case BaseType::TY_ARRAY:
  case BaseType::TY_CLASS:
    return builder.getPtrTy();
  case BaseType::TY_FUNCTION:
    return getClosurePairType();
  case BaseType::TY_ANY:
    return getAnyStructType();
  case BaseType::TY_TRAIT_EXISTENTIAL:
    return getTraitExistentialType();
  case BaseType::TY_ENUM:
    return getNominalStructType(type);
  case BaseType::TY_TUPLE: {
    if (auto it = llvmTypeCache.find(type); it != llvmTypeCache.end()) {
      return it->second;
    }
    llvm::SmallVector<llvm::Type*, 4> fields;
    for (Field* f : type->getFields()) {
      fields.push_back(getStoredType(f->type));
    }
    if (fields.empty()) {
      fields.push_back(builder.getInt8Ty());
    }
    llvm::Type* st = llvm::StructType::get(mod.getContext(), fields);
    llvmTypeCache[type] = st;
    return st;
  }
  case BaseType::TY_UNION: {
    if (auto it = llvmTypeCache.find(type); it != llvmTypeCache.end()) {
      return it->second;
    }
    if (nullablePointerUnionMember(type) != nullptr) {
      llvm::Type* p = builder.getPtrTy();
      llvmTypeCache[type] = p;
      return p;
    }
    llvm::SmallVector<llvm::Type*, 8> memberTypes;
    for (Type* m : type->getUnionMembers()) {
      if (!m->is(BaseType::TY_NULL) && !m->is(BaseType::TY_VOID)) {
        memberTypes.push_back(getStoredType(m));
      }
    }
    auto [tagTy, payloadTy] = taggedUnionLayout(type->getUnionMembers().size(), memberTypes);
    llvm::Type* st = llvm::StructType::get(mod.getContext(), {tagTy, payloadTy});
    llvmTypeCache[type] = st;
    return st;
  }
  default:
    return builder.getPtrTy();
  }
}

auto LlvmTypeLayout::getStoredType(Type* type) -> llvm::Type* {
  // A `void` value (a `Box<void>`'s field, a `Task<void>`'s result) is an empty struct; only a
  // function without a result returns LLVM's `void`.
  if (type == nullptr || type->is(BaseType::TY_VOID)) {
    return llvm::StructType::get(mod.getContext());
  }
  return getValueType(type);
}

auto LlvmTypeLayout::getUnionTagType(Type* unionTy) -> llvm::Type* {
  if (nullablePointerUnionMember(unionTy) != nullptr) {
    return builder.getInt8Ty();
  }
  return llvm::cast<llvm::StructType>(getValueType(unionTy))->getElementType(0U);
}

auto LlvmTypeLayout::getEnumTagType(Type* enumTy) -> llvm::Type* {
  return llvm::cast<llvm::StructType>(getNominalStructType(enumTy))->getElementType(0U);
}

auto LlvmTypeLayout::applyRuntimeAttrs(llvm::Function* fn) -> void {
  if (fn == nullptr || fn->hasFnAttribute(llvm::Attribute::NoUnwind)) {
    return;
  }
  llvm::StringRef const name = fn->getName();
  if (name == "exit" || name == "abort" || name == "_exit") {
    fn->addFnAttr(llvm::Attribute::NoReturn);
    fn->addFnAttr(llvm::Attribute::NoUnwind);
    fn->addFnAttr(llvm::Attribute::Cold);
    return;
  }
  if (!name.starts_with("__lesma_rt_")) {
    return;
  }
  static const llvm::StringMap<LesmaRuntimeEffect> kEffects = [] {
    llvm::StringMap<LesmaRuntimeEffect> map;
#define LESMA_RECORD_RT_EFFECT(sym, eff) map.try_emplace(#sym, LesmaRuntimeEffect::eff);
    LESMA_RUNTIME_SYMBOLS(LESMA_RECORD_RT_EFFECT)
#undef LESMA_RECORD_RT_EFFECT
    return map;
  }();
  auto const it = kEffects.find(name);
  if (it == kEffects.end()) {
    return;
  }
  fn->addFnAttr(llvm::Attribute::NoUnwind);
  fn->addFnAttr(llvm::Attribute::WillReturn);
  // What LLVM knows of malloc and free: an object nobody looks at is not allocated at all.
  if (name == "__lesma_rt_alloc") {
    fn->addFnAttr(llvm::Attribute::get(
        mod.getContext(), llvm::Attribute::AllocKind,
        static_cast<std::uint64_t>(llvm::AllocFnKind::Alloc | llvm::AllocFnKind::Uninitialized)));
    fn->addFnAttr(llvm::Attribute::getWithAllocSizeArgs(mod.getContext(), 0U, std::nullopt));
    fn->addFnAttr("alloc-family", "__lesma_rt");
  } else if (name == "__lesma_rt_free") {
    fn->addFnAttr(llvm::Attribute::get(mod.getContext(), llvm::Attribute::AllocKind,
                                       static_cast<std::uint64_t>(llvm::AllocFnKind::Free)));
    fn->addFnAttr("alloc-family", "__lesma_rt");
    fn->addParamAttr(0U, llvm::Attribute::AllocatedPointer);
  }
  switch (it->second) {
  case LesmaRuntimeEffect::Plain:
    break;
  case LesmaRuntimeEffect::ReadArgMem:
    fn->setOnlyReadsMemory();
    fn->setOnlyAccessesArgMemory();
    break;
  case LesmaRuntimeEffect::ReadOnly:
    fn->setOnlyReadsMemory();
    break;
  case LesmaRuntimeEffect::ModRefArgMem:
    fn->setMemoryEffects(llvm::MemoryEffects::argMemOnly(llvm::ModRefInfo::ModRef));
    break;
  case LesmaRuntimeEffect::Alloc:
    fn->addRetAttr(llvm::Attribute::NoAlias);
    break;
  case LesmaRuntimeEffect::AllocInaccessible:
    fn->addRetAttr(llvm::Attribute::NoAlias);
    fn->setMemoryEffects(llvm::MemoryEffects::inaccessibleMemOnly(llvm::ModRefInfo::ModRef));
    break;
  case LesmaRuntimeEffect::Free:
    fn->setMemoryEffects(llvm::MemoryEffects::inaccessibleOrArgMemOnly(llvm::ModRefInfo::ModRef));
    break;
  case LesmaRuntimeEffect::AllocArgRead:
    fn->addRetAttr(llvm::Attribute::NoAlias);
    fn->setMemoryEffects(llvm::MemoryEffects::argMemOnly(llvm::ModRefInfo::Ref) |
                         llvm::MemoryEffects::inaccessibleMemOnly(llvm::ModRefInfo::ModRef));
    break;
  }
}

auto LlvmTypeLayout::runtimeFunc(llvm::StringRef name, llvm::Type* retTy,
                                 llvm::ArrayRef<llvm::Type*> paramTys, bool varArgs)
    -> llvm::FunctionCallee {
  auto* ft = llvm::FunctionType::get(retTy, paramTys, varArgs);
  llvm::FunctionCallee callee = mod.getOrInsertFunction(name, ft);
  if (auto* fn = llvm::dyn_cast<llvm::Function>(callee.getCallee())) {
    applyRuntimeAttrs(fn);
  }
  return callee;
}

auto LlvmTypeLayout::getOrCreateArcThreadsActiveFlag(bool defineHere) -> llvm::GlobalVariable* {
  std::string const name{codegen::runtime::ARC_THREADS_ACTIVE};
  if (auto* existing = mod.getGlobalVariable(name, true)) {
    if (defineHere && existing->isDeclaration()) {
      existing->setInitializer(builder.getInt8(0));
    }
    return existing;
  }
  auto* flag = new llvm::GlobalVariable(
      mod, builder.getInt8Ty(), false, llvm::GlobalValue::ExternalLinkage,
      defineHere ? builder.getInt8(0) : nullptr, name);
  flag->setVisibility(llvm::GlobalValue::HiddenVisibility);
  return flag;
}

auto LlvmTypeLayout::emitRuntimeFailure(llvm::StringRef message) -> void {
  builder.CreateCall(runtimeFunc("dprintf", builder.getInt32Ty(),
                                 {builder.getInt32Ty(), builder.getPtrTy()}, true),
                     {builder.getInt32(2), builder.CreateGlobalString("%s"),
                      builder.CreateGlobalString(message)});
  // As the stdlib declares it (`exit(code: int)`), never returning.
  llvm::FunctionCallee exitFn =
      runtimeFunc(codegen::runtime::EXIT, builder.getVoidTy(), {builder.getInt64Ty()});
  if (auto* declared = llvm::dyn_cast<llvm::Function>(exitFn.getCallee())) {
    declared->addFnAttr(llvm::Attribute::NoReturn);
    declared->addFnAttr(llvm::Attribute::NoUnwind);
    declared->addFnAttr(llvm::Attribute::Cold);
  }
  builder.CreateCall(exitFn, {builder.getInt64(1)});
  builder.CreateUnreachable();
}

auto LlvmTypeLayout::emitLikelyBranch(llvm::Value* condition, llvm::BasicBlock* likely,
                                      llvm::BasicBlock* unlikely) -> void {
  auto* branch = builder.CreateCondBr(condition, likely, unlikely);
  branch->setMetadata(llvm::LLVMContext::MD_prof,
                      llvm::MDBuilder(mod.getContext()).createBranchWeights(1000, 1));
}

auto LlvmTypeLayout::arcDebugLiveCount() -> llvm::GlobalVariable* {
  std::string const name{codegen::runtime::ARC_DEBUG_LIVE_COUNT};
  if (auto* existing = mod.getGlobalVariable(name, true)) {
    return existing;
  }
  return new llvm::GlobalVariable(mod, builder.getInt64Ty(), false,
                                  llvm::GlobalValue::InternalLinkage, builder.getInt64(0), name);
}

auto LlvmTypeLayout::emitArcTrace(llvm::StringRef what, llvm::Value* payloadPtr) -> void {
  if (!arcTrace) {
    return;
  }
  builder.CreateCall(runtimeFunc("printf", builder.getInt32Ty(), {builder.getPtrTy()}, true),
                     {builder.CreateGlobalString("[arc] %s %p\n"), builder.CreateGlobalString(what),
                      payloadPtr});
}

auto LlvmTypeLayout::emitArcDebugCount(llvm::Value* delta) -> void {
  if (!arcDebug) {
    return;
  }
  // Objects are made and freed on every thread.
  builder.CreateAtomicRMW(llvm::AtomicRMWInst::Add, arcDebugLiveCount(), delta, llvm::MaybeAlign(8),
                          llvm::AtomicOrdering::Monotonic);
}

auto LlvmTypeLayout::emitArcDebugReport(bool counted) -> void {
  if (!arcDebug) {
    return;
  }
  auto print = runtimeFunc("printf", builder.getInt32Ty(), {builder.getPtrTy()}, true);
  if (!counted) {
    builder.CreateCall(print, {builder.CreateGlobalString(
                                  "[arc] live objects: not counted (tasks were still running or "
                                  "waiting)\n")});
    return;
  }
  builder.CreateCall(print, {builder.CreateGlobalString("[arc] live objects: %lld\n"),
                             builder.CreateLoad(builder.getInt64Ty(), arcDebugLiveCount())});
}

auto LlvmTypeLayout::runtimeStrDestroyArg(Type* strClass) -> llvm::Value* {
  if (!arcDebug) {
    return llvm::ConstantPointerNull::get(builder.getPtrTy());
  }
  return getOrCreateDestroyFn(TypeUtils::classPointeeOrSelf(strClass));
}

auto LlvmTypeLayout::emitArcFreePayload(llvm::Value* payloadPtr) -> void {
  emitArcDebugCount(builder.getInt64(-1));
  emitArcTrace("free", payloadPtr);
  auto* headerSize = builder.getInt64(typeAllocSize(getArcHeaderType()));
  auto* raw = builder.CreateInBoundsGEP(builder.getInt8Ty(), payloadPtr,
                                        builder.CreateNeg(headerSize), "arc.raw");
  emitHeapFree(raw);
}

auto LlvmTypeLayout::emitHeapAlloc(llvm::Value* bytes, const llvm::Twine& name) -> llvm::Value* {
  llvm::StringRef const fn = targetIsWasm() ? codegen::runtime::MALLOC : "__lesma_rt_alloc";
  return builder.CreateCall(runtimeFunc(fn, builder.getPtrTy(), {builder.getInt64Ty()}), {bytes},
                            name);
}

auto LlvmTypeLayout::emitHeapRealloc(llvm::Value* block, llvm::Value* bytes) -> llvm::Value* {
  llvm::StringRef const fn = targetIsWasm() ? codegen::runtime::REALLOC : "__lesma_rt_realloc";
  return builder.CreateCall(
      runtimeFunc(fn, builder.getPtrTy(), {builder.getPtrTy(), builder.getInt64Ty()}),
      {block, bytes});
}

auto LlvmTypeLayout::emitHeapFree(llvm::Value* block) -> void {
  llvm::StringRef const fn = targetIsWasm() ? codegen::runtime::FREE : "__lesma_rt_free";
  builder.CreateCall(runtimeFunc(fn, builder.getVoidTy(), {builder.getPtrTy()}), {block});
}

auto LlvmTypeLayout::emitArcAlloc(llvm::Value* payloadBytes, llvm::Function* destroyFn,
                                  const llvm::Twine& name) -> llvm::Value* {
  auto* headerTy = getArcHeaderType();
  auto* headerSize = builder.getInt64(typeAllocSize(headerTy));
  auto* total = builder.CreateAdd(payloadBytes, headerSize, name + ".bytes");
  auto* raw = emitHeapAlloc(total, name + ".raw");
  auto* rcInit = builder.CreateStore(builder.getInt64(1), builder.CreateStructGEP(headerTy, raw, 0U));
  rcInit->setMetadata(llvm::LLVMContext::MD_tbaa, tbaaArcHeader);
  builder.CreateStore(destroyFn, builder.CreateStructGEP(headerTy, raw, 1U));
  auto* payload = builder.CreateInBoundsGEP(builder.getInt8Ty(), raw, headerSize, name + ".payload");
  builder.CreateMemSet(payload, builder.getInt8(0), payloadBytes, llvm::MaybeAlign(1U));
  emitArcDebugCount(builder.getInt64(1));
  emitArcTrace("alloc", payload);
  return payload;
}

auto LlvmTypeLayout::emitArcRefcountInline(llvm::Value* payloadPtr, bool release) -> void {
  llvm::Function* parent = builder.GetInsertBlock()->getParent();
  auto& ctx = mod.getContext();
  auto* countBlk = llvm::BasicBlock::Create(ctx, release ? "arc.rel" : "arc.ret", parent);
  auto* destroyBlk = release ? llvm::BasicBlock::Create(ctx, "arc.destroy", parent) : nullptr;
  auto* doneBlk = llvm::BasicBlock::Create(ctx, "arc.done", parent);

  builder.CreateCondBr(builder.CreateIsNull(payloadPtr), doneBlk, countBlk);

  builder.SetInsertPoint(countBlk);
  emitArcTrace(release ? "release" : "retain", payloadPtr);
  auto* headerTy = getArcHeaderType();
  auto* headerSize = builder.getInt64(typeAllocSize(headerTy));
  auto* raw = builder.CreateInBoundsGEP(builder.getInt8Ty(), payloadPtr,
                                        builder.CreateNeg(headerSize));
  auto* refSlot = builder.CreateStructGEP(headerTy, raw, 0U);
  auto* one = builder.getInt64(1);
  auto loadLiveRefCount = [&]() -> llvm::LoadInst* {
    auto* cur = builder.CreateLoad(builder.getInt64Ty(), refSlot);
    cur->setMetadata(llvm::LLVMContext::MD_tbaa, tbaaArcHeader);
    // A live object's reference count before retain/release is always >= 1; this lets LLVM fold
    // paired inlined retain+release (cur -> cur+1 -> cur, icmp eq cur, 0 -> false) completely away.
    llvm::MDBuilder mdb(ctx);
    cur->setMetadata(llvm::LLVMContext::MD_range,
                     mdb.createRange(llvm::APInt(64, 1), llvm::APInt::getSignedMaxValue(64)));
    return cur;
  };
  auto storeRefCount = [&](llvm::Value* v) {
    auto* st = builder.CreateStore(v, refSlot);
    st->setMetadata(llvm::LLVMContext::MD_tbaa, tbaaArcHeader);
  };
  if (singleThreaded) {
    // Whole program starts no threads: emit only the plain non-atomic count directly.
    auto* cur = loadLiveRefCount();
    if (release) {
      auto* next = builder.CreateSub(cur, one);
      storeRefCount(next);
      builder.CreateCondBr(builder.CreateICmpEQ(next, builder.getInt64(0)), destroyBlk, doneBlk);
      builder.SetInsertPoint(destroyBlk);
      auto* dtorPtr =
          builder.CreateLoad(builder.getPtrTy(), builder.CreateStructGEP(headerTy, raw, 1U));
      auto* dtorTy = llvm::FunctionType::get(builder.getVoidTy(), {builder.getPtrTy()}, false);
      builder.CreateCall(dtorTy, dtorPtr, {payloadPtr});
      builder.CreateBr(doneBlk);
    } else {
      storeRefCount(builder.CreateAdd(cur, one));
      builder.CreateBr(doneBlk);
    }
    builder.SetInsertPoint(doneBlk);
    return;
  }
  auto* atomicBlk = llvm::BasicBlock::Create(ctx, "arc.atomic", parent);
  auto* plainBlk = llvm::BasicBlock::Create(ctx, "arc.plain", parent);
  auto* threadsLoad = builder.CreateLoad(builder.getInt8Ty(), getOrCreateArcThreadsActiveFlag());
  threadsLoad->setAtomic(llvm::AtomicOrdering::Monotonic);
  threadsLoad->setAlignment(llvm::Align(1));
  builder.CreateCondBr(builder.CreateICmpNE(threadsLoad, builder.getInt8(0)), atomicBlk, plainBlk);

  // Atomic path
  builder.SetInsertPoint(atomicBlk);
  {
    // A static object (a string literal) is not counted across threads: see STATIC_COUNT.
    auto* seen = builder.CreateLoad(builder.getInt64Ty(), refSlot);
    seen->setAtomic(llvm::AtomicOrdering::Monotonic);
    seen->setAlignment(llvm::Align(8));
    auto* sharedBlk = llvm::BasicBlock::Create(ctx, "arc.shared", parent);
    builder.CreateCondBr(builder.CreateICmpUGE(seen, builder.getInt64(STATIC_COUNT_FLOOR)), doneBlk,
                         sharedBlk);
    builder.SetInsertPoint(sharedBlk);
  }
  if (release) {
    auto* prev = builder.CreateAtomicRMW(llvm::AtomicRMWInst::Sub, refSlot, one, llvm::MaybeAlign(8),
                                         llvm::AtomicOrdering::Release);
    auto* fenceBlk = llvm::BasicBlock::Create(ctx, "arc.fence", parent);
    builder.CreateCondBr(builder.CreateICmpEQ(prev, one), fenceBlk, doneBlk);
    builder.SetInsertPoint(fenceBlk);
    builder.CreateFence(llvm::AtomicOrdering::Acquire);
    builder.CreateBr(destroyBlk);
  } else {
    builder.CreateAtomicRMW(llvm::AtomicRMWInst::Add, refSlot, one, llvm::MaybeAlign(8),
                            llvm::AtomicOrdering::Monotonic);
    builder.CreateBr(doneBlk);
  }

  // Single-thread plain path
  builder.SetInsertPoint(plainBlk);
  auto* cur = loadLiveRefCount();
  if (release) {
    auto* next = builder.CreateSub(cur, one);
    storeRefCount(next);
    builder.CreateCondBr(builder.CreateICmpEQ(next, builder.getInt64(0)), destroyBlk, doneBlk);
  } else {
    storeRefCount(builder.CreateAdd(cur, one));
    builder.CreateBr(doneBlk);
  }

  if (release) {
    builder.SetInsertPoint(destroyBlk);
    auto* dtorPtr =
        builder.CreateLoad(builder.getPtrTy(), builder.CreateStructGEP(headerTy, raw, 1U));
    auto* dtorTy = llvm::FunctionType::get(builder.getVoidTy(), {builder.getPtrTy()}, false);
    builder.CreateCall(dtorTy, dtorPtr, {payloadPtr});
    builder.CreateBr(doneBlk);
  }

  builder.SetInsertPoint(doneBlk);
}

auto LlvmTypeLayout::getOrCreateArcRefcountHelper(bool release) -> llvm::Function* {
  llvm::StringRef const name = release ? "__lesma_arc_release" : "__lesma_arc_retain";
  if (auto* existing = mod.getFunction(name)) {
    return existing;
  }
  auto* ft = llvm::FunctionType::get(builder.getVoidTy(), {builder.getPtrTy()}, false);
  auto* fn = llvm::Function::Create(ft, llvm::GlobalValue::LinkOnceODRLinkage, name, &mod);
  fn->setVisibility(llvm::GlobalValue::HiddenVisibility);
  fn->addFnAttr(llvm::Attribute::NoUnwind);
  // Hint retain (2 instructions), not release (avoids bloating huge cold `main` functions with
  // 100+ inlined destroy-check blocks; LLVM still inlines release inside hot loops).
  if (!release) {
    fn->addFnAttr(llvm::Attribute::InlineHint);
  }
  auto saved = builder.saveIP();
  builder.SetInsertPoint(llvm::BasicBlock::Create(mod.getContext(), "entry", fn));
  emitArcRefcountInline(fn->getArg(0), release);
  builder.CreateRetVoid();
  builder.restoreIP(saved);
  return fn;
}

auto LlvmTypeLayout::emitArcRetainPtr(llvm::Value* payloadPtr) -> void {
  builder.CreateCall(getOrCreateArcRefcountHelper(false), {payloadPtr});
}

auto LlvmTypeLayout::emitArcReleasePtr(llvm::Value* payloadPtr) -> void {
  builder.CreateCall(getOrCreateArcRefcountHelper(true), {payloadPtr});
}

auto LlvmTypeLayout::emitArcRetainValue(llvm::Value* val, Type* type) -> void {
  if (val == nullptr || type == nullptr || !ir::isArcManagedType(type)) {
    return;
  }
  if (type->isOneOf({BaseType::TY_CLASS, BaseType::TY_ARRAY}) ||
      (type->is(BaseType::TY_PTR) && !type->isRawPointer())) {
    emitArcRetainPtr(val);
  } else if (type->is(BaseType::TY_FUNCTION)) {
    if (val->getType()->isStructTy()) {
      emitArcRetainPtr(builder.CreateExtractValue(val, 1U));
    }
  } else if (type->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
    emitArcRetainPtr(builder.CreateExtractValue(val, 0U));
  } else if (type->is(BaseType::TY_ANY)) {
    emitArcRetainPtr(builder.CreateExtractValue(val, 1U)); // the box that holds the value
  } else if (type->is(BaseType::TY_UNION) && nullablePointerUnionMember(type) != nullptr) {
    emitArcRetainPtr(val);
  } else if (type->isOneOf({BaseType::TY_UNION, BaseType::TY_ENUM})) {
    builder.CreateCall(getOrCreateTaggedArcFn(type, /*release=*/false), {val});
  } else if (type->is(BaseType::TY_TUPLE)) {
    const auto& fields = type->getFields();
    for (unsigned i = 0; i < fields.size(); ++i) {
      if (ir::isArcManagedType(fields[i]->type)) {
        emitArcRetainValue(builder.CreateExtractValue(val, i), fields[i]->type);
      }
    }
  }
}

auto LlvmTypeLayout::emitArcReleaseValue(llvm::Value* val, Type* type) -> void {
  if (val == nullptr || type == nullptr || !ir::isArcManagedType(type)) {
    return;
  }
  if (type->isOneOf({BaseType::TY_CLASS, BaseType::TY_ARRAY}) ||
      (type->is(BaseType::TY_PTR) && !type->isRawPointer())) {
    emitArcReleasePtr(val);
  } else if (type->is(BaseType::TY_FUNCTION)) {
    if (val->getType()->isStructTy()) {
      emitArcReleasePtr(builder.CreateExtractValue(val, 1U));
    }
  } else if (type->is(BaseType::TY_TRAIT_EXISTENTIAL)) {
    emitArcReleasePtr(builder.CreateExtractValue(val, 0U));
  } else if (type->is(BaseType::TY_ANY)) {
    emitArcReleasePtr(builder.CreateExtractValue(val, 1U)); // the box that holds the value
  } else if (type->is(BaseType::TY_UNION) && nullablePointerUnionMember(type) != nullptr) {
    emitArcReleasePtr(val);
  } else if (type->isOneOf({BaseType::TY_UNION, BaseType::TY_ENUM})) {
    builder.CreateCall(getOrCreateTaggedArcFn(type, /*release=*/true), {val});
  } else if (type->is(BaseType::TY_TUPLE)) {
    const auto& fields = type->getFields();
    for (unsigned i = 0; i < fields.size(); ++i) {
      if (ir::isArcManagedType(fields[i]->type)) {
        emitArcReleaseValue(builder.CreateExtractValue(val, i), fields[i]->type);
      }
    }
  }
}

auto LlvmTypeLayout::getOrCreateTaggedArcFn(Type* type, bool release) -> llvm::Function* {
  std::string const name = std::string(release ? "__lesma_arc_release_" : "__lesma_arc_retain_") +
                           MangleUtils::getTypeMangledName({}, type);
  if (auto* existing = mod.getFunction(name)) {
    return existing;
  }
  bool const isEnum = type->is(BaseType::TY_ENUM);
  auto* valueType = llvm::cast<llvm::StructType>(isEnum ? getNominalStructType(type)
                                                        : getValueType(type));
  auto* fn = llvm::Function::Create(
      llvm::FunctionType::get(builder.getVoidTy(), {valueType}, false),
      llvm::GlobalValue::LinkOnceODRLinkage, name, &mod);
  fn->setVisibility(llvm::GlobalValue::HiddenVisibility);
  fn->addFnAttr(llvm::Attribute::NoUnwind);
  auto saved = builder.saveIP();
  auto block = [&](const char* label) {
    return llvm::BasicBlock::Create(mod.getContext(), label, fn);
  };
  builder.SetInsertPoint(block("entry"));
  auto* slot = builder.CreateAlloca(valueType);
  builder.CreateStore(fn->getArg(0), slot);
  auto* done = block("done");
  auto* tagType = llvm::cast<llvm::IntegerType>(valueType->getElementType(0U));
  auto* dispatch = builder.CreateSwitch(
      builder.CreateLoad(tagType, builder.CreateStructGEP(valueType, slot, 0U)), done);
  auto count = [&](llvm::Value* value, Type* held) {
    if (release) {
      emitArcReleaseValue(value, held);
    } else {
      emitArcRetainValue(value, held);
    }
  };
  // One case per member (or variant) that holds something counted.
  auto addCase = [&](std::uint64_t tag, llvm::Type* stored, auto&& countHeld) {
    auto* holds = block("holds");
    dispatch->addCase(llvm::ConstantInt::get(tagType, tag), holds);
    builder.SetInsertPoint(holds);
    countHeld(builder.CreateLoad(stored, builder.CreateStructGEP(valueType, slot, 1U)));
    builder.CreateBr(done);
  };
  if (isEnum) {
    const auto& variants = type->getEnumVariants();
    for (unsigned i = 0; i < variants.size(); ++i) {
      const EnumVariant* const variant = variants[i];
      if (!llvm::any_of(variant->payloadTypes,
                        [](Type* payload) { return ir::isArcManagedType(payload); })) {
        continue;
      }
      addCase(i, getVariantPayloadType(variant), [&](llvm::Value* payload) {
        if (variant->payloadTypes.size() == 1U) {
          count(payload, variant->payloadTypes[0]);
          return;
        }
        for (unsigned j = 0; j < variant->payloadTypes.size(); ++j) {
          count(builder.CreateExtractValue(payload, j), variant->payloadTypes[j]);
        }
      });
    }
  } else {
    const auto& members = type->getUnionMembers();
    for (unsigned i = 0; i < members.size(); ++i) {
      if (ir::isArcManagedType(members[i])) {
        addCase(i, getStoredType(members[i]),
                [&](llvm::Value* payload) { count(payload, members[i]); });
      }
    }
  }
  builder.SetInsertPoint(done);
  builder.CreateRetVoid();
  builder.restoreIP(saved);
  return fn;
}

auto LlvmTypeLayout::getOrCreateDestroyFn(Type* type, bool neverBuilt) -> llvm::Function* {
  std::string const name =
      std::string(neverBuilt ? "__lesma_arc_destroy_unbuilt_" : "__lesma_arc_destroy_") +
      MangleUtils::getTypeMangledName({}, type);
  if (auto* existing = mod.getFunction(name)) {
    return existing;
  }
  auto* ft = llvm::FunctionType::get(builder.getVoidTy(), {builder.getPtrTy()}, false);
  auto linkage = isProgramModule ? llvm::GlobalValue::InternalLinkage
                                 : llvm::GlobalValue::WeakODRLinkage;
  auto* fn = llvm::Function::Create(ft, linkage, name, &mod);
  if (!isProgramModule) {
    fn->setVisibility(llvm::GlobalValue::HiddenVisibility);
  }
  fn->addFnAttr(llvm::Attribute::NoUnwind);

  auto saved = builder.saveIP();
  builder.SetInsertPoint(llvm::BasicBlock::Create(mod.getContext(), "entry", fn));
  llvm::Value* payload = fn->getArg(0);

  if (type != nullptr && type->is(BaseType::TY_CLASS)) {
    auto* st = getNominalStructType(type);
    unsigned const offset = type->isClassWithoutVtableSlot() ? 0U : 1U;
    // `deinit` runs first, on an object that counts as alive again (so it can pass `self` on).
    std::vector<llvm::Function*> const deinits =
        deinitsOf && !neverBuilt ? deinitsOf(type) : std::vector<llvm::Function*>{};
    if (!deinits.empty()) {
      auto* headerSize = builder.getInt64(typeAllocSize(getArcHeaderType()));
      auto* count = builder.CreateStructGEP(
          getArcHeaderType(),
          builder.CreateInBoundsGEP(builder.getInt8Ty(), payload, builder.CreateNeg(headerSize)),
          0U);
      auto* initRc = builder.CreateStore(builder.getInt64(1), count);
      initRc->setMetadata(llvm::LLVMContext::MD_tbaa, tbaaArcHeader);
      for (llvm::Function* deinit : deinits) {
        builder.CreateCall(deinit, {payload});
      }
      // A deinit that stored `self` somewhere left a reference to memory about to be freed:
      // the program stops there, instead of a use-after-free later. Acquire pairs with the
      // release of a reference handed to another thread meanwhile.
      auto* after = builder.CreateLoad(builder.getInt64Ty(), count);
      after->setMetadata(llvm::LLVMContext::MD_tbaa, tbaaArcHeader);
      after->setAtomic(llvm::AtomicOrdering::Acquire);
      after->setAlignment(llvm::Align(8));
      auto* escaped = llvm::BasicBlock::Create(mod.getContext(), "deinit.escaped", fn);
      auto* released = llvm::BasicBlock::Create(mod.getContext(), "deinit.done", fn);
      builder.CreateCondBr(builder.CreateICmpEQ(after, builder.getInt64(1)), released, escaped);
      builder.SetInsertPoint(escaped);
      emitRuntimeFailure(fmt::format("Runtime error: `{}.deinit` kept a reference to `self`\n",
                                     type->getDisplayName()));
      builder.SetInsertPoint(released);
    }
    if (type->isBuiltinStringClass()) {
      // A `str` built by its constructor owns its bytes, unless they sit right after it.
      auto* storage = builder.CreateLoad(builder.getPtrTy(), builder.CreateStructGEP(st, payload, offset));
      auto* inlineBytes = builder.CreateInBoundsGEP(builder.getInt8Ty(), payload,
                                                    builder.getInt64(typeAllocSize(st)));
      auto* freeBlock = llvm::BasicBlock::Create(mod.getContext(), "str.free", fn);
      auto* doneBlock = llvm::BasicBlock::Create(mod.getContext(), "str.done", fn);
      builder.CreateCondBr(builder.CreateICmpNE(storage, inlineBytes), freeBlock, doneBlock);
      builder.SetInsertPoint(freeBlock);
      emitHeapFree(storage);
      builder.CreateBr(doneBlock);
      builder.SetInsertPoint(doneBlock);
    }
    const auto& fields = type->getFields();
    for (unsigned i = 0; i < fields.size(); ++i) {
      if (ir::isArcManagedType(fields[i]->type)) {
        auto* slot = builder.CreateStructGEP(st, payload, offset + i);
        auto* val = builder.CreateLoad(getStoredType(fields[i]->type), slot);
        emitArcReleaseValue(val, fields[i]->type);
      }
    }
  } else if (type != nullptr && type->is(BaseType::TY_ARRAY)) {
    auto* st = getBufferStructType(type);
    auto* dataPtr = builder.CreateLoad(builder.getPtrTy(), builder.CreateStructGEP(st, payload, 0U));
    auto* len = builder.CreateLoad(builder.getInt64Ty(), builder.CreateStructGEP(st, payload, 1U));
    Type* elemTy = type->getElementType();
    if (ir::isArcManagedType(elemTy)) {
      llvm::Type* elemLlvm = getStoredType(elemTy);
      auto& ctx = mod.getContext();
      auto* idxAlloca = builder.CreateAlloca(builder.getInt64Ty());
      builder.CreateStore(builder.getInt64(0), idxAlloca);
      auto* condBlk = llvm::BasicBlock::Create(ctx, "buf.drop.cond", fn);
      auto* bodyBlk = llvm::BasicBlock::Create(ctx, "buf.drop.body", fn);
      auto* doneBlk = llvm::BasicBlock::Create(ctx, "buf.drop.done", fn);
      builder.CreateBr(condBlk);
      builder.SetInsertPoint(condBlk);
      auto* i = builder.CreateLoad(builder.getInt64Ty(), idxAlloca);
      builder.CreateCondBr(builder.CreateICmpSLT(i, len), bodyBlk, doneBlk);
      builder.SetInsertPoint(bodyBlk);
      auto* elemPtr = builder.CreateInBoundsGEP(elemLlvm, dataPtr, i);
      emitArcReleaseValue(builder.CreateLoad(elemLlvm, elemPtr), elemTy);
      builder.CreateStore(builder.CreateAdd(i, builder.getInt64(1)), idxAlloca);
      builder.CreateBr(condBlk);
      builder.SetInsertPoint(doneBlk);
    }
    emitHeapFree(dataPtr);
  }

  emitArcFreePayload(payload);
  builder.CreateRetVoid();
  builder.restoreIP(saved);
  return fn;
}

auto LlvmTypeLayout::getOrCreateStrLiteralFn(Type* strClass) -> llvm::Function* {
  llvm::StringRef const name = codegen::runtime::STR_LITERAL;
  if (auto* existing = mod.getFunction(name)) {
    return existing;
  }
  auto* ft = llvm::FunctionType::get(builder.getPtrTy(),
                                     {builder.getPtrTy(), builder.getInt64Ty()}, false);
  auto* fn = llvm::Function::Create(ft, llvm::GlobalValue::InternalLinkage, name, &mod);
  fn->addFnAttr(llvm::Attribute::NoInline);
  fn->addFnAttr(llvm::Attribute::NoUnwind);

  auto saved = builder.saveIP();
  builder.SetInsertPoint(llvm::BasicBlock::Create(mod.getContext(), "entry", fn));
  if (targetIsWasm()) {
    Type* const cls = TypeUtils::classPointeeOrSelf(strClass);
    auto* st = getNominalStructType(cls);
    std::uint64_t const structBytes = typeAllocSize(st);
    unsigned const offset = cls->isClassWithoutVtableSlot() ? 0U : 1U;
    llvm::Value* const len = fn->getArg(1);
    llvm::Value* const totalPayload =
        builder.CreateAdd(builder.getInt64(structBytes + 1U), len);
    llvm::Value* const payload = emitArcAlloc(totalPayload, getOrCreateDestroyFn(cls), "str.lit");
    llvm::Value* const inlineBytes =
        builder.CreateInBoundsGEP(builder.getInt8Ty(), payload, builder.getInt64(structBytes));
    builder.CreateMemCpy(inlineBytes, llvm::MaybeAlign(1U), fn->getArg(0), llvm::MaybeAlign(1U),
                         len);
    builder.CreateStore(builder.getInt8(0),
                        builder.CreateInBoundsGEP(builder.getInt8Ty(), inlineBytes, len));
    builder.CreateStore(inlineBytes, builder.CreateStructGEP(st, payload, offset));
    builder.CreateStore(len, builder.CreateStructGEP(st, payload, offset + 1U));
    builder.CreateRet(payload);
    builder.restoreIP(saved);
    return fn;
  }
  auto rtNew = runtimeFunc("__lesma_rt_str_new", builder.getPtrTy(),
                           {builder.getPtrTy(), builder.getInt64Ty(), builder.getPtrTy()});
  llvm::Value* res =
      builder.CreateCall(rtNew, {fn->getArg(0), fn->getArg(1), runtimeStrDestroyArg(strClass)});
  emitArcDebugCount(builder.getInt64(1));
  builder.CreateRet(res);
  builder.restoreIP(saved);
  return fn;
}

auto LlvmTypeLayout::getOrCreateStaticStr(const std::string& text, Type* strClass)
    -> llvm::Constant* {
  auto [it, isNew] = staticStrings.try_emplace(text, nullptr);
  if (!isNew) {
    return it->second;
  }
  Type* const cls = TypeUtils::classPointeeOrSelf(strClass);
  auto* str = llvm::cast<llvm::StructType>(getNominalStructType(cls));
  auto* header = llvm::cast<llvm::StructType>(getArcHeaderType());
  std::vector<llvm::Constant*> fields;
  if (!cls->isClassWithoutVtableSlot()) {
    fields.push_back(llvm::ConstantPointerNull::get(builder.getPtrTy()));
  }
  fields.push_back(builder.CreateGlobalString(text, "str.bytes"));
  fields.push_back(builder.getInt64(text.size()));
  auto* object = llvm::ConstantStruct::getAnon(
      {llvm::ConstantStruct::get(header, {builder.getInt64(STATIC_COUNT),
                                          llvm::ConstantPointerNull::get(builder.getPtrTy())}),
       llvm::ConstantStruct::get(str, fields)});
  // Not constant: retains and releases write its count.
  auto* global = new llvm::GlobalVariable(mod, object->getType(), false,
                                          llvm::GlobalValue::PrivateLinkage, object, STATIC_STR_NAME);
  global->setAlignment(llvm::Align(8));
  it->second = llvm::ConstantExpr::getInBoundsGetElementPtr(
      builder.getInt8Ty(), global, builder.getInt64(typeAllocSize(header)));
  return it->second;
}

auto LlvmTypeLayout::emitStrOfByte(llvm::Value* byte, Type* strClass) -> llvm::Value* {
  // LesmaByteStr in the runtime (tools/wasm/kernels.c for WebAssembly): header, object, bytes.
  std::uint64_t const header = typeAllocSize(getArcHeaderType());
  std::uint64_t const stride =
      header + typeAllocSize(getNominalStructType(TypeUtils::classPointeeOrSelf(strClass))) + 8U;
  auto* table = llvm::cast<llvm::GlobalVariable>(
      mod.getOrInsertGlobal("__lesma_rt_byte_strings", builder.getInt8Ty()));
  table->setAlignment(llvm::Align(8));
  llvm::Value* const index = builder.CreateZExtOrTrunc(byte, builder.getInt64Ty());
  llvm::Value* const offset =
      builder.CreateAdd(builder.CreateMul(index, builder.getInt64(stride), "", true, true),
                        builder.getInt64(header), "", true, true);
  return builder.CreateGEP(builder.getInt8Ty(), table, offset, "byte.str");
}

auto LlvmTypeLayout::getOrCreateTypeInfoGlobal(Type* type) -> llvm::GlobalVariable* {
  std::string const name = "__lesma_typeinfo_" + MangleUtils::getTypeMangledName({}, type);
  if (auto* existing = mod.getGlobalVariable(name, true)) {
    return existing;
  }
  auto* gv = new llvm::GlobalVariable(mod, builder.getInt8Ty(), true,
                                      llvm::GlobalValue::WeakODRLinkage, builder.getInt8(0), name);
  gv->setVisibility(llvm::GlobalValue::HiddenVisibility);
  return gv;
}

auto LlvmTypeLayout::getOrCreateVtableGlobal(Type* classTy) -> llvm::GlobalVariable* {
  std::string const name = "__lesma_vtable_" + MangleUtils::getTypeMangledName({}, classTy);
  if (auto* existing = mod.getGlobalVariable(name, true)) {
    return existing;
  }
  auto* gv = new llvm::GlobalVariable(mod, builder.getPtrTy(), true,
                                      llvm::GlobalValue::WeakODRLinkage,
                                      llvm::ConstantPointerNull::get(builder.getPtrTy()), name);
  gv->setVisibility(llvm::GlobalValue::HiddenVisibility);
  return gv;
}

} // namespace lesma::backend
