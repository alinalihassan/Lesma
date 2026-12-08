#pragma once

#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace lesma {

/**
 * Edits the `dependencies` / `devDependencies` of a `les.jsonc` in place, as text: everything else
 * (comments, blank lines, the order and spelling of other fields, trailing commas, CRLF line
 * ends) stays as the user wrote it. `lesma add` and `lesma remove` use it; re-serializing the
 * file would lose its comments.
 *
 * - A new entry goes in sorted position when the object's keys are sorted, else last, indented as
 *   its neighbours (and as a new section's are, one level deeper than the top-level fields).
 * - A section that does not exist is added as the last top-level field.
 * - An existing key gets its value replaced, and nothing else changes.
 *
 * The text must be a valid les.jsonc (ProjectManifest::toPlainJson's dialect); the result is
 * one. Throws ProjectManifestError when it is not JSON with comments at all.
 */
class ManifestEditor {
public:
  /** \p text with \p section's \p key set to \p valueJson (JSON text, e.g. `"alin/http@1.4.0"`
   *  or `{ "path": "../x" }`). */
  [[nodiscard]] static auto setDependency(std::string_view text, std::string_view section,
                                          std::string_view key, std::string_view valueJson)
      -> std::string;
  /** \p text without \p section's \p key; nullopt when there is no such key. An object left empty
   *  becomes `{}`. */
  [[nodiscard]] static auto removeDependency(std::string_view text, std::string_view section,
                                             std::string_view key) -> std::optional<std::string>;

private:
  /** One `"key": value` of an object, as offsets into the text. */
  struct Member {
    std::string key;
    std::size_t keyStart = 0;
    std::size_t valueStart = 0;
    std::size_t valueEnd = 0;
    /** The `,` after the value; npos when there is none. */
    std::size_t comma = std::string_view::npos;
  };
  struct Object {
    std::size_t open = 0;  ///< the `{`
    std::size_t close = 0; ///< the `}`
    std::vector<Member> members;
  };

  /** Scans the JSONC text; every position it records is an offset into it. */
  class Scanner {
  public:
    explicit Scanner(std::string_view text) : text(text) {}
    /** The object whose `{` is the first value at or after \p pos. */
    auto object(std::size_t pos) -> Object;

  private:
    auto skipSpace(std::size_t pos) -> std::size_t;
    auto skipString(std::size_t pos) -> std::size_t;
    auto skipValue(std::size_t pos) -> std::size_t;
    [[noreturn]] auto fail(std::size_t pos, std::string_view what) -> void;
    std::string_view text;
  };

  /** The newline the text uses: `\r\n` when it has any, else `\n`. */
  [[nodiscard]] static auto newlineOf(std::string_view text) -> std::string;
  /** The start of the line holding \p pos. */
  [[nodiscard]] static auto lineStart(std::string_view text, std::size_t pos) -> std::size_t;
  /** The end of the line holding \p pos (before its `\r\n` / `\n`; the text's end on the last). */
  [[nodiscard]] static auto lineEnd(std::string_view text, std::size_t pos) -> std::size_t;
  /** Whether \p text[from, to) is only spaces and tabs. */
  [[nodiscard]] static auto isBlank(std::string_view text, std::size_t from, std::size_t to)
      -> bool;
  /** Whether \p text[from, to) is blank or a `//` comment after blanks. */
  [[nodiscard]] static auto isBlankOrComment(std::string_view text, std::size_t from,
                                             std::size_t to) -> bool;
  /** The indentation of the line holding \p pos. */
  [[nodiscard]] static auto indentOf(std::string_view text, std::size_t pos) -> std::string;
  /** Inserts `"key": value` into \p object of \p text: in sorted position when
   *  \p sortedPosition and the keys are sorted, else last. */
  [[nodiscard]] static auto insertMember(std::string_view text, const Object& object,
                                         std::string_view key, std::string_view valueJson,
                                         const std::string& memberIndent, bool sortedPosition)
      -> std::string;
  /** `"text"`, JSON-escaped. */
  [[nodiscard]] static auto quote(std::string_view text) -> std::string;
};

} // namespace lesma
