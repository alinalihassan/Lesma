#pragma once

#include <filesystem>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "liblesma/Package/PackageId.h"

namespace lesma {

/** A `les.jsonc` that cannot be used; `what()` is the whole message, path included. */
class ProjectManifestError : public std::runtime_error {
public:
  using std::runtime_error::runtime_error;
};

/** `"utils": { "path": "../utils" }`: a package in a directory of its own (it has a les.jsonc). */
struct PathDependency {
  /** The package's directory (absolute, lexically normal). */
  std::filesystem::path directory;
};

/** One entry of `dependencies` or `devDependencies`. */
struct DependencySpec {
  /** The key: the name the dependent's files import it by (`import http`). */
  std::string name;
  /** Declared in `devDependencies`. */
  bool dev = false;
  /** A path dependency, or a GitHub repository at a minimum version (`"alin/http@1.4.0"`: 1.4.0
   *  or any later version on its compatibility line, see SemVer::line). */
  std::variant<PathDependency, Requirement> source;

  [[nodiscard]] auto isPath() const -> bool {
    return std::holds_alternative<PathDependency>(source);
  }
  [[nodiscard]] auto path() const -> const PathDependency& {
    return std::get<PathDependency>(source);
  }
  [[nodiscard]] auto github() const -> const Requirement& {
    return std::get<Requirement>(source);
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

  /** Whether \p key can name a dependency: an identifier that is not a keyword. */
  [[nodiscard]] static auto isValidDependencyKey(std::string_view key) -> bool;
  /** Whether \p name is a valid package `name`: letters, digits, `-` and `_`, starting with a
   *  letter or digit. */
  [[nodiscard]] static auto isValidName(std::string_view name) -> bool;
  /** \p text as a dependency's `owner/repo@X.Y.Z`. Throws ProjectManifestError (the message
   *  names no file). */
  [[nodiscard]] static auto parseRequirement(std::string_view text) -> Requirement;

private:
  /** load, for a project about to be run or compiled: its entry file must exist. */
  [[nodiscard]] static auto loadToRun(const std::filesystem::path& manifestPath) -> ProjectManifest;
};

} // namespace lesma
