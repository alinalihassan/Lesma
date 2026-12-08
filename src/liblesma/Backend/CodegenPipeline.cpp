#include <algorithm>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include <llvm/ADT/ArrayRef.h>
#include <llvm/ADT/STLExtras.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/ADT/SmallString.h>
#include <llvm/ADT/StringSet.h>
#include <llvm/Analysis/CGSCCPassManager.h>
#include <llvm/Analysis/LoopAnalysisManager.h>
#include <llvm/BinaryFormat/Dwarf.h>
#include <llvm/Config/llvm-config.h>
#include <llvm/ExecutionEngine/JITLink/JITLink.h>
#include <llvm/ExecutionEngine/Orc/ExecutionUtils.h>
#include <llvm/ExecutionEngine/Orc/JITTargetMachineBuilder.h>
#include <llvm/ExecutionEngine/Orc/LLJIT.h>
#include <llvm/ExecutionEngine/Orc/ObjectFileInterface.h>
#include <llvm/ExecutionEngine/Orc/ObjectLinkingLayer.h>
#include <llvm/ExecutionEngine/Orc/ObjectTransformLayer.h>
#include <llvm/ExecutionEngine/Orc/ThreadSafeModule.h>
#include <llvm/IR/BasicBlock.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/DIBuilder.h>
#include <llvm/IR/DebugInfo.h>
#include <llvm/IR/DebugInfoMetadata.h>
#include <llvm/IR/DerivedTypes.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/GlobalValue.h>
#include <llvm/IR/IRBuilder.h>
#include <llvm/IR/Instruction.h>
#include <llvm/IR/Instructions.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/IR/Metadata.h>
#include <llvm/IR/Module.h>
#include <llvm/IR/PassManager.h>
#include <llvm/IR/PassTimingInfo.h>
#include <llvm/IR/Verifier.h>
#include <llvm/Linker/Linker.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Object/Archive.h>
#include <llvm/Object/ObjectFile.h>
#include <llvm/Pass.h>
#include <llvm/Passes/OptimizationLevel.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Passes/StandardInstrumentations.h>
#include <llvm/Support/Casting.h>
#include <llvm/Support/CodeGen.h>
#include <llvm/Support/Error.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/TimeProfiler.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/Target/TargetOptions.h>
#include <llvm/TargetParser/Host.h>
#include <llvm/TargetParser/SubtargetFeature.h>
#include <llvm/Transforms/IPO/GlobalDCE.h>
#include <llvm/Transforms/IPO/Inliner.h>
#include <llvm/Transforms/IPO/Internalize.h>
#include <llvm/Transforms/IPO/StripDeadPrototypes.h>
#include <llvm/Transforms/Scalar/ADCE.h>
#include <llvm/Transforms/Scalar/DeadStoreElimination.h>
#include <llvm/Transforms/Scalar/GVN.h>
#include <llvm/Transforms/Scalar/IndVarSimplify.h>
#include <llvm/Transforms/Scalar/InstSimplifyPass.h>
#include <llvm/Transforms/Scalar/LoopDeletion.h>
#include <llvm/Transforms/Scalar/LoopPassManager.h>
#include <llvm/Transforms/Scalar/LoopUnrollPass.h>
#include <llvm/Transforms/Scalar/SROA.h>
#include <llvm/Transforms/Scalar/SimplifyCFG.h>
#include <llvm/Transforms/Utils/LCSSA.h>
#include <llvm/Transforms/Utils/LoopSimplify.h>
#include <llvm/Transforms/InstCombine/InstCombine.h>
#include <llvm/Transforms/Utils/Cloning.h>
#include <llvm/Transforms/Utils/Mem2Reg.h>
#include <llvm/Transforms/Utils/ModuleUtils.h>
#include <llvm/Transforms/Utils/ValueMapper.h>
#include <llvm/Transforms/Vectorize/LoopVectorize.h>

#include "Codegen.h"
#include <dlfcn.h>
#if defined(__linux__)
#include <link.h>
#endif
#ifndef LESMA_LLD_SHIM
#include <lld/Common/Driver.h>
#if defined(__APPLE__)
LLD_HAS_DRIVER(macho)
#elif !defined(__EMSCRIPTEN__)
LLD_HAS_DRIVER(elf)
#endif
#ifdef LESMA_WASM_TARGET
LLD_HAS_DRIVER(wasm)
#endif
#endif

#include "liblesma/AST/AST.h"
#include "liblesma/Backend/CodegenError.h"
#include "liblesma/Backend/CodegenRuntimeNames.h"
#include "liblesma/Backend/LesmaArcOptPass.h"
#include "liblesma/Backend/LesmaLoopBoundsPass.h"
#include "liblesma/Common/LesmaVersion.h"
#include "liblesma/Common/Stdlib.h"
#include "liblesma/Common/Utils.h"
#if !defined(__EMSCRIPTEN__)
#include "runtime/LesmaRuntime.h"
#endif

using namespace lesma;
using namespace llvm;
using namespace llvm::orc;

auto Codegen::llvmErrorToString(Error err) -> std::string {
  std::string msg;
  handleAllErrors(std::move(err), [&](const ErrorInfoBase& ei) { msg = ei.message(); });
  return msg.empty() ? "unknown error" : msg;
}

Codegen::~Codegen() {
  // The program state is destroyed after every other member (it holds the LLVM context), but the
  // imported modules' scopes refer to types in this Codegen's type cache: drop them first, as
  // when each Codegen owned its share of them.
  if (ownedProgramState != nullptr) {
    ownedProgramState->importedScopes.clear();
  }
}

auto Codegen::initializeDebugMetadata() -> void {
  if (!emitDebugInfo) {
    return;
  }
  diBuilder = std::make_unique<DIBuilder>(*theModule);
  SmallString<512> pathNative(filename);
  sys::path::native(pathNative);
  StringRef const full = pathNative.empty() ? StringRef("<stdin>") : StringRef(pathNative);
  StringRef const dir = pathNative.empty() ? StringRef(".") : sys::path::parent_path(full);
  StringRef const fname = pathNative.empty() ? StringRef("<stdin>") : sys::path::filename(full);
  moduleDiFile = diBuilder->createFile(fname, dir.empty() ? StringRef(".") : dir);

  std::string const producer = std::string("Lesma ") + LESMA_VERSION;
  bool const isOptimized = profile == BuildProfile::Release;
  diCompileUnit = diBuilder->createCompileUnit(
      dwarf::DW_LANG_C99, moduleDiFile, producer, isOptimized, "",
      /*RuntimeVersion=*/0U, StringRef(), DICompileUnit::DebugEmissionKind::FullDebug);

  emptyDiSubroutineType =
      diBuilder->createSubroutineType(diBuilder->getOrCreateTypeArray(ArrayRef<Metadata*>{}));

  theModule->addModuleFlag(Module::Warning, "Debug Info Version", DEBUG_METADATA_VERSION);
  theModule->addModuleFlag(Module::Warning, "Dwarf Version", dwarf::DWARF_VERSION);
}

auto Codegen::finalizeDebugMetadata() -> void {
  if (diBuilder != nullptr) {
    diBuilder->finalize();
    diBuilder.reset();
  }
}

auto Codegen::getOrCreateDiFileForBuffer(unsigned bufferId) -> DIFile* {
  if (bufferId == 0U || diBuilder == nullptr) {
    return moduleDiFile;
  }
  if (auto it = diFileByBufferId.find(bufferId); it != diFileByBufferId.end()) {
    return it->second;
  }
  const MemoryBuffer* mb = sourceManager->getMemoryBuffer(bufferId);
  std::string pathStr = std::string(mb->getBufferIdentifier());
  SmallString<512> nativePath(pathStr);
  sys::path::native(nativePath);
  StringRef const full = nativePath;
  StringRef const dir = sys::path::parent_path(full);
  StringRef const fname = sys::path::filename(full);
  DIFile* df = diBuilder->createFile(fname, dir.empty() ? StringRef(".") : dir);
  diFileByBufferId.emplace(bufferId, df);
  return df;
}

auto Codegen::getDiTypeForLlvmType(llvm::Type* t) -> llvm::DIType* {
  if (diBuilder == nullptr || t == nullptr) {
    return nullptr;
  }
  DataLayout const& dl = theModule->getDataLayout();
  if (t->isIntegerTy()) {
    unsigned const bits = t->getIntegerBitWidth();
    dwarf::TypeKind ate = bits == 1U ? dwarf::DW_ATE_boolean : dwarf::DW_ATE_signed;
    return diBuilder->createBasicType("int", bits, ate);
  }
  if (t->isFloatingPointTy()) {
    return diBuilder->createBasicType("float", dl.getTypeSizeInBits(t), dwarf::DW_ATE_float);
  }
  if (t->isPointerTy()) {
    return diBuilder->createBasicType("__ptr", dl.getPointerSizeInBits(0), dwarf::DW_ATE_address);
  }
  if (t->isVoidTy()) {
    return diBuilder->createUnspecifiedType("void");
  }
  if (t->isStructTy() || t->isArrayTy()) {
    return diBuilder->createBasicType("aggregate", dl.getTypeSizeInBits(t), dwarf::DW_ATE_unsigned);
  }
  return diBuilder->createBasicType("opaque", dl.getTypeSizeInBits(t), dwarf::DW_ATE_unsigned);
}

auto Codegen::debugFileAndLine(SMRange span) -> std::pair<DIFile*, unsigned> {
  if (!span.isValid() || !span.Start.isValid()) {
    return {moduleDiFile, 1U};
  }
  unsigned const bufId = sourceManager->FindBufferContainingLoc(span.Start);
  return {bufId != 0U ? getOrCreateDiFileForBuffer(bufId) : moduleDiFile,
          sourceManager->getLineAndColumn(span.Start).first};
}

auto Codegen::attachFunctionDebugInfo(Function* f, StringRef displayName, StringRef linkageName,
                                      SMRange declSpan, GlobalValue::LinkageTypes linkage,
                                      bool isMainSubprogram) -> void {
  if (!emitDebugInfo || diBuilder == nullptr || emptyDiSubroutineType == nullptr ||
      diCompileUnit == nullptr) {
    return;
  }
  auto const [file, line] = debugFileAndLine(declSpan);
  bool const localToUnit =
      linkage == GlobalValue::InternalLinkage || linkage == GlobalValue::PrivateLinkage;
  bool const isOpt = profile == BuildProfile::Release;
  DISubprogram::DISPFlags const spFlags = DISubprogram::toSPFlags(
      localToUnit, true, isOpt, DISubprogram::SPFlagNonvirtual, isMainSubprogram);
  DISubprogram* sp = diBuilder->createFunction(static_cast<DIScope*>(diCompileUnit), displayName,
                                               linkageName, file, line, emptyDiSubroutineType, line,
                                               DINode::FlagPrototyped, spFlags);
  f->setSubprogram(sp);
}

auto Codegen::emitParameterDebugDeclare(llvm::Function* fn, llvm::Value* storage,
                                        llvm::StringRef name, unsigned dwArgNo, llvm::DIFile* file,
                                        unsigned line, llvm::Type* paramLlvmTy,
                                        llvm::Instruction* insertBefore) -> void {
  DISubprogram* sp = fn->getSubprogram();
  if (!emitDebugInfo || diBuilder == nullptr || sp == nullptr || insertBefore == nullptr) {
    return;
  }
  DIType* ty = getDiTypeForLlvmType(paramLlvmTy != nullptr ? paramLlvmTy : builder->getInt64Ty());
  DILocalVariable* v = diBuilder->createParameterVariable(sp, name, dwArgNo, file, line, ty);
  diBuilder->insertDeclare(storage, v, diBuilder->createExpression(),
                           DILocation::get(fn->getContext(), line, 0, sp),
                           InsertPosition(insertBefore->getIterator()));
}

auto Codegen::emitAutoVarDebugDeclare(llvm::AllocaInst* allocaInst, llvm::StringRef name,
                                      SMRange span, llvm::Instruction* insertBefore,
                                      llvm::Type* boxedValueType) -> void {
  if (!emitDebugInfo || diBuilder == nullptr) {
    return;
  }
  DISubprogram* sp = allocaInst->getFunction()->getSubprogram();
  if (sp == nullptr) {
    return;
  }
  auto const [file, line] = debugFileAndLine(span);
  DIType* ty = getDiTypeForLlvmType(boxedValueType != nullptr ? boxedValueType
                                                              : allocaInst->getAllocatedType());
  DILocalVariable* v = diBuilder->createAutoVariable(sp, name, file, line, ty);
  DILocation* dl = DILocation::get(allocaInst->getContext(), line, 0, sp);
  llvm::SmallVector<uint64_t, 1> ops;
  if (boxedValueType != nullptr) {
    ops.push_back(llvm::dwarf::DW_OP_deref);
  }
  // Before \p insertBefore, else right after the alloca.
  diBuilder->insertDeclare(allocaInst, v, diBuilder->createExpression(ops), dl,
                           InsertPosition(insertBefore != nullptr
                                              ? insertBefore->getIterator()
                                              : std::next(allocaInst->getIterator())));
}

auto Codegen::setDebugLoc(SMRange span) -> void {
  if (!emitDebugInfo || diBuilder == nullptr || builder->GetInsertBlock() == nullptr) {
    return;
  }
  DISubprogram* sp = builder->GetInsertBlock()->getParent()->getSubprogram();
  unsigned const bufId = sp != nullptr && span.isValid() && span.Start.isValid()
                             ? sourceManager->FindBufferContainingLoc(span.Start)
                             : 0U;
  if (bufId == 0U) {
    builder->SetCurrentDebugLocation(DebugLoc());
    return;
  }
  auto const lc = sourceManager->getLineAndColumn(span.Start);
  builder->SetCurrentDebugLocation(
      DILocation::get(theModule->getContext(), lc.first, lc.second, sp));
}

auto Codegen::createAllocaInEntry(llvm::Function* fn, llvm::Type* elemTy, const std::string& name)
    -> llvm::AllocaInst* {
  llvm::BasicBlock& entry = fn->getEntryBlock();
  llvm::IRBuilder<> atEntry(&entry, entry.getFirstInsertionPt());
  return atEntry.CreateAlloca(elemTy, nullptr, name);
}

auto Codegen::emitEntryNullInit(llvm::AllocaInst* slot, llvm::Type* storageTy) -> void {
  llvm::IRBuilder<> atEntry(slot->getParent(), std::next(slot->getIterator()));
  atEntry.CreateStore(llvm::Constant::getNullValue(storageTy), slot);
}

auto Codegen::initializeModule() -> std::unique_ptr<Module> {
  std::unique_ptr<Module> mod;
  theContext->withContextDo([&mod](LLVMContext* ctx) {
    mod = std::make_unique<Module>(std::string{codegen::runtime::LLVM_MODULE_NAME}, *ctx);
  });
  mod->setTargetTriple(targetMachine->getTargetTriple());
  mod->setDataLayout(targetMachine->createDataLayout());
  mod->setSourceFileName(filename);

  return mod;
}

auto Codegen::initializeTargetMachine() -> std::unique_ptr<llvm::TargetMachine> {
  // The codegen level is set once the optimization level is known (see the constructor).
  return createHostTargetMachine(llvm::CodeGenOptLevel::Default);
}

class Codegen::JitUnreferencedSymbolPruner : public llvm::orc::ObjectLinkingLayer::Plugin {
public:
  void modifyPassConfig(llvm::orc::MaterializationResponsibility& mr,
                        llvm::jitlink::LinkGraph& /*graph*/,
                        llvm::jitlink::PassConfiguration& config) override {
    // First: before the passes that mark the responsibility's symbols live and claim weak
    // definitions outside it (which would keep every generic instantiation).
    config.PrePrunePasses.insert(config.PrePrunePasses.begin(),
                                 [&mr](llvm::jitlink::LinkGraph& graph) -> llvm::Error {
                                   const llvm::orc::SymbolFlagsMap& wanted = mr.getSymbols();
                                   for (llvm::jitlink::Symbol* sym : graph.defined_symbols()) {
                                     if (sym->getScope() != llvm::jitlink::Scope::Local &&
                                         sym->hasName() && !wanted.contains(sym->getName())) {
                                       sym->setScope(llvm::jitlink::Scope::Local);
                                       sym->setLinkage(llvm::jitlink::Linkage::Strong);
                                     }
                                   }
                                   return llvm::Error::success();
                                 });
  }
  auto notifyFailed(llvm::orc::MaterializationResponsibility& /*mr*/) -> llvm::Error override {
    return llvm::Error::success();
  }
  auto notifyRemovingResources(llvm::orc::JITDylib& /*jd*/, llvm::orc::ResourceKey /*key*/)
      -> llvm::Error override {
    return llvm::Error::success();
  }
  void notifyTransferringResources(llvm::orc::JITDylib& /*jd*/, llvm::orc::ResourceKey /*dst*/,
                                   llvm::orc::ResourceKey /*src*/) override {}
};

auto Codegen::initializeJit() -> std::unique_ptr<LLJIT> {
  llvm::orc::LLJITBuilder jitBuilder{};
  jitBuilder.setDataLayout(theModule->getDataLayout());
  // Programs reach the JIT as object files (see buildObjects), so its IR compiler is unused.
  llvm::orc::JITTargetMachineBuilder jitTargetMachineBuilder(targetMachine->getTargetTriple());
  jitBuilder.setJITTargetMachineBuilder(std::move(jitTargetMachineBuilder));
  auto jitOrErr = jitBuilder.create();
  if (!jitOrErr) {
    throw CodegenError({}, std::string("Couldn't initialize JIT:\n") +
                               llvm::toString(jitOrErr.takeError()));
  }
  auto jit = std::move(*jitOrErr);

  // JITLink runs in-process. Debugger registration (llvm::orc::enableDebuggerSupport) is not
  // enabled: on LLVM 23 / darwin-arm64 it registers without error, but lldb (even with
  // plugin.jit-loader.gdb.enable on) resolves no breakpoints in the JIT'd code. To debug a
  // program, use `lesma compile -g` and run the executable under lldb.

  if (auto* linkingLayer =
          llvm::dyn_cast<llvm::orc::ObjectLinkingLayer>(&jit->getObjLinkingLayer())) {
    linkingLayer->addPlugin(std::make_shared<JitUnreferencedSymbolPruner>());
  }

  // Add support for C native functions
  auto& mainJd = jit->getMainJITDylib();
  auto generatorOrErr =
      DynamicLibrarySearchGenerator::GetForCurrentProcess(jit->getDataLayout().getGlobalPrefix());
  if (!generatorOrErr) {
    throw CodegenError({}, std::string("Couldn't create dynamic library search generator:\n") +
                               llvm::toString(generatorOrErr.takeError()));
  }
  auto generator = std::move(*generatorOrErr);
  mainJd.addGenerator(std::move(generator));
  // The program runs inside the compiler's process: its `exit` must not be libc's, which would run
  // the compiler's static destructors while it is still running (they double-free on Linux,
  // which mimalloc's checks catch). Flush the program's output and leave as main() does.
  auto& session = jit->getExecutionSession();
  llvm::orc::SymbolMap runtimeSymbols;
  runtimeSymbols[session.intern(jit->mangle("exit"))] = {
      llvm::orc::ExecutorAddr::fromPtr(&Codegen::exitFromJitProgram),
      llvm::JITSymbolFlags::Exported | llvm::JITSymbolFlags::Callable};
#if !defined(__EMSCRIPTEN__)
  auto registerRt = [&](const char* name, auto* fnPtr) {
    runtimeSymbols[session.intern(jit->mangle(name))] = {
        llvm::orc::ExecutorAddr::fromPtr(fnPtr),
        llvm::JITSymbolFlags::Exported | llvm::JITSymbolFlags::Callable};
  };
  registerRt("__lesma_rt_enable_mt", &__lesma_rt_enable_mt);
  registerRt("__lesma_rt_i64_to_chars", &__lesma_rt_i64_to_chars);
  registerRt("__lesma_rt_u64_to_chars", &__lesma_rt_u64_to_chars);
  registerRt("__lesma_rt_str_new", &__lesma_rt_str_new);
  registerRt("__lesma_rt_str_concat2", &__lesma_rt_str_concat2);
  registerRt("__lesma_rt_str_from_i64", &__lesma_rt_str_from_i64);
  registerRt("__lesma_rt_float_text", &__lesma_rt_float_text);
  registerRt("__lesma_rt_float_text_len", &__lesma_rt_float_text_len);
  registerRt("__lesma_rt_json_scan", &__lesma_rt_json_scan);
  registerRt("__lesma_rt_json_number", &__lesma_rt_json_number);
  registerRt("__lesma_rt_hash_blocks", &__lesma_rt_hash_blocks);
  registerRt("__lesma_rt_crc32", &__lesma_rt_crc32);
  registerRt("__lesma_rt_float32_text", &__lesma_rt_float32_text);
  registerRt("__lesma_rt_str_append_unique", &__lesma_rt_str_append_unique);
  registerRt("__lesma_rt_str_lit_i64", &__lesma_rt_str_lit_i64);
  registerRt("__lesma_rt_str_join", &__lesma_rt_str_join);
  registerRt("__lesma_rt_str_find_byte", &__lesma_rt_str_find_byte);
  registerRt("__lesma_rt_str_find", &__lesma_rt_str_find);
  registerRt("__lesma_rt_str_count", &__lesma_rt_str_count);
  registerRt("__lesma_rt_str_split_into_buf", &__lesma_rt_str_split_into_buf);
  registerRt("__lesma_rt_str_tolower", &__lesma_rt_str_tolower);
  registerRt("__lesma_rt_str_toupper", &__lesma_rt_str_toupper);
  registerRt("__lesma_rt_str_trim_start_idx", &__lesma_rt_str_trim_start_idx);
  registerRt("__lesma_rt_str_trim_end_len", &__lesma_rt_str_trim_end_len);
  registerRt("__lesma_rt_str_is_digit", &__lesma_rt_str_is_digit);
  registerRt("__lesma_rt_str_is_alpha", &__lesma_rt_str_is_alpha);
  registerRt("__lesma_rt_str_is_alnum", &__lesma_rt_str_is_alnum);
  registerRt("__lesma_rt_str_is_space", &__lesma_rt_str_is_space);
  registerRt("__lesma_rt_bn_alloc", &__lesma_rt_bn_alloc);
  registerRt("__lesma_rt_bn_free", &__lesma_rt_bn_free);
  registerRt("__lesma_rt_bn_cmp", &__lesma_rt_bn_cmp);
  registerRt("__lesma_rt_bn_add", &__lesma_rt_bn_add);
  registerRt("__lesma_rt_bn_sub", &__lesma_rt_bn_sub);
  registerRt("__lesma_rt_bn_add_1", &__lesma_rt_bn_add_1);
  registerRt("__lesma_rt_bn_sub_1", &__lesma_rt_bn_sub_1);
  registerRt("__lesma_rt_bn_mul", &__lesma_rt_bn_mul);
  registerRt("__lesma_rt_bn_mul_1", &__lesma_rt_bn_mul_1);
  registerRt("__lesma_rt_bn_divmod", &__lesma_rt_bn_divmod);
  registerRt("__lesma_rt_bn_divrem_1", &__lesma_rt_bn_divrem_1);
  registerRt("__lesma_rt_bn_shl", &__lesma_rt_bn_shl);
  registerRt("__lesma_rt_bn_shr", &__lesma_rt_bn_shr);
  registerRt("__lesma_rt_bn_to_text", &__lesma_rt_bn_to_text);
  registerRt("__lesma_rt_bn_from_text", &__lesma_rt_bn_from_text);
  registerRt("__lesma_rt_find_i64", &__lesma_rt_find_i64);
  registerRt("__lesma_rt_count_i64", &__lesma_rt_count_i64);
  registerRt("__lesma_rt_sort_i64", &__lesma_rt_sort_i64);
  registerRt("__lesma_rt_sort_f64", &__lesma_rt_sort_f64);
  registerRt("__lesma_rt_hash_bytes", &__lesma_rt_hash_bytes);
  registerRt("__lesma_rt_swiss_init", &__lesma_rt_swiss_init);
  registerRt("__lesma_rt_swiss_find_str", &__lesma_rt_swiss_find_str);
  registerRt("__lesma_rt_swiss_rebuild_i64", &__lesma_rt_swiss_rebuild_i64);
  registerRt("__lesma_rt_swiss_rebuild_str", &__lesma_rt_swiss_rebuild_str);
  registerRt("__lesma_rt_regex_new", &__lesma_rt_regex_new);
  registerRt("__lesma_rt_regex_free", &__lesma_rt_regex_free);
  registerRt("__lesma_rt_regex_exec", &__lesma_rt_regex_exec);
  registerRt("__lesma_rt_regex_replace", &__lesma_rt_regex_replace);
#endif
  if (llvm::Error err = mainJd.define(llvm::orc::absoluteSymbols(std::move(runtimeSymbols)))) {
    throw CodegenError({}, "Couldn't define the JIT's runtime symbols:\n" +
                               llvm::toString(std::move(err)));
  }

  return jit;
}

class Codegen::ExternLibraryGenerator : public llvm::orc::DefinitionGenerator {
public:
  ExternLibraryGenerator(std::unordered_map<std::string, std::string> libraryOfSymbol,
                         char globalPrefix)
      : libraryOfSymbol(std::move(libraryOfSymbol)), globalPrefix(globalPrefix) {}

  auto tryToGenerate(llvm::orc::LookupState& state, llvm::orc::LookupKind kind,
                     llvm::orc::JITDylib& jd, llvm::orc::JITDylibLookupFlags flags,
                     const llvm::orc::SymbolLookupSet& symbols) -> llvm::Error override {
    std::unordered_map<std::string, llvm::orc::SymbolLookupSet> byLibrary;
    for (const auto& [name, lookupFlags] : symbols) {
      if (auto it = libraryOfSymbol.find((*name).str()); it != libraryOfSymbol.end()) {
        byLibrary[it->second].add(name, lookupFlags);
      }
    }
    for (auto& [library, wanted] : byLibrary) {
      auto& generator = loaded[library];
      if (generator == nullptr) {
        std::string const path = findExternLibrary(library);
        if (path.empty()) {
          return llvm::make_error<llvm::StringError>("Could not find the C library '" + library +
                                                         "' on this system",
                                                     llvm::inconvertibleErrorCode());
        }
        auto created = DynamicLibrarySearchGenerator::Load(path.c_str(), globalPrefix);
        if (!created) {
          return created.takeError();
        }
        generator = std::move(*created);
      }
      if (llvm::Error err = generator->tryToGenerate(state, kind, jd, flags, wanted)) {
        return err;
      }
    }
    return llvm::Error::success();
  }

private:
  std::unordered_map<std::string, std::string> libraryOfSymbol;
  std::unordered_map<std::string, std::unique_ptr<DynamicLibrarySearchGenerator>> loaded;
  char globalPrefix;
};

auto Codegen::useExternLibrary(llvm::SMRange /*span*/, const std::string& library) -> void {
  // Only recorded here: the JIT loads a library when the program reaches one of its functions
  // (ExternLibraryGenerator, added by prepareJit), and an executable links it only if it calls
  // one (linkObjectFileWithLld).
  auto& libraries = programState->externLibraries;
  if (std::ranges::find(libraries, library) == libraries.end()) {
    libraries.push_back(library);
  }
}

auto Codegen::findExternLibrary(const std::string& library) -> std::string {
  namespace fs = std::filesystem;
  if (library.find('/') != std::string::npos) {
    return library;
  }
#ifdef __APPLE__
  // System libraries have no file on disk (they live in the dyld shared cache), but dlopen and
  // the SDK's .tbd stubs both know them by their leaf name.
  for (const std::string& candidate :
       {"lib" + library + ".dylib", "/opt/homebrew/lib/lib" + library + ".dylib",
        "/usr/local/lib/lib" + library + ".dylib"}) {
    if (void* handle = dlopen(candidate.c_str(), RTLD_LAZY | RTLD_LOCAL); handle != nullptr) {
      dlclose(handle);
      return candidate;
    }
  }
  return {};
#else
  std::string const machine = llvm::Triple(llvm::sys::getProcessTriple()).getArchName().str();
  std::string const multiarch = machine + "-linux-gnu";
  std::string const unversioned = "lib" + library + ".so";
  std::error_code ec;
  for (const fs::path& dir :
       {fs::path("/usr/local/lib"), fs::path("/usr/lib") / multiarch, fs::path("/lib") / multiarch,
        fs::path("/usr/lib64"), fs::path("/lib64"), fs::path("/usr/lib"), fs::path("/lib")}) {
    if (fs::exists(dir / unversioned, ec)) {
      return (dir / unversioned).string();
    }
    // Without the -dev package only the soname (`libcurl.so.4`) and the full version
    // (`libcurl.so.4.8.0`) exist: take the shortest name, the soname.
    std::string best;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
      std::string const name = entry.path().filename().string();
      if (name.starts_with(unversioned + ".") && (best.empty() || name.size() < best.size())) {
        best = name;
      }
    }
    if (!best.empty()) {
      return (dir / best).string();
    }
  }
  return {};
#endif
}

auto Codegen::emitProgramArgumentAccessors(llvm::Function* mainFn) -> void {
  // `main` saves argc/argv; the stdlib (`os.args()`) reads them back through two functions
  // (Lesma reaches C data only through calls), which internalizeModule keeps external.
  auto* argcSlot =
      new llvm::GlobalVariable(*theModule, builder->getInt64Ty(), false,
                               GlobalValue::InternalLinkage, builder->getInt64(0), "lesma.argc");
  auto* argvSlot =
      new llvm::GlobalVariable(*theModule, builder->getPtrTy(), false, GlobalValue::InternalLinkage,
                               llvm::ConstantPointerNull::get(builder->getPtrTy()), "lesma.argv");
  builder->CreateStore(builder->CreateSExt(mainFn->getArg(0), builder->getInt64Ty()), argcSlot);
  builder->CreateStore(mainFn->getArg(1), argvSlot);
  auto define = [this](std::string_view name, llvm::Type* type, llvm::GlobalVariable* slot) {
    Function* fn = Function::Create(FunctionType::get(type, {}, false), Function::ExternalLinkage,
                                    name, *theModule);
    builder->SetInsertPoint(BasicBlock::Create(theModule->getContext(), "entry", fn));
    builder->CreateRet(builder->CreateLoad(type, slot));
  };
  define(codegen::runtime::PROGRAM_ARGC, builder->getInt64Ty(), argcSlot);
  define(codegen::runtime::PROGRAM_ARGV, builder->getPtrTy(), argvSlot);
  // argv[i] (the prelude's `args()` asks for 1 .. argc - 1).
  Function* argFn =
      Function::Create(FunctionType::get(builder->getPtrTy(), {builder->getInt64Ty()}, false),
                       Function::ExternalLinkage, codegen::runtime::PROGRAM_ARG, *theModule);
  builder->SetInsertPoint(BasicBlock::Create(theModule->getContext(), "entry", argFn));
  llvm::Value* slot = builder->CreateGEP(
      builder->getPtrTy(), builder->CreateLoad(builder->getPtrTy(), argvSlot), argFn->getArg(0));
  builder->CreateRet(builder->CreateLoad(builder->getPtrTy(), slot));
}

auto Codegen::receiverClassType(lesma::Type* receiverType) -> lesma::Type* {
  return receiverType != nullptr && receiverType->is(BaseType::TY_PTR)
             ? receiverType->getElementType()
             : nullptr;
}

auto Codegen::firstParameterClassType(lesma::Value* fn) -> lesma::Type* {
  auto fields = fn->getType()->getFields();
  return fields.empty() ? nullptr : receiverClassType(fields.front()->type);
}

auto Codegen::isUnusedSpecializedMethod(lesma::Value* fn) -> bool {
  auto* llvmFn = llvm::dyn_cast_if_present<llvm::Function>(fn->getLlvmValue());
  if (llvmFn == nullptr || !llvmFn->use_empty() ||
      fn->getDeclarationKind() != ValueDeclarationKind::METHOD) {
    return false;
  }
  lesma::Type* classTy = firstParameterClassType(fn);
  return classTy != nullptr && specializedClassTypeEnvs.contains(classTy);
}

auto Codegen::defineMethodPrototype(std::unique_ptr<lesma::Value>& result, size_t index) -> void {
  auto* fn = std::get<0>(prototypes[index]);
  auto* cls = std::get<2>(prototypes[index]);
  auto savedGenerics = currentGenericTypes;
  auto* savedSelfForFnBody = selfSymbol;
  // The formal receiver's class (`self`, or `cls` for static methods): its type parameters (`T` on
  // `Cell<T>`) apply to the body too; `specializationEnvs` may only hold the method's own.
  // A free function whose first parameter is a class (`total(words: list<str>)`) has no receiver:
  // only a method's first parameter is `self`.
  Type* classTy = cls != nullptr ? receiverClassType(cls->getType()) : nullptr;
  if (classTy == nullptr && fn->getDeclarationKind() == ValueDeclarationKind::METHOD) {
    classTy = firstParameterClassType(fn);
  }
  auto clsEnv =
      classTy != nullptr ? specializedClassTypeEnvs.find(classTy) : specializedClassTypeEnvs.end();
  bool const isSpecializedClass = clsEnv != specializedClassTypeEnvs.end();
  if (auto env = specializationEnvs.find(fn); env != specializationEnvs.end()) {
    currentGenericTypes = env->second;
    if (isSpecializedClass) {
      for (const auto& kv : clsEnv->second) {
        currentGenericTypes[kv.first] = kv.second;
      }
    }
  } else if (isSpecializedClass) {
    currentGenericTypes = clsEnv->second;
  }
  // Prototypes store the owning class symbol in slot 2. Instance methods use `self` as the first
  // LLVM parameter; static methods use `cls` for overload identity—nested codegen still needs
  // `selfSymbol` set to the owning class so constructor lookup and `genericBindingHint` paths in
  // `callNamedFunction` see the monomorphized class.
  if (cls != nullptr) {
    selfSymbol = cls;
  }
  // A specialization of a generic free function may fail to compile for some type arguments too
  // (`__display_element<func()>`, reached from `list<func()>.str`): it is a stub the same way.
  if (isSpecializedClass || specializationEnvs.contains(fn)) {
    defineSpecializedMethodOrStub(result, fn, std::get<1>(prototypes[index]));
  } else {
    defineFunction(result, fn, std::get<1>(prototypes[index]));
  }
  selfSymbol = savedSelfForFnBody;
  currentGenericTypes = std::move(savedGenerics);
}

auto Codegen::defineSpecializedMethodOrStub(std::unique_ptr<lesma::Value>& result,
                                            lesma::Value* value, const FuncDecl* node) -> void {
  // What defineFunction (and the statements in the body) push, to unwind a failed body.
  SymbolTable* const savedScope = scope;
  auto savedGenerics = currentGenericTypes;
  lesma::Value* const savedFunction = currentFunction;
  size_t const deferDepth = deferStack.size();
  size_t const deferBaselineDepth = deferBaselineStack.size();
  size_t const arcFrameDepth = arcOwnedSlotFrames.size();
  size_t const arcFrameExitDepth = arcOwnedSlotFrameExits.size();
  size_t const breakDepth = breakBlocks.size();
  size_t const continueDepth = continueBlocks.size();
  size_t const narrowDepth = unionNarrowVariantStack.size();
  size_t const fallbackDepth = genericTypeFallbackStack.size();
  try {
    defineFunction(result, value, node);
    compiledSpecializedMethods.insert(llvm::cast<Function>(value->getLlvmValue()));
  } catch (const CodegenError& err) {
    scope = savedScope;
    currentGenericTypes = std::move(savedGenerics);
    currentFunction = savedFunction;
    deferStack.resize(deferDepth);
    while (deferBaselineStack.size() > deferBaselineDepth) {
      deferBaselineStack.pop();
    }
    arcOwnedSlotFrames.resize(arcFrameDepth);
    statementTemporaryFrames.resize(arcFrameDepth);
    arcOwnedSlotFrameExits.resize(arcFrameExitDepth);
    while (breakBlocks.size() > breakDepth) {
      breakBlocks.pop();
    }
    while (continueBlocks.size() > continueDepth) {
      continueBlocks.pop();
    }
    unionNarrowVariantStack.resize(narrowDepth);
    genericTypeFallbackStack.resize(fallbackDepth);
    codegenTemplateBodyScopeRemap.clear();
    isReturn = false;
    isBreak = false;

    auto* fn = llvm::cast<Function>(value->getLlvmValue());
    std::string method = node->getName();
    if (auto fields = value->getType()->getFields();
        value->getDeclarationKind() == ValueDeclarationKind::METHOD && !fields.empty() &&
        fields.front()->type != nullptr && fields.front()->type->getElementType() != nullptr) {
      method = fields.front()->type->getElementType()->getDisplayName() + "." + method;
    }
    replaceBodyWithRuntimeError(fn, fmt::format("`{}` is not available: {}", method, err.what()));
    uncompilableSpecializations.push_back({fn, err.getSpan(), err.what(), std::move(method)});
  }
}

auto Codegen::replaceBodyWithRuntimeError(llvm::Function* fn, const std::string& message) -> void {
  GlobalValue::LinkageTypes const linkage = fn->getLinkage();
  fn->deleteBody();
  fn->setLinkage(linkage);
  auto savedIp = builder->saveIP();
  builder->SetInsertPoint(BasicBlock::Create(theModule->getContext(), "entry", fn));
  builder->SetCurrentDebugLocation(llvm::DebugLoc());
  emitRuntimeStderrMessage("Runtime error: " + message + "\n");
  emitExit(1);
  builder->CreateUnreachable();
  builder->restoreIP(savedIp);
}

auto Codegen::reportUsedUncompilableSpecializations() -> void {
  // Specializations are shared across modules (`list<str>` made by the prelude is the program's
  // too): what an earlier module could not compile fails here as well, where this module only
  // declares it.
  for (const auto& [name, failed] : programState->uncompilableMethods) {
    llvm::Function* fn = theModule->getFunction(name);
    if (fn != nullptr &&
        std::ranges::none_of(uncompilableSpecializations,
                             [fn](const UncompilableSpecialization& u) { return u.fn == fn; })) {
      uncompilableSpecializations.push_back({fn, failed.span, failed.message, failed.method});
    }
  }
  // A specialized method nothing calls may itself call a failed one (`sorted` calls `sort`):
  // drop such callers too, until only real uses remain.
  bool pruned = true;
  while (pruned) {
    pruned = false;
    for (size_t fi = 0; fi < uncompilableSpecializations.size(); ++fi) {
      UncompilableSpecialization const failed = uncompilableSpecializations[fi];
      std::vector<llvm::Function*> deadCallers;
      for (llvm::User* user : failed.fn->users()) {
        auto* inst = llvm::dyn_cast<llvm::Instruction>(user);
        if (inst == nullptr) {
          continue;
        }
        llvm::Function* caller = inst->getFunction();
        if (caller != failed.fn && caller->use_empty() &&
            compiledSpecializedMethods.contains(caller) &&
            std::ranges::find(deadCallers, caller) == deadCallers.end()) {
          deadCallers.push_back(caller);
        }
      }
      for (llvm::Function* caller : deadCallers) {
        replaceBodyWithRuntimeError(
            caller, fmt::format("`{}` is not available: {}", failed.method, failed.message));
        compiledSpecializedMethods.erase(caller);
        // Another module may still call it: it fails the same way the method it calls does.
        uncompilableSpecializations.push_back({caller, failed.span, failed.message, failed.method});
        pruned = true;
      }
    }
  }
  for (const auto& failed : uncompilableSpecializations) {
    programState->uncompilableMethods.try_emplace(
        failed.fn->getName().str(),
        CodegenProgramState::UncompilableMethod{failed.span, failed.message, failed.method});
  }
  std::vector<UncompilableSpecialization> const failures = std::move(uncompilableSpecializations);
  uncompilableSpecializations.clear();
  compiledSpecializedMethods.clear();
  for (const auto& failed : failures) {
    if (!failed.fn->use_empty()) {
      throw CodegenError(failed.span, "{} (in `{}`, which the program uses)", failed.message,
                         failed.method);
    }
  }
}

auto Codegen::exitFromJitProgram(int64_t code) -> void {
  std::fflush(nullptr); // the program's output first, then what the hook reports
  if (jitExitHook != nullptr) {
    jitExitHook();
  }
  std::fflush(nullptr);
  std::_Exit(static_cast<int>(code));
}

auto Codegen::initializeTopLevel() -> llvm::Function* {
  // The program's `main` is C's `main(argc, argv)`; a module's top level takes nothing.
  std::vector<llvm::Type*> paramTypes = {};
  if (isMain) {
    paramTypes = {builder->getInt32Ty(), builder->getPtrTy()};
  }

  FunctionType* ft = FunctionType::get(builder->getInt64Ty(), paramTypes, false);
  Function* f = Function::Create(ft, isMain ? Function::ExternalLinkage : Function::InternalLinkage,
                                 "main", *theModule);

  auto* entry = BasicBlock::Create(theModule->getContext(), "entry", f);
  builder->SetInsertPoint(entry);
  if (isMain) {
    emitProgramArgumentAccessors(f);
    builder->SetInsertPoint(entry);
  }

  if (emitDebugInfo) {
    SMRange span;
    if (parser != nullptr && parser->getAst() != nullptr) {
      span = parser->getAst()->getSpan();
    }
    attachFunctionDebugInfo(f, isMain ? StringRef("main") : StringRef("<module>"), f->getName(),
                            span, f->getLinkage(), isMain);
  }

  return f;
}

auto Codegen::verifyFunctionOrThrow([[maybe_unused]] llvm::Function& fn,
                                    [[maybe_unused]] llvm::SMRange span,
                                    [[maybe_unused]] const std::string& what) -> void {
  // Release builds verify each module once, before it is compiled (buildObjects); debug builds
  // also check every function as it is generated, so a bad one is reported at its source.
#ifdef LESMA_VERIFY_IR
  std::string err;
  llvm::raw_string_ostream os(err);
  if (llvm::verifyFunction(fn, &os)) {
    throw CodegenError(span, "{}\n{}", what, err);
  }
#endif
}

auto Codegen::verifyIrModuleOrThrow(const std::string& contextLabel) const -> void {
  if (theModule == nullptr) {
    throw CodegenError({}, "Internal error: no LLVM module to verify ({})", contextLabel);
  }
  std::string err;
  raw_string_ostream os(err);
  if (verifyModule(*theModule, &os)) {
    os.flush();
    // Avoid fmt::format: LLVM diagnostic text can contain braces and break formatting.
    throw CodegenError({}, std::string("Invalid LLVM IR (") + contextLabel + "):\n" + err);
  }
}

auto Codegen::optimize(BuildProfile buildProfile) -> void {
  runOptimizationPipeline(*theModule, *targetMachine, buildProfile);
}

auto Codegen::moduleHasCoroutines(const llvm::Module& mod) -> bool {
  return llvm::any_of(mod, [](const llvm::Function& fn) -> bool {
    return fn.isPresplitCoroutine() || fn.getName().starts_with("llvm.coro.");
  });
}

auto Codegen::runOptimizationPipeline(llvm::Module& mod, llvm::TargetMachine& tm,
                                      BuildProfile profile) -> void {
  // Debug builds run no passes, except to lower `async` functions and the scheduler's resume of
  // one: LLVM turns a coroutine into its ramp and resume functions in the pipeline (the release
  // one includes those passes).
  bool const debugCoroutines = profile == BuildProfile::Debug && moduleHasCoroutines(mod);
  if (profile == BuildProfile::Debug && !debugCoroutines) {
    return;
  }
  llvm::LoopAnalysisManager lam;
  llvm::FunctionAnalysisManager fam;
  llvm::CGSCCAnalysisManager cgam;
  llvm::ModuleAnalysisManager mam;
  // --time-passes / --time-trace: LLVM's standard instrumentation times every pass.
  std::optional<llvm::PassInstrumentationCallbacks> pic;
  std::optional<llvm::StandardInstrumentations> instrumentation;
  if (llvm::TimePassesIsEnabled || llvm::timeTraceProfilerEnabled()) {
    pic.emplace();
    instrumentation.emplace(mod.getContext(), /*DebugLogging=*/false);
    instrumentation->registerCallbacks(*pic, &mam);
  }
  llvm::PipelineTuningOptions pto;
  // LLVM's default inline threshold at O3 (250) spends most of the optimizer's time on inlining
  // and re-simplifying; 150 compiled the release suite ~5% faster with no measurable change in
  // run time (100 slowed the string benchmark by 12%).
  constexpr int INLINE_THRESHOLD = 150;
  pto.InlinerThreshold = INLINE_THRESHOLD;
  llvm::PassBuilder pb(&tm, pto, std::nullopt, pic.has_value() ? &*pic : nullptr);
  pb.registerModuleAnalyses(mam);
  pb.registerCGSCCAnalyses(cgam);
  pb.registerFunctionAnalyses(fam);
  pb.registerLoopAnalyses(lam);
  pb.crossRegisterProxies(lam, fam, cgam, mam);
  if (!debugCoroutines && profile == BuildProfile::Release) {
    pb.registerLateLoopOptimizationsEPCallback(
        [](llvm::LoopPassManager& lpm, llvm::OptimizationLevel /*level*/) {
          lpm.addPass(LesmaLoopBoundsPass());
        });
    pb.registerVectorizerStartEPCallback(
        [](llvm::FunctionPassManager& fpm, llvm::OptimizationLevel /*level*/) {
          fpm.addPass(LesmaClearDeferredUnrollPass());
        });
  }
  // LLVM's standard pipeline: function simplification and CGSCC inlining (including the stdlib
  // functions imported available_externally), then loop and vectorization passes.
  if (!debugCoroutines && profile == BuildProfile::Release) {
    LesmaArcCallOptPass arcCallPass;
    if (!arcCallPass.run(mod, mam).areAllPreserved()) {
      mam.invalidate(mod, llvm::PreservedAnalyses::none());
    }
  }
  llvm::ModulePassManager mpm = debugCoroutines
                                    ? pb.buildO0DefaultPipeline(llvm::OptimizationLevel::O0)
                                    : pb.buildPerModuleDefaultPipeline(llvm::OptimizationLevel::O3);
  mpm.run(mod, mam);

  if (!debugCoroutines && profile == BuildProfile::Release) {
    // Run Lesma's ARC devirtualization + escape analysis / heap-to-stack promotion pass.
    // Only if it rewrites allocations/destructors do we run a cleanup pass so promoted stack slots
    // scalarize into pure CPU registers (LoopUnroll -> SROA -> InstCombine -> IndVarSimplify).
    LesmaArcOptPass arcPass;
    if (!arcPass.run(mod, mam).areAllPreserved()) {
      mam.invalidate(mod, llvm::PreservedAnalyses::none());
      llvm::FunctionPassManager fpm;
      fpm.addPass(llvm::SimplifyCFGPass());
      fpm.addPass(llvm::SROAPass(llvm::SROAOptions::ModifyCFG));
      fpm.addPass(llvm::InstCombinePass());
      fpm.addPass(llvm::DSEPass());
      fpm.addPass(llvm::LoopSimplifyPass());
      fpm.addPass(llvm::LCSSAPass());
      fpm.addPass(llvm::LoopUnrollPass(
          llvm::LoopUnrollOptions(3).setPartial(true).setRuntime(true).setPeeling(true)));
      fpm.addPass(llvm::SimplifyCFGPass());
      fpm.addPass(llvm::InstCombinePass());
      fpm.addPass(llvm::SROAPass(llvm::SROAOptions::ModifyCFG));
      fpm.addPass(llvm::InstCombinePass());
      fpm.addPass(llvm::GVNPass());
      fpm.addPass(llvm::DSEPass());
      fpm.addPass(llvm::createFunctionToLoopPassAdaptor(llvm::IndVarSimplifyPass()));
      fpm.addPass(llvm::InstCombinePass());
      fpm.addPass(llvm::SimplifyCFGPass());
      fpm.addPass(llvm::DSEPass());
      fpm.addPass(llvm::createFunctionToLoopPassAdaptor(llvm::LoopDeletionPass()));
      fpm.addPass(llvm::ADCEPass());
      fpm.addPass(llvm::SimplifyCFGPass());
      llvm::ModulePassManager postMpm;
      postMpm.addPass(llvm::createModuleToFunctionPassAdaptor(std::move(fpm)));
      postMpm.addPass(llvm::GlobalDCEPass());
      postMpm.run(mod, mam);
    }
  }
}

auto Codegen::writeFile(const std::string& path, llvm::StringRef contents) -> void {
  std::error_code err;
  llvm::raw_fd_ostream out(path, err);
  if (err) {
    throw CodegenError({}, "Error opening file {} for writing: {}", path, err.message());
  }
  out << contents;
}

auto Codegen::writeTemporaryFile(const llvm::Twine& prefix, llvm::StringRef suffix,
                                 const char* what, llvm::StringRef contents) -> std::string {
  llvm::SmallString<128> path;
  if (std::error_code const ec = llvm::sys::fs::createTemporaryFile(prefix, suffix, path)) {
    throw CodegenError({}, "Could not create temporary {}: {}", what, ec.message());
  }
  writeFile(path.str().str(), contents);
  return path.str().str();
}

auto Codegen::writeAndLinkExecutable(const std::string& output,
                                     std::vector<std::unique_ptr<llvm::MemoryBuffer>> objects)
    -> void {
  const llvm::Triple& triple = targetMachine->getTargetTriple();
  if (triple.isWasm()) {
    auto link = [&]() -> void { linkWasmExecutable(output, objects); };
    if (performanceTimer != nullptr) {
      performanceTimer->measure("Linking", link);
    } else {
      link();
    }
    return;
  }
  // The first partition is `<output>.o` (kept next to the executable for -g debug maps); the
  // others go to unique temporary files so concurrent compiles cannot collide.
  std::string const mainObject = output + ".o";
  writeFile(mainObject, objects.front()->getBuffer());
  for (size_t i = 1; i < objects.size(); ++i) {
    objectFiles.push_back(
        writeTemporaryFile("lesma-part", "o", "object file", objects[i]->getBuffer()));
  }
  if (triple.isOSLinux()) {
    objectFiles.push_back(
        writeTemporaryFile("lesma-start", "o", "object file", elfStartObject(triple)->getBuffer()));
  }
  if (triple.isOSDarwin()) {
    // The C libraries `func extern "lib"` names get stubs of their own; their symbols are not
    // libSystem's.
    llvm::StringSet<> librarySymbols;
    for (const std::string& library : programState->externLibraries) {
      const std::vector<std::string>& symbols = programState->externLibrarySymbols[library];
      for (const std::string& symbol : symbols) {
        librarySymbols.insert("_" + symbol);
      }
      libraryStubFiles.push_back(writeTemporaryFile("lesma-lib" + library, "tbd", "file",
                                                    darwinLibraryStub(library, symbols, triple)));
    }
    systemStubFile = writeTemporaryFile("lesma-libSystem", "tbd", "file",
                                        darwinSystemStub(objects, triple, librarySymbols));
  }
  if (performanceTimer != nullptr) {
    performanceTimer->measure("Linking", [&]() -> void { linkObjectFileWithLld(mainObject); });
  } else {
    linkObjectFileWithLld(mainObject);
  }
}

auto Codegen::darwinTbdStub(const llvm::Triple& triple, const std::string& installName, int version,
                            const std::vector<std::string>& symbols) -> std::string {
  auto quote = [](const std::string& text) -> std::string {
    std::string out = "'";
    for (char c : text) {
      out += c == '\'' ? std::string("''") : std::string(1, c);
    }
    return out + "'";
  };
  std::string const target = triple.getArchName().str() + "-macos";
  std::string stub = fmt::format("--- !tapi-tbd\ntbd-version: 4\ntargets: [ {} ]\n"
                                 "install-name: {}\n"
                                 "current-version: {}\ncompatibility-version: {}\n"
                                 "exports:\n  - targets: [ {} ]\n    symbols: [ ",
                                 target, quote(installName), version, version, target);
  for (size_t i = 0; i < symbols.size(); ++i) {
    stub += (i == 0 ? "" : ", ") + quote(symbols[i]);
  }
  return stub + " ]\n...\n";
}

auto Codegen::forEachObjectSymbol(const llvm::object::ObjectFile& object,
                                  llvm::function_ref<void(llvm::StringRef, bool)> fn) -> void {
  for (const llvm::object::SymbolRef& sym : object.symbols()) {
    llvm::Expected<uint32_t> flags = sym.getFlags();
    llvm::Expected<llvm::StringRef> name = sym.getName();
    if (!flags || !name) {
      llvm::consumeError(flags.takeError());
      llvm::consumeError(name.takeError());
      continue;
    }
    fn(*name, (*flags & llvm::object::SymbolRef::SF_Undefined) != 0U);
  }
}

auto Codegen::darwinLibraryStub(const std::string& library, const std::vector<std::string>& symbols,
                                const llvm::Triple& triple) -> std::string {
  // The install name is where dyld finds the library at launch: ask dyld where it loaded it
  // from (system libraries such as libcurl have no file on disk, only a shared-cache path).
  std::string const found = findExternLibrary(library);
  if (found.empty()) {
    throw CodegenError({}, "Could not find the C library '{}' to link against", library);
  }
  std::string installName = found;
  if (void* handle = dlopen(found.c_str(), RTLD_LAZY | RTLD_LOCAL); handle != nullptr) {
    for (const std::string& symbol : symbols) {
      Dl_info info{};
      if (void* address = dlsym(handle, symbol.c_str());
          address != nullptr && dladdr(address, &info) != 0 && info.dli_fname != nullptr) {
        installName = info.dli_fname;
        break;
      }
    }
    dlclose(handle);
  }
  std::vector<std::string> exported;
  exported.reserve(symbols.size());
  for (const std::string& symbol : symbols) {
    exported.push_back("_" + symbol);
  }
  return darwinTbdStub(triple, installName, 0, exported);
}

auto Codegen::darwinUnusedLibraryStubs(const std::string& executable) -> std::vector<std::string> {
  auto fileOrErr = llvm::object::ObjectFile::createObjectFile(executable);
  if (!fileOrErr) {
    llvm::consumeError(fileOrErr.takeError());
    return {};
  }
  llvm::StringSet<> imported;
  forEachObjectSymbol(*fileOrErr->getBinary(), [&imported](llvm::StringRef name, bool undefined) {
    if (undefined) {
      imported.insert(name);
    }
  });
  std::vector<std::string> unused;
  for (size_t i = 0; i < libraryStubFiles.size() && i < programState->externLibraries.size(); ++i) {
    const std::vector<std::string>& symbols =
        programState->externLibrarySymbols[programState->externLibraries[i]];
    if (std::ranges::none_of(symbols, [&imported](const std::string& symbol) -> bool {
          return imported.contains("_" + symbol);
        })) {
      unused.push_back(libraryStubFiles[i]);
    }
  }
  return unused;
}

auto Codegen::darwinSystemStub(const std::vector<std::unique_ptr<llvm::MemoryBuffer>>& objects,
                               const llvm::Triple& triple,
                               const llvm::StringSet<>& otherLibrarySymbols) -> std::string {
  llvm::StringSet<> defined;
  std::set<std::string> undefined; // sorted: the stub (and so the link) is deterministic
  for (const auto& object : objects) {
    auto fileOrErr = llvm::object::ObjectFile::createObjectFile(object->getMemBufferRef());
    if (!fileOrErr) {
      throw CodegenError({}, "Cannot read an object file to link: {}",
                         llvm::toString(fileOrErr.takeError()));
    }
    forEachObjectSymbol(**fileOrErr, [&](llvm::StringRef name, bool isUndefined) {
      if (isUndefined) {
        undefined.insert(name.str());
      } else {
        defined.insert(name);
      }
    });
  }
  // Lazy binding (without chained fixups) goes through dyld_stub_binder.
  undefined.insert("dyld_stub_binder");
  bool usesLesmaRt = false;
  for (const std::string& name : undefined) {
    if (name.starts_with("___lesma_rt_") || name.starts_with("__lesma_rt_")) {
      usesLesmaRt = true;
      break;
    }
  }
  if (usesLesmaRt) {
    // What the runtime library itself needs from libSystem (`malloc`, `realloc`, `malloc_size`),
    // read from the archive so a new runtime function cannot leave the stub behind.
    std::filesystem::path const rtPath = std::filesystem::path(runtimeLibraryDir()) / "liblesma_rt.a";
    auto buffer = llvm::MemoryBuffer::getFile(rtPath.string());
    if (!buffer) {
      throw CodegenError({}, "Cannot read {}: {}", rtPath.string(), buffer.getError().message());
    }
    auto archive = llvm::object::Archive::create((*buffer)->getMemBufferRef());
    if (!archive) {
      throw CodegenError({}, "Cannot read {}: {}", rtPath.string(),
                         llvm::toString(archive.takeError()));
    }
    llvm::Error err = llvm::Error::success();
    for (const llvm::object::Archive::Child& child : (*archive)->children(err)) {
      auto binary = child.getAsBinary();
      if (!binary) {
        llvm::consumeError(binary.takeError());
        continue;
      }
      if (auto* member = llvm::dyn_cast<llvm::object::ObjectFile>(binary->get())) {
        forEachObjectSymbol(*member, [&](llvm::StringRef name, bool isUndefined) {
          if (isUndefined) {
            undefined.insert(name.str());
          } else {
            defined.insert(name);
          }
        });
      }
    }
    if (err) {
      throw CodegenError({}, "Cannot read {}: {}", rtPath.string(), llvm::toString(std::move(err)));
    }
  }
  std::vector<std::string> exported;
  for (const std::string& name : undefined) {
    if (!defined.contains(name) && !otherLibrarySymbols.contains(name) &&
        !name.starts_with("___lesma_rt_") && !name.starts_with("__lesma_rt_")) {
      exported.push_back(name);
    }
  }
  return darwinTbdStub(triple, "/usr/lib/libSystem.B.dylib", 1, exported);
}

auto Codegen::removeIntermediateObjects(const std::string& mainObject) -> void {
  // Mach-O link leaves a debug map pointing at these .o paths; removing them
  // breaks lldb/dsymutil. Keep them when DWARF was requested.
  if (emitDebugInfo) {
    return;
  }
  std::ignore = llvm::sys::fs::remove(mainObject);
  for (const auto& obj : objectFiles) {
    std::ignore = llvm::sys::fs::remove(obj);
  }
}

auto Codegen::loadedLibraryPath(const char* soname) -> std::string {
#if defined(__linux__)
  // Already loaded into the compiler (it runs on glibc); dlopen otherwise finds it as ld.so does.
  void* handle = dlopen(soname, RTLD_LAZY | RTLD_NOLOAD);
  if (handle == nullptr) {
    handle = dlopen(soname, RTLD_LAZY);
  }
  if (handle == nullptr) {
    return {};
  }
  struct link_map* map = nullptr;
  std::string path;
  if (dlinfo(handle, RTLD_DI_LINKMAP, static_cast<void*>(&map)) == 0 && map != nullptr &&
      map->l_name != nullptr) {
    path = map->l_name;
  }
  dlclose(handle);
  return path;
#else
  (void) soname;
  return {};
#endif
}

auto Codegen::ownProgramInterpreter() -> std::string {
#if defined(__linux__)
  std::string interp;
  dl_iterate_phdr(
      [](struct dl_phdr_info* info, size_t /*size*/, void* data) -> int {
        // The first object is the executable itself.
        for (ElfW(Half) i = 0; i < info->dlpi_phnum; ++i) {
          if (info->dlpi_phdr[i].p_type == PT_INTERP) {
            *static_cast<std::string*>(data) = reinterpret_cast<const char*>( // NOLINT
                info->dlpi_addr + info->dlpi_phdr[i].p_vaddr);
          }
        }
        return 1;
      },
      &interp);
  return interp;
#else
  return {};
#endif
}

auto Codegen::elfStartupLinkArgs(const llvm::Triple& triple) -> ElfStartupLinkArgs {
  std::string interp = ownProgramInterpreter();
  if (interp.empty()) {
    // The psABI's paths (a statically linked compiler has no interpreter of its own).
    interp = triple.getArch() == llvm::Triple::x86_64 ? "/lib64/ld-linux-x86-64.so.2"
                                                      : "/lib/ld-linux-aarch64.so.1";
  }
  std::string const libc = loadedLibraryPath("libc.so.6");
  std::string const libm = loadedLibraryPath("libm.so.6");
  if (libc.empty()) {
    throw CodegenError({}, "Could not find the C library (libc.so.6) to link against");
  }
  ElfStartupLinkArgs out;
  out.before = {"-dynamic-linker", interp, "--eh-frame-hdr"};
  // libm only when the program uses it; the loader for libc.so.6's own references (_dl_*), as
  // glibc's libc.so linker script does.
  out.after = {libc, "--as-needed"};
  if (!libm.empty()) {
    out.after.push_back(libm);
  }
  out.after.insert(out.after.end(), {interp, "--no-as-needed"});
  if (!runtimeLibraryDir().empty()) {
    std::filesystem::path const builtins =
        std::filesystem::path(runtimeLibraryDir()) /
        ("libclang_rt.builtins-" + triple.getArchName().str() + ".a");
    std::error_code ec;
    if (std::filesystem::is_regular_file(builtins, ec)) {
      out.after.push_back(builtins.string());
    }
  }
  return out;
}

auto Codegen::elfStartObject(const llvm::Triple& triple) -> std::unique_ptr<llvm::MemoryBuffer> {
  llvm::LLVMContext ctx;
  llvm::Module mod("lesma-start", ctx);
  auto tm = createHostTargetMachine(llvm::CodeGenOptLevel::Default);
  mod.setTargetTriple(triple);
  mod.setDataLayout(tm->createDataLayout());
  // __libc_start_main(main, argc, argv, init, fini, rtld_fini, stack_end), with argc and argv
  // from the initial stack, rtld_fini from the loader and the frame/return registers cleared.
  if (triple.getArch() == llvm::Triple::x86_64) {
    mod.setModuleInlineAsm(llvm::StringRef(".text\n"
                                           ".globl _start\n"
                                           ".type _start,@function\n"
                                           "_start:\n"
                                           "  xorl %ebp, %ebp\n"
                                           "  movq %rdx, %r9\n"
                                           "  popq %rsi\n"
                                           "  movq %rsp, %rdx\n"
                                           "  andq $-16, %rsp\n"
                                           "  pushq %rax\n"
                                           "  pushq %rsp\n"
                                           "  xorl %r8d, %r8d\n"
                                           "  leaq __lesma_init(%rip), %rcx\n"
                                           "  leaq main(%rip), %rdi\n"
                                           "  callq *__libc_start_main@GOTPCREL(%rip)\n"
                                           "  hlt\n"));
  } else if (triple.getArch() == llvm::Triple::aarch64) {
    mod.setModuleInlineAsm(llvm::StringRef(".text\n"
                                           ".globl _start\n"
                                           ".type _start,%function\n"
                                           "_start:\n"
                                           "  mov x29, #0\n"
                                           "  mov x30, #0\n"
                                           "  mov x5, x0\n"
                                           "  ldr x1, [sp]\n"
                                           "  add x2, sp, #8\n"
                                           "  mov x6, sp\n"
                                           "  adrp x0, main\n"
                                           "  add x0, x0, :lo12:main\n"
                                           "  adrp x3, __lesma_init\n"
                                           "  add x3, x3, :lo12:__lesma_init\n"
                                           "  mov x4, #0\n"
                                           "  bl __libc_start_main\n"
                                           "  brk #0\n"));
  } else {
    throw CodegenError({}, "Linking executables for {} is not supported", triple.getArchName());
  }
  // void __lesma_init(int argc, char** argv, char** envp): call each .init_array entry with them.
  llvm::IRBuilder<> b(ctx);
  auto* ptrTy = b.getPtrTy();
  auto* initFnTy = llvm::FunctionType::get(b.getVoidTy(), {b.getInt32Ty(), ptrTy, ptrTy}, false);
  auto* init =
      llvm::Function::Create(initFnTy, llvm::GlobalValue::InternalLinkage, "__lesma_init", mod);
  llvm::appendToUsed(mod, {init});
  auto arrayBound = [&](const char* name) -> llvm::GlobalVariable* {
    auto* gv = new llvm::GlobalVariable(mod, ptrTy, true, llvm::GlobalValue::ExternalLinkage,
                                        nullptr, name);
    gv->setVisibility(llvm::GlobalValue::HiddenVisibility);
    return gv;
  };
  llvm::GlobalVariable* first = arrayBound("__init_array_start");
  llvm::GlobalVariable* last = arrayBound("__init_array_end");
  auto* entry = llvm::BasicBlock::Create(ctx, "entry", init);
  auto* loop = llvm::BasicBlock::Create(ctx, "loop", init);
  auto* body = llvm::BasicBlock::Create(ctx, "body", init);
  auto* done = llvm::BasicBlock::Create(ctx, "done", init);
  b.SetInsertPoint(entry);
  b.CreateBr(loop);
  b.SetInsertPoint(loop);
  llvm::PHINode* cur = b.CreatePHI(ptrTy, 2);
  cur->addIncoming(first, entry);
  b.CreateCondBr(b.CreateICmpEQ(cur, last), done, body);
  b.SetInsertPoint(body);
  llvm::Value* fn = b.CreateLoad(ptrTy, cur);
  b.CreateCall(initFnTy, fn, {init->getArg(0), init->getArg(1), init->getArg(2)});
  cur->addIncoming(b.CreateConstGEP1_64(ptrTy, cur, 1), body);
  b.CreateBr(loop);
  b.SetInsertPoint(done);
  b.CreateRetVoid();
  return emitObjectBuffer(mod, *tm);
}

void Codegen::linkObjectFileWithLld(const std::string& objFilename) {
  // The executable goes next to its object: `out/app.o` -> `out/app`. (Using the basename
  // here dropped the directory, so `-o dir/app` linked into the current directory.)
  llvm::StringRef outputRef(objFilename);
  outputRef.consume_back(".o");
  std::string const output = outputRef.str();

#ifdef __APPLE__
  constexpr bool DARWIN = true;
#else
  constexpr bool DARWIN = false;
#endif
  // The first argument selects LLD's flavor. Suppress linker warnings. Each import (stdlib
  // included) is its own object holding all of its code: drop what the program does not reach
  // (and, on macOS, a C library only the dead-stripped code called).
  std::vector<const char*> args{DARWIN ? "ld64.lld" : "ld.lld", "-w"};
  if (DARWIN) {
    args.insert(args.end(), {"-dead_strip", "-dead_strip_dylibs"});
  } else {
    args.push_back("--gc-sections");
  }
  // ld.lld links only what it is given: the C runtime a C compiler driver would add comes first.
  ElfStartupLinkArgs const startup =
      DARWIN ? ElfStartupLinkArgs{} : elfStartupLinkArgs(targetMachine->getTargetTriple());
  for (const auto& arg : startup.before) {
    args.push_back(arg.c_str());
  }
  args.insert(args.end(), {"-o", output.c_str(), objFilename.c_str()});
  for (const auto& obj : objectFiles) {
    args.push_back(obj.c_str());
  }
  // Link our Highway SIMD runtime archive (dead-stripped so unused kernels add zero bytes).
  std::string lesmaRtArchive;
  if (!runtimeLibraryDir().empty()) {
    std::filesystem::path const rtPath = std::filesystem::path(runtimeLibraryDir()) / "liblesma_rt.a";
    std::error_code ec;
    if (std::filesystem::is_regular_file(rtPath, ec)) {
      lesmaRtArchive = rtPath.string();
      args.push_back(lesmaRtArchive.c_str());
    }
  }
  // C libraries the program's `func extern "lib"` declarations name: on macOS the stubs made for
  // them (darwinLibraryStub), elsewhere the library itself (findExternLibrary).
  std::vector<std::string> libraryArgs;
  if (DARWIN) {
    libraryArgs = libraryStubFiles;
  } else {
    for (const auto& library : programState->externLibraries) {
      std::string path = findExternLibrary(library);
      if (path.empty()) {
        throw CodegenError({}, "Could not find the C library '{}' to link against", library);
      }
      libraryArgs.push_back(std::move(path));
    }
  }
  // macOS: the executable runs on macOS macosDeploymentTarget() and up, and links only
  // libSystem: the stub generated for it (no SDK needed). There is no SDK version either: use
  // the minimum. ELF: a library is needed only if the code --gc-sections keeps calls into it.
  std::string const arch = targetMachine->getTargetTriple().getArchName().str();
  if (DARWIN) {
    args.insert(args.end(), {"-arch", arch.c_str(), "-platform_version", "macos",
                             macosDeploymentTarget().c_str(), macosDeploymentTarget().c_str(),
                             systemStubFile.c_str()});
  } else if (!libraryArgs.empty()) {
    args.push_back("--as-needed");
  }
  for (const auto& arg : libraryArgs) {
    args.push_back(arg.c_str());
  }
  if (!DARWIN && !libraryArgs.empty()) {
    args.push_back("--no-as-needed");
  }
  for (const auto& arg : startup.after) {
    args.push_back(arg.c_str());
  }

  int retCode = runLld(args);
  // lld keeps a dylib that only dead-stripped code referenced (`import requests` without a
  // request still loaded libcurl at launch): link again without those the executable does not
  // import from.
  if (retCode == 0 && !libraryStubFiles.empty()) {
    std::vector<std::string> const unused = darwinUnusedLibraryStubs(output);
    if (!unused.empty()) {
      std::erase_if(args, [&unused](const char* arg) -> bool {
        return std::ranges::find(unused, arg) != unused.end();
      });
      retCode = runLld(args);
    }
  }
  if (!systemStubFile.empty()) {
    std::ignore = llvm::sys::fs::remove(systemStubFile);
  }
  for (const std::string& stub : libraryStubFiles) {
    std::ignore = llvm::sys::fs::remove(stub);
  }
  libraryStubFiles.clear();
  removeIntermediateObjects(objFilename);
  if (retCode != 0) {
    throw CodegenError({}, "Linking Failed");
  }
}

auto Codegen::runLld(const std::vector<const char*>& args) -> int {
#ifdef LESMA_LLD_SHIM
  // LLD lives in a module next to the compiler (see LldShim.cpp) so that runs which never link
  // do not load it, or the second copy of LLVM it depends on.
  using LinkFn = int(int, const char* const*);
  static LinkFn* linkFn = []() -> LinkFn* {
    std::string const exe = llvm::sys::fs::getMainExecutable(nullptr, nullptr);
    std::filesystem::path const exeDir = std::filesystem::path(exe).parent_path();
    std::string errors;
    for (const auto& candidate :
         {exeDir / LESMA_LLD_SHIM_FILE, exeDir / ".." / "lib" / LESMA_LLD_SHIM_FILE}) {
      void* handle = dlopen(candidate.c_str(), RTLD_NOW | RTLD_LOCAL);
      if (handle == nullptr) {
        errors += fmt::format("\n  {}: {}", candidate.string(), dlerror());
        continue;
      }
      if (void* sym = dlsym(handle, "lesmaLldLink"); sym != nullptr) {
        return reinterpret_cast<LinkFn*>(
            sym); // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
      }
      errors += fmt::format("\n  {}: missing lesmaLldLink", candidate.string());
    }
    throw CodegenError({}, "Could not load the LLD linker module:{}", errors);
  }();
  return linkFn(static_cast<int>(args.size()), args.data());
#else
  // The first argument (`ld64.lld`, `ld.lld`, `wasm-ld`) selects the driver.
  lld::Result const result = lld::lldMain(args, llvm::outs(), llvm::errs(),
                                          {
#if defined(__APPLE__)
                                              {.f = lld::Darwin, .d = &lld::macho::link},
#elif !defined(__EMSCRIPTEN__)
                                              {.f = lld::Gnu, .d = &lld::elf::link},
#endif
#ifdef LESMA_WASM_TARGET
                                              {.f = lld::Wasm, .d = &lld::wasm::link},
#endif
                                          });
  return result.retCode;
#endif
}

auto Codegen::prepareJit(std::vector<std::unique_ptr<llvm::MemoryBuffer>> objects) -> void {
  if (theJit == nullptr) {
    if (programState->jit == nullptr) {
      programState->jit = initializeJit();
    }
    theJit = programState->jit.get();
  }
  // Each object is added with only the symbols some object references (plus `main`) as its
  // interface: the stdlib's shipped objects define every function and generic instantiation
  // any program might use, and JITLink then drops what this program cannot reach instead of
  // allocating, fixing up and resolving all of it (JitUnreferencedSymbolPruner).
  llvm::orc::ExecutionSession& session = theJit->getExecutionSession();
  llvm::DenseSet<llvm::orc::SymbolStringPtr> referenced;
  referenced.insert(session.intern(theJit->mangle(topLevelFunc->getName())));
  std::vector<llvm::orc::MaterializationUnit::Interface> interfaces;
  interfaces.reserve(objects.size());
  for (const auto& obj : objects) {
    auto interfaceOrErr = llvm::orc::getObjectFileInterface(session, obj->getMemBufferRef());
    if (!interfaceOrErr) {
      throw CodegenError({}, std::string("JIT could not read an object file: ") +
                                 llvmErrorToString(interfaceOrErr.takeError()));
    }
    auto fileOrErr = llvm::object::ObjectFile::createObjectFile(obj->getMemBufferRef());
    if (!fileOrErr) {
      throw CodegenError({}, std::string("JIT could not read an object file: ") +
                                 llvmErrorToString(fileOrErr.takeError()));
    }
    forEachObjectSymbol(**fileOrErr, [&](llvm::StringRef name, bool undefined) {
      if (undefined) {
        referenced.insert(session.intern(name));
      }
    });
    interfaces.push_back(std::move(*interfaceOrErr));
  }
  llvm::orc::JITDylib& mainJd = theJit->getMainJITDylib();
  if (!programState->externLibraries.empty()) {
    std::unordered_map<std::string, std::string> libraryOfSymbol;
    for (const auto& [library, names] : programState->externLibrarySymbols) {
      for (const std::string& name : names) {
        libraryOfSymbol.emplace(theJit->mangle(name), library);
      }
    }
    mainJd.addGenerator(std::make_unique<ExternLibraryGenerator>(
        std::move(libraryOfSymbol), theJit->getDataLayout().getGlobalPrefix()));
  }
  for (size_t i = 0; i < objects.size(); ++i) {
    llvm::orc::MaterializationUnit::Interface& interface = interfaces[i];
    llvm::orc::SymbolFlagsMap kept;
    for (const auto& [name, flags] : interface.SymbolFlags) {
      if (referenced.contains(name) || name == interface.InitSymbol) {
        kept[name] = flags;
      }
    }
    interface.SymbolFlags = std::move(kept);
    if (llvm::Error addErr = theJit->getObjTransformLayer().add(mainJd, std::move(objects[i]),
                                                                std::move(interface))) {
      // Concatenate: LLVM error text may contain characters that break fmt::format placeholders.
      throw CodegenError({}, std::string("JIT addObjectFile failed: ") +
                                 llvmErrorToString(std::move(addErr)));
    }
  }
  Expected<ExecutorAddr> mainFuncOrErr = theJit->lookup(topLevelFunc->getName());
  if (!mainFuncOrErr) {
    throw CodegenError({}, std::string("Couldn't find top-level function '") +
                               topLevelFunc->getName().str() +
                               "': " + llvmErrorToString(mainFuncOrErr.takeError()));
  }
  mainFuncAddress = mainFuncOrErr->toPtr<MainFnTy>();
}

auto Codegen::executeJit(const std::vector<std::string>& args) -> int {
  if (mainFuncAddress == nullptr) {
    throw CodegenError({}, "Main function address not found, did you prepare JIT?\n");
  }
  // C's argv: writable strings, terminated by a null pointer.
  std::vector<std::string> storage = args.empty() ? std::vector<std::string>{filename} : args;
  std::vector<char*> argv;
  argv.reserve(storage.size() + 1U);
  for (auto& arg : storage) {
    argv.push_back(arg.data());
  }
  argv.push_back(nullptr);
  return mainFuncAddress(static_cast<int>(storage.size()), argv.data());
}

auto Codegen::run() -> void {
  std::unique_ptr<lesma::Value> result;
  collectTraitMetadataFromAst();
  // Load implicit stdlib modules once so every module has base (including list) helpers.
  // Done here (not in constructor) to avoid re-entrancy when creating Codegens for imported
  // modules.
  std::vector<std::string> const implicitStdlibModules = {
      std::string{codegen::runtime::IMPLICIT_STDLIB_MODULE}};
  // The prelude does not import itself.
  if (!Stdlib::isPrelude(filename)) {
    for (const auto& moduleName : implicitStdlibModules) {
      compileModule(llvm::SMRange(), Stdlib::modulePath(moduleName), std::string(moduleName), true,
                    true, {});
    }
  }

  deferStack.emplace_back();
  pushDeferBaseline();
  pushArcOwnedSlotFrame();
  if (parser->getAst() != nullptr) {
    setDebugLoc(parser->getAst()->getSpan());
  }
  result = parser->getAst()->accept(*this);

  auto instrs = deferStack.back();
  deferStack.pop_back();
  deferBaselineStack.pop();

  runDeferredStatements(instrs);

  // The prelude defines the float formatters every module calls (see
  // getOrCreateFloatTextFunction), whether or not its own code uses them.
  if (Stdlib::isPrelude(filename) && !declarationsOnly) {
    getOrCreateFloatTextFunction(false);
    getOrCreateFloatTextFunction(true);
  }

  // Define the function bodies (index-based: specializeFunction may append
  // new prototypes while we iterate, e.g. when combine<int> triggers add<int>). A module whose
  // objects come from the stdlib object cache only needs the declarations made so far.
  if (declarationsOnly) {
    prototypes.clear();
    lambdaPrototypes.clear();
    syntheticConstructorBodies.clear();
    syntheticEnumMethodBodies.clear();
  }
  // The main module defines a generic class method for a specialization only once something
  // calls it (no other module can reference the main module's code): `list<int>` has dozens of
  // methods and a program uses a few. Bodies add calls, so this runs to a fixpoint. Imports
  // define every method, since the modules that import them may call any.
  std::vector<size_t> unusedMethods;
  size_t pi = 0;
  size_t li = 0;
  size_t si = 0;
  size_t ei = 0;
  bool definedSomething = true;
  while (definedSomething) {
    definedSomething = false;
    for (; pi < prototypes.size(); ++pi) {
      if (isMain && isUnusedSpecializedMethod(std::get<0>(prototypes[pi]))) {
        unusedMethods.push_back(pi);
        continue;
      }
      definedSomething = true;
      defineMethodPrototype(result, pi);
    }
    for (size_t ui = 0; ui < unusedMethods.size();) {
      if (isUnusedSpecializedMethod(std::get<0>(prototypes[unusedMethods[ui]]))) {
        ++ui;
        continue;
      }
      size_t const index = unusedMethods[ui];
      unusedMethods.erase(unusedMethods.begin() + static_cast<std::ptrdiff_t>(ui));
      definedSomething = true;
      defineMethodPrototype(result, index);
    }

    for (; li < lambdaPrototypes.size(); ++li) {
      definedSomething = true;
      auto* fn = lambdaPrototypes[li].first;
      const LambdaExpr* lam = lambdaPrototypes[li].second;
      auto savedGenerics = currentGenericTypes;
      if (auto env = specializationEnvs.find(fn); env != specializationEnvs.end()) {
        currentGenericTypes = env->second;
      }
      defineLambdaFunction(result, fn, lam);
      currentGenericTypes = std::move(savedGenerics);
    }

    for (; si < syntheticConstructorBodies.size(); ++si) {
      definedSomething = true;
      lesma::Value* ctorSym = syntheticConstructorBodies[si].first;
      const Class* cls = syntheticConstructorBodies[si].second;
      auto savedGenerics = currentGenericTypes;
      if (auto env = specializationEnvs.find(ctorSym); env != specializationEnvs.end()) {
        currentGenericTypes = env->second;
      } else if (auto clsEnv = specializedClassTypeEnvs.find(firstParameterClassType(ctorSym));
                 clsEnv != specializedClassTypeEnvs.end()) {
        currentGenericTypes = clsEnv->second;
      }
      defineSynthesizedClassConstructor(result, ctorSym, cls);
      currentGenericTypes = std::move(savedGenerics);
    }
    for (; ei < syntheticEnumMethodBodies.size(); ++ei) {
      definedSomething = true;
      auto savedGenerics = currentGenericTypes;
      if (const auto* env =
              specializedNominalEnvFor(result, syntheticEnumMethodBodies[ei].enumType);
          env != nullptr) {
        currentGenericTypes = *env;
      }
      defineSyntheticEnumMethod(result, syntheticEnumMethodBodies[ei]);
      currentGenericTypes = std::move(savedGenerics);
    }
  }
  // Methods nothing calls stay declarations, which StripDeadPrototypes removes.

  reportUsedUncompilableSpecializations();

  // Return 0 for top-level function. Debug locations must use topLevelFunc's DISubprogram:
  // setDebugLoc takes the scope from the insert block, which until now may still be in the last
  // method defined above (a synthesized enum method), so set it only once inside topLevelFunc.
  llvm::SMRange const topLevelSpan =
      parser->getAst() != nullptr ? parser->getAst()->getSpan() : llvm::SMRange();
  auto savedIp = builder->saveIP();
  auto* finalBlock =
      llvm::BasicBlock::Create(theModule->getContext(), "top.level.return", topLevelFunc);
  for (llvm::BasicBlock& block : *topLevelFunc) {
    if (&block != finalBlock && !block.hasTerminator()) {
      builder->SetInsertPoint(&block);
      setDebugLoc(topLevelSpan);
      builder->CreateBr(finalBlock);
    }
  }
  builder->restoreIP(savedIp);
  builder->SetInsertPoint(finalBlock);
  setDebugLoc(topLevelSpan);
  emitReleaseCurrentArcOwnedSlots();
  llvm::Function* cleanupFn = getOrCreateModuleCleanupFunction();
  if (isMain) {
    // Worker threads that wait for work are stopped first. A task that still runs may use any
    // module variable: then they are left alone (the program ends without waiting for it, and
    // the live-object count of --arc-debug would mean nothing).
    llvm::Value* quiet = emitThreadExitHookCall();
    auto* releaseBlock = createBlock("exit.release", topLevelFunc);
    auto* busyBlock = createBlock("exit.busy", topLevelFunc);
    auto* returnBlock = createBlock("exit.return", topLevelFunc);
    builder->CreateCondBr(quiet, releaseBlock, busyBlock);
    builder->SetInsertPoint(releaseBlock);
    emitCallPendingModuleFinis();
    emitCallPendingModuleInits();
    if (cleanupFn != nullptr) {
      builder->CreateCall(cleanupFn);
    }
    if (emitArcDebug) {
      builder->CreateCall(getOrCreateArcDebugReportFunction());
    }
    builder->CreateBr(returnBlock);
    builder->SetInsertPoint(busyBlock);
    if (emitArcDebug) {
      emitPrintf({builder->CreateGlobalString(
          "[arc] live objects: not counted (tasks were still running or waiting)\n", "arc.debug.busy")});
    }
    builder->CreateBr(returnBlock);
    builder->SetInsertPoint(returnBlock);
  }
  // The program's exit code: what its `@main` function returned, else 0.
  builder->CreateRet(programExitCode != nullptr
                         ? static_cast<llvm::Value*>(builder->CreateLoad(
                               builder->getInt64Ty(), programExitCode, "exit.code"))
                         : ConstantInt::getSigned(builder->getInt64Ty(), 0));
  popArcOwnedSlotFrame(false);

  finalizeDebugMetadata();
  if (isMain) {
    prepareProgramModules();
  }
}

auto Codegen::markOdrDefinitions(llvm::Module& mod) -> void {
  // Generic instantiations (mangled with a `|<type args>` binding suffix), per-type ARC helpers,
  // vtables and type infos are emitted by every module that needs them. Modules share their
  // Lesma types, so the same name always denotes the same code: weak_odr lets the linker keep
  // one copy (as for C++ template instantiations) while a module optimized on its own still
  // emits it for the other objects that reference it (linkonce_odr would let it drop them).
  auto isOdr = [](llvm::StringRef name) -> bool {
    return name.starts_with("__lesma_arc_") || name.contains('|') ||
           name.starts_with("lesma.vt.") || name.starts_with("lesma.any.typeinfo");
  };
  for (llvm::Function& fn : mod) {
    if (!fn.isDeclaration() && (isOdr(fn.getName()) || fn.hasLinkOnceODRLinkage())) {
      fn.setLinkage(llvm::GlobalValue::WeakODRLinkage);
      fn.setVisibility(llvm::GlobalValue::HiddenVisibility);
    }
  }
  for (llvm::GlobalVariable& gv : mod.globals()) {
    if (!gv.isDeclaration() && gv.hasLinkOnceODRLinkage()) {
      gv.setLinkage(llvm::GlobalValue::WeakODRLinkage);
      gv.setVisibility(llvm::GlobalValue::HiddenVisibility);
    }
  }
}

auto Codegen::useFusedMultiplyAddInstruction(llvm::Module& mod) -> void {
  // C's fma, `math.fma`: LLVM knows its meaning only as the intrinsic, which is one instruction
  // where the CPU has it and this same library call where it has not.
  llvm::Function* fma = mod.getFunction("fma");
  llvm::Type* doubleTy = llvm::Type::getDoubleTy(mod.getContext());
  if (fma == nullptr || !fma->isDeclaration() ||
      fma->getFunctionType() !=
          llvm::FunctionType::get(doubleTy, {doubleTy, doubleTy, doubleTy}, false)) {
    return;
  }
  llvm::Function* intrinsic =
      llvm::Intrinsic::getOrInsertDeclaration(&mod, llvm::Intrinsic::fma, {doubleTy});
  for (llvm::User* user : llvm::make_early_inc_range(fma->users())) {
    if (auto* call = llvm::dyn_cast<llvm::CallInst>(user);
        call != nullptr && call->getCalledFunction() == fma) {
      call->setCalledFunction(intrinsic);
      call->setAttributes(intrinsic->getAttributes());
    }
  }
  if (fma->use_empty()) {
    fma->eraseFromParent();
  }
}

auto Codegen::prepareProgramModules() -> void {
  useFusedMultiplyAddInstruction(*theModule);
  for (auto& mod : linkedImports) {
    useFusedMultiplyAddInstruction(*mod);
  }
  if (targetMachine->getTargetTriple().isWasm()) {
    // Before the modules are linked or import each other's bodies: all of them then declare a C
    // function with the type its library gives it.
    if (wasmRuntimeDir().empty()) {
      throw CodegenError({}, "The WebAssembly runtime libraries (lesma-runtime/wasm) were not "
                             "found beside the compiler; build them with "
                             "scripts/build-wasm-runtime.sh");
    }
    adaptExternsToWasmLibraries(*theModule);
    for (auto& mod : linkedImports) {
      adaptExternsToWasmLibraries(*mod);
    }
  }
  for (auto& mod : linkedImports) {
    markOdrDefinitions(*mod);
  }
  // Separate objects pay off when the imports' objects are reused from the cache: a release
  // build of an edited program then only re-optimizes its own module. Without the cache, or in
  // debug builds where nothing is optimized, one linked module is faster: dead-code elimination
  // drops the imports' code the program does not use before anything is compiled.
  bool const perModule = profile == BuildProfile::Release && objectCacheDir().has_value();
  // Drop unused declarations first (imported stdlib modules expose ~150+ declarations, most of
  // which small programs never call) so neither dropDefinitionsImportsProvide nor
  // importInlinableDefinitions wastes work scanning or reading shipped bitcode for dead symbols.
  for (llvm::Function& fn : llvm::make_early_inc_range(*theModule)) {
    if (fn.isDeclaration() && fn.use_empty()) {
      fn.eraseFromParent();
    }
  }
  bool const hasUsedExternalDeclOrOdr = llvm::any_of(*theModule, [](const llvm::Function& fn) {
    if (fn.isIntrinsic()) {
      return false;
    }
    if (fn.isDeclaration()) {
      return !fn.use_empty();
    }
    llvm::StringRef const name = fn.getName();
    return name.starts_with("__lesma_arc_") || name.contains('|');
  }) || llvm::any_of(theModule->globals(), [](const llvm::GlobalVariable& gv) {
    return !gv.isDeclaration() && gv.hasLinkOnceODRLinkage();
  });
  auto ensureShippedIrLoaded = [&]() -> void {
    if (!hasUsedExternalDeclOrOdr) {
      return;
    }
    // Load shipped stdlib IR in deterministic `linkedImports` order: reading bitcode into the
    // shared LLVMContext interns struct types in read order, so iterating `stdlibObjects`
    // (an unordered_map keyed by Module*) would vary the program's bitcode and object-cache key.
    for (const auto& mod : linkedImports) {
      auto it = programState->stdlibObjects.find(mod.get());
      if (it != programState->stdlibObjects.end() && it->second.hasOptimizedIr &&
          it->second.optimizedIr == nullptr) {
        it->second.optimizedIr = readStdlibIr(it->second.path);
      }
    }
  };
  if (!perModule) {
    markOdrDefinitions(*theModule);
    llvm::Linker linker(*theModule);
    // Stdlib modules stay separate: their objects are compiled once and reused (see
    // stdlibObjectPath); the rest of the program is one module.
    std::vector<std::unique_ptr<llvm::Module>> separate;
    for (auto& mod : linkedImports) {
      if (programState->stdlibObjects.contains(mod.get())) {
        separate.push_back(std::move(mod));
        continue;
      }
      if (linker.linkInModule(std::move(mod))) {
        throw CodegenError({}, "Internal error: could not link imported module IR");
      }
    }
    linkedImports = std::move(separate);
    if (!linkedImports.empty() && hasUsedExternalDeclOrOdr) {
      ensureShippedIrLoaded();
      dropDefinitionsImportsProvide();
    }
  } else if (hasUsedExternalDeclOrOdr) {
    ensureShippedIrLoaded();
    dropDefinitionsImportsProvide();
  }
  defineArcThreadsActiveFlag();
  // `main` is the program's only entry point (it runs the module initializers too), so the rest
  // of the program module may be inlined or dropped. The stdlib's objects read the threads flag.
  llvm::internalizeModule(*theModule, [](const llvm::GlobalValue& gv) -> bool {
    llvm::StringRef const name = gv.getName();
    return name == "main" || name == llvm::StringRef(codegen::runtime::PROGRAM_ARGC) ||
           name == llvm::StringRef(codegen::runtime::PROGRAM_ARGV) ||
           name == llvm::StringRef(codegen::runtime::PROGRAM_ARG) ||
           name == llvm::StringRef(codegen::runtime::ARC_THREADS_ACTIVE) ||
           name == llvm::StringRef(codegen::runtime::THREAD_EXIT_HOOK);
  });
  bool const shippedStdlibIr =
      llvm::any_of(programState->stdlibObjects,
                   [](const auto& entry) -> bool { return entry.second.optimizedIr != nullptr; });
  if ((perModule || shippedStdlibIr) && !emitDebugInfo && hasUsedExternalDeclOrOdr) {
    importInlinableDefinitions(*theModule);
    annotateShippedDeclarations();
    // Cloning across modules adds an (empty) llvm.dbg.cu, which reads back from bitcode as
    // malformed debug info and prints a warning; there is no debug info without -g anyway.
    llvm::StripDebugInfo(*theModule);
  }
  importInlinableDefinitionsIntoImports();
  bool const hasUnusedInternalDefs = llvm::any_of(*theModule, [](const llvm::Function& fn) {
    return !fn.isDeclaration() && fn.hasLocalLinkage() && fn.use_empty();
  }) || llvm::any_of(theModule->globals(), [](const llvm::GlobalVariable& gv) {
    return !gv.isDeclaration() && gv.hasLocalLinkage() && gv.use_empty();
  });
  if (hasUnusedInternalDefs) {
    llvm::ModuleAnalysisManager mam;
    llvm::PassBuilder pb(targetMachine);
    pb.registerModuleAnalyses(mam);
    llvm::ModulePassManager mpm;
    mpm.addPass(llvm::GlobalDCEPass());
    mpm.addPass(llvm::StripDeadPrototypesPass());
    mpm.run(*theModule, mam);
  } else {
    for (llvm::Function& fn : llvm::make_early_inc_range(*theModule)) {
      if (fn.isDeclaration() && fn.use_empty()) {
        fn.eraseFromParent();
      }
    }
  }
  if (targetMachine->getTargetTriple().isWasm()) {
    // What the C runtime calls for a `main` that takes arguments (clang names it so too), with
    // C's `int` result: WebAssembly checks the signature.
    if (llvm::Function* mainFn = theModule->getFunction("main")) {
      llvm::IRBuilder<> entry(theModule->getContext());
      auto* i32 = entry.getInt32Ty();
      llvm::Function* cMain = llvm::Function::Create(
          llvm::FunctionType::get(i32, mainFn->getFunctionType()->params(), false),
          llvm::GlobalValue::ExternalLinkage, "__main_argc_argv", *theModule);
      mainFn->setLinkage(llvm::GlobalValue::InternalLinkage);
      entry.SetInsertPoint(llvm::BasicBlock::Create(theModule->getContext(), "entry", cMain));
      llvm::Value* code = entry.CreateCall(mainFn, {cMain->getArg(0), cMain->getArg(1)});
      entry.CreateRet(mainFn->getReturnType()->isVoidTy()
                          ? static_cast<llvm::Value*>(entry.getInt32(0))
                          : entry.CreateSExtOrTrunc(code, i32));
    }
  }
  if (emitDebugInfo) {
    // Private symbols are assembler-local: Mach-O drops them from the symbol table, so the
    // debugger's debug map cannot tie their DWARF to code (no breakpoints on `func add`).
    // Internal linkage is just as local to the object but keeps the symbol.
    keepDebuggableSymbols(*theModule);
    for (auto& mod : linkedImports) {
      keepDebuggableSymbols(*mod);
    }
  }
}

auto Codegen::keepDebuggableSymbols(llvm::Module& mod) -> void {
  for (llvm::Function& fn : mod) {
    if (fn.hasPrivateLinkage() && fn.getSubprogram() != nullptr) {
      fn.setLinkage(GlobalValue::InternalLinkage);
    }
  }
}

auto Codegen::dropDefinitionsImportsProvide() -> void {
  // Generic instantiations and ARC helpers the program shares with an import (both emit
  // `dict<str, JsonValue>` methods, say) are identical code: use the import's copy, which is
  // compiled and cached with the import, instead of optimizing another one in every program.
  // Small ones come back as available_externally bodies for inlining.
  llvm::StringSet<> provided;
  llvm::StringSet<> providedGlobals;
  for (llvm::Module* mod : importDefinitionSources()) {
    for (const llvm::Function& fn : *mod) {
      if (!fn.isDeclaration() && fn.hasWeakODRLinkage()) {
        provided.insert(fn.getName());
      }
    }
    for (const llvm::GlobalVariable& gv : mod->globals()) {
      if (!gv.isDeclaration() && gv.hasWeakODRLinkage()) {
        providedGlobals.insert(gv.getName());
      }
    }
  }
  // ODR globals (type infos, vtables) must be one object program-wide: `is` compares type info
  // addresses. The program would otherwise internalize its own copy.
  for (llvm::GlobalVariable& gv : theModule->globals()) {
    if (gv.isDeclaration() || !gv.hasLinkOnceODRLinkage() ||
        !providedGlobals.contains(gv.getName())) {
      continue;
    }
    gv.setInitializer(nullptr);
    gv.setLinkage(llvm::GlobalValue::ExternalLinkage);
    gv.setVisibility(llvm::GlobalValue::HiddenVisibility);
  }
  if (provided.empty()) {
    return;
  }
  auto isOdrName = [](llvm::StringRef name) -> bool {
    return name.starts_with("__lesma_arc_") || name.contains('|');
  };
  for (llvm::Function& fn : *theModule) {
    if (fn.isDeclaration() || !isOdrName(fn.getName()) || !provided.contains(fn.getName())) {
      continue;
    }
    fn.deleteBody();
    fn.setLinkage(llvm::GlobalValue::ExternalLinkage);
    fn.setVisibility(llvm::GlobalValue::HiddenVisibility);
  }
}

auto Codegen::collectReferencedGlobals(const llvm::Function& fn,
                                       llvm::SmallPtrSetImpl<const llvm::GlobalValue*>& out)
    -> void {
  llvm::SmallVector<const llvm::Constant*, 16> pending;
  llvm::SmallPtrSet<const llvm::Constant*, 32> seen;
  for (const llvm::BasicBlock& bb : fn) {
    for (const llvm::Instruction& inst : bb) {
      for (const llvm::Value* op : inst.operands()) {
        if (const auto* c = llvm::dyn_cast<llvm::Constant>(op)) {
          pending.push_back(c);
        }
      }
    }
  }
  while (!pending.empty()) {
    const llvm::Constant* c = pending.pop_back_val();
    if (!seen.insert(c).second) {
      continue;
    }
    if (const auto* gv = llvm::dyn_cast<llvm::GlobalValue>(c)) {
      out.insert(gv);
      continue;
    }
    for (const llvm::Value* op : c->operands()) {
      if (const auto* inner = llvm::dyn_cast<llvm::Constant>(op)) {
        pending.push_back(inner);
      }
    }
  }
}

auto Codegen::importDefinitionSources() const -> std::vector<llvm::Module*> {
  std::vector<llvm::Module*> sources;
  for (const auto& mod : linkedImports) {
    auto stdlib = programState->stdlibObjects.find(mod.get());
    if (stdlib != programState->stdlibObjects.end() && stdlib->second.optimizedIr != nullptr) {
      sources.push_back(stdlib->second.optimizedIr.get());
    } else {
      sources.push_back(mod.get());
    }
  }
  return sources;
}

auto Codegen::annotateShippedDeclarations() -> void {
  // Only exact definitions: another copy of an ODR function (weak_odr) may be the one linked,
  // and LLVM does not infer attributes from those either.
  static constexpr llvm::Attribute::AttrKind FUNCTION_ATTRIBUTES[] = {
      llvm::Attribute::NoUnwind, llvm::Attribute::WillReturn, llvm::Attribute::NoFree,
      llvm::Attribute::NoSync,   llvm::Attribute::NoRecurse,  llvm::Attribute::MustProgress};
  static constexpr llvm::Attribute::AttrKind PARAMETER_ATTRIBUTES[] = {
      llvm::Attribute::ReadOnly, llvm::Attribute::ReadNone, llvm::Attribute::WriteOnly,
      llvm::Attribute::NoAlias,  llvm::Attribute::NonNull,  llvm::Attribute::NoUndef};
  std::vector<llvm::Module*> shipped;
  for (const auto& mod : linkedImports) {
    if (auto stdlib = programState->stdlibObjects.find(mod.get());
        stdlib != programState->stdlibObjects.end() && stdlib->second.optimizedIr != nullptr) {
      shipped.push_back(stdlib->second.optimizedIr.get());
    }
  }
  for (llvm::Function& decl : *theModule) {
    if (!decl.isDeclaration() || decl.isIntrinsic() || decl.use_empty()) {
      continue;
    }
    for (llvm::Module* mod : shipped) {
      llvm::Function* def = mod->getFunction(decl.getName());
      if (def == nullptr || def->isDeclaration() || !def->isDefinitionExact() ||
          def->getFunctionType() != decl.getFunctionType() ||
          def->getCallingConv() != decl.getCallingConv()) {
        continue;
      }
      decl.setMemoryEffects(decl.getMemoryEffects() & def->getMemoryEffects());
      for (llvm::Attribute::AttrKind kind : FUNCTION_ATTRIBUTES) {
        if (def->hasFnAttribute(kind)) {
          decl.addFnAttr(kind);
        }
      }
      for (unsigned i = 0; i < decl.arg_size(); ++i) {
        for (llvm::Attribute::AttrKind kind : PARAMETER_ATTRIBUTES) {
          if (def->hasParamAttribute(i, kind)) {
            decl.addParamAttr(i, kind);
          }
        }
        if (def->hasParamAttribute(i, llvm::Attribute::Captures)) {
          decl.removeParamAttr(i, llvm::Attribute::Captures);
          decl.addParamAttr(i, def->getParamAttribute(i, llvm::Attribute::Captures));
        }
      }
      for (llvm::Attribute::AttrKind kind :
           {llvm::Attribute::NoAlias, llvm::Attribute::NonNull, llvm::Attribute::NoUndef}) {
        if (def->hasRetAttribute(kind)) {
          decl.addRetAttr(kind);
        }
      }
      break;
    }
  }
}

auto Codegen::importInlinableDefinitionsIntoImports() -> void {
  // Imports call each other (and the prelude above all: `json` reads its text with
  // `str.byteAt`, every module indexes lists) through declarations too. An import that is
  // compiled here, not taken from the stdlib's shipped objects, gets the same small bodies the
  // program does; without them a parser's inner loop was a call per byte.
  if (profile != BuildProfile::Release || emitDebugInfo) {
    return;
  }
  std::vector<llvm::Module*> compiled;
  for (const auto& mod : linkedImports) {
    auto stdlib = programState->stdlibObjects.find(mod.get());
    if (stdlib != programState->stdlibObjects.end() && !stdlib->second.objects.empty()) {
      continue;
    }
    if (llvm::any_of(*mod, [](const llvm::Function& fn) -> bool { return !fn.isDeclaration(); })) {
      compiled.push_back(mod.get());
    }
  }
  if (compiled.empty() || linkedImports.size() < 2) {
    return;
  }
  // Load shipped stdlib IR in deterministic `linkedImports` order (see ensureShippedIrLoaded).
  for (const auto& mod : linkedImports) {
    auto it = programState->stdlibObjects.find(mod.get());
    if (it != programState->stdlibObjects.end() && it->second.hasOptimizedIr &&
        it->second.optimizedIr == nullptr && !it->second.objects.empty()) {
      it->second.optimizedIr = readStdlibIr(it->second.path);
    }
  }
  for (llvm::Module* mod : compiled) {
    importInlinableDefinitions(*mod);
    llvm::StripDebugInfo(*mod);
  }
}

auto Codegen::importInlinableDefinitions(llvm::Module& dest) -> void {
  // ThinLTO-style function import: the program calls into imports through declarations, which
  // keeps the stdlib objects independent of the program (and cacheable) but hides small helpers
  // (`str.len`, `print`, list accessors) from the inliner. Copy the bodies of small callees into
  // the program as available_externally: the optimizer may inline them and then drops the
  // copies; calls it keeps go to the import's own object.
  constexpr unsigned MAX_IMPORTED_INSTRUCTIONS = 60;
  constexpr int IMPORT_ROUNDS = 2; // also bring in what imported bodies call
  std::vector<llvm::Module*> sources = importDefinitionSources();
  for (const auto& mod : linkedImports) {
    // An import takes bodies from the other imports, never from its own shipped IR.
    if (mod.get() == &dest) {
      auto stdlib = programState->stdlibObjects.find(mod.get());
      std::erase(sources, stdlib != programState->stdlibObjects.end() &&
                                  stdlib->second.optimizedIr != nullptr
                              ? stdlib->second.optimizedIr.get()
                              : mod.get());
    }
  }
  for (int round = 0; round < IMPORT_ROUNDS; ++round) {
    bool importedAny = false;
    std::vector<llvm::Function*> declarations;
    for (llvm::Function& fn : dest) {
      if (fn.isDeclaration() && !fn.isIntrinsic() && !fn.use_empty()) {
        declarations.push_back(&fn);
      }
    }
    for (llvm::Function* destFn : declarations) {
      for (llvm::Module* src : sources) {
        llvm::Function* srcFn = src->getFunction(destFn->getName());
        if (srcFn == nullptr || srcFn->hasLocalLinkage() ||
            srcFn->getFunctionType() != destFn->getFunctionType()) {
          continue;
        }
        // Shipped stdlib IR is read lazily: read a body only when it is a candidate.
        if (srcFn->isMaterializable()) {
          if (llvm::Error err = srcFn->materialize()) {
            llvm::consumeError(std::move(err));
            continue;
          }
        }
        if (srcFn->isDeclaration()) {
          continue;
        }
        if (srcFn->getInstructionCount() <= MAX_IMPORTED_INSTRUCTIONS) {
          importedAny |= importDefinitionInto(*srcFn, *destFn);
        }
        break;
      }
    }
    if (!importedAny) {
      break;
    }
  }
}

auto Codegen::importDefinitionInto(llvm::Function& srcFn, llvm::Function& destFn) -> bool {
  llvm::Module& dest = *destFn.getParent();
  llvm::SmallPtrSet<const llvm::GlobalValue*, 16> referenced;
  collectReferencedGlobals(srcFn, referenced);
  // By name: a pointer set's order differs from run to run, and the declarations made below
  // follow it, so the program's IR (and its object-cache key) would differ every run.
  std::vector<const llvm::GlobalValue*> inNameOrder(referenced.begin(), referenced.end());
  std::ranges::sort(inNameOrder, {}, [](const llvm::GlobalValue* gv) { return gv->getName(); });
  llvm::ValueToValueMapTy vmap;
  // Map every global the body uses into the program first; give up on anything that cannot be
  // referenced from another module (local functions, non-constant local data, aliases).
  for (const llvm::GlobalValue* gv : inNameOrder) {
    if (const auto* fn = llvm::dyn_cast<llvm::Function>(gv)) {
      if (fn->hasLocalLinkage()) {
        return false;
      }
      // Intrinsics too: a declaration with the same (mangled) name is the same intrinsic.
      llvm::Function* existing = dest.getFunction(fn->getName());
      if (existing != nullptr && existing->getFunctionType() != fn->getFunctionType()) {
        return false;
      }
      if (existing == nullptr) {
        existing = llvm::Function::Create(fn->getFunctionType(), llvm::GlobalValue::ExternalLinkage,
                                          fn->getName(), dest);
        existing->setAttributes(fn->getAttributes());
        existing->setCallingConv(fn->getCallingConv());
      }
      vmap[fn] = existing;
      continue;
    }
    const auto* var = llvm::dyn_cast<llvm::GlobalVariable>(gv);
    if (var == nullptr) {
      return false;
    }
    if (var->hasLocalLinkage()) {
      // String literals and other private constants: give the program its own copy.
      if (!var->isConstant() || !var->hasInitializer()) {
        return false;
      }
      llvm::SmallPtrSet<const llvm::GlobalValue*, 4> nested;
      llvm::SmallVector<const llvm::Constant*, 4> stack{var->getInitializer()};
      while (!stack.empty()) {
        const llvm::Constant* c = stack.pop_back_val();
        if (llvm::isa<llvm::GlobalValue>(c)) {
          return false;
        }
        for (const llvm::Value* op : c->operands()) {
          stack.push_back(llvm::cast<llvm::Constant>(op));
        }
      }
      auto* copy = new llvm::GlobalVariable(
          dest, var->getValueType(), true, llvm::GlobalValue::PrivateLinkage,
          const_cast<llvm::Constant*>(
              var->getInitializer()), // NOLINT(cppcoreguidelines-pro-type-const-cast)
          var->getName());
      copy->setUnnamedAddr(var->getUnnamedAddr());
      copy->setAlignment(var->getAlign());
      vmap[var] = copy;
      continue;
    }
    llvm::GlobalVariable* existing = dest.getGlobalVariable(var->getName(), true);
    if (existing != nullptr && existing->getValueType() != var->getValueType()) {
      return false;
    }
    if (existing == nullptr) {
      existing =
          new llvm::GlobalVariable(dest, var->getValueType(), var->isConstant(),
                                   llvm::GlobalValue::ExternalLinkage, nullptr, var->getName());
      existing->setAlignment(var->getAlign());
      existing->setThreadLocalMode(var->getThreadLocalMode());
    }
    vmap[var] = existing;
  }
  auto destArg = destFn.arg_begin();
  for (const llvm::Argument& arg : srcFn.args()) {
    destArg->setName(arg.getName());
    vmap[&arg] = &*destArg++;
  }
  llvm::SmallVector<llvm::ReturnInst*, 4> returns;
  llvm::CloneFunctionInto(&destFn, &srcFn, vmap, llvm::CloneFunctionChangeType::DifferentModule,
                          returns);
  // An optimized body (the stdlib's shipped IR) records what was inlined into it as metadata
  // naming the source module's functions, which this module cannot reference. It only keeps the
  // inliner from going round a cycle again; this copy starts its own history.
  for (llvm::BasicBlock& bb : destFn) {
    for (llvm::Instruction& inst : bb) {
      inst.setMetadata(llvm::LLVMContext::MD_inline_history, nullptr);
    }
  }
  destFn.setLinkage(llvm::GlobalValue::AvailableExternallyLinkage);
  destFn.setVisibility(llvm::GlobalValue::DefaultVisibility);
  return true;
}

auto Codegen::moduleToString() const -> std::string {
  std::string moduleText;
  llvm::raw_string_ostream os(moduleText);
  theModule->print(os, nullptr);
  os.flush();
  return moduleText;
}
