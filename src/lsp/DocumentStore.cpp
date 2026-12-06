#include "DocumentStore.h"

#include <filesystem>
#include <string>

#include <lsp/uri.h>

namespace lesma::lsp_srv {

auto DocumentStore::canonicalFilePath(const ::lsp::DocumentUri& uri) -> std::optional<std::string> {
  if (!uri.toString().starts_with("file:")) {
    return std::nullopt;
  }
  std::string decoded = ::lsp::Uri::decode(std::string(uri.path()));
  std::filesystem::path const p(decoded);
  std::error_code ec;
  std::filesystem::path canon = std::filesystem::weakly_canonical(p, ec);
  if (!ec) {
    return canon.make_preferred().string();
  }
  std::filesystem::path abs = std::filesystem::absolute(p, ec);
  if (!ec) {
    return abs.lexically_normal().make_preferred().string();
  }
  return decoded;
}

void DocumentStore::open(const ::lsp::DocumentUri& uri, std::int32_t version, std::string text) {
  documents[uriToKey(uri)] =
      Document{.path = canonicalFilePath(uri).value_or(::lsp::Uri::decode(std::string(uri.path()))),
               .version = version,
               .text = std::move(text)};
}

void DocumentStore::change(const ::lsp::DocumentUri& uri, std::int32_t version, std::string text) {
  if (auto it = documents.find(uriToKey(uri)); it != documents.end()) {
    it->second.version = version;
    it->second.text = std::move(text);
  }
}

void DocumentStore::close(const ::lsp::DocumentUri& uri) { documents.erase(uriToKey(uri)); }

auto DocumentStore::getPath(const ::lsp::DocumentUri& uri) const -> std::optional<std::string> {
  auto it = documents.find(uriToKey(uri));
  return it != documents.end() ? std::optional(it->second.path) : std::nullopt;
}

auto DocumentStore::getAnalyzeMainFilePath(const ::lsp::DocumentUri& uri) const
    -> std::optional<std::string> {
  return documents.contains(uriToKey(uri)) ? canonicalFilePath(uri) : std::nullopt;
}

auto DocumentStore::getDocument(const ::lsp::DocumentUri& uri) const
    -> std::optional<DocumentStore::Document> {
  auto it = documents.find(uriToKey(uri));
  return it != documents.end() ? std::optional(it->second) : std::nullopt;
}

auto DocumentStore::uriToKey(const ::lsp::DocumentUri& uri) const -> std::string {
  return canonicalFilePath(uri).value_or(uri.toString());
}

} // namespace lesma::lsp_srv
