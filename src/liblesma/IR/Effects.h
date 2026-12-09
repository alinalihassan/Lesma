#pragma once

#include <string>
#include <string_view>
#include <unordered_set>

#include "liblesma/IR/IR.h"

namespace lesma::ir {

/// What a program is told about the functions other objects define (the stdlib's shipped
/// objects): written beside each object when it is built, read by the programs that link it.
struct ShippedFacts {
  /// The quiet functions (`Function::isQuiet`), by mangled name.
  std::unordered_set<std::string> quietFunctions;
  /// Every `deinit` of the classes those objects create is quiet.
  bool deinitsAreQuiet = true;
  /// The instantiations those objects define (generic code made for the types they use), by
  /// mangled name: a program that needs one calls theirs instead of making it again
  /// (`LowerOptions::shippedInstantiations`).
  std::unordered_set<std::string> instantiations;

  /// One fact per line, the form `parse` reads.
  [[nodiscard]] auto str() const -> std::string;
  /// Adds the facts in \p text (what `str` wrote for another object) to these.
  auto parse(std::string_view text) -> void;
};

/// Finds the quiet functions of \p program (see `Function::isQuiet`) and marks them, given what
/// is known of the functions it only declares. Runs before reference counting is made explicit,
/// which is what uses the answer: an argument read from a field need not be held for a call that
/// cannot drop it.
auto findQuietFunctions(Program& program, const ShippedFacts& shipped = {}) -> void;

/// Whether evaluating the expression \p id of \p fn, operands included, is quiet.
[[nodiscard]] auto isQuietExpression(const Program& program, const Function& fn, ExprId id) -> bool;

/// Whether the call \p id of \p fn itself, apart from its operands, is quiet; true for an
/// expression that calls nothing.
[[nodiscard]] auto isQuietOperation(const Program& program, const Function& fn, ExprId id) -> bool;

/// What programs linking the object of \p program may assume of it: the functions it defines
/// for them that are quiet, and whether its classes' `deinit`s are. Which instantiations the
/// object keeps is only known once it is optimized: whoever builds it adds those.
[[nodiscard]] auto shippedFactsOf(const Program& program) -> ShippedFacts;

} // namespace lesma::ir
