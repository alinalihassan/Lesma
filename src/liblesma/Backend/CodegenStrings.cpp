// Codegen: string literals, concatenation and interpolation.
#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DebugLoc.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/Value.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/SourceMgr.h>

#include "Codegen.h"

#include "liblesma/AST/AST.h"
#include "liblesma/Backend/CodegenError.h"
#include "liblesma/Backend/CodegenRuntimeNames.h"
#include "liblesma/Common/OperatorUtils.h"
#include "liblesma/Symbol/Type.h"
#include "liblesma/Symbol/TypeUtils.h"
#include "liblesma/Symbol/Value.h"
#include "liblesma/Token/TokenType.h"

using namespace lesma;

auto Codegen::isStrBoxLesmaType(lesma::Type* t) -> bool {
  if (t != nullptr && t->is(BaseType::TY_PTR) && t->getElementType() != nullptr) {
    t = t->getElementType();
  }
  return t != nullptr && t->isBuiltinStringClass();
}

auto Codegen::stripPtrValue(llvm::Value* v) -> llvm::Value* {
  while (auto* castInst = llvm::dyn_cast_if_present<llvm::CastInst>(v)) {
    if (!castInst->getType()->isPointerTy()) {
      break;
    }
    v = castInst->getOperand(0);
  }
  return v;
}

auto Codegen::isOwnedMallocCstrBuffer(llvm::Value* v) -> bool {
  if (v == nullptr || llvm::isa<llvm::Constant>(v)) {
    return false;
  }
  auto* call = llvm::dyn_cast_if_present<llvm::CallBase>(stripPtrValue(v));
  llvm::Function* callee = call != nullptr ? call->getCalledFunction() : nullptr;
  return callee != nullptr && callee->getName() == llvm::StringRef(codegen::runtime::MALLOC);
}

auto Codegen::emitCstrConcatValues(llvm::Value* a, llvm::Value* b) -> llvm::Value* {
  llvm::Type* i8 = builder->getInt8Ty();
  auto strlenFn = theModule->getOrInsertFunction(
      std::string{codegen::runtime::STRLEN},
      llvm::FunctionType::get(builder->getInt64Ty(), {builder->getPtrTy()}, false));
  auto memcpyFn = theModule->getOrInsertFunction(
      std::string{codegen::runtime::MEMCPY},
      llvm::FunctionType::get(builder->getPtrTy(),
                              {builder->getPtrTy(), builder->getPtrTy(), builder->getInt64Ty()},
                              false));
  auto* lenA = builder->CreateCall(strlenFn, {a}, "ip.strcat.lenA");
  auto* lenB = builder->CreateCall(strlenFn, {b}, "ip.strcat.lenB");
  auto* total =
      builder->CreateAdd(builder->CreateAdd(lenA, lenB), builder->getInt64(1), "ip.strcat.total");
  llvm::Value* buf = emitMalloc(total, "ip.strcat.buf");
  builder->CreateCall(memcpyFn, {buf, a, lenA});
  auto* tail = builder->CreateInBoundsGEP(i8, buf, lenA, "ip.strcat.tail");
  builder->CreateCall(memcpyFn, {tail, b, lenB});
  auto* endPtr = builder->CreateInBoundsGEP(
      i8, buf, builder->CreateSub(total, builder->getInt64(1)), "ip.strcat.nul");
  builder->CreateStore(llvm::ConstantInt::get(i8, 0), endPtr);
  // The operands' buffers, when this code made them, are not used again.
  if (isOwnedMallocCstrBuffer(a)) {
    emitFree(a);
  }
  if (b != a && isOwnedMallocCstrBuffer(b)) {
    emitFree(b);
  }
  return buf;
}

auto Codegen::emitSnprintfToCstr(const char* format, llvm::Value* value, const llvm::Twine& bufName)
    -> llvm::Value* {
  llvm::Value* buf = emitMalloc(builder->getInt64(80), bufName);
  llvm::Value* fmt = builder->CreateGlobalString(format);
  auto* snprintfTy = llvm::FunctionType::get(
      builder->getInt32Ty(), {builder->getPtrTy(), builder->getInt64Ty(), builder->getPtrTy()},
      true);
  llvm::FunctionCallee snprintfFn = theModule->getOrInsertFunction("snprintf", snprintfTy);
  builder->CreateCall(snprintfFn, {buf, builder->getInt64(79), fmt, value});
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
  llvm::Value* classHandle = emitClassObjectAlloc(strClass, "ip.str.dyn");
  auto* storagePtr = builder->CreateStructGEP(getOrCreateLlvmType(strClass), classHandle,
                                              TypeUtils::classDataFieldStructIndex(strClass, 0U),
                                              "ip.str.dyn.ptr");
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

auto Codegen::specializeInterpolatedType(lesma::Type* exprTy) -> lesma::Type* {
  // `"${value}"` in generic code (`value: T`): the type this specialization binds.
  return substituteCurrentGenerics(exprTy);
}

auto Codegen::emitDisplayStrCall(llvm::SMRange span, lesma::Value* value)
    -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  return callMethodByName(result, span, value, "str", {});
}

auto Codegen::emitOptionalText(lesma::Value* optional, lesma::Type* payloadTy,
                               llvm::function_ref<llvm::Value*(std::unique_ptr<lesma::Value>)> some,
                               llvm::function_ref<llvm::Value*()> none) -> llvm::PHINode* {
  llvm::Value* isNull = emitOptionalIsNull(optional);
  llvm::Function* parent = builder->GetInsertBlock()->getParent();
  auto* someBlock = createBlock("ip.opt.some", parent);
  auto* noneBlock = createBlock("ip.opt.none", parent);
  auto* mergeBlock = createBlock("ip.opt.merge", parent);
  builder->CreateCondBr(isNull, noneBlock, someBlock);
  builder->SetInsertPoint(someBlock);
  llvm::Value* someText =
      some(materializeNarrowedUnionValue(optional, payloadTy, "ip.opt.payload"));
  llvm::BasicBlock* someIncoming = builder->GetInsertBlock();
  builder->CreateBr(mergeBlock);
  builder->SetInsertPoint(noneBlock);
  llvm::Value* noneText = none();
  llvm::BasicBlock* noneIncoming = builder->GetInsertBlock();
  builder->CreateBr(mergeBlock);
  builder->SetInsertPoint(mergeBlock);
  llvm::PHINode* phi = builder->CreatePHI(someText->getType(), 2U, "ip.opt.text");
  phi->addIncoming(someText, someIncoming);
  phi->addIncoming(noneText, noneIncoming);
  return phi;
}

auto Codegen::emitInterpolationValueToCstr(llvm::SMRange span, lesma::Value* v, lesma::Type* exprTy)
    -> llvm::Value* {
  std::unique_ptr<lesma::Value> result;
  if (isStrBoxLesmaType(exprTy)) {
    return callMethodByName(result, span, v, "cstr", {})->getLlvmValue();
  }
  if (exprTy->is(BaseType::TY_STRING)) {
    return v->getLlvmValue();
  }
  if (exprTy->is(BaseType::TY_INT)) {
    bool const isSigned = exprTy->isSigned();
    llvm::Value* i64v =
        builder->CreateIntCast(v->getLlvmValue(), builder->getInt64Ty(), isSigned, "ip.i64");
    return emitSnprintfToCstr(isSigned ? "%lld" : "%llu", i64v, "ip.int.buf");
  }
  if (exprTy->isOneOf({BaseType::TY_FLOAT, BaseType::TY_FLOAT32})) {
    llvm::Value* dbl = v->getLlvmValue();
    if (exprTy->is(BaseType::TY_FLOAT32)) {
      dbl = builder->CreateFPExt(dbl, builder->getDoubleTy(), "ip.dbl");
    }
    return emitSnprintfToCstr("%g", dbl, "ip.flt.buf");
  }
  if (exprTy->is(BaseType::TY_BOOL)) {
    llvm::Value* trueStr = builder->CreateGlobalString("true");
    llvm::Value* falseStr = builder->CreateGlobalString("false");
    return builder->CreateSelect(v->getLlvmValue(), trueStr, falseStr);
  }
  if (lesma::Type* payloadTy = getOptionalPayloadType(exprTy); payloadTy != nullptr) {
    return emitOptionalText(
        v, payloadTy,
        [&](std::unique_ptr<lesma::Value> payload) {
          return emitInterpolationValueToCstr(span, payload.get(), payloadTy);
        },
        [&] { return builder->CreateGlobalString("null"); });
  }
  if (exprTy->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM, BaseType::TY_PTR,
                       BaseType::TY_TRAIT_EXISTENTIAL, BaseType::TY_ARRAY})) {
    // Display: the C string of `value.str()`, which has to outlive it, so the box is kept.
    auto text = emitDisplayStrCall(span, v);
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
    lesma::Type* textType = nullptr;
    llvm::PHINode* phi = emitOptionalText(
        value.get(), payloadTy,
        [&](std::unique_ptr<lesma::Value> payload) {
          payload->setArcOwnedValue(false); // borrowed from the optional
          auto text =
              emitInterpolationValueToBoxedStr(span, std::move(payload), payloadTy, strClass);
          textType = text->getType();
          return text->getLlvmValue();
        },
        [&] { return emitBoxedStrLiteralText(span, "null", strClass)->getLlvmValue(); });
    releaseOwnedTemporary(value.get());
    auto out = std::make_unique<Value>("", textType, phi);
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

auto Codegen::visit(const StringInterpolation* node) -> std::unique_ptr<lesma::Value> {
  setDebugLoc(node->getSpan());
  std::vector<std::string> const& chunks = node->getChunks();
  std::vector<Expression*> const exprs = node->getExprs();
  std::vector<Type*> const& exprTys = node->getInterpolatedExprTypes();
  if (exprTys.size() != exprs.size()) {
    throw CodegenError(node->getSpan(), "String interpolation not typechecked");
  }
  lesma::Type* strClass = node->getResolvedStrClassType();
  std::unique_ptr<lesma::Value> result;
  if (strClass != nullptr && strClass->is(BaseType::TY_CLASS)) {
    std::unique_ptr<Value> acc = emitBoxedStrLiteralText(node->getSpan(), chunks[0], strClass);
    std::string const opPlus = std::string{*OperatorUtils::getBinaryOperatorName(TokenType::PLUS)};
    for (size_t i = 0; i < exprs.size(); ++i) {
      lesma::Type* exprTy = specializeInterpolatedType(exprTys[i]);
      std::unique_ptr<Value> rhs = exprs[i]->accept(*this);
      setDebugLoc(node->getSpan());
      if (!isStrBoxLesmaType(exprTy)) {
        rhs = emitInterpolationValueToBoxedStr(node->getSpan(), std::move(rhs), exprTy, strClass);
      }
      setDebugLoc(node->getSpan());
      acc = callMethodByName(result, node->getSpan(), acc.get(), opPlus, {rhs.get()});
      std::unique_ptr<Value> tail =
          emitBoxedStrLiteralText(node->getSpan(), chunks[i + 1], strClass);
      setDebugLoc(node->getSpan());
      acc = callMethodByName(result, node->getSpan(), acc.get(), opPlus, {tail.get()});
    }
    return acc;
  }

  llvm::Value* acc = builder->CreateGlobalString(chunks[0]);
  for (size_t i = 0; i < exprs.size(); ++i) {
    lesma::Type* exprTy = specializeInterpolatedType(exprTys[i]);
    std::unique_ptr<lesma::Value> value = exprs[i]->accept(*this);
    setDebugLoc(node->getSpan());
    acc = emitCstrConcatValues(acc,
                               emitInterpolationValueToCstr(node->getSpan(), value.get(), exprTy));
    acc = emitCstrConcatValues(acc, builder->CreateGlobalString(chunks[i + 1]));
  }
  return std::make_unique<Value>("", types.primitive(BaseType::TY_STRING, builder->getPtrTy()),
                                 acc);
}