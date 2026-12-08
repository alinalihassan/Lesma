#include "liblesma/Package/GitHubSource.h"

#include <algorithm>
#include <cstdlib>
#include <utility>

#include "liblesma/Package/PackageError.h"

namespace lesma {

auto GitHubSource::Endpoints::mirror(std::string_view base) -> Endpoints {
  std::string trimmed(base);
  while (trimmed.ends_with('/') && !trimmed.ends_with("://")) {
    trimmed.pop_back();
  }
  return Endpoints{.gitBase = trimmed, .archiveBase = trimmed};
}

auto GitHubSource::Endpoints::fromEnvironment() -> Endpoints {
  std::string const name(HOST_ENV);
  if (const char* host = std::getenv(name.c_str()); host != nullptr && *host != '\0') {
    return mirror(host);
  }
  return Endpoints{};
}

GitHubSource::GitHubSource(Endpoints endpoints, std::optional<std::string> token)
    : bases(std::move(endpoints)), http([this, &token]() -> HttpClient::Options {
        HttpClient::Options options;
        options.githubToken = std::move(token);
        // A mirror may be served over plain HTTP or be files; GitHub only ever over HTTPS.
        for (const std::string* base : {&bases.gitBase, &bases.archiveBase}) {
          std::string const scheme = HttpClient::urlScheme(*base);
          if (!scheme.empty() &&
              std::ranges::find(options.allowedSchemes, scheme) == options.allowedSchemes.end()) {
            options.allowedSchemes.push_back(scheme);
          }
        }
        return options;
      }()) {}

auto GitHubSource::refsUrl(const PackageId& package) const -> std::string {
  return bases.gitBase + "/" + package.owner() + "/" + package.repo() +
         ".git/info/refs?service=git-upload-pack";
}

auto GitHubSource::archiveUrl(const PackageId& package, const std::string& ref) const
    -> std::string {
  if (bases.isGitHub() && http.hasGitHubToken()) {
    constexpr std::string_view tagsPrefix = "refs/tags/";
    std::string const name = ref.starts_with(tagsPrefix) ? ref.substr(tagsPrefix.size()) : ref;
    return std::string(API_BASE) + "/repos/" + package.owner() + "/" + package.repo() +
           "/tarball/" + name;
  }
  return bases.archiveBase + "/" + package.owner() + "/" + package.repo() + "/tar.gz/" + ref;
}

auto GitHubSource::notFoundMessage(const PackageId& package) const -> std::string {
  if (bases.isGitHub()) {
    return "package " + package.str() + " not found: there is no GitHub repository " +
           package.str() +
           ", or it is private (for a private repository, set LESMA_GITHUB_TOKEN to a token "
           "that can read it)";
  }
  return "package " + package.str() + " not found in the package mirror " + bases.gitBase + " (" +
         std::string(HOST_ENV) + ")";
}

auto GitHubSource::isObjectId(std::string_view text) -> bool {
  // SHA-1 repositories have 40 hex digits, SHA-256 ones 64.
  return (text.size() == 40 || text.size() == 64) && std::ranges::all_of(text, [](char c) -> bool {
           return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
         });
}

auto GitHubSource::addRefLine(std::string_view line, char separator, std::vector<GitRef>& refs)
    -> void {
  // "<oid> <ref>\0<capabilities>" (smart, the first line) or "<oid>\t<ref>" (dumb).
  line = line.substr(0, line.find('\0'));
  if (line.ends_with('\n')) {
    line.remove_suffix(1);
  }
  std::size_t const split = line.find(separator);
  if (split == std::string_view::npos || !isObjectId(line.substr(0, split))) {
    throw PackageError(PackageErrorKind::Network,
                       "unexpected answer listing the versions: a malformed ref line");
  }
  std::string_view const object = line.substr(0, split);
  std::string_view name = line.substr(split + 1);
  if (name == "capabilities^{}") {
    // An empty repository advertises only its capabilities.
    return;
  }
  if (name.ends_with("^{}")) {
    name.remove_suffix(3);
    auto it =
        std::ranges::find_if(refs, [name](const GitRef& ref) -> bool { return ref.name == name; });
    if (it != refs.end()) {
      it->peeled = std::string(object);
    }
    return;
  }
  refs.push_back(GitRef{.name = std::string(name), .object = std::string(object), .peeled = {}});
}

auto GitHubSource::parseRefAdvertisement(std::string_view data) -> std::vector<GitRef> {
  std::vector<GitRef> refs;
  auto hexValue = [](char c) -> int {
    if (c >= '0' && c <= '9') {
      return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
      return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
      return c - 'A' + 10;
    }
    return -1;
  };
  bool const smart =
      data.size() >= 4 &&
      std::ranges::all_of(data.substr(0, 4), [&](char c) -> bool { return hexValue(c) >= 0; }) &&
      data.substr(4).starts_with("# service=");
  if (!smart) {
    // A dumb-HTTP info/refs file: one "<oid>\t<ref>" line per ref; empty for an empty repository.
    while (!data.empty()) {
      std::size_t const end = data.find('\n');
      std::string_view const line = data.substr(0, end);
      data = end == std::string_view::npos ? std::string_view() : data.substr(end + 1);
      if (!line.empty()) {
        addRefLine(line, '\t', refs);
      }
    }
    return refs;
  }
  while (!data.empty()) {
    if (data.size() < 4) {
      throw PackageError(PackageErrorKind::Network,
                         "unexpected answer listing the versions: a truncated pkt-line");
    }
    std::size_t length = 0;
    for (char const c : data.substr(0, 4)) {
      int const digit = hexValue(c);
      if (digit < 0) {
        throw PackageError(PackageErrorKind::Network,
                           "unexpected answer listing the versions: a malformed pkt-line");
      }
      length = (length * 16U) + static_cast<std::size_t>(digit);
    }
    if (length < 4) {
      // 0000 flush, 0001 delimiter, 0002 response end: no payload.
      data.remove_prefix(4);
      continue;
    }
    if (length > data.size()) {
      throw PackageError(PackageErrorKind::Network,
                         "unexpected answer listing the versions: a truncated pkt-line");
    }
    std::string_view const payload = data.substr(4, length - 4);
    data.remove_prefix(length);
    if (payload.starts_with("# service=")) {
      continue;
    }
    addRefLine(payload, ' ', refs);
  }
  return refs;
}

auto GitHubSource::versionsFromRefs(const std::vector<GitRef>& refs) -> std::vector<TaggedVersion> {
  constexpr std::string_view tagsPrefix = "refs/tags/";
  std::vector<TaggedVersion> versions;
  for (const GitRef& ref : refs) {
    if (!ref.name.starts_with(tagsPrefix)) {
      continue;
    }
    std::string const tag = ref.name.substr(tagsPrefix.size());
    auto version = SemVer::fromTag(tag);
    if (!version) {
      continue;
    }
    std::string const commit = ref.peeled.empty() ? ref.object : ref.peeled;
    auto existing = std::ranges::find_if(
        versions, [&](const TaggedVersion& known) -> bool { return known.version == *version; });
    if (existing != versions.end()) {
      if (!existing->tag.starts_with('v') && tag.starts_with('v')) {
        existing->tag = tag;
        existing->commit = commit;
      }
      continue;
    }
    versions.push_back(TaggedVersion{.version = *version, .tag = tag, .commit = commit});
  }
  std::ranges::sort(versions, {}, &TaggedVersion::version);
  return versions;
}

auto GitHubSource::versions(const PackageId& package) -> std::vector<TaggedVersion> {
  {
    std::lock_guard<std::mutex> const lock(cacheMutex);
    if (auto it = versionCache.find(package); it != versionCache.end()) {
      return it->second;
    }
  }
  std::string const url = refsUrl(package);
  HttpClient::RequestOptions request;
  request.maxBytes = MAX_REFS_BYTES;
  request.acceptEncoding = true;
  std::pair<HttpClient::Response, std::string> answer;
  try {
    answer = http.getText(url, request);
  } catch (const PackageError& error) {
    if (error.kind() == PackageErrorKind::NotFound) {
      throw PackageError(PackageErrorKind::NotFound, notFoundMessage(package));
    }
    throw;
  }
  long const status = answer.first.status;
  // GitHub answers 401 (asking for credentials) for a repository that does not exist or that
  // the request may not see, 404 with a token that cannot see it.
  if (status == 401 || status == 403 || status == 404) {
    throw PackageError(PackageErrorKind::NotFound, notFoundMessage(package));
  }
  if (status != 200) {
    throw PackageError(PackageErrorKind::Network, "listing the versions of " + package.str() +
                                                      " failed: " + url + " answered HTTP " +
                                                      std::to_string(status));
  }
  std::vector<TaggedVersion> found = versionsFromRefs(parseRefAdvertisement(answer.second));
  std::lock_guard<std::mutex> const lock(cacheMutex);
  versionCache[package] = found;
  return found;
}

auto GitHubSource::downloadArchive(const PackageId& package, const std::string& ref,
                                   const HttpClient::Sink& sink) -> void {
  std::string const url = archiveUrl(package, ref);
  HttpClient::RequestOptions request;
  request.maxBytes = MAX_ARCHIVE_BYTES;
  request.acceptEncoding = false;
  HttpClient::Response response;
  std::string const what = package.str() + " at " + ref;
  try {
    response = http.get(url, sink, request);
  } catch (const PackageError& error) {
    if (error.kind() == PackageErrorKind::NotFound) {
      throw PackageError(PackageErrorKind::NotFound, "no archive of " + what + " (" + url + ")");
    }
    throw;
  }
  if (response.status == 401 || response.status == 403 || response.status == 404) {
    throw PackageError(PackageErrorKind::NotFound, "no archive of " + what + ": " + url +
                                                       " answered HTTP " +
                                                       std::to_string(response.status));
  }
  if (response.status != 200) {
    throw PackageError(PackageErrorKind::Network, "downloading " + what + " failed: " + url +
                                                      " answered HTTP " +
                                                      std::to_string(response.status));
  }
}

} // namespace lesma
