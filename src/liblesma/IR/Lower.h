#pragma once

#include <functional>
#include <memory>
#include <string>
#include <unordered_set>

#include "liblesma/Driver/AnalysisResult.h"
#include "liblesma/IR/IR.h"

namespace lesma::ir {

/// What of an analyzed program becomes one `Program` (one object).
struct LowerOptions {
  /// The modules whose code another object supplies (the stdlib's shipped objects), by file:
  /// their functions, variables and initializers are declared here, not lowered. Generic code
  /// is instantiated by whoever uses it, whatever module it comes from.
  std::function<bool(const std::string& path)> isPrebuilt;
  /// The instantiations those objects define, by mangled name (null: none): one of them is
  /// declared here like the module's own functions, so neither it nor what only it calls is
  /// checked, lowered and compiled again.
  const std::unordered_set<std::string>* shippedInstantiations = nullptr;
  /// Empty for a program (what `main` reaches). Else the file of one module, lowered as the
  /// object other programs link: every function it declares, its top-level code as its
  /// initializer, and the instantiations those use.
  std::string module;
};

/// Lower an error-free typechecked program (main module + every analyzed import) into LesmaIR.
[[nodiscard]] auto lowerProgram(const AnalysisResult& analysis, const LowerOptions& options = {})
    -> Program;

} // namespace lesma::ir
