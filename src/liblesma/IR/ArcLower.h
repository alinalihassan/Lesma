#pragma once

#include "liblesma/IR/IR.h"

namespace lesma::ir {

/// True if values of type \p t participate in ARC (class, str, closure, buffer, any, trait box,
/// or union/enum/tuple containing an ARC-managed type).
[[nodiscard]] auto isArcManagedType(const Type* t) -> bool;

/// Compute expression ownership (None / Borrowed / Owned) and insert explicit RetainStmt and
/// ReleaseStmt operations across every concrete function in \p program, with move optimization
/// and borrowed-argument elision.
auto lowerArcProgram(Program& program) -> void;

} // namespace lesma::ir
