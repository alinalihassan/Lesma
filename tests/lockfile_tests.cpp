// les.lock (Lockfile), whether it satisfies a project's requirements, and the textual editing of
// les.jsonc that `lesma add` / `lesma remove` do (ManifestEditor).

#include <algorithm>
#include <filesystem>
#include <iterator>
#include <optional>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "liblesma/Driver/ManifestEditor.h"
#include "liblesma/Driver/ProjectManifest.h"
#include "liblesma/Package/Lockfile.h"
#include "liblesma/Package/PackageError.h"
#include "liblesma/Package/ProjectPackages.h"

using namespace lesma;

class LockfileTest : public ::testing::Test {
public:
  static auto hash(char digit) -> std::string { return "sha256-" + std::string(64, digit); }
  static auto commit(char digit) -> std::string { return std::string(40, digit); }
  static auto package(const char* name, const char* version,
                      std::vector<LockedPackage::Dependency> dependencies = {}) -> LockedPackage {
    return LockedPackage{.package = PackageId::parseOrThrow(name),
                         .version = SemVer::parseOrThrow(version),
                         .tag = std::string("v") + version,
                         .commit = commit('a'),
                         .contentHash = hash('b'),
                         .dependencies = std::move(dependencies)};
  }
  static auto dependency(const char* requirement, const char* version)
      -> LockedPackage::Dependency {
    return LockedPackage::Dependency{.requirement = Requirement::parse(requirement),
                                     .version = SemVer::parseOrThrow(version)};
  }
  static auto parseError(const std::string& text) -> std::string {
    try {
      (void) Lockfile::parse(text, "/p/les.lock");
    } catch (const PackageError& e) {
      return e.what();
    }
    return "";
  }
  /** A lockfile: app -> http 1.5.2 -> url 0.3.4; app -> url 0.4.0 (another line). */
  static auto sample() -> Lockfile {
    Lockfile lockfile;
    lockfile.packages = {package("alin/url", "0.4.0"),
                         package("alin/http", "1.5.2", {dependency("alin/url@0.3.1", "0.3.4")}),
                         package("alin/url", "0.3.4")};
    return lockfile;
  }
};

TEST_F(LockfileTest, WritesOneStableLayout) {
  Lockfile const lockfile = sample();
  std::string const text = lockfile.str();
  EXPECT_EQ(text, R"({
  "lockfileVersion": 1,
  "packages": {
    "alin/http@1.5.2": {
      "tag": "v1.5.2",
      "commit": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
      "hash": "sha256-bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
      "dependencies": {
        "alin/url@0.3.1": "0.3.4"
      }
    },
    "alin/url@0.3.4": {
      "tag": "v0.3.4",
      "commit": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
      "hash": "sha256-bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
      "dependencies": {}
    },
    "alin/url@0.4.0": {
      "tag": "v0.4.0",
      "commit": "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa",
      "hash": "sha256-bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb",
      "dependencies": {}
    }
  }
}
)");
  // Round trip, and the same text whatever order the packages were in.
  Lockfile const read = Lockfile::parse(text, "/p/les.lock");
  EXPECT_EQ(read.str(), text);
  ASSERT_EQ(read.packages.size(), 3U);
  EXPECT_EQ(read.packages[0],
            package("alin/http", "1.5.2", {dependency("alin/url@0.3.1", "0.3.4")}));
  Lockfile reversed = lockfile;
  std::ranges::reverse(reversed.packages);
  EXPECT_EQ(reversed.str(), text);
  EXPECT_EQ(Lockfile{}.str(), "{\n  \"lockfileVersion\": 1,\n  \"packages\": {}\n}\n");
}

TEST_F(LockfileTest, ReadsTolerantlyAndRejectsWhatItCannotUse) {
  // Unknown fields are ignored (a later lesma may add some).
  Lockfile const read = Lockfile::parse(
      R"({"lockfileVersion": 1, "generatedBy": "x", "packages": {"alin/http@1.0.0": {
            "tag": "v1.0.0", "commit": ")" +
          commit('c') + R"(", "hash": ")" + hash('d') +
          R"(", "dependencies": {}, "extra": true}}})",
      "/p/les.lock");
  ASSERT_EQ(read.packages.size(), 1U);
  EXPECT_EQ(read.packages[0].commit, commit('c'));

  EXPECT_NE(parseError(R"({"lockfileVersion": 2, "packages": {}})")
                .find("written by a newer lesma (lockfile format 2; this lesma reads format 1)"),
            std::string::npos);
  EXPECT_NE(parseError(R"({"lockfileVersion": 0})").find("unknown lockfile format 0"),
            std::string::npos);
  EXPECT_NE(parseError(R"({"packages": {}})").find("no \"lockfileVersion\""), std::string::npos);
  EXPECT_NE(parseError("<<<<<<< HEAD").find("/p/les.lock: not valid JSON"), std::string::npos);
  EXPECT_NE(parseError(R"({"lockfileVersion": 1, "packages": {"http": {}}})")
                .find("package \"http\": expected \"owner/repo@X.Y.Z\""),
            std::string::npos);
  EXPECT_NE(parseError(R"({"lockfileVersion": 1, "packages": {"a/b@1.0.0": {"hash": "md5"}}})")
                .find("content hash"),
            std::string::npos);
  EXPECT_EQ(Lockfile::read("/nonexistent/les.lock"), std::nullopt);
}

TEST_F(LockfileTest, WritesAtomicallyAndOnlyWhenChanged) {
  std::filesystem::path const dir =
      std::filesystem::temp_directory_path() / "lesma-lockfile-test-write";
  std::filesystem::remove_all(dir);
  std::filesystem::create_directories(dir);
  std::filesystem::path const path = dir / "les.lock";
  sample().write(path);
  auto const written = std::filesystem::last_write_time(path);
  sample().write(path); // the same text: the file is left alone
  EXPECT_EQ(std::filesystem::last_write_time(path), written);
  EXPECT_EQ(Lockfile::read(path)->str(), sample().str());
  // No temporary files are left behind.
  EXPECT_EQ(std::distance(std::filesystem::directory_iterator(dir),
                          std::filesystem::directory_iterator()),
            1);
  std::filesystem::remove_all(dir);
}

TEST_F(LockfileTest, SaysWhetherItSatisfiesTheRequirements) {
  Lockfile const lockfile = sample();
  auto roots = [](std::vector<const char*> texts) -> std::vector<Requirement> {
    std::vector<Requirement> requirements;
    for (const char* text : texts) {
      requirements.push_back(Requirement::parse(text));
    }
    return requirements;
  };
  EXPECT_TRUE(lockfile.differences(roots({"alin/http@1.5.0", "alin/url@0.4.0"})).empty());
  // A newer minimum than the lock has.
  EXPECT_EQ(lockfile.differences(roots({"alin/http@1.6.0", "alin/url@0.4.0"})),
            (std::vector<std::string>{
                "the project requires alin/http@1.6.0, but les.lock has alin/http 1.5.2",
                "les.lock lists alin/http 1.5.2, which nothing requires",
                "les.lock lists alin/url 0.3.4, which nothing requires"}));
  // A new line, and a package nothing requires any more.
  EXPECT_EQ(lockfile.differences(roots({"alin/http@1.5.0", "alin/url@0.4.0", "alin/http@2.0.0"})),
            (std::vector<std::string>{
                "the project requires alin/http@2.0.0, which les.lock does not list"}));
  EXPECT_EQ(lockfile.differences(roots({"alin/http@1.5.0"})),
            (std::vector<std::string>{"les.lock lists alin/url 0.4.0, which nothing requires"}));
  // A locked package's own dependency must be locked too.
  Lockfile broken = lockfile;
  std::erase_if(broken.packages,
                [](const LockedPackage& p) -> bool { return p.version.str() == "0.3.4"; });
  EXPECT_EQ(broken.differences(roots({"alin/http@1.5.0", "alin/url@0.4.0"})),
            (std::vector<std::string>{
                "alin/http 1.5.2 requires alin/url@0.3.1, which les.lock does not list"}));
  // Prereleases only when a requirement names them.
  Lockfile pre;
  pre.packages = {package("alin/http", "2.0.0-rc.1")};
  EXPECT_TRUE(pre.differences(roots({"alin/http@2.0.0-rc.1"})).empty());
  EXPECT_FALSE(pre.differences(roots({"alin/http@2.0.0-alpha"})).empty());
}

TEST_F(LockfileTest, DerivesDependencyNamesFromRepositories) {
  EXPECT_EQ(ProjectPackages::keyForRepository("http"), "http");
  EXPECT_EQ(ProjectPackages::keyForRepository("les-toml"), "les_toml");
  EXPECT_EQ(ProjectPackages::keyForRepository("JSON.les"), "json_les");
  EXPECT_EQ(ProjectPackages::keyForRepository("2d"), "_2d");
  EXPECT_EQ(ProjectPackages::keyForRepository("import"), std::nullopt);
}

class ManifestEditorTest : public ::testing::Test {
public:
  static auto set(const std::string& text, const char* key, const char* value,
                  const char* section = "dependencies") -> std::string {
    std::string result = ManifestEditor::setDependency(text, section, key, value);
    // Every result is a valid les.jsonc.
    EXPECT_NO_THROW((void) ProjectManifest::parse(result, "/p/les.jsonc")) << result;
    return result;
  }
  static auto remove(const std::string& text, const char* key, const char* section = "dependencies")
      -> std::string {
    std::optional<std::string> result = ManifestEditor::removeDependency(text, section, key);
    EXPECT_TRUE(result.has_value()) << key;
    if (result) {
      EXPECT_NO_THROW((void) ProjectManifest::parse(*result, "/p/les.jsonc")) << *result;
    }
    return result.value_or("");
  }
};

TEST_F(ManifestEditorTest, InsertsInSortedPositionKeepingComments) {
  std::string const text = R"(// my app
{
  "name": "app", // the name
  "version": "0.1.0",
  "dependencies": {
    // HTTP client
    "httpx": "alin/httpx@1.4.0",
    /* JSON */ "jsonx": "alin/json@0.2.0",
  },
}
)";
  EXPECT_EQ(set(text, "abc", R"("x/abc@1.0.0")"), R"(// my app
{
  "name": "app", // the name
  "version": "0.1.0",
  "dependencies": {
    "abc": "x/abc@1.0.0",
    // HTTP client
    "httpx": "alin/httpx@1.4.0",
    /* JSON */ "jsonx": "alin/json@0.2.0",
  },
}
)");
  // After the last one: its trailing comma style is kept.
  EXPECT_EQ(set(text, "zed", R"({ "path": "../zed" })"), R"(// my app
{
  "name": "app", // the name
  "version": "0.1.0",
  "dependencies": {
    // HTTP client
    "httpx": "alin/httpx@1.4.0",
    /* JSON */ "jsonx": "alin/json@0.2.0",
    "zed": { "path": "../zed" },
  },
}
)");
  // An existing key: only its value changes.
  EXPECT_EQ(set(text, "httpx", R"("alin/httpx@2.0.0")"),
            std::string(text).replace(text.find("alin/httpx@1.4.0"), 16, "alin/httpx@2.0.0"));
}

TEST_F(ManifestEditorTest, AppendsWhenUnsortedAndAddsCommas) {
  std::string const text = "{\n  \"name\": \"a\",\n  \"version\": \"0.1.0\",\n  \"dependencies\": "
                           "{\n    \"zeta\": \"a/z@1.0.0\",\n    \"alpha\": \"a/a@1.0.0\" // last\n"
                           "  }\n}\n";
  EXPECT_EQ(set(text, "mid", R"("a/m@1.0.0")"),
            "{\n  \"name\": \"a\",\n  \"version\": \"0.1.0\",\n  \"dependencies\": {\n    "
            "\"zeta\": \"a/z@1.0.0\",\n    \"alpha\": \"a/a@1.0.0\", // last\n    \"mid\": "
            "\"a/m@1.0.0\"\n  }\n}\n");
}

TEST_F(ManifestEditorTest, CreatesMissingAndFillsEmptySections) {
  std::string const absent = "{\n    \"name\": \"a\",\n    \"version\": \"0.1.0\" // v\n}\n";
  EXPECT_EQ(set(absent, "httpx", R"("alin/httpx@1.4.0")"),
            "{\n    \"name\": \"a\",\n    \"version\": \"0.1.0\", // v\n    \"dependencies\": {\n"
            "        \"httpx\": \"alin/httpx@1.4.0\"\n    }\n}\n");
  std::string const empty =
      "{\n  \"name\": \"a\",\n  \"version\": \"0.1.0\",\n  \"dependencies\": {}\n}\n";
  EXPECT_EQ(set(empty, "httpx", R"("alin/httpx@1.4.0")"),
            "{\n  \"name\": \"a\",\n  \"version\": \"0.1.0\",\n  \"dependencies\": {\n    "
            "\"httpx\": \"alin/httpx@1.4.0\"\n  }\n}\n");
  EXPECT_EQ(set(empty, "t", R"("a/t@1.0.0")", "devDependencies"),
            "{\n  \"name\": \"a\",\n  \"version\": \"0.1.0\",\n  \"dependencies\": {},\n  "
            "\"devDependencies\": {\n    \"t\": \"a/t@1.0.0\"\n  }\n}\n");
  // One line.
  EXPECT_EQ(
      set(R"({"name": "a", "version": "0.1.0", "dependencies": {"b": "a/b@1.0.0"}})", "c",
          R"("a/c@1.0.0")"),
      R"({"name": "a", "version": "0.1.0", "dependencies": {"b": "a/b@1.0.0", "c": "a/c@1.0.0"}})");
}

TEST_F(ManifestEditorTest, KeepsCrlfLineEnds) {
  std::string const text = "{\r\n  \"name\": \"a\",\r\n  \"version\": \"0.1.0\",\r\n  "
                           "\"dependencies\": {\r\n    \"b\": \"a/b@1.0.0\"\r\n  }\r\n}\r\n";
  std::string const added = set(text, "c", R"("a/c@1.0.0")");
  EXPECT_EQ(added, "{\r\n  \"name\": \"a\",\r\n  \"version\": \"0.1.0\",\r\n  \"dependencies\": "
                   "{\r\n    \"b\": \"a/b@1.0.0\",\r\n    \"c\": \"a/c@1.0.0\"\r\n  }\r\n}\r\n");
  EXPECT_EQ(remove(added, "c"), text);
}

TEST_F(ManifestEditorTest, RemovesEntries) {
  std::string const text = R"({
  "name": "a",
  "version": "0.1.0",
  "dependencies": {
    "a": "x/a@1.0.0", // first
    "b": "x/b@1.0.0",
    "c": "x/c@1.0.0"
  }
}
)";
  EXPECT_EQ(remove(text, "a"), R"({
  "name": "a",
  "version": "0.1.0",
  "dependencies": {
    "b": "x/b@1.0.0",
    "c": "x/c@1.0.0"
  }
}
)");
  // The new last entry loses the comma the old last one did not have.
  EXPECT_EQ(remove(text, "c"), R"({
  "name": "a",
  "version": "0.1.0",
  "dependencies": {
    "a": "x/a@1.0.0", // first
    "b": "x/b@1.0.0"
  }
}
)");
  EXPECT_EQ(remove(remove(remove(text, "a"), "b"), "c"),
            "{\n  \"name\": \"a\",\n  \"version\": \"0.1.0\",\n  \"dependencies\": {}\n}\n");
  EXPECT_EQ(
      remove(
          R"({"name": "a", "version": "0.1.0", "dependencies": {"b": "a/b@1.0.0", "c": "a/c@1.0.0"}})",
          "c"),
      R"({"name": "a", "version": "0.1.0", "dependencies": {"b": "a/b@1.0.0"}})");
  EXPECT_EQ(ManifestEditor::removeDependency(text, "dependencies", "zzz"), std::nullopt);
  EXPECT_EQ(ManifestEditor::removeDependency(text, "devDependencies", "a"), std::nullopt);
}
