#include "liblesma/Package/HttpClient.h"

#include <algorithm>
#include <array>
#include <cstdlib>
#include <exception>
#include <mutex>
#include <utility>

#ifndef __EMSCRIPTEN__
#include <dlfcn.h>
#endif

#include <llvm/ADT/ScopeExit.h>
#include <llvm/Support/Base64.h>

#include "liblesma/Package/PackageError.h"

namespace lesma {

// libcurl's ABI, as curl.h declares it (stable since 7.x): option numbers are
// CURLOPTTYPE_LONG 0, OBJECTPOINT 10000, FUNCTIONPOINT 20000 plus the option's index; info
// numbers CURLINFO_STRING 0x100000, LONG 0x200000 plus its index.
struct HttpClient::Curl {
  using InitFn = void* (*)();
  using CleanupFn = void (*)(void*);
  using SetoptFn = int (*)(void*, int, ...);
  using PerformFn = int (*)(void*);
  using GetinfoFn = int (*)(void*, int, ...);
  using StrerrorFn = const char* (*)(int);
  using SlistAppendFn = void* (*)(void*, const char*);
  using SlistFreeFn = void (*)(void*);
  using GlobalInitFn = int (*)(long);

  static constexpr int OPT_WRITEDATA = 10001;
  static constexpr int OPT_URL = 10002;
  static constexpr int OPT_ERRORBUFFER = 10010;
  static constexpr int OPT_USERAGENT = 10018;
  static constexpr int OPT_HTTPHEADER = 10023;
  static constexpr int OPT_ACCEPT_ENCODING = 10102;
  static constexpr int OPT_PROTOCOLS_STR = 10318;
  static constexpr int OPT_REDIR_PROTOCOLS_STR = 10319;
  static constexpr int OPT_WRITEFUNCTION = 20011;
  static constexpr int OPT_LOW_SPEED_LIMIT = 19;
  static constexpr int OPT_LOW_SPEED_TIME = 20;
  static constexpr int OPT_FOLLOWLOCATION = 52;
  static constexpr int OPT_CONNECTTIMEOUT = 78;
  static constexpr int OPT_NOSIGNAL = 99;
  static constexpr int OPT_PROTOCOLS = 181;
  static constexpr int OPT_REDIR_PROTOCOLS = 182;
  static constexpr int INFO_RESPONSE_CODE = 0x200000 + 2;
  static constexpr int INFO_REDIRECT_URL = 0x100000 + 31;
  static constexpr long PROTO_HTTP = 1;
  static constexpr long PROTO_HTTPS = 2;
  static constexpr long PROTO_FILE = 1024;
  static constexpr long GLOBAL_ALL = 3;
  static constexpr int E_OK = 0;
  static constexpr int E_UNSUPPORTED_PROTOCOL = 1;
  static constexpr int E_WRITE_ERROR = 23;
  static constexpr int E_FILE_COULDNT_READ_FILE = 37;
  static constexpr int E_UNKNOWN_OPTION = 48;
  static constexpr std::size_t ERROR_SIZE = 256;

  InitFn init = nullptr;
  CleanupFn cleanup = nullptr;
  SetoptFn setopt = nullptr;
  PerformFn perform = nullptr;
  GetinfoFn getinfo = nullptr;
  StrerrorFn strerror = nullptr;
  SlistAppendFn slistAppend = nullptr;
  SlistFreeFn slistFree = nullptr;
  std::string loadError;
};

/** One request's state, shared with the write callback. */
struct HttpClient::Transfer {
  const Curl* api = nullptr;
  void* handle = nullptr;
  const Sink* sink = nullptr;
  bool isFile = false;
  std::uint64_t maxBytes = 0;
  std::uint64_t received = 0;
  bool tooLarge = false;
  bool sinkStopped = false;
  std::exception_ptr sinkError;
};

HttpClient::HttpClient(Options options) : options(std::move(options)) {
  token = this->options.githubToken.has_value() ? *this->options.githubToken : environmentToken();
}

HttpClient::HttpClient() : HttpClient(Options{}) {}

auto HttpClient::environmentToken() -> std::string {
  for (const char* name : {"LESMA_GITHUB_TOKEN", "GITHUB_TOKEN"}) {
    if (const char* value = std::getenv(name); value != nullptr && *value != '\0') {
      return value;
    }
  }
  return {};
}

auto HttpClient::urlScheme(std::string_view url) -> std::string {
  std::size_t const colon = url.find("://");
  if (colon == std::string_view::npos || colon == 0) {
    return {};
  }
  std::string scheme(url.substr(0, colon));
  for (char& c : scheme) {
    bool const ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                    c == '+' || c == '-' || c == '.';
    if (!ok) {
      return {};
    }
    if (c >= 'A' && c <= 'Z') {
      c = static_cast<char>(c - 'A' + 'a');
    }
  }
  return scheme;
}

auto HttpClient::urlHost(std::string_view url) -> std::string {
  std::size_t const colon = url.find("://");
  if (colon == std::string_view::npos) {
    return {};
  }
  std::string_view authority = url.substr(colon + 3);
  authority = authority.substr(0, authority.find_first_of("/?#"));
  if (std::size_t const at = authority.rfind('@'); at != std::string_view::npos) {
    authority.remove_prefix(at + 1);
  }
  if (authority.starts_with('[')) {
    authority = authority.substr(0, authority.find(']') + 1);
  } else {
    authority = authority.substr(0, authority.find(':'));
  }
  std::string host(authority);
  for (char& c : host) {
    if (c >= 'A' && c <= 'Z') {
      c = static_cast<char>(c - 'A' + 'a');
    }
  }
  // A fully qualified name may end in a dot.
  if (host.ends_with('.')) {
    host.pop_back();
  }
  return host;
}

auto HttpClient::isGitHubHost(std::string_view host) -> bool {
  return std::ranges::any_of(std::array<std::string_view, 2>{"github.com", "githubusercontent.com"},
                             [host](std::string_view domain) -> bool {
                               return host == domain ||
                                      (host.ends_with(domain) && host.size() > domain.size() &&
                                       host.substr(0, host.size() - domain.size()).ends_with('.'));
                             });
}

auto HttpClient::authorizationHeader(std::string_view url, const std::string& token)
    -> std::string {
  if (token.empty() || urlScheme(url) != "https" || !isGitHubHost(urlHost(url))) {
    return {};
  }
  std::string const credentials = "x-access-token:" + token;
  return "Authorization: Basic " + llvm::encodeBase64(llvm::StringRef(credentials));
}

auto HttpClient::displayUrl(std::string_view url) -> std::string {
  return std::string(url.substr(0, url.find_first_of("?#")));
}

auto HttpClient::resolveRedirect(std::string_view base, std::string_view location) -> std::string {
  if (!urlScheme(location).empty()) {
    return std::string(location);
  }
  std::string const scheme = urlScheme(base);
  if (location.starts_with("//")) {
    return scheme + ":" + std::string(location);
  }
  std::size_t const authorityStart = scheme.size() + 3;
  std::size_t pathStart = base.find_first_of("/?#", authorityStart);
  if (pathStart == std::string_view::npos) {
    pathStart = base.size();
  }
  std::string_view const origin = base.substr(0, pathStart);
  if (location.starts_with('/')) {
    return std::string(origin) + std::string(location);
  }
  std::string_view path = base.substr(pathStart);
  path = path.substr(0, path.find_first_of("?#"));
  std::size_t const lastSlash = path.rfind('/');
  std::string_view const directory =
      lastSlash == std::string_view::npos ? "/" : path.substr(0, lastSlash + 1);
  return std::string(origin) + std::string(directory) + std::string(location);
}

auto HttpClient::loadCurl() -> Curl* {
  auto* api = new Curl(); // NOLINT(cppcoreguidelines-owning-memory): lives for the process
#ifdef __EMSCRIPTEN__
  api->loadError = "packages cannot be downloaded in this build (the compiler for the web)";
  return api;
#else
#ifdef __APPLE__
  std::array<const char*, 3> const candidates = {"/usr/lib/libcurl.4.dylib", "libcurl.4.dylib",
                                                 "libcurl.dylib"};
#else
  std::array<const char*, 5> const candidates = {"libcurl.so.4", "libcurl-gnutls.so.4",
                                                 "libcurl-nss.so.4", "libcurl.so.3", "libcurl.so"};
#endif
  void* library = nullptr;
  for (const char* candidate : candidates) {
    library = dlopen(candidate, RTLD_NOW | RTLD_LOCAL);
    if (library != nullptr) {
      break;
    }
  }
  if (library == nullptr) {
#ifdef __APPLE__
    api->loadError = "downloading packages needs libcurl, which macOS ships as "
                     "/usr/lib/libcurl.4.dylib, but it could not be loaded";
#else
    api->loadError = "downloading packages needs libcurl (libcurl.so.4), which is not installed: "
                     "install it with your package manager (Debian/Ubuntu: `apt install "
                     "libcurl4`, Fedora: `dnf install libcurl`, Alpine: `apk add libcurl`)";
#endif
    return api;
  }
  auto symbol = [library](const char* name) -> void* { return dlsym(library, name); };
  // POSIX guarantees object and function pointers convert both ways for dlsym.
  // NOLINTBEGIN(cppcoreguidelines-pro-type-reinterpret-cast)
  api->init = reinterpret_cast<Curl::InitFn>(symbol("curl_easy_init"));
  api->cleanup = reinterpret_cast<Curl::CleanupFn>(symbol("curl_easy_cleanup"));
  api->setopt = reinterpret_cast<Curl::SetoptFn>(symbol("curl_easy_setopt"));
  api->perform = reinterpret_cast<Curl::PerformFn>(symbol("curl_easy_perform"));
  api->getinfo = reinterpret_cast<Curl::GetinfoFn>(symbol("curl_easy_getinfo"));
  api->strerror = reinterpret_cast<Curl::StrerrorFn>(symbol("curl_easy_strerror"));
  api->slistAppend = reinterpret_cast<Curl::SlistAppendFn>(symbol("curl_slist_append"));
  api->slistFree = reinterpret_cast<Curl::SlistFreeFn>(symbol("curl_slist_free_all"));
  auto globalInit = reinterpret_cast<Curl::GlobalInitFn>(symbol("curl_global_init"));
  // NOLINTEND(cppcoreguidelines-pro-type-reinterpret-cast)
  if (api->init == nullptr || api->cleanup == nullptr || api->setopt == nullptr ||
      api->perform == nullptr || api->getinfo == nullptr || api->strerror == nullptr ||
      api->slistAppend == nullptr || api->slistFree == nullptr || globalInit == nullptr) {
    api->loadError = "the libcurl found on this system lacks functions the package manager needs";
    api->init = nullptr;
    return api;
  }
  // Not thread-safe in older libcurls, so done once, here, before any handle exists.
  globalInit(Curl::GLOBAL_ALL);
  return api;
#endif
}

auto HttpClient::curl() -> const Curl* {
  const Curl& api = curlState();
  return api.init != nullptr ? &api : nullptr;
}

auto HttpClient::curlState() -> const Curl& {
  static Curl* const api = loadCurl();
  return *api;
}

auto HttpClient::isAvailable() -> bool { return curl() != nullptr; }

auto HttpClient::unavailableReason() -> std::string {
  return curl() != nullptr ? std::string() : curlState().loadError;
}

auto HttpClient::writeCallback(char* data, std::size_t size, std::size_t count, void* userData)
    -> std::size_t {
  auto& transfer = *static_cast<Transfer*>(userData);
  std::size_t const bytes = size * count;
  long status = 0;
  transfer.api->getinfo(transfer.handle, Curl::INFO_RESPONSE_CODE, &status);
  bool const success = transfer.isFile ? status == 0 || (status >= 200 && status < 300)
                                       : status >= 200 && status < 300;
  transfer.received += bytes;
  if (transfer.received > transfer.maxBytes) {
    transfer.tooLarge = true;
    return 0;
  }
  if (!success) {
    // The body of a redirect or an error page: not the caller's.
    return bytes;
  }
  try {
    if (!(*transfer.sink)(std::string_view(data, bytes))) {
      transfer.sinkStopped = true;
      return 0;
    }
  } catch (...) {
    transfer.sinkError = std::current_exception();
    return 0;
  }
  return bytes;
}

auto HttpClient::performOnce(const Curl& api, const std::string& url, Transfer& transfer,
                             const RequestOptions& request, std::string& redirect) -> long {
  // Never in messages as it is: a redirect's query string may hold a temporary credential.
  std::string const shown = displayUrl(url);
  void* handle = api.init();
  if (handle == nullptr) {
    throw PackageError(PackageErrorKind::Network, "could not start a download of " + shown);
  }
  void* headers = nullptr;
  llvm::scope_exit const cleanup([&api, handle, &headers]() -> void {
    if (headers != nullptr) {
      api.slistFree(headers);
    }
    api.cleanup(handle);
  });

  std::array<char, Curl::ERROR_SIZE> errorBuffer{};
  std::string const userAgent(USER_AGENT);
  api.setopt(handle, Curl::OPT_URL, url.c_str());
  api.setopt(handle, Curl::OPT_ERRORBUFFER, errorBuffer.data());
  api.setopt(handle, Curl::OPT_USERAGENT, userAgent.c_str());
  api.setopt(handle, Curl::OPT_FOLLOWLOCATION, 0L);
  api.setopt(handle, Curl::OPT_NOSIGNAL, 1L);
  api.setopt(handle, Curl::OPT_CONNECTTIMEOUT, CONNECT_TIMEOUT_SECONDS);
  api.setopt(handle, Curl::OPT_LOW_SPEED_LIMIT, LOW_SPEED_BYTES);
  api.setopt(handle, Curl::OPT_LOW_SPEED_TIME, LOW_SPEED_SECONDS);
  if (request.acceptEncoding) {
    api.setopt(handle, Curl::OPT_ACCEPT_ENCODING, "");
  }
  // Defence in depth: curl itself refuses any other scheme.
  std::string protocols;
  long protocolMask = 0;
  for (const std::string& scheme : options.allowedSchemes) {
    protocols += (protocols.empty() ? "" : ",") + scheme;
    if (scheme == "https") {
      protocolMask += Curl::PROTO_HTTPS;
    } else if (scheme == "http") {
      protocolMask += Curl::PROTO_HTTP;
    } else if (scheme == "file") {
      protocolMask += Curl::PROTO_FILE;
    }
  }
  if (api.setopt(handle, Curl::OPT_PROTOCOLS_STR, protocols.c_str()) == Curl::E_UNKNOWN_OPTION) {
    api.setopt(handle, Curl::OPT_PROTOCOLS, protocolMask);
    api.setopt(handle, Curl::OPT_REDIR_PROTOCOLS, protocolMask);
  } else {
    api.setopt(handle, Curl::OPT_REDIR_PROTOCOLS_STR, protocols.c_str());
  }
  if (std::string const authorization = authorizationHeader(url, token); !authorization.empty()) {
    headers = api.slistAppend(headers, authorization.c_str());
    api.setopt(handle, Curl::OPT_HTTPHEADER, headers);
  }
  transfer.api = &api;
  transfer.handle = handle;
  transfer.received = 0;
  api.setopt(handle, Curl::OPT_WRITEFUNCTION, &HttpClient::writeCallback);
  api.setopt(handle, Curl::OPT_WRITEDATA, &transfer);

  int const code = api.perform(handle);
  if (transfer.sinkError) {
    std::rethrow_exception(transfer.sinkError);
  }
  if (transfer.tooLarge) {
    throw PackageError(PackageErrorKind::Integrity,
                       shown + " is larger than the limit of " +
                           std::to_string(request.maxBytes / (1024ULL * 1024U)) + " MB");
  }
  if (transfer.sinkStopped) {
    throw PackageError(PackageErrorKind::Network, "the download of " + shown + " was stopped");
  }
  if (code != Curl::E_OK) {
    std::string detail = errorBuffer.front() != '\0' ? std::string(errorBuffer.data())
                                                     : std::string(api.strerror(code));
    if (code == Curl::E_FILE_COULDNT_READ_FILE) {
      throw PackageError(PackageErrorKind::NotFound, shown + " does not exist (" + detail + ")");
    }
    if (code == Curl::E_UNSUPPORTED_PROTOCOL) {
      throw PackageError(PackageErrorKind::Invalid, "cannot download " + shown + ": " + detail);
    }
    throw PackageError(PackageErrorKind::Network, "could not download " + shown + ": " + detail);
  }
  long status = 0;
  api.getinfo(handle, Curl::INFO_RESPONSE_CODE, &status);
  if (transfer.isFile && status == 0) {
    status = 200;
  }
  redirect.clear();
  if (status >= 300 && status < 400) {
    const char* location = nullptr;
    api.getinfo(handle, Curl::INFO_REDIRECT_URL, &location);
    if (location != nullptr) {
      redirect = location;
    }
  }
  return status;
}

auto HttpClient::get(const std::string& url, const Sink& sink, const RequestOptions& request)
    -> Response {
  const Curl* api = curl();
  if (api == nullptr) {
    throw PackageError(PackageErrorKind::Unavailable, unavailableReason());
  }
  std::string current = url;
  for (int hop = 0; hop <= MAX_REDIRECTS; ++hop) {
    std::string const scheme = urlScheme(current);
    if (std::ranges::find(options.allowedSchemes, scheme) == options.allowedSchemes.end()) {
      throw PackageError(PackageErrorKind::Invalid,
                         hop == 0 ? "refusing to download " + displayUrl(current) + ": only " +
                                        options.allowedSchemes.front() + " URLs are allowed"
                                  : "refusing to follow a redirect from " + displayUrl(url) +
                                        " to " + displayUrl(current));
    }
    Transfer transfer;
    transfer.sink = &sink;
    transfer.isFile = scheme == "file";
    transfer.maxBytes = request.maxBytes;
    std::string redirect;
    long const status = performOnce(*api, current, transfer, request, redirect);
    if (status >= 300 && status < 400 && !redirect.empty()) {
      current = resolveRedirect(current, redirect);
      continue;
    }
    return Response{.status = status};
  }
  throw PackageError(PackageErrorKind::Network, "too many redirects downloading " +
                                                    displayUrl(url) + " (more than " +
                                                    std::to_string(MAX_REDIRECTS) + ")");
}

auto HttpClient::getText(const std::string& url, const RequestOptions& request)
    -> std::pair<Response, std::string> {
  std::string body;
  Response response = get(
      url,
      [&body](std::string_view piece) -> bool {
        body.append(piece);
        return true;
      },
      request);
  return {response, std::move(body)};
}

} // namespace lesma
