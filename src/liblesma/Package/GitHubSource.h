#pragma once

#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "liblesma/Package/HttpClient.h"
#include "liblesma/Package/PackageId.h"
#include "liblesma/Package/SemVer.h"

namespace lesma {

/** One ref of a repository, as git advertises it. */
struct GitRef {
  /** `refs/tags/v1.2.0`. */
  std::string name;
  /** The object the ref points at: a commit, or an annotated tag object. */
  std::string object;
  /** For an annotated tag, the commit it points at (git's `^{}` entry); empty otherwise. */
  std::string peeled;
};

/** A published version: a tag named `vX.Y.Z` or `X.Y.Z`, and its commit. */
struct TaggedVersion {
  SemVer version;
  /** The tag's name, `v1.2.0` or `1.2.0`. */
  std::string tag;
  /** The commit the tag points at (peeled through an annotated tag), hex. */
  std::string commit;
};

/** Where packages come from: GitHub repositories, or a mirror laid out the same way.
 *
 *  - **Versions** are read from git's smart HTTP ref advertisement,
 *    `<gitBase>/<owner>/<repo>.git/info/refs?service=git-upload-pack` (what `git ls-remote`
 *    reads): one request per package, not GitHub's REST API, which allows 60 unauthenticated
 *    requests an hour. Dumb-HTTP `info/refs` files (`<sha>\t<ref>` lines, as
 *    `git update-server-info` writes) are read too.
 *  - **Archives** are `<archiveBase>/<owner>/<repo>/tar.gz/<ref>`, `<ref>` being
 *    `refs/tags/<tag>` or a full commit SHA (GitHub's codeload service; GitHub's own
 *    `https://github.com/<owner>/<repo>/archive/refs/tags/<tag>.tar.gz` redirects there).
 *    Codeload does not accept tokens, so with a GitHub token (which may be for a private
 *    repository) archives come from the REST API instead,
 *    `https://api.github.com/repos/<owner>/<repo>/tarball/<sha or tag>`, which redirects to
 *    codeload with a temporary credential; authenticated, the API allows 5,000 requests an hour.
 *
 *  `$LESMA_PACKAGE_HOST` (or the Endpoints given to the constructor) replaces both bases, for a
 *  mirror or a test fixture; `file://` works, so a mirror can be plain files:
 *
 *      <root>/<owner>/<repo>.git/info/refs              ref advertisement (smart or dumb)
 *      <root>/<owner>/<repo>/tar.gz/refs/tags/<tag>     the tag's .tar.gz
 *      <root>/<owner>/<repo>/tar.gz/<commit sha>        the commit's .tar.gz (optional)
 *
 *  with owner and repo in lowercase (PackageId's normal form; `?service=...` is ignored for
 *  file URLs). Each archive holds one top-level directory, as GitHub's do (`git archive
 *  --prefix=<repo>-<tag>/ --format=tar.gz <tag>` makes one). Only GitHub hosts over HTTPS ever
 *  receive the GitHub token (HttpClient). */
class GitHubSource {
public:
  static constexpr std::string_view DEFAULT_GIT_BASE = "https://github.com";
  static constexpr std::string_view DEFAULT_ARCHIVE_BASE = "https://codeload.github.com";
  static constexpr std::string_view API_BASE = "https://api.github.com";
  static constexpr std::string_view HOST_ENV = "LESMA_PACKAGE_HOST";
  /** A ref advertisement larger than this is refused. */
  static constexpr std::uint64_t MAX_REFS_BYTES = 32ULL * 1024U * 1024U;
  /** A compressed archive larger than this is refused (the unpacked size has its own limit,
   *  ArchiveLimits). */
  static constexpr std::uint64_t MAX_ARCHIVE_BYTES = 256ULL * 1024U * 1024U;

  struct Endpoints {
    std::string gitBase{DEFAULT_GIT_BASE};
    std::string archiveBase{DEFAULT_ARCHIVE_BASE};

    /** GitHub, unless `$LESMA_PACKAGE_HOST` names a mirror (both bases). */
    [[nodiscard]] static auto fromEnvironment() -> Endpoints;
    /** One base for both, e.g. `file:///tmp/mirror`. Trailing slashes are dropped. */
    [[nodiscard]] static auto mirror(std::string_view base) -> Endpoints;
    [[nodiscard]] auto isGitHub() const -> bool {
      return gitBase == DEFAULT_GIT_BASE && archiveBase == DEFAULT_ARCHIVE_BASE;
    }
  };

  /** \p token: as HttpClient::Options::githubToken (nullopt reads the environment). */
  explicit GitHubSource(Endpoints endpoints = Endpoints::fromEnvironment(),
                        std::optional<std::string> token = std::nullopt);

  [[nodiscard]] auto endpoints() const -> const Endpoints& { return bases; }

  /** \p package's published versions, oldest first (fetched once per GitHubSource). Throws
   *  PackageError: NotFound for a repository that does not exist or is private, Network,
   *  Unavailable. */
  auto versions(const PackageId& package) -> std::vector<TaggedVersion>;
  /** Streams the `.tar.gz` of \p ref (`refs/tags/<tag>` or a commit SHA) to \p sink. Throws
   *  PackageError: NotFound when there is no such ref. */
  auto downloadArchive(const PackageId& package, const std::string& ref,
                       const HttpClient::Sink& sink) -> void;

  [[nodiscard]] auto refsUrl(const PackageId& package) const -> std::string;
  [[nodiscard]] auto archiveUrl(const PackageId& package, const std::string& ref) const
      -> std::string;

  /** The refs in a smart-HTTP advertisement (pkt-lines) or a dumb-HTTP `info/refs` file. Throws
   *  PackageError (Network) for anything else, such as an HTML page. */
  [[nodiscard]] static auto parseRefAdvertisement(std::string_view data) -> std::vector<GitRef>;
  /** The tags among \p refs that name versions, oldest first; when `vX.Y.Z` and `X.Y.Z` both
   *  exist, `vX.Y.Z`. */
  [[nodiscard]] static auto versionsFromRefs(const std::vector<GitRef>& refs)
      -> std::vector<TaggedVersion>;

private:
  [[nodiscard]] static auto isObjectId(std::string_view text) -> bool;
  static auto addRefLine(std::string_view line, char separator, std::vector<GitRef>& refs) -> void;
  [[nodiscard]] auto notFoundMessage(const PackageId& package) const -> std::string;

  Endpoints bases;
  HttpClient http;
  std::mutex cacheMutex;
  std::map<PackageId, std::vector<TaggedVersion>> versionCache;
};

} // namespace lesma
