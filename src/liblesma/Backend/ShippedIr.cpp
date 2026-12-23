#include "liblesma/Backend/ShippedIr.h"

#include <algorithm>

#include <llvm/Bitcode/BitcodeReader.h>
#include <llvm/IR/Constants.h>
#include <llvm/IR/GlobalVariable.h>
#include <llvm/IR/Instructions.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Transforms/Utils/Cloning.h>

#include "liblesma/Backend/BackendSupport.h"
#include "liblesma/Backend/LlvmTypeLayout.h"

namespace lesma::backend {

auto ShippedIr::read(const std::string& objectPath, llvm::LLVMContext& context)
    -> std::unique_ptr<llvm::Module> {
  auto file = llvm::MemoryBuffer::getFile(stdlibIrPath(objectPath), /*IsText=*/false,
                                          /*RequiresNullTerminator=*/false);
  if (!file) {
    return nullptr;
  }
  auto module = llvm::getOwningLazyBitcodeModule(std::move(*file), context);
  if (!module) {
    llvm::consumeError(module.takeError());
    return nullptr;
  }
  return std::move(*module);
}

auto ShippedIr::dropOdrDefinitions(llvm::Module& dest, llvm::ArrayRef<llvm::Module*> sources)
    -> void {
  auto isOdrFunction = [](const llvm::Function& fn) -> bool {
    if (fn.isWeakForLinker()) {
      return true;
    }
    llvm::StringRef const name = fn.getName();
    return name.starts_with("__lesma_arc_") || name.contains('|') ||
           (name.starts_with("&") && name.contains('<'));
  };
  for (llvm::Function& fn : dest) {
    if (fn.isDeclaration() || !isOdrFunction(fn) || fn.hasFnAttribute("lesma.owned_params")) {
      continue;
    }
    // Keep the program's own tiny retain/release helpers so single-threaded programs keep
    // their non-atomic fast path.
    llvm::StringRef const name = fn.getName();
    if (name == "__lesma_arc_retain" || name == "__lesma_arc_release") {
      continue;
    }
    for (llvm::Module* source : sources) {
      llvm::Function* def = source->getFunction(name);
      if (def == nullptr || def->hasLocalLinkage() ||
          def->getFunctionType() != fn.getFunctionType()) {
        continue;
      }
      if (!def->isDeclaration() || def->isMaterializable()) {
        fn.deleteBody();
        fn.setLinkage(llvm::GlobalValue::ExternalLinkage);
        fn.setVisibility(llvm::GlobalValue::HiddenVisibility);
        break;
      }
    }
  }
  // ODR globals (type infos, vtables) must be unique program-wide: `is` compares type info
  // addresses.
  for (llvm::GlobalVariable& gv : dest.globals()) {
    if (gv.isDeclaration() || (!gv.hasLinkOnceODRLinkage() && !gv.hasWeakODRLinkage())) {
      continue;
    }
    for (llvm::Module* source : sources) {
      llvm::GlobalVariable* def = source->getGlobalVariable(gv.getName(), true);
      if (def == nullptr || def->isDeclaration() || def->hasLocalLinkage() ||
          def->getValueType() != gv.getValueType()) {
        continue;
      }
      gv.setInitializer(nullptr);
      gv.setLinkage(llvm::GlobalValue::ExternalLinkage);
      gv.setVisibility(llvm::GlobalValue::HiddenVisibility);
      break;
    }
  }
}

auto ShippedIr::importSmallDefinitions(llvm::Module& dest, llvm::ArrayRef<llvm::Module*> sources)
    -> void {
  constexpr unsigned MAX_IMPORTED_INSTRUCTIONS = 60;
  constexpr int ROUNDS = 2; // also what the imported bodies call
  for (int round = 0; round < ROUNDS; ++round) {
    bool importedAny = false;
    std::vector<llvm::Function*> declarations;
    for (llvm::Function& function : dest) {
      if (function.isDeclaration() && !function.isIntrinsic() && !function.use_empty()) {
        declarations.push_back(&function);
      }
    }
    for (llvm::Function* declared : declarations) {
      for (llvm::Module* source : sources) {
        llvm::Function* definition = source->getFunction(declared->getName());
        if (definition == nullptr || definition->hasLocalLinkage() ||
            definition->getFunctionType() != declared->getFunctionType()) {
          continue;
        }
        // Read lazily: a body only when it is a candidate.
        if (definition->isMaterializable()) {
          if (llvm::Error error = definition->materialize()) {
            llvm::consumeError(std::move(error));
            continue;
          }
        }
        if (definition->isDeclaration()) {
          continue;
        }
        if (definition->getInstructionCount() <= MAX_IMPORTED_INSTRUCTIONS) {
          importedAny |= importDefinition(*definition, *declared);
        }
        break;
      }
    }
    if (!importedAny) {
      break;
    }
  }
}

auto ShippedIr::collectReferencedGlobals(const llvm::Function& function,
                                         llvm::SmallPtrSetImpl<const llvm::GlobalValue*>& out)
    -> void {
  llvm::SmallVector<const llvm::Constant*, 16> pending;
  llvm::SmallPtrSet<const llvm::Constant*, 32> seen;
  for (const llvm::BasicBlock& block : function) {
    for (const llvm::Instruction& instruction : block) {
      for (const llvm::Value* operand : instruction.operands()) {
        if (const auto* constant = llvm::dyn_cast<llvm::Constant>(operand)) {
          pending.push_back(constant);
        }
      }
    }
  }
  while (!pending.empty()) {
    const llvm::Constant* constant = pending.pop_back_val();
    if (!seen.insert(constant).second) {
      continue;
    }
    if (const auto* global = llvm::dyn_cast<llvm::GlobalValue>(constant)) {
      out.insert(global);
      continue;
    }
    for (const llvm::Value* operand : constant->operands()) {
      if (const auto* inner = llvm::dyn_cast<llvm::Constant>(operand)) {
        pending.push_back(inner);
      }
    }
  }
}

auto ShippedIr::copyLocalData(const llvm::GlobalVariable& variable, llvm::Module& dest,
                              llvm::ValueToValueMapTy& mapped) -> bool {
  if (mapped.count(&variable) != 0) {
    return true;
  }
  // String literals and other private constants: the program gets a copy of its own. A literal's
  // object is not constant, since its count moves, but any copy of it is as good.
  bool const isLiteral = variable.getName().starts_with(LlvmTypeLayout::STATIC_STR_NAME);
  if (!variable.hasLocalLinkage() || !variable.hasInitializer() ||
      (!variable.isConstant() && !isLiteral)) {
    return false;
  }
  llvm::SmallVector<const llvm::Constant*, 4> stack{variable.getInitializer()};
  while (!stack.empty()) {
    const llvm::Constant* constant = stack.pop_back_val();
    if (llvm::isa<llvm::GlobalValue>(constant)) {
      const auto* inner = llvm::dyn_cast<llvm::GlobalVariable>(constant);
      if (inner == nullptr || !inner->isConstant() || !copyLocalData(*inner, dest, mapped)) {
        return false;
      }
      continue;
    }
    for (const llvm::Value* operand : constant->operands()) {
      stack.push_back(llvm::cast<llvm::Constant>(operand));
    }
  }
  auto* copy = new llvm::GlobalVariable(
      dest, variable.getValueType(), variable.isConstant(), llvm::GlobalValue::PrivateLinkage,
      llvm::MapValue(variable.getInitializer(), mapped), variable.getName());
  copy->setUnnamedAddr(variable.getUnnamedAddr());
  copy->setAlignment(variable.getAlign());
  mapped[&variable] = copy;
  return true;
}

auto ShippedIr::importDefinition(llvm::Function& source, llvm::Function& destFn) -> bool {
  llvm::Module& dest = *destFn.getParent();
  llvm::SmallPtrSet<const llvm::GlobalValue*, 16> referenced;
  collectReferencedGlobals(source, referenced);
  // By name: a pointer set's order differs from run to run, and the declarations made below
  // follow it, so the program's IR (and its object-cache key) would differ every run.
  std::vector<const llvm::GlobalValue*> inNameOrder(referenced.begin(), referenced.end());
  std::ranges::sort(inNameOrder, {}, [](const llvm::GlobalValue* gv) { return gv->getName(); });
  llvm::ValueToValueMapTy mapped;
  // Everything the body names is mapped into the program first; anything another module cannot
  // name (local functions, local data that is not constant, aliases) ends the import.
  for (const llvm::GlobalValue* global : inNameOrder) {
    if (const auto* function = llvm::dyn_cast<llvm::Function>(global)) {
      if (function->hasLocalLinkage()) {
        return false;
      }
      // Intrinsics too: a declaration with the same (mangled) name is the same intrinsic.
      llvm::Function* existing = dest.getFunction(function->getName());
      if (existing != nullptr && existing->getFunctionType() != function->getFunctionType()) {
        return false;
      }
      if (existing == nullptr) {
        existing = llvm::Function::Create(function->getFunctionType(),
                                          llvm::GlobalValue::ExternalLinkage, function->getName(),
                                          dest);
        existing->setAttributes(function->getAttributes());
        existing->setCallingConv(function->getCallingConv());
        existing->setVisibility(function->getVisibility());
      }
      mapped[function] = existing;
      continue;
    }
    const auto* variable = llvm::dyn_cast<llvm::GlobalVariable>(global);
    if (variable == nullptr) {
      return false;
    }
    if (variable->hasLocalLinkage()) {
      if (!copyLocalData(*variable, dest, mapped)) {
        return false;
      }
      continue;
    }
    llvm::GlobalVariable* existing = dest.getGlobalVariable(variable->getName(), true);
    if (existing != nullptr && existing->getValueType() != variable->getValueType()) {
      return false;
    }
    if (existing == nullptr) {
      existing = new llvm::GlobalVariable(dest, variable->getValueType(), variable->isConstant(),
                                          llvm::GlobalValue::ExternalLinkage, nullptr,
                                          variable->getName());
      existing->setAlignment(variable->getAlign());
      existing->setThreadLocalMode(variable->getThreadLocalMode());
      existing->setVisibility(variable->getVisibility());
    }
    mapped[variable] = existing;
  }
  auto destArg = destFn.arg_begin();
  for (const llvm::Argument& arg : source.args()) {
    destArg->setName(arg.getName());
    mapped[&arg] = &*destArg++;
  }
  llvm::SmallVector<llvm::ReturnInst*, 4> returns;
  llvm::CloneFunctionInto(&destFn, &source, mapped, llvm::CloneFunctionChangeType::DifferentModule,
                          returns);
  // An optimized body records what was inlined into it as metadata naming its own module's
  // functions, which this module cannot reference. It only keeps the inliner from going round a
  // cycle again; this copy starts its own history.
  for (llvm::BasicBlock& block : destFn) {
    for (llvm::Instruction& instruction : block) {
      instruction.setMetadata(llvm::LLVMContext::MD_inline_history, nullptr);
    }
  }
  destFn.setLinkage(llvm::GlobalValue::AvailableExternallyLinkage);
  destFn.setVisibility(llvm::GlobalValue::DefaultVisibility);
  return true;
}

auto ShippedIr::annotateDeclarations(llvm::Module& dest, llvm::ArrayRef<llvm::Module*> sources)
    -> void {
  // Only exact definitions: another copy of an ODR function may be the one linked, and LLVM
  // does not infer attributes from those either.
  static constexpr llvm::Attribute::AttrKind FUNCTION_ATTRIBUTES[] = {
      llvm::Attribute::NoUnwind, llvm::Attribute::WillReturn, llvm::Attribute::NoFree,
      llvm::Attribute::NoSync,   llvm::Attribute::NoRecurse,  llvm::Attribute::MustProgress};
  static constexpr llvm::Attribute::AttrKind PARAMETER_ATTRIBUTES[] = {
      llvm::Attribute::ReadOnly, llvm::Attribute::ReadNone, llvm::Attribute::WriteOnly,
      llvm::Attribute::NoAlias,  llvm::Attribute::NonNull,  llvm::Attribute::NoUndef};
  for (llvm::Function& declared : dest) {
    if (!declared.isDeclaration() || declared.isIntrinsic() || declared.use_empty()) {
      continue;
    }
    for (llvm::Module* source : sources) {
      llvm::Function* definition = source->getFunction(declared.getName());
      if (definition == nullptr || definition->isDeclaration() ||
          !definition->isDefinitionExact() ||
          definition->getFunctionType() != declared.getFunctionType() ||
          definition->getCallingConv() != declared.getCallingConv()) {
        continue;
      }
      declared.setMemoryEffects(declared.getMemoryEffects() & definition->getMemoryEffects());
      for (llvm::Attribute::AttrKind kind : FUNCTION_ATTRIBUTES) {
        if (definition->hasFnAttribute(kind)) {
          declared.addFnAttr(kind);
        }
      }
      for (unsigned i = 0; i < declared.arg_size(); ++i) {
        for (llvm::Attribute::AttrKind kind : PARAMETER_ATTRIBUTES) {
          if (definition->hasParamAttribute(i, kind)) {
            declared.addParamAttr(i, kind);
          }
        }
        if (definition->hasParamAttribute(i, llvm::Attribute::Captures)) {
          declared.removeParamAttr(i, llvm::Attribute::Captures);
          declared.addParamAttr(i, definition->getParamAttribute(i, llvm::Attribute::Captures));
        }
      }
      for (llvm::Attribute::AttrKind kind :
           {llvm::Attribute::NoAlias, llvm::Attribute::NonNull, llvm::Attribute::NoUndef}) {
        if (definition->hasRetAttribute(kind)) {
          declared.addRetAttr(kind);
        }
      }
      break;
    }
  }
}

} // namespace lesma::backend
