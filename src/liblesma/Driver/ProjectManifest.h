#pragma once

#include <filesystem>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace lesma {

/** A `les.jsonc` that cannot be used; `what()` is the whole message, path included. */
class ProjectManifestError : public std::runtime_error {
public:
  using std::runtime_error::runtime_error;
};

/** A project's `les.jsonc`: JSON with `//` and block comments and trailing commas, as
 *  `tsconfig.json`.
 *
 *      {
 *        "name": "hello",        // required: letters, digits, `-`, `_`; the executable's name
 *        "version": "0.1.0",     // required: MAJOR.MINOR.PATCH[-prerelease][+build]
 *        "description": "...",   // optional
 *        "entry": "main.les"     // optional (this is the default), relative to the les.jsonc
 *      }
 */
class ProjectManifest {
public:
  static constexpr std::string_view FILE_NAME = "les.jsonc";
  /** The manifest's name before it had the `.jsonc` extension: one found is an error saying
   *  to rename it, rather than a project that is silently not there. */
  static constexpr std::string_view LEGACY_FILE_NAME = "les.json";
  static constexpr std::string_view DEFAULT_ENTRY = "main.les";
  static constexpr std::string_view BUILD_DIR = "build";

  /** The `les.jsonc` this was read from (absolute). */
  std::filesystem::path path;
  std::string name;
  std::string version;
  std::string description;
  /** The program's main source file (absolute). */
  std::filesystem::path entry;
  /** Where `lesma compile` writes the executable unless given `-o`: `build/<name>` beside the
   *  `les.jsonc`. */
  [[nodiscard]] auto defaultExecutablePath() const -> std::filesystem::path {
    return path.parent_path() / BUILD_DIR / name;
  }
  /** Fields this compiler does not know; they are ignored. */
  std::vector<std::string> unknownFields;

  /** Read and validate \p manifestPath; the entry file must exist. Throws ProjectManifestError
   *  (also for a `les.json`, saying to rename it). */
  [[nodiscard]] static auto load(const std::filesystem::path& manifestPath) -> ProjectManifest;
  /** Validate \p text as the contents of \p manifestPath, without looking at the entry file. */
  [[nodiscard]] static auto parse(std::string_view text, const std::filesystem::path& manifestPath)
      -> ProjectManifest;
  /** The `les.jsonc` of \p startDir or of its nearest parent directory that has one (or a
   *  `les.json` there, which load() then reports). */
  [[nodiscard]] static auto find(const std::filesystem::path& startDir)
      -> std::optional<std::filesystem::path>;
  /** What `lesma run|compile [input]` names: no input is the project around \p cwd, a directory
   *  is the project in it and a `les.jsonc` is that project. Any other input is a source file
   *  (nullopt). Throws ProjectManifestError when the project is missing or invalid. */
  [[nodiscard]] static auto forInput(const std::string& input, const std::filesystem::path& cwd)
      -> std::optional<ProjectManifest>;
  /** \p text as plain JSON: comments and trailing commas become spaces, so every other
   *  character keeps its line and column. */
  [[nodiscard]] static auto toPlainJson(std::string_view text) -> std::string;

private:
  /** The error for a manifest still named `les.json`. */
  [[nodiscard]] static auto legacyFileError(const std::filesystem::path& legacyPath)
      -> ProjectManifestError;
  [[nodiscard]] static auto isValidName(std::string_view name) -> bool;
  [[nodiscard]] static auto isValidVersion(std::string_view version) -> bool;
  /** A dot-separated list of non-empty identifiers (letters, digits, `-`), as semver's
   *  prerelease and build parts. */
  [[nodiscard]] static auto isDotSeparatedIdentifiers(std::string_view text) -> bool;
};

} // namespace lesma
