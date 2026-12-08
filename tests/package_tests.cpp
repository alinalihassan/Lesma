// The package manager's library (src/liblesma/Package): versions, names, the HTTP client's
// rules, git ref advertisements, archives, content hashes, the store (against a file:// mirror)
// and resolution (against an in-memory source). Nothing here uses the network unless
// LESMA_TEST_NETWORK=1, and nothing writes outside temporary directories.

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <llvm/ADT/SmallString.h>
#include <llvm/ADT/StringExtras.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/SHA256.h>

#include <arpa/inet.h>
#include <gtest/gtest.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include <zlib.h>

#include "liblesma/Package/Archive.h"
#include "liblesma/Package/ContentHash.h"
#include "liblesma/Package/GitHubSource.h"
#include "liblesma/Package/HttpClient.h"
#include "liblesma/Package/PackageError.h"
#include "liblesma/Package/PackageId.h"
#include "liblesma/Package/PackageResolver.h"
#include "liblesma/Package/PackageStore.h"
#include "liblesma/Package/SemVer.h"

using namespace lesma;
using namespace std::string_view_literals;
namespace fs = std::filesystem;

// Helpers shared by the tests below, as static members (no anonymous namespaces).
class PackageTestSupport {
public:
  /** A fresh directory under the system's temporary directory, removed with its contents. */
  class TempDir {
  public:
    TempDir() {
      llvm::SmallString<128> created;
      if (llvm::sys::fs::createUniqueDirectory("lesma-package-test", created)) {
        ADD_FAILURE() << "cannot create a temporary directory";
      }
      // Canonical (macOS's /var is /private/var), so paths compare as they are printed.
      dir = fs::canonical(fs::path(created.str().str()));
    }
    TempDir(const TempDir&) = delete;
    TempDir(TempDir&&) = delete;
    auto operator=(const TempDir&) -> TempDir& = delete;
    auto operator=(TempDir&&) -> TempDir& = delete;
    ~TempDir() {
      std::error_code ec;
      fs::remove_all(dir, ec);
    }
    [[nodiscard]] auto path() const -> const fs::path& { return dir; }

  private:
    fs::path dir;
  };

  /** Builds tar streams header by header, so tests can make every kind of hostile archive. */
  class TarBuilder {
  public:
    auto entry(std::string_view name, char type, std::string_view data = {}, unsigned mode = 0644,
               std::string_view link = {}, std::string_view prefix = {}) -> TarBuilder& {
      std::string header(512, '\0');
      header.replace(0, std::min<std::size_t>(name.size(), 100), name.substr(0, 100));
      octal(header, 100, 8, mode);
      octal(header, 108, 8, 1000);
      octal(header, 116, 8, 1000);
      octal(header, 124, 12, data.size());
      octal(header, 136, 12, 1700000000);
      header[156] = type;
      header.replace(157, std::min<std::size_t>(link.size(), 100), link.substr(0, 100));
      header.replace(257, 6, "ustar\0"sv);
      header.replace(263, 2, "00");
      header.replace(345, std::min<std::size_t>(prefix.size(), 155), prefix.substr(0, 155));
      header.replace(148, 8, "        ");
      unsigned sum = 0;
      for (char const c : header) {
        sum += static_cast<unsigned char>(c);
      }
      std::array<char, 8> checksum{};
      std::snprintf(checksum.data(), checksum.size(), "%06o", sum);
      header.replace(148, 6, checksum.data(), 6);
      header[154] = '\0';
      header[155] = ' ';
      out += header;
      out += data;
      out.append((512 - (data.size() % 512)) % 512, '\0');
      return *this;
    }
    auto file(std::string_view name, std::string_view content, unsigned mode = 0644)
        -> TarBuilder& {
      return entry(name, '0', content, mode);
    }
    auto directory(std::string_view name) -> TarBuilder& { return entry(name, '5', {}, 0755); }
    auto pax(const std::vector<std::pair<std::string, std::string>>& records, char type = 'x')
        -> TarBuilder& {
      std::string data;
      for (const auto& [key, value] : records) {
        std::size_t const body = key.size() + value.size() + 3; // " ", "=", "\n"
        std::size_t length = body + 1;
        while (std::to_string(length).size() + body != length) {
          length = std::to_string(length).size() + body;
        }
        data += std::to_string(length) + " " + key + "=" + value + "\n";
      }
      return entry(type == 'g' ? "pax_global_header" : "PaxHeader", type, data, 0644);
    }
    auto gnuLongName(std::string_view name) -> TarBuilder& {
      return entry("././@LongLink", 'L', std::string(name) + '\0');
    }
    [[nodiscard]] auto finish() const -> std::string { return out + std::string(1024, '\0'); }
    [[nodiscard]] auto unfinished() const -> const std::string& { return out; }

  private:
    static auto octal(std::string& header, std::size_t offset, std::size_t width,
                      std::uint64_t value) -> void {
      std::string digits(width - 1, '0');
      for (std::size_t i = width - 1; i-- > 0 && value != 0; value >>= 3U) {
        digits[i] = static_cast<char>('0' + (value & 7U));
      }
      header.replace(offset, width - 1, digits);
      header[offset + width - 1] = '\0';
    }

    std::string out;
  };

  static auto gzip(std::string_view data) -> std::string {
    z_stream stream{};
    EXPECT_EQ(deflateInit2(&stream, Z_BEST_COMPRESSION, Z_DEFLATED, 16 + MAX_WBITS, 8,
                           Z_DEFAULT_STRATEGY),
              Z_OK);
    std::string out(deflateBound(&stream, data.size()) + 64, '\0');
    stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(data.data()));
    stream.avail_in = static_cast<uInt>(data.size());
    stream.next_out = reinterpret_cast<Bytef*>(out.data());
    stream.avail_out = static_cast<uInt>(out.size());
    EXPECT_EQ(deflate(&stream, Z_FINISH), Z_STREAM_END);
    out.resize(stream.total_out);
    deflateEnd(&stream);
    return out;
  }

  /** A gzip stream of \p count zero bytes, compressed in pieces (a "gzip bomb"). */
  static auto gzipZeros(std::uint64_t count) -> std::string {
    z_stream stream{};
    deflateInit2(&stream, Z_BEST_COMPRESSION, Z_DEFLATED, 16 + MAX_WBITS, 8, Z_DEFAULT_STRATEGY);
    std::string const zeros(1 << 20, '\0');
    std::string out;
    std::string buffer(1 << 16, '\0');
    for (std::uint64_t written = 0; written < count;) {
      auto const piece =
          static_cast<std::size_t>(std::min<std::uint64_t>(zeros.size(), count - written));
      written += piece;
      stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(zeros.data()));
      stream.avail_in = static_cast<uInt>(piece);
      int const flush = written == count ? Z_FINISH : Z_NO_FLUSH;
      do {
        stream.next_out = reinterpret_cast<Bytef*>(buffer.data());
        stream.avail_out = static_cast<uInt>(buffer.size());
        deflate(&stream, flush);
        out.append(buffer.data(), buffer.size() - stream.avail_out);
      } while (stream.avail_out == 0);
    }
    deflateEnd(&stream);
    return out;
  }

  static auto writeFile(const fs::path& path, std::string_view content) -> void {
    fs::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary);
    out << content;
  }

  static auto readFile(const fs::path& path) -> std::string {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
  }

  static auto pktLine(std::string_view payload) -> std::string {
    std::array<char, 5> length{};
    std::snprintf(length.data(), length.size(), "%04x", static_cast<unsigned>(payload.size() + 4));
    return std::string(length.data(), 4) + std::string(payload);
  }

  /** A fake commit id for \p seed. */
  static auto commitFor(std::string_view seed) -> std::string {
    return llvm::toHex(llvm::SHA256::hash(llvm::arrayRefFromStringRef(seed)), true).substr(0, 40);
  }

  /** A file:// package mirror (GitHubSource's layout) in a temporary directory. */
  class Mirror {
  public:
    struct Release {
      std::string tag;
      std::map<std::string, std::string> files;
      /** Points the tag at an annotated tag object (peeled in the advertisement). */
      bool annotated = false;
    };

    auto publish(std::string_view owner, std::string_view repo, const Release& release)
        -> std::string {
      std::string const key = std::string(owner) + "/" + std::string(repo);
      std::string const commit =
          commitFor(key + "@" + release.tag + "#" + std::to_string(releases[key].size()));
      writeArchive(owner, repo, commit, release.tag, release.files);
      releases[key].push_back({release.tag, commit, release.annotated});
      writeRefs(owner, repo);
      return commit;
    }

    auto writeArchive(std::string_view owner, std::string_view repo, const std::string& commit,
                      std::string_view tag, const std::map<std::string, std::string>& files)
        -> void {
      TarBuilder tar;
      tar.pax({{"comment", commit}}, 'g');
      std::string const top = std::string(repo) + "-" + std::string(tag) + "/";
      tar.directory(top);
      for (const auto& [name, content] : files) {
        tar.file(top + name, content);
      }
      std::string const archive = gzip(tar.finish());
      fs::path const base = dir.path() / owner / repo / "tar.gz";
      writeFile(base / commit, archive);
      writeFile(base / "refs" / "tags" / tag, archive);
    }

    [[nodiscard]] auto url() const -> std::string { return "file://" + dir.path().string(); }
    [[nodiscard]] auto source() const -> GitHubSource::Endpoints {
      return GitHubSource::Endpoints::mirror(url());
    }
    [[nodiscard]] auto root() const -> const fs::path& { return dir.path(); }

  private:
    struct Published {
      std::string tag;
      std::string commit;
      bool annotated;
    };

    auto writeRefs(std::string_view owner, std::string_view repo) -> void {
      std::string const key = std::string(owner) + "/" + std::string(repo);
      std::string refs = pktLine("# service=git-upload-pack\n") + "0000";
      std::string const head = commitFor(key + "HEAD");
      refs += pktLine(head + " HEAD" + std::string(1, '\0') +
                      "multi_ack thin-pack side-band symref=HEAD:refs/heads/main\n");
      refs += pktLine(head + " refs/heads/main\n");
      for (const Published& published : releases[key]) {
        if (published.annotated) {
          refs += pktLine(commitFor("tag object " + published.commit) + " refs/tags/" +
                          published.tag + "\n");
          refs += pktLine(published.commit + " refs/tags/" + published.tag + "^{}\n");
        } else {
          refs += pktLine(published.commit + " refs/tags/" + published.tag + "\n");
        }
      }
      refs += "0000";
      writeFile(dir.path() / owner / (std::string(repo) + ".git") / "info" / "refs", refs);
    }

    TempDir dir;
    std::map<std::string, std::vector<Published>> releases;
  };

  /** An HTTP/1.1 server on 127.0.0.1 for the client's redirect and error handling: each path
   *  answers with a fixed response, one request per connection. */
  class LocalHttpServer {
  public:
    struct Route {
      int status = 200;
      std::string headers;
      std::string body;
    };

    LocalHttpServer() {
      listener = ::socket(AF_INET, SOCK_STREAM, 0);
      sockaddr_in address{};
      address.sin_family = AF_INET;
      address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      address.sin_port = 0;
      EXPECT_EQ(::bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)), 0);
      EXPECT_EQ(::listen(listener, 16), 0);
      socklen_t length = sizeof(address);
      ::getsockname(listener, reinterpret_cast<sockaddr*>(&address), &length);
      port = ntohs(address.sin_port);
      thread = std::thread([this] { serve(); });
    }
    LocalHttpServer(const LocalHttpServer&) = delete;
    LocalHttpServer(LocalHttpServer&&) = delete;
    auto operator=(const LocalHttpServer&) -> LocalHttpServer& = delete;
    auto operator=(LocalHttpServer&&) -> LocalHttpServer& = delete;
    ~LocalHttpServer() {
      stopping = true;
      thread.join();
      ::close(listener);
    }

    auto route(const std::string& path, Route response) -> void {
      std::lock_guard<std::mutex> const lock(mutex);
      routes[path] = std::move(response);
    }
    [[nodiscard]] auto url(std::string_view path) const -> std::string {
      return "http://127.0.0.1:" + std::to_string(port) + std::string(path);
    }
    [[nodiscard]] auto requests() -> std::vector<std::string> {
      std::lock_guard<std::mutex> const lock(mutex);
      return received;
    }

  private:
    auto serve() -> void {
      while (!stopping) {
        pollfd ready{.fd = listener, .events = POLLIN, .revents = 0};
        if (::poll(&ready, 1, 20) <= 0) {
          continue;
        }
        int const connection = ::accept(listener, nullptr, nullptr);
        if (connection < 0) {
          continue;
        }
        std::string request;
        std::array<char, 4096> buffer{};
        while (request.find("\r\n\r\n") == std::string::npos) {
          ssize_t const got = ::recv(connection, buffer.data(), buffer.size(), 0);
          if (got <= 0) {
            break;
          }
          request.append(buffer.data(), static_cast<std::size_t>(got));
        }
        std::size_t const start = request.find(' ') + 1;
        std::string path = request.substr(start, request.find(' ', start) - start);
        path = path.substr(0, path.find('?'));
        Route response{.status = 404, .headers = {}, .body = "not found"};
        {
          std::lock_guard<std::mutex> const lock(mutex);
          received.push_back(request);
          if (auto it = routes.find(path); it != routes.end()) {
            response = it->second;
          }
        }
        std::string const answer = "HTTP/1.1 " + std::to_string(response.status) + " X\r\n" +
                                   response.headers +
                                   "Content-Length: " + std::to_string(response.body.size()) +
                                   "\r\nConnection: close\r\n\r\n" + response.body;
        std::string_view rest = answer;
        while (!rest.empty()) {
          ssize_t const sent = ::send(connection, rest.data(), rest.size(), 0);
          if (sent <= 0) {
            break;
          }
          rest.remove_prefix(static_cast<std::size_t>(sent));
        }
        ::close(connection);
      }
    }

    int listener = -1;
    int port = 0;
    std::atomic<bool> stopping{false};
    std::thread thread;
    std::mutex mutex;
    std::map<std::string, Route> routes;
    std::vector<std::string> received;
  };

  /** An in-memory PackageSource for the resolver. */
  class FakeSource : public PackageSource {
  public:
    auto add(std::string_view package, std::string_view version,
             const std::vector<std::string>& requirements = {}) -> FakeSource& {
      std::vector<Requirement> parsed;
      for (const std::string& requirement : requirements) {
        parsed.push_back(Requirement::parse(requirement));
      }
      packages[PackageId::parseOrThrow(package)][SemVer::parseOrThrow(version)] = parsed;
      return *this;
    }

    auto versions(const PackageId& package) -> std::vector<SemVer> override {
      ++versionCalls;
      auto it = packages.find(package);
      if (it == packages.end()) {
        throw PackageError(PackageErrorKind::NotFound, "package " + package.str() + " not found");
      }
      std::vector<SemVer> found;
      for (const auto& [version, requirements] : it->second) {
        found.push_back(version);
      }
      return found;
    }

    auto requirements(const PackageId& package, const SemVer& version)
        -> std::vector<Requirement> override {
      ++requirementCalls;
      return packages.at(package).at(version);
    }

    int versionCalls = 0;
    int requirementCalls = 0;

  private:
    std::map<PackageId, std::map<SemVer, std::vector<Requirement>>> packages;
  };

  static auto requirements(const std::vector<std::string>& texts) -> std::vector<Requirement> {
    std::vector<Requirement> parsed;
    for (const std::string& text : texts) {
      parsed.push_back(Requirement::parse(text));
    }
    return parsed;
  }

  /** `owner/repo@version` of every package of \p resolution. */
  static auto chosen(const Resolution& resolution) -> std::vector<std::string> {
    std::vector<std::string> names;
    for (const ResolvedPackage& package : resolution.packages) {
      names.push_back(package.package.str() + "@" + package.version.str());
    }
    return names;
  }

  /** The kind and message of the PackageError \p action throws. */
  template <typename Action>
  static auto errorOf(Action&& action) -> std::pair<PackageErrorKind, std::string> {
    try {
      action();
    } catch (const PackageError& error) {
      return {error.kind(), error.what()};
    }
    ADD_FAILURE() << "no PackageError was thrown";
    return {PackageErrorKind::Invalid, ""};
  }

  static auto extract(const std::string& tar, const fs::path& destination,
                      const ArchiveLimits& limits = {}) -> ExtractionResult {
    return TarExtractor::extractTarGz(gzip(tar), destination, true, limits);
  }
};

using Support = PackageTestSupport;

// ---------------------------------------------------------------------------------------------
// SemVer

TEST(SemVerTest, ParsesAndPrintsValidVersions) {
  for (const char* text :
       {"0.0.0", "1.2.3", "10.20.30", "1.0.0-alpha", "1.0.0-alpha.1", "1.0.0-0.3.7",
        "1.0.0-x.7.z.92", "1.0.0+20130313144700", "1.0.0-beta+exp.sha.5114f85", "1.0.0-x-y-z.--"}) {
    auto version = SemVer::parse(text);
    ASSERT_TRUE(version.has_value()) << text;
    EXPECT_EQ(version->str(), text);
  }
  auto version = SemVer::parse("1.2.3-rc.1+build.5");
  ASSERT_TRUE(version);
  EXPECT_EQ(version->major, 1U);
  EXPECT_EQ(version->minor, 2U);
  EXPECT_EQ(version->patch, 3U);
  EXPECT_EQ(version->prerelease, (std::vector<std::string>{"rc", "1"}));
  EXPECT_EQ(version->build, (std::vector<std::string>{"build", "5"}));
}

TEST(SemVerTest, RejectsInvalidVersions) {
  for (const char* text : {"",           "1",          "1.2",
                           "1.2.3.4",    "01.2.3",     "1.02.3",
                           "1.2.03",     "v1.2.3",     " 1.2.3",
                           "1.2.3 ",     "1.2.3-",     "1.2.3+",
                           "1.2.3-01",   "1.2.3-a..b", "1.2.3-a_b",
                           "1.2.3+a..b", "-1.2.3",     "1.2.-3",
                           "a.b.c",      "1.2.3-α",    "99999999999999999999.0.0"}) {
    EXPECT_FALSE(SemVer::parse(text).has_value()) << text;
  }
  auto [kind, message] = Support::errorOf([] { (void) SemVer::parseOrThrow("1.2"); });
  EXPECT_EQ(kind, PackageErrorKind::Invalid);
  EXPECT_NE(message.find("'1.2' is not a version"), std::string::npos) << message;
}

TEST(SemVerTest, OrdersBySemVerPrecedence) {
  // The example from semver.org, section 11.
  std::vector<std::string> const ordered = {"1.0.0-alpha", "1.0.0-alpha.1", "1.0.0-alpha.beta",
                                            "1.0.0-beta",  "1.0.0-beta.2",  "1.0.0-beta.11",
                                            "1.0.0-rc.1",  "1.0.0",         "1.0.1",
                                            "1.1.0",       "1.10.0",        "2.0.0"};
  for (std::size_t i = 0; i + 1 < ordered.size(); ++i) {
    SemVer const a = SemVer::parseOrThrow(ordered[i]);
    SemVer const b = SemVer::parseOrThrow(ordered[i + 1]);
    EXPECT_LT(SemVer::comparePrecedence(a, b), 0) << ordered[i] << " < " << ordered[i + 1];
    EXPECT_LT(a, b);
    EXPECT_GT(b, a);
  }
  // Build metadata does not change precedence, but two spellings are not equal.
  SemVer const plain = SemVer::parseOrThrow("1.0.0");
  SemVer const built = SemVer::parseOrThrow("1.0.0+build.1");
  EXPECT_TRUE(plain.samePrecedence(built));
  EXPECT_NE(plain, built);
  EXPECT_EQ(plain, SemVer(1, 0, 0));
}

TEST(SemVerTest, CompatibilityLinesFollowMajorOrZeroMinor) {
  EXPECT_EQ(SemVer::parseOrThrow("1.4.0").line(), SemVer::parseOrThrow("1.9.2").line());
  EXPECT_NE(SemVer::parseOrThrow("1.4.0").line(), SemVer::parseOrThrow("2.0.0").line());
  EXPECT_EQ(SemVer::parseOrThrow("0.3.1").line(), SemVer::parseOrThrow("0.3.9").line());
  EXPECT_NE(SemVer::parseOrThrow("0.3.1").line(), SemVer::parseOrThrow("0.4.0").line());
  EXPECT_EQ(SemVer::parseOrThrow("2.5.0").line().str(), "2");
  EXPECT_EQ(SemVer::parseOrThrow("0.3.5").line().str(), "0.3");
  EXPECT_EQ(SemVer::parseOrThrow("0.0.3").line().str(), "0.0");
}

TEST(SemVerTest, SatisfiesMinimumOnItsLineOnly) {
  auto satisfies = [](const char* version, const char* minimum) {
    return SemVer::parseOrThrow(version).satisfiesMinimum(SemVer::parseOrThrow(minimum));
  };
  EXPECT_TRUE(satisfies("1.4.0", "1.4.0"));
  EXPECT_TRUE(satisfies("1.9.3", "1.4.0"));
  EXPECT_FALSE(satisfies("1.3.9", "1.4.0"));
  EXPECT_FALSE(satisfies("2.0.0", "1.4.0"));
  EXPECT_TRUE(satisfies("0.3.9", "0.3.1"));
  EXPECT_FALSE(satisfies("0.4.0", "0.3.1"));
  EXPECT_FALSE(satisfies("0.3.0", "0.3.1"));
  // Prereleases only when named exactly.
  EXPECT_FALSE(satisfies("1.5.0-beta.1", "1.4.0"));
  EXPECT_TRUE(satisfies("1.5.0-beta.1", "1.5.0-beta.1"));
  EXPECT_FALSE(satisfies("1.5.0-beta.2", "1.5.0-beta.1"));
  EXPECT_TRUE(satisfies("1.5.0", "1.5.0-beta.1"));
}

TEST(SemVerTest, ReadsVersionTags) {
  EXPECT_EQ(SemVer::fromTag("v1.2.3"), SemVer(1, 2, 3));
  EXPECT_EQ(SemVer::fromTag("1.2.3"), SemVer(1, 2, 3));
  EXPECT_FALSE(SemVer::fromTag("vv1.2.3"));
  EXPECT_FALSE(SemVer::fromTag("V1.2.3"));
  EXPECT_FALSE(SemVer::fromTag("release-1.2.3"));
  EXPECT_FALSE(SemVer::fromTag("v1.2"));
}

// ---------------------------------------------------------------------------------------------
// Package names and requirements

TEST(PackageIdTest, NormalisesCaseAndValidates) {
  auto id = PackageId::parse("Lesma-Lang/JSON.les");
  ASSERT_TRUE(id);
  EXPECT_EQ(id->owner(), "lesma-lang");
  EXPECT_EQ(id->repo(), "json.les");
  EXPECT_EQ(id->str(), "lesma-lang/json.les");
  EXPECT_EQ(*id, PackageId::parseOrThrow("lesma-lang/json.LES"));
  EXPECT_TRUE(PackageId::parse("a/b"));
  EXPECT_TRUE(PackageId::parse("a-b/.github"));
  EXPECT_TRUE(PackageId::parse("o/re_po-1.x"));
  for (const char* text :
       {"",       "a",      "/b",   "a/",    "a/b/c",   "-a/b",     "a-/b",  "a--b/c",
        "a_b/c",  "a.b/c",  "a/..", "a/.",   "a/b.git", "a/B.GIT",  "a/b c", "a/b%2f",
        "a/b\\c", "a/../b", "..",   "a/b?x", "a/b#x",   "a/b@1.0.0"}) {
    EXPECT_FALSE(PackageId::parse(text)) << text;
  }
  EXPECT_FALSE(PackageId::parse(std::string(40, 'a') + "/b"));
  EXPECT_TRUE(PackageId::parse(std::string(39, 'a') + "/b"));
  EXPECT_FALSE(PackageId::parse("a/" + std::string(101, 'b')));
  auto [kind, message] = Support::errorOf([] { (void) PackageId::parseOrThrow("owner/repo.git"); });
  EXPECT_EQ(kind, PackageErrorKind::Invalid);
  EXPECT_NE(message.find("without '.git'"), std::string::npos) << message;
}

TEST(PackageIdTest, ParsesRequirements) {
  Requirement const requirement = Requirement::parse("Owner/Repo@1.4.0");
  EXPECT_EQ(requirement.package.str(), "owner/repo");
  EXPECT_EQ(requirement.minimum, SemVer(1, 4, 0));
  EXPECT_EQ(requirement.str(), "owner/repo@1.4.0");
  for (const char* text : {"owner/repo", "owner/repo@", "owner/repo@1.4", "owner/repo@^1.4.0",
                           "owner/repo@>=1.4.0", "@1.0.0", "owner@1.0.0"}) {
    EXPECT_EQ(Support::errorOf([text] { (void) Requirement::parse(text); }).first,
              PackageErrorKind::Invalid)
        << text;
  }
}

// ---------------------------------------------------------------------------------------------
// HTTP client rules (no requests)

TEST(HttpClientTest, ParsesSchemesAndHosts) {
  EXPECT_EQ(HttpClient::urlScheme("HTTPS://GitHub.com/x"), "https");
  EXPECT_EQ(HttpClient::urlScheme("file:///tmp/x"), "file");
  EXPECT_EQ(HttpClient::urlScheme("github.com/x"), "");
  EXPECT_EQ(HttpClient::urlHost("https://GitHub.com/x"), "github.com");
  EXPECT_EQ(HttpClient::urlHost("https://codeload.github.com:443/a?b"), "codeload.github.com");
  EXPECT_EQ(HttpClient::urlHost("https://github.com@evil.example/x"), "evil.example");
  EXPECT_EQ(HttpClient::urlHost("https://user:pw@github.com/x"), "github.com");
  EXPECT_EQ(HttpClient::urlHost("https://github.com./x"), "github.com");
  EXPECT_EQ(HttpClient::urlHost("https://[::1]:8080/x"), "[::1]");
  EXPECT_EQ(HttpClient::urlHost("file:///tmp/x"), "");
}

TEST(HttpClientTest, SendsTheTokenOnlyToGitHubOverHttps) {
  EXPECT_TRUE(HttpClient::isGitHubHost("github.com"));
  EXPECT_TRUE(HttpClient::isGitHubHost("codeload.github.com"));
  EXPECT_TRUE(HttpClient::isGitHubHost("objects.githubusercontent.com"));
  EXPECT_FALSE(HttpClient::isGitHubHost("github.com.evil.example"));
  EXPECT_FALSE(HttpClient::isGitHubHost("evilgithub.com"));
  EXPECT_FALSE(HttpClient::isGitHubHost("github.co"));
  std::string const token = "secret-token";
  // Basic credentials x-access-token:secret-token, as GitHub's git endpoint wants them.
  std::string const basic = "Authorization: Basic eC1hY2Nlc3MtdG9rZW46c2VjcmV0LXRva2Vu";
  EXPECT_EQ(HttpClient::authorizationHeader("https://github.com/a/b.git/info/refs", token), basic);
  EXPECT_EQ(HttpClient::authorizationHeader("https://codeload.github.com/a/b/tar.gz/x", token),
            basic);
  EXPECT_EQ(HttpClient::authorizationHeader("https://api.github.com/repos/a/b/tarball/x", token),
            basic);
  EXPECT_EQ(HttpClient::authorizationHeader("http://github.com/a/b", token), "");
  EXPECT_EQ(HttpClient::authorizationHeader("https://mirror.example/a/b", token), "");
  EXPECT_EQ(HttpClient::authorizationHeader("https://github.com@evil.example/a", token), "");
  EXPECT_EQ(HttpClient::authorizationHeader("file:///tmp/github.com/a", token), "");
  EXPECT_EQ(HttpClient::authorizationHeader("https://github.com/a", ""), "");
}

TEST(HttpClientTest, ResolvesRedirects) {
  EXPECT_EQ(HttpClient::resolveRedirect("https://github.com/a/b/archive/x.tar.gz",
                                        "https://codeload.github.com/a/b/tar.gz/x"),
            "https://codeload.github.com/a/b/tar.gz/x");
  EXPECT_EQ(HttpClient::resolveRedirect("https://github.com/a/b?c", "/d/e"),
            "https://github.com/d/e");
  EXPECT_EQ(HttpClient::resolveRedirect("https://github.com/a/b?c", "f"), "https://github.com/a/f");
  EXPECT_EQ(HttpClient::resolveRedirect("https://github.com/a/b", "//other.example/x"),
            "https://other.example/x");
  EXPECT_EQ(HttpClient::resolveRedirect("https://github.com", "x"), "https://github.com/x");
  EXPECT_EQ(HttpClient::displayUrl("https://codeload.github.com/a/b/legacy.tar.gz/x?token=SECRET"),
            "https://codeload.github.com/a/b/legacy.tar.gz/x");
}

TEST(HttpClientTest, RefusesSchemesThatAreNotAllowed) {
  if (!HttpClient::isAvailable()) {
    GTEST_SKIP() << HttpClient::unavailableReason();
  }
  HttpClient client(HttpClient::Options{.allowedSchemes = {"https"}, .githubToken = ""});
  auto [kind, message] = Support::errorOf(
      [&client] { (void) client.getText("file:///etc/passwd", HttpClient::RequestOptions{}); });
  EXPECT_EQ(kind, PackageErrorKind::Invalid);
  EXPECT_NE(message.find("only https URLs are allowed"), std::string::npos) << message;
}

TEST(HttpClientTest, FollowsRedirectsAndChecksEveryHop) {
  if (!HttpClient::isAvailable()) {
    GTEST_SKIP() << HttpClient::unavailableReason();
  }
  Support::LocalHttpServer server;
  server.route("/final", {.status = 200, .headers = {}, .body = "hello"});
  server.route("/relative", {.status = 302, .headers = "Location: final\r\n", .body = "moved"});
  server.route(
      "/absolute",
      {.status = 301, .headers = "Location: " + server.url("/relative") + "\r\n", .body = {}});
  server.route("/loop", {.status = 302, .headers = "Location: /loop\r\n", .body = {}});
  server.route("/to-file",
               {.status = 302, .headers = "Location: file:///etc/passwd\r\n", .body = {}});
  server.route(
      "/to-https",
      {.status = 307, .headers = "Location: https://github.com/x?token=SECRET\r\n", .body = {}});
  server.route("/big", {.status = 200, .headers = {}, .body = std::string(5000, 'b')});
  server.route("/error", {.status = 500, .headers = {}, .body = "oops"});
  HttpClient client(HttpClient::Options{.allowedSchemes = {"http"}, .githubToken = "secret"});
  HttpClient::RequestOptions const options;

  auto [response, body] = client.getText(server.url("/absolute"), options);
  EXPECT_EQ(response.status, 200);
  EXPECT_EQ(body, "hello") << "only the final response's body";

  auto [missing, missingBody] = client.getText(server.url("/nothing"), options);
  EXPECT_EQ(missing.status, 404);
  EXPECT_EQ(missingBody, "");
  EXPECT_EQ(client.getText(server.url("/error"), options).first.status, 500);

  auto [loopKind, loop] =
      Support::errorOf([&] { (void) client.getText(server.url("/loop"), options); });
  EXPECT_EQ(loopKind, PackageErrorKind::Network);
  EXPECT_NE(loop.find("too many redirects"), std::string::npos) << loop;

  auto [fileKind, file] =
      Support::errorOf([&] { (void) client.getText(server.url("/to-file"), options); });
  EXPECT_EQ(fileKind, PackageErrorKind::Invalid);
  EXPECT_NE(file.find("refusing to follow a redirect"), std::string::npos) << file;
  auto [httpsKind, https] =
      Support::errorOf([&] { (void) client.getText(server.url("/to-https"), options); });
  EXPECT_EQ(httpsKind, PackageErrorKind::Invalid);
  EXPECT_EQ(https.find("SECRET"), std::string::npos) << "no query strings in messages: " << https;

  HttpClient::RequestOptions small;
  small.maxBytes = 1000;
  EXPECT_EQ(Support::errorOf([&] { (void) client.getText(server.url("/big"), small); }).first,
            PackageErrorKind::Integrity);

  for (const std::string& request : server.requests()) {
    EXPECT_EQ(request.find("Authorization"), std::string::npos) << "not a GitHub host";
    EXPECT_NE(request.find("User-Agent: lesma\r\n"), std::string::npos) << request;
  }

  // GitHub's answers for a repository it will not show, and for a failure.
  server.route("/acme/private.git/info/refs", {.status = 401, .headers = {}, .body = {}});
  server.route("/acme/broken.git/info/refs", {.status = 503, .headers = {}, .body = {}});
  GitHubSource source(GitHubSource::Endpoints::mirror(server.url("")), "");
  EXPECT_EQ(Support::errorOf([&] {
              (void) source.versions(PackageId::parseOrThrow("acme/private"));
            }).first,
            PackageErrorKind::NotFound);
  auto [brokenKind, broken] =
      Support::errorOf([&] { (void) source.versions(PackageId::parseOrThrow("acme/broken")); });
  EXPECT_EQ(brokenKind, PackageErrorKind::Network);
  EXPECT_NE(broken.find("HTTP 503"), std::string::npos) << broken;
}

// ---------------------------------------------------------------------------------------------
// Git ref advertisements

TEST(GitRefsTest, ParsesGitHubsSmartAdvertisement) {
  // Captured from https://github.com/kelseyhightower/envconfig.git/info/refs?service=
  // git-upload-pack (pull request refs left out); both `1.1.0` and `v1.1.0` exist.
  std::string_view const captured =
      "001e# service=git-upload-pack\n"
      "0000"
      "015b7834011875d613aec60c606b52c2b0fe8949fe91 HEAD\0multi_ack thin-pack side-band "
      "side-band-64k ofs-delta shallow deepen-since deepen-not deepen-relative no-progress "
      "include-tag multi_ack_detailed allow-tip-sha1-in-want allow-reachable-sha1-in-want "
      "no-done symref=HEAD:refs/heads/master filter object-format=sha1 "
      "agent=git/github-e8bf84c4ed2c-Linux\n"
      "003f7834011875d613aec60c606b52c2b0fe8949fe91 refs/heads/master\n"
      "003dac12b1f15efba734211a556d8b125110dc538016 refs/tags/1.1.0\n"
      "003e0280e33525f5d88edb71638a80b31724153225ba refs/tags/v1.0.0\n"
      "003eac12b1f15efba734211a556d8b125110dc538016 refs/tags/v1.1.0\n"
      "003e9aca109c9aec4633fced9717c4a09ecab3d33111 refs/tags/v1.2.0\n"
      "003ef611eb38b3875cc3bd991ca91c51d06446afa14c refs/tags/v1.3.0\n"
      "003e0b417c4ec4a8a82eecc22a1459a504aa55163d61 refs/tags/v1.4.0\n"
      "0000"sv;
  std::vector<GitRef> const refs = GitHubSource::parseRefAdvertisement(captured);
  ASSERT_EQ(refs.size(), 8U);
  EXPECT_EQ(refs[0].name, "HEAD");
  EXPECT_EQ(refs[0].object, "7834011875d613aec60c606b52c2b0fe8949fe91");
  EXPECT_EQ(refs[1].name, "refs/heads/master");
  std::vector<TaggedVersion> const versions = GitHubSource::versionsFromRefs(refs);
  ASSERT_EQ(versions.size(), 5U);
  std::vector<std::string> tags;
  for (const TaggedVersion& version : versions) {
    tags.push_back(version.tag);
  }
  EXPECT_EQ(tags, (std::vector<std::string>{"v1.0.0", "v1.1.0", "v1.2.0", "v1.3.0", "v1.4.0"}));
  EXPECT_EQ(versions[4].version, SemVer(1, 4, 0));
  EXPECT_EQ(versions[4].commit, "0b417c4ec4a8a82eecc22a1459a504aa55163d61");
}

TEST(GitRefsTest, PeelsAnnotatedTagsAndSkipsOtherRefs) {
  using S = PackageTestSupport;
  std::string const tagObject(40, 'a');
  std::string const commit(40, 'b');
  std::string const other(40, 'c');
  std::string const data =
      S::pktLine("# service=git-upload-pack\n") + "0000" +
      S::pktLine(other + " HEAD" + std::string(1, '\0') + "caps\n") +
      S::pktLine(tagObject + " refs/tags/v2.0.0\n") +
      S::pktLine(commit + " refs/tags/v2.0.0^{}\n") + S::pktLine(other + " refs/tags/2.0.0\n") +
      S::pktLine(other + " refs/tags/nightly\n") + S::pktLine(other + " refs/tags/v2.1\n") +
      S::pktLine(other + " refs/heads/v3.0.0\n") + S::pktLine(other + " refs/tags/v3.0.0-rc.1\n") +
      "0000";
  std::vector<TaggedVersion> const versions =
      GitHubSource::versionsFromRefs(GitHubSource::parseRefAdvertisement(data));
  ASSERT_EQ(versions.size(), 2U);
  EXPECT_EQ(versions[0].version, SemVer(2, 0, 0));
  EXPECT_EQ(versions[0].tag, "v2.0.0");
  EXPECT_EQ(versions[0].commit, commit) << "the commit, not the tag object";
  EXPECT_EQ(versions[1].version.str(), "3.0.0-rc.1");
}

TEST(GitRefsTest, ReadsEmptyRepositoriesAndDumbRefs) {
  using S = PackageTestSupport;
  std::string const empty =
      S::pktLine("# service=git-upload-pack\n") + "0000" +
      S::pktLine(std::string(40, '0') + " capabilities^{}" + std::string(1, '\0') + "caps\n") +
      "0000";
  EXPECT_TRUE(GitHubSource::parseRefAdvertisement(empty).empty());
  // `git update-server-info`'s info/refs.
  std::string const dumb = std::string(40, 'a') + "\trefs/tags/v1.0.0\n" + std::string(40, 'b') +
                           "\trefs/tags/v1.0.0^{}\n" + std::string(40, 'c') + "\trefs/heads/main\n";
  auto versions = GitHubSource::versionsFromRefs(GitHubSource::parseRefAdvertisement(dumb));
  ASSERT_EQ(versions.size(), 1U);
  EXPECT_EQ(versions[0].commit, std::string(40, 'b'));
  EXPECT_TRUE(GitHubSource::parseRefAdvertisement("").empty());
}

TEST(GitRefsTest, RejectsWhatIsNotARefAdvertisement) {
  using S = PackageTestSupport;
  for (const std::string& data :
       {std::string("<!DOCTYPE html><html>Sign in</html>"),
        S::pktLine("# service=git-upload-pack\n") + "00",
        S::pktLine("# service=git-upload-pack\n") + "0100" + std::string(40, 'a'),
        S::pktLine("# service=git-upload-pack\n") + S::pktLine("not-a-sha refs/tags/v1.0.0\n"),
        S::pktLine("# service=git-upload-pack\n") + "zzzz"}) {
    EXPECT_EQ(S::errorOf([&data] { (void) GitHubSource::parseRefAdvertisement(data); }).first,
              PackageErrorKind::Network)
        << data;
  }
}

// ---------------------------------------------------------------------------------------------
// Archives

TEST(ArchiveTest, ExtractsAGitHubStyleArchive) {
  Support::TempDir out;
  Support::TarBuilder tar;
  tar.pax({{"comment", std::string(40, 'f')}}, 'g')
      .directory("repo-1.0.0/")
      .file("repo-1.0.0/les.jsonc", "{}\n")
      .directory("repo-1.0.0/src/")
      .file("repo-1.0.0/src/main.les", "func main() {}\n")
      .file("repo-1.0.0/run.sh", "#!/bin/sh\n", 0755)
      .file("repo-1.0.0/setuid", "x", 04777)
      .file("repo-1.0.0/empty", "")
      .file("repo-1.0.0/./dot/./ted", "dotted");
  ExtractionResult const result = Support::extract(tar.finish(), out.path());
  EXPECT_EQ(result.topDirectory, "repo-1.0.0");
  EXPECT_EQ(result.files, 6U);
  EXPECT_TRUE(result.skipped.empty());
  EXPECT_EQ(Support::readFile(out.path() / "les.jsonc"), "{}\n");
  EXPECT_EQ(Support::readFile(out.path() / "src" / "main.les"), "func main() {}\n");
  EXPECT_EQ(Support::readFile(out.path() / "dot" / "ted"), "dotted");
  EXPECT_TRUE(fs::is_regular_file(out.path() / "empty"));
  auto mode = [&out](const char* name) {
    struct stat info{};
    ::stat((out.path() / name).c_str(), &info);
    return info.st_mode & 07777U;
  };
  EXPECT_EQ(mode("les.jsonc"), 0444U);
  EXPECT_EQ(mode("run.sh"), 0555U);
  EXPECT_EQ(mode("setuid"), 0555U) << "no setuid, setgid, sticky or write bits";
  EXPECT_FALSE(fs::exists(out.path() / "repo-1.0.0"));
}

TEST(ArchiveTest, ReadsLongNames) {
  Support::TempDir out;
  std::string const deep = "a/" + std::string(120, 'b') + "/c.les";
  std::string const deeper = "d/" + std::string(150, 'e') + "/f.les";
  std::string const prefixed = std::string(90, 'g');
  Support::TarBuilder tar;
  tar.pax({{"path", "top/" + deep}, {"mtime", "1700000000.5"}})
      .file("top/truncated-name-ignored", "pax")
      .gnuLongName("top/" + deeper)
      .file("top/also-ignored", "gnu")
      .entry("h.les", '0', "ustar", 0644, {}, "top/" + prefixed);
  ExtractionResult const result = Support::extract(tar.finish(), out.path());
  EXPECT_EQ(result.files, 3U);
  EXPECT_EQ(Support::readFile(out.path() / deep), "pax");
  EXPECT_EQ(Support::readFile(out.path() / deeper), "gnu");
  EXPECT_EQ(Support::readFile(out.path() / prefixed / "h.les"), "ustar");
}

TEST(ArchiveTest, SkipsLinksAndDevices) {
  Support::TempDir out;
  Support::TempDir outside;
  Support::TarBuilder tar;
  tar.directory("top/")
      .entry("top/link", '2', {}, 0777, outside.path().string())
      .entry("top/hard", '1', {}, 0644, "top/les.jsonc")
      .entry("top/char", '3')
      .entry("top/block", '4')
      .entry("top/fifo", '6')
      // Through the skipped link's name: lands in a real directory inside the destination.
      .file("top/link/escaped", "inside");
  ExtractionResult const result = Support::extract(tar.finish(), out.path());
  EXPECT_EQ(result.skipped, (std::vector<std::string>{"link", "hard", "char", "block", "fifo"}));
  EXPECT_FALSE(fs::is_symlink(out.path() / "link"));
  EXPECT_EQ(Support::readFile(out.path() / "link" / "escaped"), "inside");
  EXPECT_FALSE(fs::exists(outside.path() / "escaped"));
  EXPECT_FALSE(fs::exists(out.path() / "hard"));
}

TEST(ArchiveTest, RejectsHostilePaths) {
  struct Case {
    const char* what;
    std::string tar;
    const char* expected;
  };
  std::vector<Case> cases;
  auto add = [&cases](const char* what, const Support::TarBuilder& tar, const char* expected) {
    cases.push_back({what, tar.finish(), expected});
  };
  add("absolute", Support::TarBuilder().file("/etc/passwd", "x"), "absolute path");
  add("dot-dot", Support::TarBuilder().file("top/../../escape", "x"), "'..'");
  add("dot-dot at the end", Support::TarBuilder().directory("top/a/..").file("top/x", "x"), "'..'");
  add("pax dot-dot",
      Support::TarBuilder().pax({{"path", "top/../../escape"}}).file("top/fine", "x"), "'..'");
  add("gnu dot-dot", Support::TarBuilder().gnuLongName("top/../escape").file("top/fine", "x"),
      "'..'");
  add("pax absolute", Support::TarBuilder().pax({{"path", "/tmp/escape"}}).file("top/x", "x"),
      "absolute path");
  add("backslash", Support::TarBuilder().file("top/..\\escape", "x"), "backslash");
  add("newline", Support::TarBuilder().file("top/a\nb", "x"), "control character");
  add("two top directories", Support::TarBuilder().file("top/a", "x").file("other/b", "y"),
      "outside the top-level directory");
  add("a file at the top level", Support::TarBuilder().file("README", "x"), "top level");
  add("duplicate", Support::TarBuilder().file("top/a", "x").file("top/a", "y"), "twice");
  add("duplicate through dot", Support::TarBuilder().file("top/a", "x").file("top/./a", "y"),
      "twice");
  add("unknown type", Support::TarBuilder().entry("top/sparse", 'S', "x"), "unsupported entry");
  add("root", Support::TarBuilder().directory("./"), "root");
  for (const Case& c : cases) {
    Support::TempDir out;
    Support::TempDir parent;
    auto [kind, message] =
        Support::errorOf([&c, &out] { (void) Support::extract(c.tar, out.path()); });
    EXPECT_EQ(kind, PackageErrorKind::Integrity) << c.what;
    EXPECT_NE(message.find(c.expected), std::string::npos) << c.what << ": " << message;
    EXPECT_FALSE(fs::exists(out.path().parent_path() / "escape")) << c.what;
  }
}

TEST(ArchiveTest, EnforcesLimits) {
  ArchiveLimits limits;
  limits.maxUnpackedBytes = 1024U * 1024U;
  limits.maxEntries = 8;
  limits.maxMetadataBytes = 4096;
  limits.maxPathBytes = 64;
  auto failure = [&limits](const std::string& tar) {
    Support::TempDir out;
    return Support::errorOf([&] { (void) Support::extract(tar, out.path(), limits); });
  };
  auto [bigKind, big] = failure(Support::TarBuilder()
                                    .file("top/big", std::string(limits.maxUnpackedBytes + 1, 'x'))
                                    .finish());
  EXPECT_EQ(bigKind, PackageErrorKind::Integrity);
  EXPECT_NE(big.find("larger than the limit"), std::string::npos) << big;

  Support::TarBuilder many;
  for (int i = 0; i < 9; ++i) {
    many.file("top/f" + std::to_string(i), "x");
  }
  EXPECT_NE(failure(many.finish()).second.find("more than 8 entries"), std::string::npos);
  EXPECT_NE(failure(Support::TarBuilder().file("top/" + std::string(70, 'p'), "x").finish())
                .second.find("longer than 64 bytes"),
            std::string::npos);
  EXPECT_NE(failure(Support::TarBuilder().pax({{"comment", std::string(5000, 'c')}}).finish())
                .second.find("metadata header is larger"),
            std::string::npos);

  // A gzip bomb: 64 MB of zeros (a few dozen KB compressed) stops at the stream limit.
  Support::TempDir out;
  auto [bombKind, bomb] = Support::errorOf([&] {
    (void) TarExtractor::extractTarGz(Support::gzipZeros(64ULL << 20U), out.path(), true, limits);
  });
  EXPECT_EQ(bombKind, PackageErrorKind::Integrity);
  EXPECT_NE(bomb.find("MB"), std::string::npos) << bomb;
}

TEST(ArchiveTest, RejectsCorruptAndTruncatedArchives) {
  std::string const good =
      Support::TarBuilder().file("top/a.les", std::string(2000, 'a')).file("top/b", "b").finish();
  auto failure = [](const std::string& gz) {
    Support::TempDir out;
    return Support::errorOf([&] { (void) TarExtractor::extractTarGz(gz, out.path(), true); });
  };
  std::string badChecksum = good;
  badChecksum[10] = 'X';
  EXPECT_NE(failure(Support::gzip(badChecksum)).second.find("checksum"), std::string::npos);
  EXPECT_NE(failure(Support::gzip(good.substr(0, 1000))).second.find("truncated"),
            std::string::npos);
  std::string const gz = Support::gzip(good);
  EXPECT_NE(failure(gz.substr(0, gz.size() / 2)).second.find("gzip"), std::string::npos);
  std::string corrupt = gz;
  corrupt[gz.size() / 2] = static_cast<char>(corrupt[gz.size() / 2] ^ 0x55);
  EXPECT_EQ(failure(corrupt).first, PackageErrorKind::Integrity);
  EXPECT_NE(failure("not gzip at all").second.find("gzip"), std::string::npos);
  EXPECT_NE(failure("").second.find("gzip"), std::string::npos);
  // Fed in single bytes, the same archive extracts the same.
  Support::TempDir out;
  TarExtractor tar(out.path(), true);
  for (char const c : good) {
    tar.write(std::string_view(&c, 1));
  }
  EXPECT_EQ(tar.finish().files, 2U);
  EXPECT_EQ(Support::readFile(out.path() / "a.les"), std::string(2000, 'a'));
}

// ---------------------------------------------------------------------------------------------
// Content hashes

TEST(ContentHashTest, IsStableAndMatchesTheDocumentedFormat) {
  Support::TempDir first;
  Support::TempDir second;
  Support::writeFile(first.path() / "les.jsonc", "{}\n");
  Support::writeFile(first.path() / "src" / "a.les", "func main() {}\n");
  // The same tree, written in another order, with an empty directory more.
  Support::writeFile(second.path() / "src" / "a.les", "func main() {}\n");
  Support::writeFile(second.path() / "les.jsonc", "{}\n");
  fs::create_directories(second.path() / "empty");
  fs::permissions(second.path() / "les.jsonc", fs::perms::owner_read);
  // shasum -a 256 of "<sha256 of les.jsonc>  les.jsonc\n<sha256 of a.les>  src/a.les\n".
  std::string const expected =
      "sha256-319f73bd21664127dfa52df01eb99f885c6edad1486a665ff58821cd838e0f2e";
  EXPECT_EQ(ContentHash::ofDirectory(first.path()), expected);
  EXPECT_EQ(ContentHash::ofDirectory(second.path()), expected);
  EXPECT_TRUE(ContentHash::isWellFormed(expected));

  Support::writeFile(first.path() / "src" / "a.les", "func main() { }\n");
  std::string const edited = ContentHash::ofDirectory(first.path());
  EXPECT_NE(edited, expected);
  fs::rename(first.path() / "src" / "a.les", first.path() / "src" / "b.les");
  EXPECT_NE(ContentHash::ofDirectory(first.path()), edited);

  Support::TempDir empty;
  EXPECT_EQ(ContentHash::ofDirectory(empty.path()),
            "sha256-e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  EXPECT_FALSE(ContentHash::isWellFormed("sha256-abc"));
  EXPECT_FALSE(ContentHash::isWellFormed("sha512-" + std::string(64, 'a')));
  EXPECT_FALSE(ContentHash::isWellFormed("sha256-" + std::string(64, 'A')));
}

TEST(ContentHashTest, RefusesSymbolicLinks) {
  Support::TempDir dir;
  Support::writeFile(dir.path() / "a", "a");
  fs::create_symlink("/etc/passwd", dir.path() / "link");
  EXPECT_EQ(Support::errorOf([&] { (void) ContentHash::ofDirectory(dir.path()); }).first,
            PackageErrorKind::Integrity);
}

// ---------------------------------------------------------------------------------------------
// The store, against a file:// mirror

class PackageStoreTest : public ::testing::Test {
protected:
  void SetUp() override {
    if (!HttpClient::isAvailable()) {
      GTEST_SKIP() << HttpClient::unavailableReason();
    }
  }

  static auto files(std::string_view version) -> std::map<std::string, std::string> {
    return {{"les.jsonc", R"({"name": "json", "version": ")" + std::string(version) + "\"}\n"},
            {"src/json.les", "export func parse() {}\n"}};
  }

  Support::Mirror mirror;
  Support::TempDir storeDir;
};

TEST_F(PackageStoreTest, ListsVersionsFromTheMirror) {
  mirror.publish("acme", "json", {.tag = "v1.0.0", .files = files("1.0.0"), .annotated = false});
  std::string const commit =
      mirror.publish("acme", "json", {.tag = "1.2.0", .files = files("1.2.0"), .annotated = true});
  GitHubSource source(mirror.source(), "");
  std::vector<TaggedVersion> const versions = source.versions(PackageId::parseOrThrow("ACME/Json"));
  ASSERT_EQ(versions.size(), 2U);
  EXPECT_EQ(versions[0].tag, "v1.0.0");
  EXPECT_EQ(versions[1].tag, "1.2.0");
  EXPECT_EQ(versions[1].commit, commit);

  auto [kind, message] =
      Support::errorOf([&] { (void) source.versions(PackageId::parseOrThrow("acme/missing")); });
  EXPECT_EQ(kind, PackageErrorKind::NotFound);
  EXPECT_NE(message.find("acme/missing not found in the package mirror"), std::string::npos)
      << message;
}

TEST_F(PackageStoreTest, DownloadsExtractsAndReuses) {
  std::string const commit = mirror.publish(
      "acme", "json", {.tag = "v1.2.0", .files = files("1.2.0"), .annotated = false});
  GitHubSource source(mirror.source(), "");
  PackageStore store(storeDir.path(), &source);
  PackageId const id = PackageId::parseOrThrow("acme/json");
  EXPECT_FALSE(store.find(id, SemVer(1, 2, 0)));

  StoredPackage const first = store.fetch({.package = id, .version = SemVer(1, 2, 0)});
  EXPECT_TRUE(first.downloaded);
  EXPECT_EQ(first.directory, storeDir.path() / "acme" / "json@1.2.0");
  EXPECT_EQ(first.commit, commit);
  EXPECT_EQ(first.tag, "v1.2.0");
  EXPECT_EQ(first.contentHash, ContentHash::ofDirectory(first.directory));
  EXPECT_EQ(Support::readFile(first.directory / "src" / "json.les"), "export func parse() {}\n");
  EXPECT_EQ(fs::status(first.directory / "les.jsonc").permissions() & fs::perms::all,
            fs::perms::owner_read | fs::perms::group_read | fs::perms::others_read);
  EXPECT_EQ(fs::status(first.directory).permissions() & fs::perms::all,
            fs::perms::owner_all | fs::perms::group_read | fs::perms::group_exec |
                fs::perms::others_read | fs::perms::others_exec);
  EXPECT_TRUE(fs::is_empty(storeDir.path() / ".tmp"));
  std::string const info = Support::readFile(storeDir.path() / "acme" / "json@1.2.0.info");
  EXPECT_NE(info.find("hash " + first.contentHash + "\n"), std::string::npos) << info;
  EXPECT_NE(info.find("commit " + commit + "\n"), std::string::npos) << info;

  StoredPackage const second =
      store.fetch({.package = id, .version = SemVer(1, 2, 0), .expectedHash = first.contentHash});
  EXPECT_FALSE(second.downloaded);
  EXPECT_EQ(second.contentHash, first.contentHash);
  EXPECT_EQ(second.commit, commit);
  EXPECT_EQ(store.installedVersions(id), std::vector<SemVer>{SemVer(1, 2, 0)});
  EXPECT_EQ(store.verify(id, SemVer(1, 2, 0)), first.contentHash);

  // Without the record, the directory is hashed again.
  fs::remove(storeDir.path() / "acme" / "json@1.2.0.info");
  EXPECT_EQ(store.find(id, SemVer(1, 2, 0))->contentHash, first.contentHash);
}

TEST_F(PackageStoreTest, DownloadsByTheLockedCommit) {
  std::string const commit = mirror.publish(
      "acme", "json", {.tag = "v1.0.0", .files = files("1.0.0"), .annotated = false});
  // Without a ref advertisement: a locked commit needs no listing.
  fs::remove_all(mirror.root() / "acme" / "json.git");
  GitHubSource source(mirror.source(), "");
  PackageStore store(storeDir.path(), &source);
  StoredPackage const stored = store.fetch({.package = PackageId::parseOrThrow("acme/json"),
                                            .version = SemVer(1, 0, 0),
                                            .commit = commit});
  EXPECT_TRUE(stored.downloaded);
  EXPECT_EQ(stored.commit, commit);
  EXPECT_EQ(stored.tag, "");
}

TEST_F(PackageStoreTest, HashMismatchIsAnErrorThatKeepsTheEvidence) {
  mirror.publish("acme", "json", {.tag = "v1.0.0", .files = files("1.0.0"), .annotated = false});
  GitHubSource source(mirror.source(), "");
  PackageStore store(storeDir.path(), &source);
  PackageId const id = PackageId::parseOrThrow("acme/json");
  std::string const wrong = "sha256-" + std::string(64, '0');

  // A download that does not match is not installed, and is kept for inspection.
  auto [kind, message] = Support::errorOf([&] {
    (void) store.fetch({.package = id, .version = SemVer(1, 0, 0), .expectedHash = wrong});
  });
  EXPECT_EQ(kind, PackageErrorKind::Integrity);
  EXPECT_NE(message.find("expected: " + wrong), std::string::npos) << message;
  EXPECT_NE(message.find("download: sha256-"), std::string::npos) << message;
  EXPECT_FALSE(store.find(id, SemVer(1, 0, 0)));
  fs::path const kept = storeDir.path() / ".mismatch" / "acme" / "json@1.0.0";
  EXPECT_NE(message.find(kept.string()), std::string::npos) << message;
  EXPECT_TRUE(fs::exists(kept / "les.jsonc"));

  // A stored copy that does not match is not removed.
  StoredPackage const stored = store.fetch({.package = id, .version = SemVer(1, 0, 0)});
  auto [storedKind, storedMessage] = Support::errorOf([&] {
    (void) store.fetch({.package = id, .version = SemVer(1, 0, 0), .expectedHash = wrong});
  });
  EXPECT_EQ(storedKind, PackageErrorKind::Integrity);
  EXPECT_NE(storedMessage.find("stored:   " + stored.contentHash), std::string::npos)
      << storedMessage;
  EXPECT_NE(storedMessage.find(stored.directory.string()), std::string::npos) << storedMessage;
  EXPECT_TRUE(fs::exists(stored.directory / "les.jsonc"));

  // Changing a stored file is found by verify.
  fs::permissions(stored.directory / "les.jsonc", fs::perms::owner_write, fs::perm_options::add);
  Support::writeFile(stored.directory / "les.jsonc", "tampered");
  EXPECT_EQ(Support::errorOf([&] { (void) store.verify(id, SemVer(1, 0, 0)); }).first,
            PackageErrorKind::Integrity);
}

TEST_F(PackageStoreTest, OfflineNeverDownloads) {
  mirror.publish("acme", "json", {.tag = "v1.0.0", .files = files("1.0.0"), .annotated = false});
  GitHubSource source(mirror.source(), "");
  PackageStore store(storeDir.path(), &source);
  PackageId const id = PackageId::parseOrThrow("acme/json");
  auto [kind, message] = Support::errorOf(
      [&] { (void) store.fetch({.package = id, .version = SemVer(1, 0, 0), .offline = true}); });
  EXPECT_EQ(kind, PackageErrorKind::Offline);
  EXPECT_NE(message.find("acme/json@1.0.0 is not in the package store"), std::string::npos)
      << message;
  EXPECT_NE(message.find((storeDir.path() / "acme" / "json@1.0.0").string()), std::string::npos)
      << message;
  EXPECT_FALSE(fs::exists(storeDir.path() / "acme"));

  (void) store.fetch({.package = id, .version = SemVer(1, 0, 0)});
  // A store without a source is offline too.
  PackageStore readOnly(storeDir.path());
  EXPECT_FALSE(
      readOnly.fetch({.package = id, .version = SemVer(1, 0, 0), .offline = true}).downloaded);
}

TEST_F(PackageStoreTest, ReportsMissingVersionsAndRepositories) {
  mirror.publish("acme", "json", {.tag = "v1.0.0", .files = files("1.0.0"), .annotated = false});
  mirror.publish("acme", "json", {.tag = "v1.1.0", .files = files("1.1.0"), .annotated = false});
  GitHubSource source(mirror.source(), "");
  PackageStore store(storeDir.path(), &source);
  auto [kind, message] = Support::errorOf([&] {
    (void) store.fetch(
        {.package = PackageId::parseOrThrow("acme/json"), .version = SemVer(1, 5, 0)});
  });
  EXPECT_EQ(kind, PackageErrorKind::NotFound);
  EXPECT_NE(message.find("has no version 1.5.0 (published: 1.0.0, 1.1.0)"), std::string::npos)
      << message;
  EXPECT_EQ(Support::errorOf([&] {
              (void) store.fetch(
                  {.package = PackageId::parseOrThrow("acme/nothing"), .version = SemVer(1, 0, 0)});
            }).first,
            PackageErrorKind::NotFound);
  EXPECT_EQ(Support::errorOf([&] {
              (void) store.fetch({.package = PackageId::parseOrThrow("acme/json"),
                                  .version = SemVer(1, 0, 0),
                                  .commit = std::string(40, 'd')});
            }).first,
            PackageErrorKind::NotFound);
  EXPECT_EQ(Support::errorOf([&] {
              (void) store.fetch({.package = PackageId::parseOrThrow("acme/json"),
                                  .version = SemVer(1, 0, 0),
                                  .commit = "../../etc"});
            }).first,
            PackageErrorKind::Invalid);
}

TEST_F(PackageStoreTest, AHostileArchiveIsNotInstalled) {
  std::string const commit =
      mirror.publish("acme", "evil", {.tag = "v1.0.0", .files = {{"a", "a"}}, .annotated = false});
  Support::writeFile(
      mirror.root() / "acme" / "evil" / "tar.gz" / commit,
      Support::gzip(Support::TarBuilder().file("top/../../../escape", "x").finish()));
  GitHubSource source(mirror.source(), "");
  PackageStore store(storeDir.path(), &source);
  EXPECT_EQ(Support::errorOf([&] {
              (void) store.fetch(
                  {.package = PackageId::parseOrThrow("acme/evil"), .version = SemVer(1, 0, 0)});
            }).first,
            PackageErrorKind::Integrity);
  EXPECT_FALSE(fs::exists(storeDir.path() / "acme" / "evil@1.0.0"));
  EXPECT_TRUE(fs::is_empty(storeDir.path() / ".tmp"));
  EXPECT_FALSE(fs::exists(storeDir.path().parent_path() / "escape"));
}

TEST_F(PackageStoreTest, ReportsSkippedLinksAndRemovesStaleExtractions) {
  std::string const commit =
      mirror.publish("acme", "links", {.tag = "v1.0.0", .files = {{"a", "a"}}, .annotated = false});
  Support::writeFile(mirror.root() / "acme" / "links" / "tar.gz" / commit,
                     Support::gzip(Support::TarBuilder()
                                       .file("top/a.les", "a")
                                       .entry("top/link.les", '2', {}, 0777, "a.les")
                                       .finish()));
  // Left by a process that died while extracting, two days ago.
  fs::path const stale = storeDir.path() / ".tmp" / "acme-links@0.1.0-abcdef";
  Support::writeFile(stale / "partial", "x");
  fs::last_write_time(stale, fs::file_time_type::clock::now() - std::chrono::hours(48));
  fs::path const recent = storeDir.path() / ".tmp" / "acme-links@0.2.0-abcdef";
  fs::create_directories(recent);
  GitHubSource source(mirror.source(), "");
  PackageStore store(storeDir.path(), &source);
  StoredPackage const stored =
      store.fetch({.package = PackageId::parseOrThrow("acme/links"), .version = SemVer(1, 0, 0)});
  EXPECT_EQ(stored.skipped, std::vector<std::string>{"link.les"});
  EXPECT_FALSE(fs::exists(stored.directory / "link.les"));
  EXPECT_FALSE(fs::exists(stale));
  EXPECT_TRUE(fs::exists(recent)) << "possibly still in progress";
}

TEST_F(PackageStoreTest, ConcurrentFetchesOfOnePackageAgree) {
  std::map<std::string, std::string> many = files("1.0.0");
  for (int i = 0; i < 200; ++i) {
    many["src/f" + std::to_string(i) + ".les"] =
        std::string(5000, static_cast<char>('a' + (i % 26)));
  }
  mirror.publish("acme", "json", {.tag = "v1.0.0", .files = many, .annotated = false});
  GitHubSource source(mirror.source(), "");
  PackageStore store(storeDir.path(), &source);
  PackageId const id = PackageId::parseOrThrow("acme/json");
  constexpr int THREADS = 4;
  std::vector<StoredPackage> results(THREADS, StoredPackage{.package = id, .version = {}});
  std::vector<std::string> errors(THREADS);
  std::vector<std::thread> threads;
  std::atomic<int> ready{0};
  for (int i = 0; i < THREADS; ++i) {
    threads.emplace_back([&, i] {
      ready.fetch_add(1);
      while (ready.load() < THREADS) {}
      try {
        results[i] = store.fetch({.package = id, .version = SemVer(1, 0, 0)});
      } catch (const std::exception& error) {
        errors[i] = error.what();
      }
    });
  }
  for (std::thread& thread : threads) {
    thread.join();
  }
  int downloaded = 0;
  for (int i = 0; i < THREADS; ++i) {
    EXPECT_EQ(errors[i], "");
    EXPECT_EQ(results[i].directory, storeDir.path() / "acme" / "json@1.0.0");
    EXPECT_EQ(results[i].contentHash, results[0].contentHash);
    downloaded += results[i].downloaded ? 1 : 0;
  }
  EXPECT_EQ(downloaded, 1);
  EXPECT_EQ(store.verify(id, SemVer(1, 0, 0)), results[0].contentHash);
  EXPECT_TRUE(fs::is_empty(storeDir.path() / ".tmp"));
}

// ---------------------------------------------------------------------------------------------
// Resolution, against an in-memory source

TEST(PackageResolverTest, PicksTheNewestOfTheRequiredLine) {
  Support::FakeSource source;
  source.add("a/a", "1.0.0").add("a/a", "1.2.0").add("a/a", "1.10.0").add("a/a", "2.0.0");
  PackageResolver resolver(source);
  Resolution const resolution = resolver.resolve(Support::requirements({"a/a@1.1.0"}));
  EXPECT_EQ(Support::chosen(resolution), std::vector<std::string>{"a/a@1.10.0"});
  ASSERT_EQ(resolution.roots.size(), 1U);
  EXPECT_EQ(resolution.roots[0].version, SemVer(1, 10, 0));
  EXPECT_EQ(resolution.roots[0].requirement.str(), "a/a@1.1.0");
  EXPECT_TRUE(resolver.resolve({}).packages.empty());
}

TEST(PackageResolverTest, ResolvesADiamond) {
  Support::FakeSource source;
  source.add("o/app-a", "1.0.0", {"o/c@1.1.0"})
      .add("o/app-b", "1.0.0", {"o/c@1.3.0"})
      .add("o/c", "1.0.0")
      .add("o/c", "1.1.0")
      .add("o/c", "1.3.0")
      .add("o/c", "1.5.0");
  auto const roots = Support::requirements({"o/app-a@1.0.0", "o/app-b@1.0.0"});
  {
    PackageResolver resolver(source);
    Resolution const fresh = resolver.resolve(roots);
    EXPECT_EQ(Support::chosen(fresh),
              (std::vector<std::string>{"o/app-a@1.0.0", "o/app-b@1.0.0", "o/c@1.5.0"}));
    const ResolvedPackage* appA = fresh.find({PackageId::parseOrThrow("o/app-a"), {1, {}}});
    ASSERT_NE(appA, nullptr);
    ASSERT_EQ(appA->dependencies.size(), 1U);
    EXPECT_EQ(appA->dependencies[0].requirement.str(), "o/c@1.1.0");
    EXPECT_EQ(appA->dependencies[0].version, SemVer(1, 5, 0));
  }
  PackageId const c = PackageId::parseOrThrow("o/c");
  PackageId const appA = PackageId::parseOrThrow("o/app-a");
  PackageId const appB = PackageId::parseOrThrow("o/app-b");
  {
    // Locked to 1.3.0, which satisfies both minimums: kept.
    PackageResolver resolver(source);
    Resolution const locked = resolver.resolve(
        roots, {{appA, SemVer(1, 0, 0)}, {appB, SemVer(1, 0, 0)}, {c, SemVer(1, 3, 0)}});
    EXPECT_EQ(Support::chosen(locked),
              (std::vector<std::string>{"o/app-a@1.0.0", "o/app-b@1.0.0", "o/c@1.3.0"}));
  }
  {
    // Locked to 1.1.0, below app-b's minimum: the newest instead.
    PackageResolver resolver(source);
    Resolution const locked = resolver.resolve(
        roots, {{appA, SemVer(1, 0, 0)}, {appB, SemVer(1, 0, 0)}, {c, SemVer(1, 1, 0)}});
    EXPECT_EQ(Support::chosen(locked).back(), "o/c@1.5.0");
  }
}

TEST(PackageResolverTest, LockedVersionsNeedNoListing) {
  Support::FakeSource source;
  source.add("o/a", "1.0.0", {"o/b@1.0.0"})
      .add("o/a", "1.1.0")
      .add("o/b", "1.0.0")
      .add("o/b", "1.2.0");
  PackageResolver resolver(source);
  Resolution const resolution =
      resolver.resolve(Support::requirements({"o/a@1.0.0"}),
                       {{PackageId::parseOrThrow("o/a"), SemVer(1, 0, 0)},
                        {PackageId::parseOrThrow("o/b"), SemVer(1, 0, 0)},
                        {PackageId::parseOrThrow("o/unused"), SemVer(3, 0, 0)}});
  EXPECT_EQ(Support::chosen(resolution), (std::vector<std::string>{"o/a@1.0.0", "o/b@1.0.0"}))
      << "kept, and the lock nothing requires is dropped";
  EXPECT_EQ(source.versionCalls, 0);
}

TEST(PackageResolverTest, ATransitiveMinimumForcesAnUpgrade) {
  Support::FakeSource source;
  source.add("o/a", "1.0.0", {"o/b@1.0.0"})
      .add("o/a", "1.1.0", {"o/b@1.4.0"})
      .add("o/b", "1.0.0")
      .add("o/b", "1.4.0")
      .add("o/b", "1.5.0");
  PackageResolver resolver(source);
  // The project now asks for a 1.1.0, whose own minimum for b is above b's lock.
  Resolution const resolution = resolver.resolve(
      Support::requirements({"o/a@1.1.0"}), {{PackageId::parseOrThrow("o/a"), SemVer(1, 0, 0)},
                                             {PackageId::parseOrThrow("o/b"), SemVer(1, 0, 0)}});
  EXPECT_EQ(Support::chosen(resolution), (std::vector<std::string>{"o/a@1.1.0", "o/b@1.5.0"}));
}

TEST(PackageResolverTest, TwoLinesOfOnePackageCoexist) {
  Support::FakeSource source;
  source.add("o/a", "1.0.0", {"o/c@1.2.0"})
      .add("o/b", "1.0.0", {"o/c@2.0.0"})
      .add("o/c", "1.2.0")
      .add("o/c", "1.3.0")
      .add("o/c", "2.0.0")
      .add("o/c", "2.1.0")
      .add("o/c", "3.0.0");
  PackageResolver resolver(source);
  Resolution const resolution = resolver.resolve(Support::requirements({"o/a@1.0.0", "o/b@1.0.0"}));
  EXPECT_EQ(Support::chosen(resolution),
            (std::vector<std::string>{"o/a@1.0.0", "o/b@1.0.0", "o/c@1.3.0", "o/c@2.1.0"}));
}

TEST(PackageResolverTest, ZeroMajorVersionsUseTheMinorAsTheLine) {
  Support::FakeSource source;
  source.add("o/d", "0.3.0")
      .add("o/d", "0.3.1")
      .add("o/d", "0.3.5")
      .add("o/d", "0.4.0")
      .add("o/d", "0.4.2")
      .add("o/e", "1.0.0", {"o/d@0.4.0"});
  PackageResolver resolver(source);
  EXPECT_EQ(Support::chosen(resolver.resolve(Support::requirements({"o/d@0.3.1"}))),
            std::vector<std::string>{"o/d@0.3.5"});
  EXPECT_EQ(Support::chosen(resolver.resolve(Support::requirements({"o/d@0.3.1", "o/e@1.0.0"}))),
            (std::vector<std::string>{"o/d@0.3.5", "o/d@0.4.2", "o/e@1.0.0"}));
}

TEST(PackageResolverTest, ExplainsUnsatisfiableRequirements) {
  Support::FakeSource source;
  source.add("o/a", "1.0.0", {"o/c@1.7.0"})
      .add("o/c", "1.0.0")
      .add("o/c", "1.5.0")
      .add("o/c", "2.0.0");
  PackageResolver resolver(source);
  auto [kind, message] = Support::errorOf(
      [&] { (void) resolver.resolve(Support::requirements({"o/a@1.0.0", "o/c@1.2.0"})); });
  EXPECT_EQ(kind, PackageErrorKind::Resolution);
  EXPECT_NE(message.find("no version of o/c satisfies every requirement on its 1.x line"),
            std::string::npos)
      << message;
  EXPECT_NE(message.find("the project requires o/c@1.2.0"), std::string::npos) << message;
  EXPECT_NE(message.find("o/a@1.0.0 requires o/c@1.7.0"), std::string::npos) << message;
  EXPECT_NE(message.find("published 1.x versions: 1.0.0, 1.5.0 (other lines: 2.0.0)"),
            std::string::npos)
      << message;

  auto [lineKind, lineMessage] =
      Support::errorOf([&] { (void) resolver.resolve(Support::requirements({"o/c@3.0.0"})); });
  EXPECT_EQ(lineKind, PackageErrorKind::Resolution);
  EXPECT_NE(lineMessage.find("no 3.x versions are published (published: 1.0.0, 1.5.0, 2.0.0)"),
            std::string::npos)
      << lineMessage;

  // The source's own errors pass through.
  EXPECT_EQ(Support::errorOf([&] {
              (void) resolver.resolve(Support::requirements({"o/missing@1.0.0"}));
            }).first,
            PackageErrorKind::NotFound);
}

TEST(PackageResolverTest, PicksPrereleasesOnlyWhenNamed) {
  Support::FakeSource source;
  source.add("o/p", "1.0.0")
      .add("o/p", "1.1.0")
      .add("o/p", "1.2.0-beta.1")
      .add("o/p", "1.2.0-beta.2")
      .add("o/q", "2.0.0-rc.1")
      .add("o/user", "1.0.0", {"o/p@1.2.0-beta.1"});
  PackageResolver resolver(source);
  EXPECT_EQ(Support::chosen(resolver.resolve(Support::requirements({"o/p@1.0.0"}))),
            std::vector<std::string>{"o/p@1.1.0"});
  EXPECT_EQ(Support::chosen(resolver.resolve(Support::requirements({"o/p@1.2.0-beta.1"}))),
            std::vector<std::string>{"o/p@1.2.0-beta.1"});
  // Named by one requirement, it satisfies the others it is above.
  EXPECT_EQ(Support::chosen(resolver.resolve(Support::requirements({"o/p@1.0.0", "o/user@1.0.0"}))),
            (std::vector<std::string>{"o/p@1.2.0-beta.1", "o/user@1.0.0"}));
  // A locked prerelease that nothing names any more is replaced.
  EXPECT_EQ(Support::chosen(resolver.resolve(
                Support::requirements({"o/p@1.0.0"}),
                {{PackageId::parseOrThrow("o/p"), SemVer::parseOrThrow("1.2.0-beta.2")}})),
            std::vector<std::string>{"o/p@1.1.0"});
  auto [kind, message] =
      Support::errorOf([&] { (void) resolver.resolve(Support::requirements({"o/q@2.0.0"})); });
  EXPECT_EQ(kind, PackageErrorKind::Resolution);
  EXPECT_NE(message.find("prereleases are only used when a requirement names one"),
            std::string::npos)
      << message;

  // A stable release of the named prerelease is newer, so it is picked.
  source.add("o/p", "1.2.0");
  PackageResolver fresh(source);
  EXPECT_EQ(Support::chosen(fresh.resolve(Support::requirements({"o/p@1.2.0-beta.1"}))),
            std::vector<std::string>{"o/p@1.2.0"});
}

TEST(PackageResolverTest, DependencyCyclesTerminate) {
  Support::FakeSource source;
  source.add("o/a", "1.0.0", {"o/b@1.0.0"})
      .add("o/a", "1.1.0", {"o/b@1.1.0"})
      .add("o/b", "1.0.0", {"o/a@1.0.0"})
      .add("o/b", "1.1.0", {"o/a@1.1.0"})
      .add("o/self", "1.0.0", {"o/self@1.0.0", "o/self@0.9.0"})
      .add("o/self", "0.9.0", {"o/self@1.0.0"});
  PackageId const a = PackageId::parseOrThrow("o/a");
  PackageId const b = PackageId::parseOrThrow("o/b");
  PackageResolver resolver(source);
  EXPECT_EQ(Support::chosen(resolver.resolve(Support::requirements({"o/a@1.0.0"}))),
            (std::vector<std::string>{"o/a@1.1.0", "o/b@1.1.0"}));
  EXPECT_EQ(Support::chosen(resolver.resolve(Support::requirements({"o/a@1.0.0"}),
                                             {{a, SemVer(1, 0, 0)}, {b, SemVer(1, 0, 0)}})),
            (std::vector<std::string>{"o/a@1.0.0", "o/b@1.0.0"}));
  // b's lock is raised by the root, and its new minimum for a raises a's.
  EXPECT_EQ(Support::chosen(resolver.resolve(Support::requirements({"o/a@1.0.0", "o/b@1.1.0"}),
                                             {{a, SemVer(1, 0, 0)}, {b, SemVer(1, 0, 0)}})),
            (std::vector<std::string>{"o/a@1.1.0", "o/b@1.1.0"}));
  EXPECT_EQ(Support::chosen(resolver.resolve(Support::requirements({"o/self@1.0.0"}))),
            (std::vector<std::string>{"o/self@0.9.0", "o/self@1.0.0"}));
}

// The real source: versions from the mirror, requirements from the stored package's files.
TEST_F(PackageStoreTest, ResolvesThroughTheStore) {
  mirror.publish("acme", "app", {.tag = "v1.0.0", .files = {{"deps", "acme/json@1.1.0\n"}}});
  mirror.publish("acme", "json", {.tag = "v1.0.0", .files = {{"deps", ""}}});
  mirror.publish("acme", "json", {.tag = "v1.1.0", .files = {{"deps", ""}}});
  mirror.publish("acme", "json", {.tag = "v1.2.0", .files = {{"deps", ""}}});
  GitHubSource github(mirror.source(), "");
  PackageStore store(storeDir.path(), &github);
  auto readDeps = [](const PackageId& /*package*/, const SemVer& /*version*/,
                     const fs::path& directory) {
    std::vector<Requirement> found;
    std::ifstream in(directory / "deps");
    for (std::string line; std::getline(in, line);) {
      found.push_back(Requirement::parse(line));
    }
    return found;
  };
  StorePackageSource online(store, &github, readDeps, /*offline=*/false);
  Resolution const resolution =
      PackageResolver(online).resolve(Support::requirements({"acme/app@1.0.0"}));
  EXPECT_EQ(Support::chosen(resolution),
            (std::vector<std::string>{"acme/app@1.0.0", "acme/json@1.2.0"}));
  EXPECT_TRUE(store.find(PackageId::parseOrThrow("acme/json"), SemVer(1, 2, 0)));

  // Offline, the versions are the stored ones.
  StorePackageSource offline(store, nullptr, readDeps, /*offline=*/true);
  EXPECT_EQ(
      Support::chosen(PackageResolver(offline).resolve(Support::requirements({"acme/app@1.0.0"}))),
      (std::vector<std::string>{"acme/app@1.0.0", "acme/json@1.2.0"}));
  auto [kind, message] = Support::errorOf([&] {
    (void) PackageResolver(offline).resolve(Support::requirements({"acme/other@1.0.0"}));
  });
  EXPECT_EQ(kind, PackageErrorKind::Resolution);
  EXPECT_NE(message.find("acme/other has no published versions"), std::string::npos) << message;

  // A pinned hash that does not match stops the resolution.
  StorePackageSource pinned(store, &github, readDeps, false,
                            {{{PackageId::parseOrThrow("acme/app"), SemVer(1, 0, 0)},
                              {.commit = "", .contentHash = "sha256-" + std::string(64, '1')}}});
  EXPECT_EQ(Support::errorOf([&] {
              (void) PackageResolver(pinned).resolve(Support::requirements({"acme/app@1.0.0"}));
            }).first,
            PackageErrorKind::Integrity);
}

// ---------------------------------------------------------------------------------------------
// GitHub itself: only with LESMA_TEST_NETWORK=1.

TEST(PackageNetworkTest, ListsAndDownloadsFromGitHub) {
  const char* enabled = std::getenv("LESMA_TEST_NETWORK");
  if (enabled == nullptr || std::string_view(enabled) != "1") {
    GTEST_SKIP() << "set LESMA_TEST_NETWORK=1 to test against github.com";
  }
  // A small public repository whose tags are lightweight, with both `1.1.0` and `v1.1.0`.
  PackageId const id = PackageId::parseOrThrow("KelseyHightower/EnvConfig");
  GitHubSource github(GitHubSource::Endpoints{});
  std::vector<TaggedVersion> const versions = github.versions(id);
  auto it = std::ranges::find_if(
      versions, [](const TaggedVersion& version) { return version.version == SemVer(1, 4, 0); });
  ASSERT_NE(it, versions.end());
  EXPECT_EQ(it->tag, "v1.4.0");
  EXPECT_EQ(it->commit, "0b417c4ec4a8a82eecc22a1459a504aa55163d61");
  auto older = std::ranges::find_if(
      versions, [](const TaggedVersion& version) { return version.version == SemVer(1, 1, 0); });
  ASSERT_NE(older, versions.end());
  EXPECT_EQ(older->tag, "v1.1.0");

  Support::TempDir dir;
  PackageStore store(dir.path(), &github);
  StoredPackage const stored = store.fetch({.package = id, .version = SemVer(1, 4, 0)});
  EXPECT_TRUE(stored.downloaded);
  EXPECT_TRUE(fs::exists(stored.directory / "envconfig.go"));
  EXPECT_TRUE(ContentHash::isWellFormed(stored.contentHash));

  // The archive by tag (the URL form GitHub redirects /archive/ to) has the same files.
  Support::TempDir byTag;
  TarExtractor tar(byTag.path(), true);
  GzipDecoder gzip([&tar](std::string_view piece) { tar.write(piece); }, 1ULL << 30U);
  github.downloadArchive(id, "refs/tags/v1.4.0", [&gzip](std::string_view piece) {
    gzip.write(piece);
    return true;
  });
  gzip.finish();
  (void) tar.finish();
  EXPECT_EQ(ContentHash::ofDirectory(byTag.path()), stored.contentHash);

  auto [kind, message] = Support::errorOf(
      [&] { (void) github.versions(PackageId::parseOrThrow("lesma-test-nonexistent-0/none")); });
  EXPECT_EQ(kind, PackageErrorKind::NotFound);
  EXPECT_NE(message.find("or it is private"), std::string::npos) << message;

  // With a token, a private repository of LESMA_TEST_PRIVATE_REPO=owner/repo: its HEAD commit.
  const char* privateRepo = std::getenv("LESMA_TEST_PRIVATE_REPO");
  if (privateRepo == nullptr || *privateRepo == '\0') {
    return;
  }
  PackageId const privateId = PackageId::parseOrThrow(privateRepo);
  HttpClient http;
  auto [response, body] = http.getText(github.refsUrl(privateId), HttpClient::RequestOptions{});
  ASSERT_EQ(response.status, 200);
  std::vector<GitRef> const refs = GitHubSource::parseRefAdvertisement(body);
  ASSERT_FALSE(refs.empty());
  Support::TempDir privateDir;
  TarExtractor privateTar(privateDir.path(), true);
  GzipDecoder privateGzip([&privateTar](std::string_view piece) { privateTar.write(piece); },
                          1ULL << 30U);
  github.downloadArchive(privateId, refs[0].object, [&privateGzip](std::string_view piece) {
    privateGzip.write(piece);
    return true;
  });
  privateGzip.finish();
  EXPECT_GT(privateTar.finish().files, 0U);
}
