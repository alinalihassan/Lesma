#pragma once

namespace lesma::lsp_srv {

/// `lesma lsp`: serves the Language Server Protocol on stdin/stdout until the client sends `exit`.
/// Returns the process's exit code.
auto runLanguageServer() -> int;

} // namespace lesma::lsp_srv
