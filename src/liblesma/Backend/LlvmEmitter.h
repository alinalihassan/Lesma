#pragma once

#include <memory>
#include <string>
#include <vector>

#include <llvm/IR/LLVMContext.h>
#include <llvm/IR/Module.h>
#include <llvm/Support/SourceMgr.h>

#include "liblesma/IR/IR.h"

namespace lesma::backend {

/// What the emitter adds beside the program's own code.
struct EmitOptions {
  /// `--arc-debug`: count live objects and report the count when the program ends.
  bool arcDebug = false;
  /// `--arc-trace`: print every allocation, free, retain and release.
  bool arcTrace = false;
  /// `-g`: describe functions, lines and variables for a debugger, with positions looked up
  /// here (the program's sources); null for no debug info.
  const llvm::SourceMgr* debugSources = nullptr;
  /// The module is optimized afterwards (what the debug info says of itself).
  bool optimized = false;
};

/// The LLVM module of \p program, whose reference counting is explicit (ir::lowerArcProgram).
[[nodiscard]] auto emitProgram(const ir::Program& program, llvm::LLVMContext& ctx,
                               const llvm::DataLayout& dataLayout, const llvm::Triple& triple,
                               const EmitOptions& options = {}) -> std::unique_ptr<llvm::Module>;

} // namespace lesma::backend
