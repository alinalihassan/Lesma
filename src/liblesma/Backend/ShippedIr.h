#pragma once

#include <memory>
#include <string>
#include <vector>

#include <llvm/ADT/ArrayRef.h>
#include <llvm/ADT/SmallPtrSet.h>
#include <llvm/IR/Function.h>
#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/Transforms/Utils/ValueMapper.h>

namespace lesma::backend {

/// The optimized IR that ships beside each stdlib object of a release build, and what a
/// program's module takes from it: the stdlib's code stays in its own objects (independent of
/// the program, so shared and cached), but its small functions still inline, as with ThinLTO's
/// function import.
class ShippedIr {
public:
  /// The IR of the object at \p objectPath, read lazily (a function's body when it is asked
  /// for); null when there is none.
  [[nodiscard]] static auto read(const std::string& objectPath, llvm::LLVMContext& context)
      -> std::unique_ptr<llvm::Module>;
  /// Drops ODR definitions (such as ARC destroy helpers and generic instantiations) that one of
  /// \p sources already defines, turning them into declarations so the program does not
  /// re-optimize and re-codegen them.
  static auto dropOdrDefinitions(llvm::Module& dest, llvm::ArrayRef<llvm::Module*> sources) -> void;
  /// Copies into \p dest, as `available_externally`, the bodies of the small functions it
  /// declares and uses that one of \p sources defines, and of the small functions those call:
  /// the optimizer may inline them and drops the copies; calls it keeps go to the object.
  static auto importSmallDefinitions(llvm::Module& dest, llvm::ArrayRef<llvm::Module*> sources)
      -> void;
  /// Gives the functions \p dest only declares the attributes LLVM inferred for their
  /// definitions in \p sources (what they read and write, that they return).
  static auto annotateDeclarations(llvm::Module& dest, llvm::ArrayRef<llvm::Module*> sources)
      -> void;

private:
  /// Makes \p dest a copy of \p source (a function of another module of the same context);
  /// false when its body names something \p dest's module cannot.
  static auto importDefinition(llvm::Function& source, llvm::Function& dest) -> bool;
  /// Gives \p dest a copy of \p variable, private data of another module, and of what it points
  /// to, recorded in \p mapped; false when a copy would not be the same thing.
  static auto copyLocalData(const llvm::GlobalVariable& variable, llvm::Module& dest,
                            llvm::ValueToValueMapTy& mapped) -> bool;
  static auto collectReferencedGlobals(const llvm::Function& function,
                                       llvm::SmallPtrSetImpl<const llvm::GlobalValue*>& out)
      -> void;
};

} // namespace lesma::backend
