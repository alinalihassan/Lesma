// The language server in the compiler built for the web (scripts/build-web.sh). A browser has no
// stdin to block on, so the page's worker (tools/wasm/compiler.mjs, `startLanguageServer`) hands
// the server one message at a time and gets the answers through a callback:
//
//   pointer = _lesmaLspInput(byteLength)   room for a message; the worker writes its JSON there
//   _lesmaLspMessage(byteLength)           answer it; calls Module.onLspMessage(json) per answer
//
// The instance stays alive between calls, as the `lesma lsp` process does between messages.
#include <cstddef>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>

#include "LspServer.h"
#include <emscripten.h>
#include <lsp/io/stream.h>

EM_JS_DEPS(lesmaLspDeps, "$UTF8ToString");
// NOLINTNEXTLINE(readability-identifier-naming)
EM_JS(void, lesmaLspDeliver, (const char* json, size_t length),
      { Module["onLspMessage"](UTF8ToString(json, length)); });

namespace lesma::lsp_srv {

/// The server's connection to the page: reads the message the page wrote, hands each answer back.
class WebConnection final : public ::lsp::io::Stream {
public:
  static auto instance() -> WebConnection& {
    static WebConnection connection;
    return connection;
  }

  /// Room for a message of \p length bytes, after the header the protocol wants before it.
  auto input(std::size_t length) -> char* {
    message = "Content-Length: " + std::to_string(length) + "\r\n\r\n";
    std::size_t const header = message.size();
    message.resize(header + length);
    return message.data() + header;
  }

  /// Answers the message written to `input`.
  void handleMessage() {
    offset = 0;
    try {
      if (!server) {
        server = std::make_unique<LanguageServer>(*this);
      }
      static_cast<void>(server->processMessage());
    } catch (const std::exception& e) {
      // A message the server could not read: the page sees it in its console, and the next
      // message is read from a clean buffer.
      std::cerr << "lesma lsp: " << e.what() << '\n';
    }
    message.clear();
  }

  void read(char* buffer, std::size_t size) override {
    if (size > message.size() - offset) {
      throw ::lsp::io::Error("no message to read");
    }
    message.copy(buffer, size, offset);
    offset += size;
  }

  /// Called with one whole message: its header, a blank line, the JSON.
  void write(const char* buffer, std::size_t size) override {
    std::string_view const text(buffer, size);
    std::size_t const headerEnd = text.find("\r\n\r\n");
    std::string_view const json =
        headerEnd == std::string_view::npos ? text : text.substr(headerEnd + 4U);
    lesmaLspDeliver(json.data(), json.size());
  }

private:
  std::string message;
  std::size_t offset = 0;
  std::unique_ptr<LanguageServer> server;
};

} // namespace lesma::lsp_srv

extern "C" {

// NOLINTBEGIN(readability-identifier-naming)
EMSCRIPTEN_KEEPALIVE auto lesmaLspInput(size_t length) -> char* {
  return lesma::lsp_srv::WebConnection::instance().input(length);
}

EMSCRIPTEN_KEEPALIVE void lesmaLspMessage() {
  lesma::lsp_srv::WebConnection::instance().handleMessage();
}
// NOLINTEND(readability-identifier-naming)
}
