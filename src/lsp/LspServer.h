#pragma once

#include <memory>

namespace lsp::io {
class Stream;
} // namespace lsp::io

namespace lesma::lsp_srv {

/// A language server on one connection. The caller decides where messages come from: `lesma lsp`
/// reads stdin until the client leaves, the compiler built for the web is handed one message at a
/// time by the page (LspWeb.cpp).
class LanguageServer {
public:
  /// \p stream carries LSP messages with their `Content-Length` headers; it must outlive the
  /// server.
  explicit LanguageServer(::lsp::io::Stream& stream);
  ~LanguageServer();
  LanguageServer(const LanguageServer&) = delete;
  auto operator=(const LanguageServer&) -> LanguageServer& = delete;

  /// Reads one message from the stream and answers it. False once the client has sent `exit`.
  auto processMessage() -> bool;

  /// What `lesma lsp` exits with once the client has sent `exit`: 0 if it asked to `shutdown`
  /// first, else 1, as the protocol says.
  [[nodiscard]] auto exitCode() const -> int;

private:
  struct State;
  std::unique_ptr<State> state;
};

/// `lesma lsp`: serves the Language Server Protocol on stdin/stdout until the client sends `exit`.
/// Returns the process's exit code.
auto runLanguageServer() -> int;

} // namespace lesma::lsp_srv
