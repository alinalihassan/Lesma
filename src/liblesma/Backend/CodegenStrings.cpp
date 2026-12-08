// Codegen: string literals, concatenation and interpolation.
#include <cstddef>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <llvm/ADT/STLExtras.h>
#include <llvm/ADT/SmallPtrSet.h>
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
#include "liblesma/Common/Stdlib.h"
#include "liblesma/Backend/CodegenError.h"
#include "liblesma/Backend/CodegenRuntimeNames.h"
#include "liblesma/Common/OperatorUtils.h"
#include "liblesma/Symbol/Type.h"
#include "liblesma/Symbol/TypeUtils.h"
#include "liblesma/Symbol/Value.h"
#include "liblesma/Token/TokenType.h"

using namespace lesma;

auto Codegen::isStrBoxLesmaType(lesma::Type* t) -> bool {
  t = pointeeOrSelf(t);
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

auto Codegen::emitFloatTextToCstr(llvm::Value* value, const llvm::Twine& bufName) -> llvm::Value* {
  bool const single = value->getType()->isFloatTy();
  if (single) {
    value = builder->CreateFPExt(value, builder->getDoubleTy(), "flt.wide"); // exact
  }
  llvm::Value* buf = emitMalloc(builder->getInt64(FLOAT_TEXT_BUFFER_SIZE), bufName);
  builder->CreateCall(getOrCreateFloatTextFunction(single), {buf, value});
  return buf;
}

auto Codegen::getOrCreateFloatTextFunction(bool single) -> llvm::Function* {
  llvm::StringRef const name = single ? "__lesma_float32_text" : "__lesma_float_text";
  if (llvm::Function* existing = theModule->getFunction(name)) {
    return existing;
  }
  llvm::Type* i8 = builder->getInt8Ty();
  llvm::Type* i32 = builder->getInt32Ty();
  llvm::Type* i64 = builder->getInt64Ty();
  llvm::Type* ptr = builder->getPtrTy();
  llvm::Type* dbl = builder->getDoubleTy();
  // Defined once, by the prelude's module, whose object ships with the compiler: a program that
  // prints a float only calls it (optimizing and compiling its loops took longer than the rest of
  // a small program). Never inlined: the call is cheap next to the snprintf/strtod calls it makes.
  auto* fn =
      llvm::Function::Create(llvm::FunctionType::get(builder->getVoidTy(), {ptr, dbl}, false),
                             llvm::GlobalValue::ExternalLinkage, name, *theModule);
  fn->setVisibility(llvm::GlobalValue::HiddenVisibility);
  fn->addFnAttr(llvm::Attribute::NoInline);
  if (!Stdlib::isPrelude(filename) || declarationsOnly) {
    return fn;
  }
  // The digits are found with the C library, whose printf rounds correctly and whose strtod reads
  // back the nearest double: the shortest digit count whose rounding reads back as x is the
  // shortest round-trip text. Below 15 digits the rounding is the only candidate that can; at 16 a
  // power of two (whose neighbour below is closer) may read back only through the other
  // neighbour; 17 digits always do. Subnormals, being less precise, can need fewer than 15. A
  // `float32` is the same search with its own counts (6, 8 and 9) and read back with strtof.
  unsigned const exactDigits = single ? 6U : 15U;
  unsigned const nudgeDigits = single ? 8U : 16U;
  double const smallestNormal =
      single ? std::numeric_limits<float>::min() : std::numeric_limits<double>::min();
  return emitHelperBody(fn, /*clearDebugLoc=*/true, [&]() -> void {
    llvm::Value* out = fn->getArg(0);
    llvm::Value* x = fn->getArg(1);
    if (!targetIsWasm()) {
      // The runtime finds the digits with Dragonbox instead of this search (a snprintf and a
      // strtod per digit count tried): the same text, about ten times sooner.
      builder->CreateCall(runtimeFunction(single ? "__lesma_rt_float32_text"
                                                 : "__lesma_rt_float_text",
                                          builder->getVoidTy(), {ptr, dbl}),
                          {out, x});
      builder->CreateRetVoid();
      return;
    }
    auto* snprintfTy = llvm::FunctionType::get(i32, {ptr, i64, ptr}, true);
    llvm::FunctionCallee snprintfFn = theModule->getOrInsertFunction("snprintf", snprintfTy);
    llvm::Type* readType = single ? builder->getFloatTy() : dbl;
    llvm::FunctionCallee strtodFn = theModule->getOrInsertFunction(
        single ? "strtof" : "strtod", llvm::FunctionType::get(readType, {ptr, ptr}, false));
    auto* nullPtr = llvm::ConstantPointerNull::get(builder->getPtrTy());
    auto byteAt = [&](llvm::Value* base, llvm::Value* index) -> llvm::Value* {
      return builder->CreateInBoundsGEP(i8, base, index);
    };
    auto readBack = [&](llvm::Value* text) -> llvm::Value* {
      llvm::Value* back = builder->CreateCall(strtodFn, {text, nullPtr}, "flt.back");
      return single ? builder->CreateFPExt(back, dbl, "flt.back.wide") : back;
    };
    auto* special = createBlock("special", fn);
    auto* search = createBlock("search", fn);
    auto* attempt = createBlock("attempt", fn);
    auto* neighbour = createBlock("neighbour", fn);
    auto* nudge = createBlock("nudge", fn);
    auto* nudgeUp = createBlock("nudge.up", fn);
    auto* nudgeDown = createBlock("nudge.down", fn);
    auto* nudgeNext = createBlock("nudge.next", fn);
    auto* nudgeDone = createBlock("nudge.done", fn);
    auto* nudgeCheck = createBlock("nudge.check", fn);
    auto* nextDigits = createBlock("next.digits", fn);
    auto* found = createBlock("found", fn);

    // nan, inf, -inf, 0 and -0 as printf writes them.
    llvm::Value* magnitude =
        builder->CreateUnaryIntrinsic(llvm::Intrinsic::fabs, x, nullptr, "mag");
    llvm::Value* finite =
        builder->CreateFCmpOLT(magnitude, llvm::ConstantFP::getInfinity(dbl), "finite");
    llvm::Value* zero = builder->CreateFCmpOEQ(x, llvm::ConstantFP::get(dbl, 0.0), "zero");
    builder->CreateCondBr(builder->CreateOr(builder->CreateNot(finite), zero), special, search);
    builder->SetInsertPoint(special);
    builder->CreateCall(snprintfFn, {out, builder->getInt64(FLOAT_TEXT_BUFFER_SIZE),
                                     builder->CreateGlobalString("%g"), x});
    builder->CreateRetVoid();

    // digits: "[-]d.ddd…e±XX" with `p` significant digits ('#' keeps the '.' when p is 1).
    builder->SetInsertPoint(search);
    llvm::AllocaInst* digits =
        createAllocaInEntry(fn, llvm::ArrayType::get(i8, FLOAT_TEXT_BUFFER_SIZE), "digits");
    llvm::AllocaInst* cursor = createAllocaInEntry(fn, i64, "cursor");
    llvm::Value* subnormal =
        builder->CreateFCmpOLT(magnitude, llvm::ConstantFP::get(dbl, smallestNormal), "subnormal");
    llvm::Value* firstCount = builder->CreateSelect(subnormal, builder->getInt32(1),
                                                    builder->getInt32(exactDigits), "p.first");
    builder->CreateBr(attempt);

    builder->SetInsertPoint(attempt);
    auto* count = builder->CreatePHI(i32, 2, "p");
    count->addIncoming(firstCount, search);
    builder->CreateCall(snprintfFn, {digits, builder->getInt64(FLOAT_TEXT_BUFFER_SIZE),
                                     builder->CreateGlobalString("%#.*e"),
                                     builder->CreateSub(count, builder->getInt32(1)), x});
    llvm::Value* rounded = readBack(digits);
    builder->CreateCondBr(builder->CreateFCmpOEQ(rounded, x), found, neighbour);

    builder->SetInsertPoint(neighbour);
    llvm::Value* negative =
        builder->CreateICmpEQ(builder->CreateLoad(i8, digits), builder->getInt8('-'), "negative");
    llvm::Value* signWidth = builder->CreateZExt(negative, i64, "sign.width");
    llvm::Value* countWide = builder->CreateZExt(count, i64, "p.wide");
    builder->CreateCondBr(builder->CreateICmpEQ(count, builder->getInt32(nudgeDigits)), nudge,
                          nextDigits);

    // The other neighbour: the last digit one step away from the rounding, towards x.
    builder->SetInsertPoint(nudge);
    llvm::Value* towardsLarger = builder->CreateFCmpOLT(
        builder->CreateUnaryIntrinsic(llvm::Intrinsic::fabs, rounded), magnitude, "larger");
    // The last digit is at sign + p (the first digit, then '.', then p - 1 digits).
    builder->CreateStore(builder->CreateAdd(signWidth, countWide), cursor);
    builder->CreateBr(nudgeUp);
    builder->SetInsertPoint(nudgeUp);
    llvm::Value* position = builder->CreateLoad(i64, cursor, "pos");
    llvm::Value* slot = byteAt(digits, position);
    llvm::Value* digit = builder->CreateLoad(i8, slot, "digit");
    llvm::Value* wraps =
        builder->CreateSelect(towardsLarger, builder->CreateICmpEQ(digit, builder->getInt8('9')),
                              builder->CreateICmpEQ(digit, builder->getInt8('0')), "wraps");
    builder->CreateCondBr(wraps, nudgeNext, nudgeDown);
    // No carry: this digit takes the step.
    builder->SetInsertPoint(nudgeDown);
    builder->CreateStore(builder->CreateSelect(towardsLarger,
                                               builder->CreateAdd(digit, builder->getInt8(1)),
                                               builder->CreateSub(digit, builder->getInt8(1))),
                         slot);
    builder->CreateBr(nudgeDone);
    // Carry or borrow: this digit wraps, the one before it steps (skipping the '.').
    builder->SetInsertPoint(nudgeNext);
    builder->CreateStore(
        builder->CreateSelect(towardsLarger, builder->getInt8('0'), builder->getInt8('9')), slot);
    llvm::Value* previous = builder->CreateSelect(
        builder->CreateICmpEQ(position, builder->CreateAdd(signWidth, builder->getInt64(2))),
        signWidth, builder->CreateSub(position, builder->getInt64(1)), "prev");
    builder->CreateStore(previous, cursor);
    // Past the first digit the exponent would change: a power of two is never that close to a
    // power of ten, so 17 digits are right there.
    builder->CreateCondBr(builder->CreateICmpEQ(position, signWidth), nextDigits, nudgeUp);
    builder->SetInsertPoint(nudgeDone);
    builder->CreateCondBr(builder->CreateICmpEQ(builder->CreateLoad(i8, byteAt(digits, signWidth)),
                                                builder->getInt8('0')),
                          nextDigits, nudgeCheck);
    builder->SetInsertPoint(nudgeCheck);
    builder->CreateCondBr(builder->CreateFCmpOEQ(readBack(digits), x), found, nextDigits);

    builder->SetInsertPoint(nextDigits);
    count->addIncoming(builder->CreateAdd(count, builder->getInt32(1)), nextDigits);
    builder->CreateBr(attempt);

    // Lay the digits out: [-]d.ddde±XX below 1e-4 and from 1e16 on, else fixed-point.
    builder->SetInsertPoint(found);
    llvm::Value* sign = builder->CreateZExt(
        builder->CreateICmpEQ(builder->CreateLoad(i8, digits), builder->getInt8('-')), i64, "sign");
    llvm::Value* digitCount = builder->CreateZExt(count, i64, "count");
    auto digitAt = [&](llvm::Value* index) -> llvm::Value* {
      llvm::Value* skipsPoint =
          builder->CreateZExt(builder->CreateICmpNE(index, builder->getInt64(0)), i64);
      return builder->CreateLoad(
          i8, byteAt(digits, builder->CreateAdd(builder->CreateAdd(sign, index), skipsPoint)));
    };
    auto loop = [&](llvm::Value* start, llvm::Value* end, const char* name,
                    llvm::function_ref<void(llvm::Value*)> body) -> void {
      llvm::BasicBlock* before = builder->GetInsertBlock();
      auto* head = createBlock(std::string(name) + ".head", fn);
      auto* step = createBlock(std::string(name) + ".body", fn);
      auto* done = createBlock(std::string(name) + ".done", fn);
      builder->CreateBr(head);
      builder->SetInsertPoint(head);
      auto* index = builder->CreatePHI(i64, 2, name);
      index->addIncoming(start, before);
      builder->CreateCondBr(builder->CreateICmpSLT(index, end), step, done);
      builder->SetInsertPoint(step);
      body(index);
      index->addIncoming(builder->CreateAdd(index, builder->getInt64(1)),
                         builder->GetInsertBlock());
      builder->CreateBr(head);
      builder->SetInsertPoint(done);
    };
    // The exponent after "e": a sign, then digits up to the NUL.
    llvm::Value* exponentSign =
        builder->CreateAdd(sign, builder->CreateAdd(digitCount, builder->getInt64(2)), "exp.at");
    llvm::Value* exponentNegative =
        builder->CreateICmpEQ(builder->CreateLoad(i8, byteAt(digits, exponentSign)),
                              builder->getInt8('-'), "exp.negative");
    llvm::Value* firstExponentDigit = builder->CreateAdd(exponentSign, builder->getInt64(1));
    llvm::BasicBlock* exponentEntry = builder->GetInsertBlock();
    auto* exponentHead = createBlock("exp.head", fn);
    auto* exponentDigit = createBlock("exp.digit", fn);
    auto* exponentDone = createBlock("exp.done", fn);
    builder->CreateBr(exponentHead);
    builder->SetInsertPoint(exponentHead);
    auto* exponentIndex = builder->CreatePHI(i64, 2, "exp.index");
    auto* exponentValue = builder->CreatePHI(i64, 2, "exp.value");
    exponentIndex->addIncoming(firstExponentDigit, exponentEntry);
    exponentValue->addIncoming(builder->getInt64(0), exponentEntry);
    llvm::Value* exponentChar = builder->CreateLoad(i8, byteAt(digits, exponentIndex));
    builder->CreateCondBr(builder->CreateICmpEQ(exponentChar, builder->getInt8(0)), exponentDone,
                          exponentDigit);
    builder->SetInsertPoint(exponentDigit);
    exponentIndex->addIncoming(builder->CreateAdd(exponentIndex, builder->getInt64(1)),
                               exponentDigit);
    exponentValue->addIncoming(
        builder->CreateAdd(
            builder->CreateMul(exponentValue, builder->getInt64(10)),
            builder->CreateSub(builder->CreateZExt(exponentChar, i64), builder->getInt64('0'))),
        exponentDigit);
    builder->CreateBr(exponentHead);
    builder->SetInsertPoint(exponentDone);
    llvm::Value* exponent = builder->CreateSelect(
        exponentNegative, builder->CreateNeg(exponentValue), exponentValue, "exp");
    // Trailing zeros are not significant.
    llvm::AllocaInst* significantSlot = createAllocaInEntry(fn, i64, "significant.slot");
    builder->CreateStore(digitCount, significantSlot);
    {
      auto* head = createBlock("trim.head", fn);
      auto* body = createBlock("trim.body", fn);
      auto* done = createBlock("trim.done", fn);
      builder->CreateBr(head);
      builder->SetInsertPoint(head);
      llvm::Value* significant = builder->CreateLoad(i64, significantSlot);
      llvm::Value* last = builder->CreateSub(significant, builder->getInt64(1));
      builder->CreateCondBr(builder->CreateICmpUGT(significant, builder->getInt64(1)), body, done);
      builder->SetInsertPoint(body);
      auto* trimmed = createBlock("trim.drop", fn);
      builder->CreateCondBr(builder->CreateICmpEQ(digitAt(last), builder->getInt8('0')), trimmed,
                            done);
      builder->SetInsertPoint(trimmed);
      builder->CreateStore(last, significantSlot);
      builder->CreateBr(head);
      builder->SetInsertPoint(done);
    }
    llvm::Value* significant = builder->CreateLoad(i64, significantSlot, "significant");

    llvm::AllocaInst* written = createAllocaInEntry(fn, i64, "written");
    builder->CreateStore(builder->getInt64(0), written);
    auto put = [&](llvm::Value* byte) -> void {
      llvm::Value* at = builder->CreateLoad(i64, written);
      builder->CreateStore(byte, byteAt(out, at));
      builder->CreateStore(builder->CreateAdd(at, builder->getInt64(1)), written);
    };
    auto putDigits = [&](llvm::Value* start, llvm::Value* end) -> void {
      loop(start, end, "copy", [&](llvm::Value* index) -> void { put(digitAt(index)); });
    };
    auto* signed_ = createBlock("sign.put", fn);
    auto* layout = createBlock("layout", fn);
    builder->CreateCondBr(builder->CreateICmpNE(sign, builder->getInt64(0)), signed_, layout);
    builder->SetInsertPoint(signed_);
    put(builder->getInt8('-'));
    builder->CreateBr(layout);

    builder->SetInsertPoint(layout);
    auto* scientific = createBlock("scientific", fn);
    auto* fixed = createBlock("fixed", fn);
    auto* small = createBlock("fixed.small", fn);
    auto* large = createBlock("fixed.large", fn);
    auto* terminate = createBlock("terminate", fn);
    llvm::Value* useExponent =
        builder->CreateOr(builder->CreateICmpSLT(exponent, builder->getInt64(-4)),
                          builder->CreateICmpSGE(exponent, builder->getInt64(16)), "use.exp");
    builder->CreateCondBr(useExponent, scientific, fixed);

    // d[.ddd]e±XX, the exponent as printf's %e writes it.
    builder->SetInsertPoint(scientific);
    put(digitAt(builder->getInt64(0)));
    auto* fraction = createBlock("scientific.fraction", fn);
    auto* exponentPart = createBlock("scientific.exp", fn);
    builder->CreateCondBr(builder->CreateICmpUGT(significant, builder->getInt64(1)), fraction,
                          exponentPart);
    builder->SetInsertPoint(fraction);
    put(builder->getInt8('.'));
    putDigits(builder->getInt64(1), significant);
    builder->CreateBr(exponentPart);
    builder->SetInsertPoint(exponentPart);
    llvm::Value* at = builder->CreateLoad(i64, written);
    builder->CreateCall(
        snprintfFn,
        {byteAt(out, at), builder->CreateSub(builder->getInt64(FLOAT_TEXT_BUFFER_SIZE), at),
         builder->CreateGlobalString("e%+03d"), builder->CreateTrunc(exponent, i32)});
    builder->CreateRetVoid();

    builder->SetInsertPoint(fixed);
    builder->CreateCondBr(builder->CreateICmpSLT(exponent, builder->getInt64(0)), small, large);
    // 0.000ddd
    builder->SetInsertPoint(small);
    put(builder->getInt8('0'));
    put(builder->getInt8('.'));
    loop(builder->getInt64(0),
         builder->CreateSub(builder->CreateNeg(exponent), builder->getInt64(1)), "zeros",
         [&](llvm::Value*) -> void { put(builder->getInt8('0')); });
    putDigits(builder->getInt64(0), significant);
    builder->CreateBr(terminate);
    // ddd[000][.ddd]
    builder->SetInsertPoint(large);
    llvm::Value* integerDigits = builder->CreateAdd(exponent, builder->getInt64(1), "int.digits");
    loop(builder->getInt64(0), integerDigits, "int", [&](llvm::Value* index) -> void {
      put(builder->CreateSelect(builder->CreateICmpSLT(index, significant), digitAt(index),
                                builder->getInt8('0')));
    });
    auto* largeFraction = createBlock("fixed.fraction", fn);
    builder->CreateCondBr(builder->CreateICmpSGT(significant, integerDigits), largeFraction,
                          terminate);
    builder->SetInsertPoint(largeFraction);
    put(builder->getInt8('.'));
    putDigits(integerDigits, significant);
    builder->CreateBr(terminate);

    builder->SetInsertPoint(terminate);
    put(builder->getInt8(0));
    builder->CreateRetVoid();
  });
}

auto Codegen::emitBoxedStrLiteralText(llvm::SMRange span, const std::string& text,
                                      lesma::Type* strClass) -> std::unique_ptr<lesma::Value> {
  // The literal's length is known here: it may hold 0 bytes (`"a\0b"`).
  llvm::Value* boxed =
      builder->CreateCall(getOrCreateStrLiteralFunction(span, strClass),
                          {builder->CreateGlobalString(text), builder->getInt64(text.size())});
  auto out = std::make_unique<Value>("", strClass, boxed);
  out->setArcOwnedValue(true);
  return out;
}

auto Codegen::emitSourceLocationText(llvm::SMRange span) -> std::unique_ptr<lesma::Value> {
  lesma::Type* strClass = resolveBuiltinStrClass();
  if (strClass == nullptr) {
    throw CodegenError(span, "__caller_location needs the prelude's str");
  }
  std::string text = "<unknown>";
  unsigned const bufferId =
      span.Start.isValid() ? sourceManager->FindBufferContainingLoc(span.Start) : 0U;
  if (bufferId != 0U) {
    auto const [line, column] = sourceManager->getLineAndColumn(span.Start, bufferId);
    text = fmt::format("{}:{}:{}",
                       sourceManager->getMemoryBuffer(bufferId)->getBufferIdentifier().str(), line,
                       column);
  }
  return emitBoxedStrLiteralText(span, text, strClass);
}

auto Codegen::typeHasText(lesma::Type* type) -> bool {
  llvm::SmallPtrSet<lesma::Type*, 8> visiting;
  auto hasText = [&](auto&& self, lesma::Type* t) -> bool {
    t = pointeeOrSelf(t);
    if (t == nullptr) {
      return false;
    }
    if (t->isOneOf({BaseType::TY_INT, BaseType::TY_FLOAT, BaseType::TY_FLOAT32, BaseType::TY_BOOL,
                    BaseType::TY_STRING}) ||
        t->isBuiltinStringClass()) {
      return true;
    }
    if (!visiting.insert(t).second) {
      return true; // a recursive type: written as far as its parts are
    }
    auto all = [&](const std::vector<lesma::Type*>& parts) {
      return llvm::all_of(parts, [&](lesma::Type* part) { return self(self, part); });
    };
    bool result = false;
    if (t->is(BaseType::TY_UNION)) {
      result = llvm::all_of(t->getUnionMembers(), [&](lesma::Type* member) {
        return member != nullptr && (member->is(BaseType::TY_NULL) || self(self, member));
      });
    } else if (t->is(BaseType::TY_TUPLE)) {
      result = llvm::all_of(t->getFields(), [&](Field* field) { return self(self, field->type); });
    } else if (t->is(BaseType::TY_ARRAY)) {
      result = self(self, t->getElementType());
    } else if (t->is(BaseType::TY_ENUM) && !classDeclaresOperator(t, "str")) {
      result = llvm::all_of(t->getEnumVariants(),
                            [&](EnumVariant* variant) { return all(variant->payloadTypes); });
    } else if (t->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM})) {
      // Its `str()`; a specialization's (`list<T>.str()`) writes its type arguments.
      result = classDeclaresOperator(t, "str") && all(t->getSpecializationArgs());
    }
    visiting.erase(t);
    return result;
  };
  return hasText(hasText, type);
}

auto Codegen::emitDescribedText(llvm::SMRange span, std::unique_ptr<lesma::Value> value)
    -> std::unique_ptr<lesma::Value> {
  lesma::Type* strClass = resolveBuiltinStrClass();
  if (strClass == nullptr) {
    throw CodegenError(span, "__describe needs the prelude's str");
  }
  lesma::Type* type = value->getType();
  if (typeHasText(type)) {
    return emitInterpolationValueToBoxedStr(span, std::move(value), type, strClass,
                                            /*quoteStrings=*/true);
  }
  lesma::Type* named = pointeeOrSelf(type);
  return emitBoxedStrLiteralText(span, "<" + (named != nullptr ? named->toString() : "?") + ">",
                                 strClass);
}

auto Codegen::getOrCreateStrLiteralFunction(llvm::SMRange span, lesma::Type* strClass)
    -> llvm::Function* {
  if (llvm::Function* existing = theModule->getFunction(codegen::runtime::STR_LITERAL)) {
    return existing;
  }
  // Private to the module, as the live-object count `--arc-debug` keeps is.
  auto* fn = llvm::Function::Create(
      llvm::FunctionType::get(builder->getPtrTy(), {builder->getPtrTy(), builder->getInt64Ty()},
                              false),
      llvm::GlobalValue::InternalLinkage, codegen::runtime::STR_LITERAL, *theModule);
  // Inlined, it would be the same ~16 instructions per literal again for an optimized build.
  fn->addFnAttr(llvm::Attribute::NoInline);
  return emitHelperBody(fn, /*clearDebugLoc=*/true, [&]() -> void {
    builder->CreateRet(
        emitBoxedStrWithCstrField(span, fn->getArg(0), strClass, fn->getArg(1))->getLlvmValue());
  });
}

auto Codegen::emitBoxedStrWithCstrField(llvm::SMRange span, llvm::Value* nulTerminatedPtr,
                                        lesma::Type* strClass, llvm::Value* knownLength)
    -> std::unique_ptr<lesma::Value> {
  if (strClass == nullptr || !strClass->is(BaseType::TY_CLASS)) {
    throw CodegenError(span, "Invalid str class for string interpolation");
  }
  // The prelude's `str`: its bytes (followed by a 0 byte), then their count.
  auto fields = strClass->getFields();
  if (fields.size() < 2U || fields[0]->type == nullptr ||
      !fields[0]->type->is(BaseType::TY_STRING) || fields[1]->type == nullptr ||
      !fields[1]->type->is(BaseType::TY_INT)) {
    throw CodegenError(span, "String interpolation: invalid stdlib str class");
  }
  llvm::Value* length = knownLength;
  if (length == nullptr) {
    length = builder->CreateCall(
        runtimeFunction(codegen::runtime::STRLEN, builder->getInt64Ty(), {builder->getPtrTy()}),
        {nulTerminatedPtr}, "ip.str.len");
  }
  if (!isOwnedMallocCstrBuffer(nulTerminatedPtr) && !targetIsWasm()) {
    llvm::Value* destroyArg = getRuntimeStrDestroyArg(strClass);
    auto rtNew = runtimeFunction("__lesma_rt_str_new", builder->getPtrTy(),
                                 {builder->getPtrTy(), builder->getInt64Ty(), builder->getPtrTy()});
    if (auto* fn = llvm::dyn_cast<llvm::Function>(rtNew.getCallee());
        fn != nullptr && !fn->hasFnAttribute(llvm::Attribute::NoUnwind)) {
      fn->addFnAttr(llvm::Attribute::NoUnwind);
      fn->addFnAttr(llvm::Attribute::WillReturn);
      fn->addRetAttr(llvm::Attribute::NoAlias);
      fn->setMemoryEffects(llvm::MemoryEffects::argMemOnly(llvm::ModRefInfo::Ref) |
                           llvm::MemoryEffects::inaccessibleMemOnly(llvm::ModRefInfo::ModRef));
    }
    llvm::Value* boxed =
        builder->CreateCall(rtNew, {nulTerminatedPtr, length, destroyArg}, "ip.str.inline");
    emitArcDebugDelta(1, boxed, "[arc] alloc");
    auto out = std::make_unique<Value>("", strClass, boxed);
    out->setArcOwnedValue(true);
    return out;
  }
  llvm::Value* ownedCstr = nulTerminatedPtr;
  if (!isOwnedMallocCstrBuffer(nulTerminatedPtr)) {
    // The bytes and the 0 after them.
    llvm::Value* size = builder->CreateAdd(length, builder->getInt64(1), "ip.str.size");
    ownedCstr = emitMalloc(size, "ip.str.copy");
    builder->CreateCall(memcpyFunction(), {ownedCstr, nulTerminatedPtr, size});
  }
  llvm::Value* classHandle = emitClassObjectAlloc(strClass, "ip.str.dyn");
  auto* classTy = getOrCreateLlvmType(strClass);
  builder->CreateStore(ownedCstr,
                       builder->CreateStructGEP(classTy, classHandle,
                                                TypeUtils::classDataFieldStructIndex(strClass, 0U),
                                                "ip.str.dyn.ptr"));
  builder->CreateStore(length,
                       builder->CreateStructGEP(classTy, classHandle,
                                                TypeUtils::classDataFieldStructIndex(strClass, 1U),
                                                "ip.str.dyn.len"));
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
  if (hasStructuralText(value->getType())) {
    return emitStructuralText(span, value, pointeeOrSelf(value->getType()));
  }
  return callMethodByName(result, span, value, "str", {});
}

auto Codegen::hasStructuralText(lesma::Type* type) -> bool {
  type = pointeeOrSelf(type);
  if (type == nullptr) {
    return false;
  }
  // An enum with a `str()` of its own is written with it.
  return type->isOneOf({BaseType::TY_TUPLE, BaseType::TY_UNION}) ||
         (type->is(BaseType::TY_ENUM) && !classDeclaresOperator(type, "str"));
}

auto Codegen::emitTextConcat(llvm::SMRange span, std::unique_ptr<lesma::Value> text,
                             std::unique_ptr<lesma::Value> tail) -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  std::string const opPlus = std::string{*OperatorUtils::getBinaryOperatorName(TokenType::PLUS)};
  return callMethodByName(result, span, text.get(), opPlus, {tail.get()});
}

auto Codegen::emitParenthesizedText(llvm::SMRange span, const std::string& name,
                                    const std::vector<lesma::Type*>& partTypes,
                                    const std::vector<llvm::Value*>& parts, lesma::Type* strClass)
    -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> text = emitBoxedStrLiteralText(span, name + "(", strClass);
  for (size_t i = 0; i < parts.size(); ++i) {
    if (i > 0) {
      text = emitTextConcat(span, std::move(text), emitBoxedStrLiteralText(span, ", ", strClass));
    }
    lesma::Type* partType = partTypes[i];
    getOrCreateLlvmType(partType);
    // Borrowed from the value being written.
    auto part = std::make_unique<Value>("", classAsPointerType(partType), parts[i]);
    text = emitTextConcat(span, std::move(text),
                          emitInterpolationValueToBoxedStr(span, std::move(part), partType,
                                                           strClass, /*quoteStrings=*/true));
  }
  // `(1,)` is how a one-element tuple is written; an enum's single payload is `Some(1)`.
  std::string const close = name.empty() && parts.size() == 1U ? ",)" : ")";
  return emitTextConcat(span, std::move(text), emitBoxedStrLiteralText(span, close, strClass));
}

auto Codegen::emitUnionText(llvm::SMRange span, llvm::Value* aggregate, lesma::Type* unionTy,
                            lesma::Type* strClass, bool quoteStrings)
    -> std::unique_ptr<lesma::Value> {
  // The text of the member the union holds, as that member alone is written (`null` for null).
  llvm::Function* parentFn = builder->GetInsertBlock()->getParent();
  llvm::AllocaInst* slot =
      createAllocaInEntry(parentFn, getOrCreateLlvmType(unionTy), "text.union");
  builder->CreateStore(aggregate, slot);
  llvm::Value* tag = emitTagLoad(unionTy, slot, "text.union.tag");
  const auto& members = unionTy->getUnionMembers();
  llvm::BasicBlock* invalidBlock = createBlock("text.union.invalid", parentFn);
  llvm::BasicBlock* mergeBlock = createBlock("text.union.done", parentFn);
  auto* dispatch = builder->CreateSwitch(tag, invalidBlock, static_cast<unsigned>(members.size()));
  std::vector<std::pair<llvm::Value*, llvm::BasicBlock*>> incomings;
  for (unsigned index = 0; index < members.size(); ++index) {
    lesma::Type* memberTy = substituteCurrentGenerics(members[index]);
    llvm::BasicBlock* memberBlock = createBlock("text.union.member", parentFn);
    dispatch->addCase(llvm::cast<llvm::ConstantInt>(llvm::ConstantInt::get(tag->getType(), index)),
                      memberBlock);
    builder->SetInsertPoint(memberBlock);
    std::unique_ptr<lesma::Value> text;
    if (memberTy->is(BaseType::TY_NULL)) {
      text = emitBoxedStrLiteralText(span, "null", strClass);
    } else {
      getOrCreateLlvmType(memberTy);
      // Borrowed from the union.
      auto member =
          std::make_unique<Value>("", classAsPointerType(memberTy),
                                  emitUnionPayloadLoadFromSlot(slot, unionTy, members[index]));
      text = emitInterpolationValueToBoxedStr(span, std::move(member), memberTy, strClass,
                                              quoteStrings);
    }
    incomings.emplace_back(text->getLlvmValue(), builder->GetInsertBlock());
    builder->CreateBr(mergeBlock);
  }
  builder->SetInsertPoint(invalidBlock);
  builder->CreateUnreachable();
  builder->SetInsertPoint(mergeBlock);
  llvm::PHINode* phi = builder->CreatePHI(builder->getPtrTy(),
                                          static_cast<unsigned>(incomings.size()), "text.union");
  for (const auto& [text, block] : incomings) {
    phi->addIncoming(text, block);
  }
  auto out = std::make_unique<Value>("", strClass, phi);
  out->setArcOwnedValue(true);
  return out;
}

auto Codegen::emitStructuralText(llvm::SMRange span, lesma::Value* value, lesma::Type* type)
    -> std::unique_ptr<lesma::Value> {
  std::unique_ptr<lesma::Value> result;
  lesma::Type* strClass = resolveBuiltinStrClass();
  if (strClass == nullptr) {
    throw CodegenError(span, "No str class to write {} with", type->toString());
  }
  llvm::Type* llvmType = getOrCreateLlvmType(type);
  llvm::Value* aggregate = value->getLlvmValue();
  if (aggregate->getType()->isPointerTy()) {
    aggregate = builder->CreateLoad(llvmType, aggregate, "text.value");
  }
  if (type->is(BaseType::TY_TUPLE)) {
    std::vector<lesma::Type*> partTypes;
    std::vector<llvm::Value*> parts;
    std::vector<Field*> const fields = type->getFields();
    for (unsigned i = 0; i < fields.size(); ++i) {
      partTypes.push_back(substituteCurrentGenerics(fields[i]->type));
      parts.push_back(builder->CreateExtractValue(aggregate, {i}, "text.part"));
    }
    return emitParenthesizedText(span, "", partTypes, parts, strClass);
  }
  if (type->is(BaseType::TY_UNION)) {
    return emitUnionText(span, aggregate, type, strClass, /*quoteStrings=*/false);
  }

  // An enum: the variant's name (`Red`), with its payloads in parentheses (`Circle(1.5)`), as
  // Rust's `{:?}` and Swift write them.
  auto substitute = [this, type, &result](lesma::Type* payloadType) -> lesma::Type* {
    if (!currentGenericTypes.empty()) {
      return substituteTypeForSpecializationEnv(payloadType, currentGenericTypes);
    }
    if (const auto* env = specializedNominalEnvFor(result, type); env != nullptr) {
      return substituteTypeForSpecializationEnv(payloadType, *env);
    }
    return payloadType;
  };
  llvm::Function* parentFn = builder->GetInsertBlock()->getParent();
  llvm::AllocaInst* slot = createAllocaInEntry(parentFn, llvmType, "text.enum");
  builder->CreateStore(aggregate, slot);
  llvm::Value* tag = emitTagLoad(type, slot, "text.tag");
  auto variants = type->getEnumVariants();
  llvm::BasicBlock* invalidBlock = createBlock("text.enum.invalid", parentFn);
  llvm::BasicBlock* mergeBlock = createBlock("text.enum.done", parentFn);
  auto* dispatch = builder->CreateSwitch(tag, invalidBlock, static_cast<unsigned>(variants.size()));
  std::vector<std::pair<llvm::Value*, llvm::BasicBlock*>> incomings;
  for (unsigned index = 0; index < variants.size(); ++index) {
    const EnumVariant* variant = variants[index];
    llvm::BasicBlock* variantBlock = createBlock("text.enum." + variant->name, parentFn);
    dispatch->addCase(llvm::cast<llvm::ConstantInt>(llvm::ConstantInt::get(tag->getType(), index)),
                      variantBlock);
    builder->SetInsertPoint(variantBlock);
    std::unique_ptr<lesma::Value> text;
    if (variant->payloadTypes.empty()) {
      text = emitBoxedStrLiteralText(span, variant->name, strClass);
    } else {
      llvm::Value* payload = emitEnumPayloadLoadFromSlot(slot, type, index);
      std::vector<lesma::Type*> partTypes;
      std::vector<llvm::Value*> parts;
      bool const single = variant->payloadTypes.size() == 1U;
      for (unsigned i = 0; i < variant->payloadTypes.size(); ++i) {
        partTypes.push_back(substitute(variant->payloadTypes[i]));
        parts.push_back(single ? payload : builder->CreateExtractValue(payload, {i}));
      }
      text = emitParenthesizedText(span, variant->name, partTypes, parts, strClass);
    }
    incomings.emplace_back(text->getLlvmValue(), builder->GetInsertBlock());
    builder->CreateBr(mergeBlock);
  }
  builder->SetInsertPoint(invalidBlock);
  builder->CreateUnreachable();
  builder->SetInsertPoint(mergeBlock);
  llvm::PHINode* phi =
      builder->CreatePHI(builder->getPtrTy(), static_cast<unsigned>(incomings.size()), "text.enum");
  for (const auto& [text, block] : incomings) {
    phi->addIncoming(text, block);
  }
  auto out = std::make_unique<Value>("", strClass, phi);
  out->setArcOwnedValue(true);
  return out;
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
    return emitFloatTextToCstr(v->getLlvmValue(), "ip.flt.buf");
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
          payload->setArcOwnedValue(false); // borrowed from the optional
          return emitInterpolationValueToCstr(span, payload.get(), payloadTy);
        },
        [&] { return builder->CreateGlobalString("null"); });
  }
  if (exprTy->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM, BaseType::TY_PTR,
                       BaseType::TY_TRAIT_EXISTENTIAL, BaseType::TY_ARRAY, BaseType::TY_TUPLE,
                       BaseType::TY_UNION})) {
    // Display: the C string of `value.str()`, which has to outlive it, so the box is kept.
    auto text = emitDisplayStrCall(span, v);
    return callMethodByName(result, span, text.get(), "cstr", {})->getLlvmValue();
  }
  throw CodegenError(span, "Unsupported string interpolation type");
}

auto Codegen::emitInterpolationValueToBoxedStr(llvm::SMRange span,
                                               std::unique_ptr<lesma::Value> value,
                                               lesma::Type* valueTy, lesma::Type* strClass,
                                               bool quoteStrings) -> std::unique_ptr<lesma::Value> {
  // Every path hands back a +1 box, so the optional's two arms can meet in one phi.
  auto owned = [this](std::unique_ptr<lesma::Value> box) -> std::unique_ptr<lesma::Value> {
    if (!box->getArcOwnedValue()) {
      emitRetainLoadedValue(box->getType(), box->getLlvmValue());
      box->setArcOwnedValue(true);
    }
    return box;
  };
  if (isStrBoxLesmaType(valueTy)) {
    if (quoteStrings) {
      std::unique_ptr<lesma::Value> result;
      auto quoted = owned(callMethodByName(result, span, value.get(), "__quoted", {}));
      releaseOwnedTemporary(value.get());
      return quoted;
    }
    return owned(std::move(value));
  }
  if (lesma::Type* payloadTy = getOptionalPayloadType(valueTy); payloadTy != nullptr) {
    lesma::Type* textType = nullptr;
    llvm::PHINode* phi = emitOptionalText(
        value.get(), payloadTy,
        [&](std::unique_ptr<lesma::Value> payload) {
          payload->setArcOwnedValue(false); // borrowed from the optional
          auto text = emitInterpolationValueToBoxedStr(span, std::move(payload), payloadTy,
                                                       strClass, quoteStrings);
          textType = text->getType();
          return text->getLlvmValue();
        },
        [&] { return emitBoxedStrLiteralText(span, "null", strClass)->getLlvmValue(); });
    releaseOwnedTemporary(value.get());
    auto out = std::make_unique<Value>("", textType, phi);
    out->setArcOwnedValue(true);
    return out;
  }
  if (valueTy->is(BaseType::TY_UNION)) {
    llvm::Value* aggregate = value->getLlvmValue();
    if (aggregate->getType()->isPointerTy()) {
      aggregate = builder->CreateLoad(getOrCreateLlvmType(valueTy), aggregate, "text.value");
    }
    auto text = emitUnionText(span, aggregate, valueTy, strClass, quoteStrings);
    releaseOwnedTemporary(value.get());
    return text;
  }
  if (valueTy->isOneOf({BaseType::TY_CLASS, BaseType::TY_ENUM, BaseType::TY_PTR,
                        BaseType::TY_TRAIT_EXISTENTIAL, BaseType::TY_ARRAY, BaseType::TY_TUPLE})) {
    auto text = owned(emitDisplayStrCall(span, value.get()));
    releaseOwnedTemporary(value.get());
    return text;
  }
  if (valueTy->is(BaseType::TY_INT) && !targetIsWasm()) {
    bool const isSigned = valueTy->isSigned();
    llvm::Value* i64v =
        builder->CreateIntCast(value->getLlvmValue(), builder->getInt64Ty(), isSigned, "ip.i64");
    llvm::Value* destroyArg = getRuntimeStrDestroyArg(strClass);
    llvm::Value* boxed = nullptr;
    if (isSigned) {
      auto rtFn = runtimeFunction("__lesma_rt_str_from_i64", builder->getPtrTy(),
                                  {builder->getInt64Ty(), builder->getPtrTy()});
      if (auto* fn = llvm::dyn_cast<llvm::Function>(rtFn.getCallee());
          fn != nullptr && !fn->hasFnAttribute(llvm::Attribute::NoUnwind)) {
        fn->addFnAttr(llvm::Attribute::NoUnwind);
        fn->addFnAttr(llvm::Attribute::WillReturn);
        fn->addRetAttr(llvm::Attribute::NoAlias);
        fn->setMemoryEffects(llvm::MemoryEffects::inaccessibleMemOnly(llvm::ModRefInfo::ModRef));
      }
      boxed = builder->CreateCall(rtFn, {i64v, destroyArg}, "ip.str.i64");
    } else {
      llvm::AllocaInst* tmpBuf = createAllocaInEntry(
          builder->GetInsertBlock()->getParent(), llvm::ArrayType::get(builder->getInt8Ty(), 32),
          "ip.u64.buf");
      auto rtFmt = runtimeFunction("__lesma_rt_u64_to_chars", builder->getInt64Ty(),
                                   {builder->getPtrTy(), builder->getInt64Ty()});
      llvm::Value* numLen = builder->CreateCall(rtFmt, {tmpBuf, i64v}, "ip.u64.len");
      auto rtNew =
          runtimeFunction("__lesma_rt_str_new", builder->getPtrTy(),
                          {builder->getPtrTy(), builder->getInt64Ty(), builder->getPtrTy()});
      if (auto* fn = llvm::dyn_cast<llvm::Function>(rtNew.getCallee());
          fn != nullptr && !fn->hasFnAttribute(llvm::Attribute::NoUnwind)) {
        fn->addFnAttr(llvm::Attribute::NoUnwind);
        fn->addFnAttr(llvm::Attribute::WillReturn);
        fn->addRetAttr(llvm::Attribute::NoAlias);
        fn->setMemoryEffects(llvm::MemoryEffects::argMemOnly(llvm::ModRefInfo::Ref) |
                             llvm::MemoryEffects::inaccessibleMemOnly(llvm::ModRefInfo::ModRef));
      }
      boxed = builder->CreateCall(rtNew, {tmpBuf, numLen, destroyArg}, "ip.str.u64");
    }
    emitArcDebugDelta(1, boxed, "[arc] alloc");
    auto out = std::make_unique<Value>("", strClass, boxed);
    out->setArcOwnedValue(true);
    return out;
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
    // Fast path for the common `"prefix${intExpr}"` / `"${intExpr}"` shape: one single-allocation
    // inline str call (no snprintf, no strlen, no intermediate str objects, no empty tail concat).
    if (!targetIsWasm() && exprs.size() == 1U && chunks[1].empty()) {
      lesma::Type* exprTy = specializeInterpolatedType(exprTys[0]);
      if (exprTy != nullptr && exprTy->is(BaseType::TY_INT) && exprTy->isSigned()) {
        std::unique_ptr<Value> rhs = exprs[0]->accept(*this);
        setDebugLoc(node->getSpan());
        llvm::Value* i64v =
            builder->CreateIntCast(rhs->getLlvmValue(), builder->getInt64Ty(), true, "ip.i64");
        llvm::Value* destroyArg = getRuntimeStrDestroyArg(strClass);
        llvm::Value* boxed = nullptr;
        if (chunks[0].empty()) {
          auto rtFn = runtimeFunction("__lesma_rt_str_from_i64", builder->getPtrTy(),
                                      {builder->getInt64Ty(), builder->getPtrTy()});
          if (auto* fn = llvm::dyn_cast<llvm::Function>(rtFn.getCallee());
              fn != nullptr && !fn->hasFnAttribute(llvm::Attribute::NoUnwind)) {
            fn->addFnAttr(llvm::Attribute::NoUnwind);
            fn->addFnAttr(llvm::Attribute::WillReturn);
            fn->addRetAttr(llvm::Attribute::NoAlias);
            fn->setMemoryEffects(
                llvm::MemoryEffects::inaccessibleMemOnly(llvm::ModRefInfo::ModRef));
          }
          boxed = builder->CreateCall(rtFn, {i64v, destroyArg}, "ip.str.i64");
        } else {
          auto rtFn = runtimeFunction(
              "__lesma_rt_str_lit_i64", builder->getPtrTy(),
              {builder->getPtrTy(), builder->getInt64Ty(), builder->getInt64Ty(),
               builder->getPtrTy()});
          if (auto* fn = llvm::dyn_cast<llvm::Function>(rtFn.getCallee());
              fn != nullptr && !fn->hasFnAttribute(llvm::Attribute::NoUnwind)) {
            fn->addFnAttr(llvm::Attribute::NoUnwind);
            fn->addFnAttr(llvm::Attribute::WillReturn);
            fn->addRetAttr(llvm::Attribute::NoAlias);
            fn->setMemoryEffects(
                llvm::MemoryEffects::argMemOnly(llvm::ModRefInfo::Ref) |
                llvm::MemoryEffects::inaccessibleMemOnly(llvm::ModRefInfo::ModRef));
          }
          boxed = builder->CreateCall(
              rtFn,
              {builder->CreateGlobalString(chunks[0]), builder->getInt64(chunks[0].size()), i64v,
               destroyArg},
              "ip.str.lit_i64");
        }
        emitArcDebugDelta(1, boxed, "[arc] alloc");
        auto out = std::make_unique<Value>("", strClass, boxed);
        out->setArcOwnedValue(true);
        return out;
      }
    }

    std::string const opPlus = std::string{*OperatorUtils::getBinaryOperatorName(TokenType::PLUS)};
    std::unique_ptr<Value> acc;
    if (!chunks[0].empty()) {
      acc = emitBoxedStrLiteralText(node->getSpan(), chunks[0], strClass);
    }
    auto appendPart = [&](std::unique_ptr<Value> part) -> void {
      if (acc == nullptr) {
        if (!part->getArcOwnedValue()) {
          emitRetainLoadedValue(part->getType(), part->getLlvmValue());
          part->setArcOwnedValue(true);
        }
        acc = std::move(part);
        return;
      }
      setDebugLoc(node->getSpan());
      acc = callMethodByName(result, node->getSpan(), acc.get(), opPlus, {part.get()});
    };
    for (size_t i = 0; i < exprs.size(); ++i) {
      lesma::Type* exprTy = specializeInterpolatedType(exprTys[i]);
      std::unique_ptr<Value> rhs = exprs[i]->accept(*this);
      setDebugLoc(node->getSpan());
      if (!isStrBoxLesmaType(exprTy)) {
        rhs = emitInterpolationValueToBoxedStr(node->getSpan(), std::move(rhs), exprTy, strClass);
      }
      appendPart(std::move(rhs));
      if (!chunks[i + 1].empty()) {
        appendPart(emitBoxedStrLiteralText(node->getSpan(), chunks[i + 1], strClass));
      }
    }
    if (acc == nullptr) {
      acc = emitBoxedStrLiteralText(node->getSpan(), "", strClass);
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