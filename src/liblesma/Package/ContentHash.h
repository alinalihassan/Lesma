#pragma once

#include <filesystem>
#include <string>
#include <string_view>

namespace lesma {

/** The hash of a package's files, independent of the archive they came in (GitHub does not
 *  promise an archive's bytes stay the same, only the tree's).
 *
 *  Format `sha256-<64 lowercase hex digits>`; the prefix names the scheme, so another can be
 *  introduced later beside it. The scheme (Go's `h1:` dirhash, in hex):
 *  1. every regular file under the directory, by its path relative to it with `/` separators,
 *     sorted by the paths' bytes; directories themselves (empty ones too) and file modes do not
 *     count;
 *  2. a summary with one line per file, `<sha256 of its contents, lowercase hex>  <path>\n`
 *     (two spaces: `sha256sum`'s output);
 *  3. the SHA-256 of that summary, lowercase hex, after `sha256-`.
 *  An empty directory hashes the empty summary. A symbolic link, device or FIFO in the tree, or
 *  a path with a newline, cannot be hashed and throws PackageError (Integrity); the store never
 *  writes one. */
class ContentHash {
public:
  static constexpr std::string_view PREFIX = "sha256-";

  /** The hash of \p directory's files. Throws PackageError (Io, Integrity). */
  [[nodiscard]] static auto ofDirectory(const std::filesystem::path& directory) -> std::string;
  /** Whether \p text has the form of a content hash this compiler knows. */
  [[nodiscard]] static auto isWellFormed(std::string_view text) -> bool;

private:
  [[nodiscard]] static auto hashFile(const std::filesystem::path& file) -> std::string;
};

} // namespace lesma
