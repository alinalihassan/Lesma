// Codegen: string literals, concatenation and interpolation.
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

auto Codegen::isStrBoxLesmaType(lesma::Type* t) -> bool {
  if (t == nullptr) {
    return false;
  }
  lesma::Type* b = t;
  if (t->is(BaseType::TY_PTR) && t->getElementType() != nullptr) {
    b = t->getElementType();
  }
  return b->isBuiltinStringClass();
}

auto Codegen::stripPtrValue(llvm::Value* v) -> llvm::Value* {
  while (v != nullptr) {
    if (auto* ce = llvm::dyn_cast<llvm::CastInst>(v)) {
      if (!ce->getType()->isPointerTy()) {
        break;
      }
      v = ce->getOperand(0);
      continue;
    }
    break;
  }
  return v;
}

auto Codegen::isOwnedMallocCstrBuffer(llvm::Value* v) -> bool {
  if (v == nullptr || llvm::isa<llvm::Constant>(v)) {
    return false;
  }
  v = stripPtrValue(v);
  if (v == nullptr || llvm::isa<llvm::Constant>(v)) {
    return false;
  }
  auto* call = llvm::dyn_cast<llvm::CallBase>(v);
  if (call == nullptr) {
    return false;
  }
  llvm::Function* callee = call->getCalledFunction();
  if (callee == nullptr) {
    return false;
  }
  llvm::StringRef calleeName = callee->getName();
  return std::string_view{calleeName.data(), calleeName.size()} == codegen::runtime::MALLOC;
}

auto Codegen::emitCstrConcatValues(llvm::SMRange span, llvm::Value* a, llvm::Value* b)
    -> llvm::Value* {
  (void) span;
  llvm::Type* i8 = llvm::Type::getInt8Ty(theModule->getContext());
  auto strlenFn = theModule->getOrInsertFunction(
      std::string{codegen::runtime::STRLEN},
      llvm::FunctionType::get(builder->getInt64Ty(), {builder->getPtrTy()}, false));
  auto memcpyFn = theModule->getOrInsertFunction(
      std::string{codegen::runtime::MEMCPY},
      llvm::FunctionType::get(builder->getPtrTy(),
                              {builder->getPtrTy(), builder->getPtrTy(), builder->getInt64Ty()},
                              false));
  llvm::Value* la = a;
  llvm::Value* lb = b;
  auto* lenA = builder->CreateCall(strlenFn, {la}, "ip.strcat.lenA");
  auto* lenB = builder->CreateCall(strlenFn, {lb}, "ip.strcat.lenB");
  auto* total =
      builder->CreateAdd(builder->CreateAdd(lenA, lenB), builder->getInt64(1), "ip.strcat.total");
  llvm::Value* buf = emitMalloc(total, "ip.strcat.buf");
  builder->CreateCall(memcpyFn, {buf, la, lenA});
  auto* tail = builder->CreateInBoundsGEP(i8, buf, lenA, "ip.strcat.tail");
  builder->CreateCall(memcpyFn, {tail, lb, lenB});
  auto* endPtr = builder->CreateInBoundsGEP(
      i8, buf, builder->CreateSub(total, builder->getInt64(1)), "ip.strcat.nul");
  builder->CreateStore(llvm::ConstantInt::get(i8, 0), endPtr);

  if (la == lb) {
    if (isOwnedMallocCstrBuffer(la)) {
      emitFree(la);
    }
  } else {
    if (isOwnedMallocCstrBuffer(la)) {
      emitFree(la);
    }
    if (isOwnedMallocCstrBuffer(lb)) {
      emitFree(lb);
    }
  }
  return buf;
}

auto Codegen::emitFormatIntegerToCstr(llvm::SMRange span, llvm::Value* intVal, lesma::Type* intTy)
    -> llvm::Value* {
  (void) span;
  llvm::Value* i64v = intVal;
  if (!intVal->getType()->isIntegerTy(64)) {
    if (intTy != nullptr && intTy->isSigned()) {
      i64v = builder->CreateSExt(intVal, builder->getInt64Ty(), "ip.i64");
    } else {
      i64v = builder->CreateZExt(intVal, builder->getInt64Ty(), "ip.i64");
    }
  }
  llvm::Value* buf = emitMalloc(builder->getInt64(80), "ip.int.buf");
  llvm::Value* fmt = (intTy != nullptr && intTy->isSigned()) ? builder->CreateGlobalString("%lld")
                                                             : builder->CreateGlobalString("%llu");
  auto* snprintfTy = llvm::FunctionType::get(
      builder->getInt32Ty(), {builder->getPtrTy(), builder->getInt64Ty(), builder->getPtrTy()},
      true);
  llvm::FunctionCallee snprintfFn = theModule->getOrInsertFunction("snprintf", snprintfTy);
  builder->CreateCall(snprintfFn, {buf, builder->getInt64(79), fmt, i64v});
  return buf;
}

auto Codegen::emitFormatFloatToCstr(llvm::SMRange span, llvm::Value* floatVal, lesma::Type* floatTy)
    -> llvm::Value* {
  (void) span;
  llvm::Value* dbl = floatVal;
  if (floatTy != nullptr && floatTy->is(BaseType::TY_FLOAT32)) {
    dbl = builder->CreateFPExt(floatVal, builder->getDoubleTy(), "ip.dbl");
  }
  llvm::Value* buf = emitMalloc(builder->getInt64(80), "ip.flt.buf");
  llvm::Value* fmt = builder->CreateGlobalString("%g");
  auto* snprintfTy = llvm::FunctionType::get(
      builder->getInt32Ty(), {builder->getPtrTy(), builder->getInt64Ty(), builder->getPtrTy()},
      true);
  llvm::FunctionCallee snprintfFn = theModule->getOrInsertFunction("snprintf", snprintfTy);
  builder->CreateCall(snprintfFn, {buf, builder->getInt64(79), fmt, dbl});
  return buf;
}

auto Codegen::emitBoxedStrLiteralText(llvm::SMRange span, const std::string& text,
                                      lesma::Type* strClass) -> std::unique_ptr<lesma::Value> {
  return emitBoxedStrWithCstrField(span, builder->CreateGlobalString(text), strClass);
}

auto Codegen::emitBoxedStrWithCstrField(llvm::SMRange span, llvm::Value* nulTerminatedPtr,
                                        lesma::Type* strClass) -> std::unique_ptr<lesma::Value> {
  if (strClass == nullptr || !strClass->is(BaseType::TY_CLASS)) {
    throw CodegenError(span, "Invalid str class for string interpolation");
  }
  auto fields = strClass->getFields();
  if (fields.empty() || fields.front()->type == nullptr ||
      !fields.front()->type->is(BaseType::TY_STRING)) {
    throw CodegenError(span, "String interpolation: invalid stdlib str class");
  }
  auto* structType = llvm::cast<llvm::StructType>(getOrCreateLlvmType(strClass));
  auto* classSize =
      builder->getInt64(theModule->getDataLayout().getTypeAllocSize(structType).getFixedValue());
  auto* classHandle =
      emitArcAlloc(classSize, getOrCreateArcDestroyFunction(strClass), "ip.str.dyn");
  emitInitClassVtablePointer(strClass, classHandle);
  unsigned const strFieldIdx2 = TypeUtils::classDataFieldStructIndex(strClass, 0U);
  auto* storagePtr =
      builder->CreateStructGEP(structType, classHandle, strFieldIdx2, "ip.str.dyn.ptr");
  llvm::Value* ownedCstr = nulTerminatedPtr;
  if (!isOwnedMallocCstrBuffer(nulTerminatedPtr)) {
    auto* strdupTy = llvm::FunctionType::get(builder->getPtrTy(), {builder->getPtrTy()}, false);
    llvm::FunctionCallee strdupFn = theModule->getOrInsertFunction("strdup", strdupTy);
    ownedCstr = builder->CreateCall(strdupFn, {nulTerminatedPtr}, "ip.strdup");
  }
  builder->CreateStore(ownedCstr, storagePtr);
  auto out = std::make_unique<Value>("", strClass, classHandle);
  out->setArcOwnedValue(true);
  return out;
}

auto Codegen::emitInterpolationExprToCstr(std::unique_ptr<lesma::Value>& result, llvm::SMRange span,
                                          const Expression* expr, lesma::Type* exprTy)
    -> llvm::Value* {
  exprTy = specializeInterpolatedType(exprTy);
  result = expr->accept(*this);
  std::unique_ptr<lesma::Value> v = std::move(result);
  setDebugLoc(span);
  return emitInterpolationValueToCstr(span, v.get(), exprTy);
}

auto Codegen::specializeInterpolatedType(lesma::Type* exprTy) -> lesma::Type* {
  // `"${value}"` in generic code (`value: T`): the type this specialization binds.
  if (exprTy != nullptr && !currentGenericTypes.empty() && typeContainsUnboundGeneric(exprTy)) {
    return substituteTypeForSpecializationEnv(exprTy, currentGenericTypes);
  }
  return exprTy;
}

auto Codegen::emitDisplayStrCall(llvm::SMRange span, lesma::Value* value)
    -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  return callMethodByName(result, span, value, "str", {});
}

auto Codegen::emitInterpolationValueToCstr(llvm::SMRange span, lesma::Value* v, lesma::Type* exprTy)
    -> llvm::Value* {
  if (isStrBoxLesmaType(exprTy)) {
    std::unique_ptr<lesma::Value> result;
    std::unique_ptr<lesma::Value> cstrV = callMethodByName(result, span, v, "cstr", {});
    return cstrV->getLlvmValue();
  }
  if (exprTy->is(BaseType::TY_STRING)) {
    return v->getLlvmValue();
  }
  if (exprTy->is(BaseType::TY_INT)) {
    return emitFormatIntegerToCstr(span, v->getLlvmValue(), exprTy);
  }
  if (exprTy->is(BaseType::TY_FLOAT) || exprTy->is(BaseType::TY_FLOAT32)) {
    return emitFormatFloatToCstr(span, v->getLlvmValue(), exprTy);
  }
  if (exprTy->is(BaseType::TY_BOOL)) {
    llvm::Value* trueStr = builder->CreateGlobalString("true");
    llvm::Value* falseStr = builder->CreateGlobalString("false");
    return builder->CreateSelect(v->getLlvmValue(), trueStr, falseStr);
  }
  if (lesma::Type* payloadTy = getOptionalPayloadType(exprTy); payloadTy != nullptr) {
    llvm::Value* isNull = emitOptionalIsNull(v);
    llvm::Function* parent = builder->GetInsertBlock()->getParent();
    auto* someBlock = llvm::BasicBlock::Create(theModule->getContext(), "ip.opt.some", parent);
    auto* noneBlock = llvm::BasicBlock::Create(theModule->getContext(), "ip.opt.none", parent);
    auto* mergeBlock = llvm::BasicBlock::Create(theModule->getContext(), "ip.opt.merge", parent);
    builder->CreateCondBr(isNull, noneBlock, someBlock);
    builder->SetInsertPoint(someBlock);
    auto payload = materializeNarrowedUnionValue(v, payloadTy, "ip.opt.payload");
    llvm::Value* someText = emitInterpolationValueToCstr(span, payload.get(), payloadTy);
    llvm::BasicBlock* someIncoming = builder->GetInsertBlock();
    builder->CreateBr(mergeBlock);
    builder->SetInsertPoint(noneBlock);
    llvm::Value* noneText = builder->CreateGlobalString("null");
    builder->CreateBr(mergeBlock);
    builder->SetInsertPoint(mergeBlock);
    llvm::PHINode* phi = builder->CreatePHI(builder->getPtrTy(), 2U, "ip.opt.text");
    phi->addIncoming(someText, someIncoming);
    phi->addIncoming(noneText, noneBlock);
    return phi;
  }
  if (exprTy->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM, BaseType::TY_PTR,
                       BaseType::TY_TRAIT_EXISTENTIAL, BaseType::TY_ARRAY})) {
    // Display: the C string of `value.str()`, which has to outlive it, so the box is kept.
    auto text = emitDisplayStrCall(span, v);
    std::unique_ptr<lesma::Value> result;
    return callMethodByName(result, span, text.get(), "cstr", {})->getLlvmValue();
  }
  throw CodegenError(span, "Unsupported string interpolation type");
}

auto Codegen::emitInterpolationValueToBoxedStr(llvm::SMRange span,
                                               std::unique_ptr<lesma::Value> value,
                                               lesma::Type* valueTy, lesma::Type* strClass)
    -> std::unique_ptr<lesma::Value> {
  // Every path hands back a +1 box, so the optional's two arms can meet in one phi.
  auto owned = [this](std::unique_ptr<lesma::Value> box) -> std::unique_ptr<lesma::Value> {
    if (!box->getArcOwnedValue()) {
      emitRetainLoadedValue(box->getType(), box->getLlvmValue());
      box->setArcOwnedValue(true);
    }
    return box;
  };
  if (isStrBoxLesmaType(valueTy)) {
    return owned(std::move(value));
  }
  if (lesma::Type* payloadTy = getOptionalPayloadType(valueTy); payloadTy != nullptr) {
    llvm::Value* isNull = emitOptionalIsNull(value.get());
    llvm::Function* parent = builder->GetInsertBlock()->getParent();
    auto* someBlock = llvm::BasicBlock::Create(theModule->getContext(), "ip.opt.some", parent);
    auto* noneBlock = llvm::BasicBlock::Create(theModule->getContext(), "ip.opt.none", parent);
    auto* mergeBlock = llvm::BasicBlock::Create(theModule->getContext(), "ip.opt.merge", parent);
    builder->CreateCondBr(isNull, noneBlock, someBlock);
    builder->SetInsertPoint(someBlock);
    // The payload is borrowed from the optional.
    auto payload = materializeNarrowedUnionValue(value.get(), payloadTy, "ip.opt.payload");
    payload->setArcOwnedValue(false);
    auto someText = emitInterpolationValueToBoxedStr(span, std::move(payload), payloadTy, strClass);
    llvm::BasicBlock* someIncoming = builder->GetInsertBlock();
    builder->CreateBr(mergeBlock);
    builder->SetInsertPoint(noneBlock);
    auto noneText = emitBoxedStrLiteralText(span, "null", strClass);
    llvm::BasicBlock* noneIncoming = builder->GetInsertBlock();
    builder->CreateBr(mergeBlock);
    builder->SetInsertPoint(mergeBlock);
    llvm::PHINode* phi = builder->CreatePHI(someText->getLlvmValue()->getType(), 2U, "ip.opt.text");
    phi->addIncoming(someText->getLlvmValue(), someIncoming);
    phi->addIncoming(noneText->getLlvmValue(), noneIncoming);
    releaseOwnedTemporary(value.get());
    auto out = std::make_unique<Value>("", someText->getType(), phi);
    out->setArcOwnedValue(true);
    return out;
  }
  if (valueTy->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM, BaseType::TY_PTR,
                        BaseType::TY_TRAIT_EXISTENTIAL, BaseType::TY_ARRAY})) {
    auto text = owned(emitDisplayStrCall(span, value.get()));
    releaseOwnedTemporary(value.get());
    return text;
  }
  llvm::Value* c = emitInterpolationValueToCstr(span, value.get(), valueTy);
  return emitBoxedStrWithCstrField(span, c, strClass);
}

auto Codegen::emitInterpolationExprToBoxedStr(std::unique_ptr<lesma::Value>& result,
                                              llvm::SMRange span, const Expression* expr,
                                              lesma::Type* exprTy, lesma::Type* strClass)
    -> std::unique_ptr<lesma::Value> {
  exprTy = specializeInterpolatedType(exprTy);
  if (isStrBoxLesmaType(exprTy)) {
    result = expr->accept(*this);
    setDebugLoc(span);
    return std::move(result);
  }
  result = expr->accept(*this);
  std::unique_ptr<lesma::Value> v = std::move(result);
  setDebugLoc(span);
  return emitInterpolationValueToBoxedStr(span, std::move(v), exprTy, strClass);
}

auto Codegen::visit(const StringInterpolation* node) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  setDebugLoc(node->getSpan());
  std::vector<std::string> const& chunks = node->getChunks();
  std::vector<Expression*> exprs = node->getExprs();
  std::vector<Type*> const& exprTys = node->getInterpolatedExprTypes();
  if (exprTys.size() != exprs.size()) {
    throw CodegenError(node->getSpan(), "String interpolation not typechecked");
  }
  lesma::Type* strClass = node->getResolvedStrClassType();

  if (strClass != nullptr && strClass->is(BaseType::TY_CLASS)) {
    std::unique_ptr<Value> acc = emitBoxedStrLiteralText(node->getSpan(), chunks[0], strClass);
    std::string const opPlus = std::string{*OperatorUtils::getBinaryOperatorName(TokenType::PLUS)};
    for (size_t i = 0; i < exprs.size(); ++i) {
      std::unique_ptr<Value> rhs =
          emitInterpolationExprToBoxedStr(result, node->getSpan(), exprs[i], exprTys[i], strClass);
      setDebugLoc(node->getSpan());
      acc = callMethodByName(result, node->getSpan(), acc.get(), opPlus, {rhs.get()});
      std::unique_ptr<Value> tail =
          emitBoxedStrLiteralText(node->getSpan(), chunks[i + 1], strClass);
      setDebugLoc(node->getSpan());
      acc = callMethodByName(result, node->getSpan(), acc.get(), opPlus, {tail.get()});
    }
    result = std::move(acc);
    return result;
  }

  llvm::Value* acc = builder->CreateGlobalString(chunks[0]);
  for (size_t i = 0; i < exprs.size(); ++i) {
    llvm::Value* part = emitInterpolationExprToCstr(result, node->getSpan(), exprs[i], exprTys[i]);
    acc = emitCstrConcatValues(node->getSpan(), acc, part);
    llvm::Value* tailG = builder->CreateGlobalString(chunks[i + 1]);
    acc = emitCstrConcatValues(node->getSpan(), acc, tailG);
  }
  auto* ty = types.primitive(BaseType::TY_STRING, builder->getPtrTy());
  result = std::make_unique<Value>("", ty, acc);
  return result;
}
