#pragma once

#include <cstdint>
#include <functional>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace lesma {

/** GET requests for the package manager, over the system's libcurl loaded at run time
 *  (`dlopen`: macOS `/usr/lib/libcurl.4.dylib`, Linux `libcurl.so.4` or the gnutls/nss builds'
 *  sonames), so the compiler has no link-time dependency on curl and runs without it until a
 *  download is needed. In the compiler built for the web (`__EMSCRIPTEN__`) every request fails
 *  with PackageErrorKind::Unavailable.
 *
 *  - Redirects are followed by the client itself (at most MAX_REDIRECTS), so that every hop is
 *    checked: its scheme must be allowed, and the GitHub token goes only to GitHub hosts over
 *    HTTPS (`isGitHubHost`), never to a redirect target elsewhere.
 *  - The token is `$LESMA_GITHUB_TOKEN`, else `$GITHUB_TOKEN`, sent as HTTP Basic credentials
 *    `x-access-token:<token>` (what GitHub's git endpoint accepts; its API and codeload accept it
 *    too). It never appears in an error message, and neither does a URL's query string (GitHub
 *    redirects private archives to a URL with a temporary token in it).
 *  - User-Agent `lesma`; proxies from the environment as curl reads them (`https_proxy`, ...).
 *  - Connecting may take CONNECT_TIMEOUT_SECONDS; a transfer is abandoned when it moves fewer
 *    than LOW_SPEED_BYTES per second for LOW_SPEED_SECONDS, never for being long. */
class HttpClient {
public:
  static constexpr int MAX_REDIRECTS = 10;
  static constexpr long CONNECT_TIMEOUT_SECONDS = 30;
  static constexpr long LOW_SPEED_BYTES = 1;
  static constexpr long LOW_SPEED_SECONDS = 60;
  static constexpr std::string_view USER_AGENT = "lesma";

  struct Options {
    /** Schemes a request and every redirect may use. */
    std::vector<std::string> allowedSchemes = {"https"};
    /** The token for GitHub hosts; nullopt: read the environment (see the class comment). An
     *  empty string sends none. */
    std::optional<std::string> githubToken;
  };

  struct RequestOptions {
    /** The body's size limit: a larger one stops the transfer with PackageErrorKind::Integrity. */
    std::uint64_t maxBytes = 1ULL << 30U;
    /** Ask for gzip/deflate transfer encoding (curl decodes it). Off for archives, which are
     *  compressed already and must arrive as served. */
    bool acceptEncoding = false;
  };

  /** Receives the body of a successful (2xx) response in pieces; returning false stops the
   *  transfer, and get() then rethrows what the sink threw or reports it stopped. */
  using Sink = std::function<bool(std::string_view)>;

  struct Response {
    long status = 0;
  };

  explicit HttpClient(Options options);
  HttpClient();

  /** GET \p url; a 2xx body goes to \p sink, any other status is returned with nothing written
   *  (file:// gives 200, or NotFound when the file is missing). Throws PackageError: Network for
   *  a failed transfer, NotFound for a missing local file, Unavailable without libcurl,
   *  Invalid for a scheme that is not allowed, Integrity over the size limit. */
  auto get(const std::string& url, const Sink& sink, const RequestOptions& request) -> Response;
  /** GET \p url into a string (only for 2xx; the status says). */
  auto getText(const std::string& url, const RequestOptions& request)
      -> std::pair<Response, std::string>;

  /** Whether a GitHub token is configured. */
  [[nodiscard]] auto hasGitHubToken() const -> bool { return !token.empty(); }

  /** Whether downloads can work here: libcurl loads. */
  [[nodiscard]] static auto isAvailable() -> bool;
  /** Why libcurl could not be loaded, with what to do about it; empty if it loads. */
  [[nodiscard]] static auto unavailableReason() -> std::string;

  /** The scheme of \p url, lowercase (`https`); empty if there is none. */
  [[nodiscard]] static auto urlScheme(std::string_view url) -> std::string;
  /** The host of \p url, lowercase, without user info or port; empty if there is none. */
  [[nodiscard]] static auto urlHost(std::string_view url) -> std::string;
  /** Hosts that may receive the GitHub token: github.com, its subdomains (codeload, api) and
   *  githubusercontent.com's. */
  [[nodiscard]] static auto isGitHubHost(std::string_view host) -> bool;
  /** The `Authorization` header to send with a request to \p url, or empty: only for https URLs
   *  of GitHub hosts and a non-empty \p token. */
  [[nodiscard]] static auto authorizationHeader(std::string_view url, const std::string& token)
      -> std::string;
  /** \p url for messages: without its query string or fragment, which may carry credentials. */
  [[nodiscard]] static auto displayUrl(std::string_view url) -> std::string;
  /** \p location resolved against \p base (absolute, scheme-relative, absolute-path or relative).
   */
  [[nodiscard]] static auto resolveRedirect(std::string_view base, std::string_view location)
      -> std::string;

private:
  struct Curl;
  struct Transfer;

  /** libcurl's entry points, loaded once per process; null when it cannot be loaded. */
  [[nodiscard]] static auto curl() -> const Curl*;
  [[nodiscard]] static auto curlState() -> const Curl&;
  [[nodiscard]] static auto loadCurl() -> Curl*;
  [[nodiscard]] static auto environmentToken() -> std::string;
  static auto writeCallback(char* data, std::size_t size, std::size_t count, void* userData)
      -> std::size_t;
  auto performOnce(const Curl& api, const std::string& url, Transfer& transfer,
                   const RequestOptions& request, std::string& redirect) -> long;

  Options options;
  std::string token;
};

} // namespace lesma
