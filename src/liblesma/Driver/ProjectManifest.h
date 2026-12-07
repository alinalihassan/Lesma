#pragma once

#include <compare>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace lesma {

/** A `les.jsonc` that cannot be used; `what()` is the whole message, path included. */
class ProjectManifestError : public std::runtime_error {
public:
  using std::runtime_error::runtime_error;
};

/** A SemVer 2.0 version: MAJOR.MINOR.PATCH[-prerelease][+build]. Ordered by SemVer precedence
 *  (the build part is ignored, a prerelease comes before its release). */
struct SemanticVersion {
  uint64_t major = 0;
  uint64_t minor = 0;
  uint64_t patch = 0;
  std::string prerelease; ///< without the `-`; empty for a release
  std::string build;      ///< without the `+`

  /** \p text as a version, or nullopt if it is not exactly one (no `v` prefix, no leading
   *  zeros, no ranges). */
  [[nodiscard]] static auto parse(std::string_view text) -> std::optional<SemanticVersion>;
  [[nodiscard]] auto toString() const -> std::string;
  [[nodiscard]] auto operator<=>(const SemanticVersion& other) const -> std::strong_ordering;
  [[nodiscard]] auto operator==(const SemanticVersion& other) const -> bool {
    return (*this <=> other) == std::strong_ordering::equal;
  }

private:
  /** A dot-separated list of non-empty identifiers (letters, digits, `-`), as SemVer's
   *  prerelease and build parts. */
  [[nodiscard]] static auto isDotSeparatedIdentifiers(std::string_view text) -> bool;
  [[nodiscard]] static auto comparePrerelease(std::string_view a, std::string_view b)
      -> std::strong_ordering;
};

/** `"utils": { "path": "../utils" }`: a package in a directory of its own (it has a les.jsonc). */
struct PathDependency {
  /** The package's directory (absolute, lexically normal). */
  std::filesystem::path directory;
};

/** `"http": "alin/http@1.4.0"`: the GitHub repository `alin/http`, version 1.4.0 or any later
 *  1.x version (a minimum: there are no ranges or operators). */
struct GitHubDependency {
  std::string owner;
  std::string repo;
  SemanticVersion minimum;

  /** \p text as `owner/repo@X.Y.Z`. Throws ProjectManifestError (the message names no file). */
  [[nodiscard]] static auto parse(std::string_view text) -> GitHubDependency;
  /** `owner/repo`. */
  [[nodiscard]] auto repository() const -> std::string { return owner + "/" + repo; }
  /** `owner/repo@X.Y.Z`, as written in a les.jsonc. */
  [[nodiscard]] auto toString() const -> std::string {
    return repository() + "@" + minimum.toString();
  }
  /** Whether \p version satisfies the requirement: the same major version, not older than the
   *  minimum. */
  [[nodiscard]] auto accepts(const SemanticVersion& version) const -> bool {
    return version.major == minimum.major && version >= minimum;
  }
};

/** One entry of `dependencies` or `devDependencies`. */
struct DependencySpec {
  /** The key: the name the dependent's files import it by (`import http`). */
  std::string name;
  /** Declared in `devDependencies`. */
  bool dev = false;
  std::variant<PathDependency, GitHubDependency> source;

  [[nodiscard]] auto isPath() const -> bool {
    return std::holds_alternative<PathDependency>(source);
  }
  [[nodiscard]] auto path() const -> const PathDependency& {
    return std::get<PathDependency>(source);
  }
  [[nodiscard]] auto github() const -> const GitHubDependency& {
    return std::get<GitHubDependency>(source);
  }
  /** As written in a les.jsonc: `owner/repo@X.Y.Z`, or the path dependency's directory. */
  [[nodiscard]] auto describe() const -> std::string;
};

/** A project's `les.jsonc`: JSON with `//` and block comments and trailing commas, as
 *  `tsconfig.json`.
 *
 *      {
 *        "name": "hello",        // required: letters, digits, `-`, `_`; the executable's name
 *        "version": "0.1.0",     // required: MAJOR.MINOR.PATCH[-prerelease][+build]
 *        "description": "...",   // optional
 *        "entry": "main.les",    // optional (this is the default), relative to the les.jsonc
 *        "lib": "src/lib.les",   // optional: what `import <name>` gives a package depending on it
 *        "exports": { "router": "src/router.les" },  // optional: `import <name>.router`
 *        "dependencies": {       // optional: key = the name this package's files import
 *          "http": "alin/http@1.4.0",       // GitHub `owner/repo`, at least this version
 *          "utils": { "path": "../utils" }  // a package directory, relative to the les.jsonc
 *        },
 *        "devDependencies": {}   // optional, same shape: used only by the project being built
 *      }
 *
 *  A project needs its entry file only to be run, and a package its `lib` only to be imported.
 */
class ProjectManifest {
public:
  static constexpr std::string_view FILE_NAME = "les.jsonc";
  static constexpr std::string_view DEFAULT_ENTRY = "main.les";
  static constexpr std::string_view BUILD_DIR = "build";

  /** The `les.jsonc` this was read from (absolute). */
  std::filesystem::path path;
  std::string name;
  std::string version;
  std::string description;
  /** The program's main source file (absolute). It need not exist: a package that is only
   *  imported has none (see entryExists). */
  std::filesystem::path entry;
  /** The module `import <name>` gives a dependent (absolute); nullopt when there is none. */
  std::optional<std::filesystem::path> lib;
  /** Submodules a dependent imports as `<name>.<export>`: export name to file (absolute). */
  std::map<std::string, std::filesystem::path> exports;
  /** `dependencies`, then `devDependencies`, each sorted by name. */
  std::vector<DependencySpec> dependencies;
  /** Where `lesma compile` writes the executable unless given `-o`: `build/<name>` beside the
   *  `les.jsonc`. */
  [[nodiscard]] auto defaultExecutablePath() const -> std::filesystem::path {
    return path.parent_path() / BUILD_DIR / name;
  }
  /** Fields this compiler does not know; they are ignored. */
  std::vector<std::string> unknownFields;

  /** Whether the entry file exists (a project is run from it). */
  [[nodiscard]] auto entryExists() const -> bool;
  /** The `dependencies` entry named \p name (devDependencies when \p withDev); null if none. */
  [[nodiscard]] auto findDependency(std::string_view name, bool withDev) const
      -> const DependencySpec*;

  /** Read and validate \p manifestPath; `lib` and `exports` files must exist (the entry file need
   *  not). Throws ProjectManifestError. */
  [[nodiscard]] static auto load(const std::filesystem::path& manifestPath) -> ProjectManifest;
  /** Validate \p text as the contents of \p manifestPath, without looking at any other file. */
  [[nodiscard]] static auto parse(std::string_view text, const std::filesystem::path& manifestPath)
      -> ProjectManifest;
  /** The `les.jsonc` of \p startDir or of its nearest parent directory that has one. */
  [[nodiscard]] static auto find(const std::filesystem::path& startDir)
      -> std::optional<std::filesystem::path>;
  /** What `lesma run|compile [input]` names: no input is the project around \p cwd, a directory
   *  is the project in it and a `les.jsonc` is that project. Any other input is a source file
   *  (nullopt). Throws ProjectManifestError when the project is missing or invalid, or has no
   *  entry file to run. */
  [[nodiscard]] static auto forInput(const std::string& input, const std::filesystem::path& cwd)
      -> std::optional<ProjectManifest>;
  /** \p text as plain JSON: comments and trailing commas become spaces, so every other
   *  character keeps its line and column. */
  [[nodiscard]] static auto toPlainJson(std::string_view text) -> std::string;

private:
  [[nodiscard]] static auto isValidName(std::string_view name) -> bool;
  /** load, for a project about to be run or compiled: its entry file must exist. */
  [[nodiscard]] static auto loadToRun(const std::filesystem::path& manifestPath) -> ProjectManifest;
  /** Whether \p key can name a dependency: an identifier that is not a keyword. */
  [[nodiscard]] static auto isValidDependencyKey(std::string_view key) -> bool;
};

} // namespace lesma
