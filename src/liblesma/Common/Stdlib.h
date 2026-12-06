#pragma once

#include <cstdint>
#include <memory>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>

#include <llvm/Support/ErrorOr.h>
#include <llvm/Support/MemoryBuffer.h>

namespace lesma {

/**
 * Where the standard library comes from, and the one place that knows which files are part of
 * it.
 *
 * The compiler carries its own copy of `src/stdlib` (generated into the binary by
 * cmake/EmbedStdlib.cmake), so a lone `lesma` executable works. A stdlib on disk takes
 * precedence, resolved once per process:
 *
 *  1. `$LESMA_STDLIB`: a directory, or `embedded` to force the built-in copy;
 *  2. `<prefix>/stdlib` or `<prefix>/share/lesma/stdlib` beside `<prefix>/bin/lesma`;
 *  3. the source tree the compiler was built from (a build-tree compiler reads its checkout's
 *     `src/stdlib` in place, so stdlib edits need no rebuild);
 *  4. the built-in copy, whose files have paths under the virtual root \c EMBEDDED_ROOT.
 *
 * Paths handed out (\c root, \c modulePath, \c preludePath) are absolute and normalized; the
 * predicates normalize their argument the same way, so a module is recognized by what it is
 * rather than by comparing hand-built paths.
 */
class Stdlib {
public:
  struct EmbeddedFile {
    std::string_view name;     ///< file name, e.g. "base.les"
    std::string_view contents; ///< NUL-terminated (the terminator is not part of the view)
  };

  /** Virtual directory of the built-in copy's files (diagnostics show these paths). */
  static constexpr std::string_view EMBEDDED_ROOT = "/<lesma-stdlib>/";
  /** The prelude, imported implicitly by every module except itself. */
  static constexpr std::string_view PRELUDE_FILE = "base.les";

  /** Stdlib directory, with a trailing separator. */
  [[nodiscard]] static auto root() -> const std::string&;
  /** Whether the built-in copy is in use (no stdlib on disk, or `LESMA_STDLIB=embedded`). */
  [[nodiscard]] static auto isEmbedded() -> bool;
  /** Path of the stdlib file \p fileName (e.g. "math.les"). */
  [[nodiscard]] static auto modulePath(std::string_view fileName) -> std::string;
  /** Path of the prelude (base.les). */
  [[nodiscard]] static auto preludePath() -> const std::string&;
  /** True if \p path names the prelude. */
  [[nodiscard]] static auto isPrelude(const std::string& path) -> bool;
  /** True if \p path names a file of the stdlib. */
  [[nodiscard]] static auto contains(const std::string& path) -> bool;
  /** Read a source file: from the built-in copy for paths under \c EMBEDDED_ROOT, else from disk.
   */
  [[nodiscard]] static auto openFile(const std::string& path)
      -> llvm::ErrorOr<std::unique_ptr<llvm::MemoryBuffer>>;
  /** True if \p path names a source file `openFile` can read (the built-in copy included). */
  [[nodiscard]] static auto fileExists(const std::string& path) -> bool;
  /** Make the stdlib a real directory, for tools that hand paths to other programs (the LSP's
   *  go-to-definition): when the built-in copy is in use, write it once to
   *  `~/.lesma/cache/stdlib-<hash>/` and use that from now on. Call before anything resolves a
   *  stdlib path. Returns the directory, or an empty string if it could not be written. */
  static auto useOnDiskCopy() -> std::string;

  /** \p path with a stdlib file's location replaced by \c EMBEDDED_ROOT (other paths are only
   *  normalized). Symbols named after a module's path use it, so objects compiled from the stdlib
   *  are the same wherever it is. */
  [[nodiscard]] static auto portablePath(const std::string& path) -> std::string;
  /** Hash of the contents of the stdlib file \p path: equal for the built-in copy and an
   *  identical copy on disk. The objects shipped with the compiler are keyed on the hashes of the
   *  files a module is built from. Stdlib files read through \c openFile are hashed as they are
   *  read, so this normally costs no I/O. */
  [[nodiscard]] static auto sourceHash(const std::string& path) -> uint64_t;

  /** The built-in copy (generated). */
  [[nodiscard]] static auto embeddedFiles() -> std::span<const EmbeddedFile>;
  /** Hash of the built-in copy's contents (generated), naming its on-disk copy. */
  [[nodiscard]] static auto embeddedHash() -> std::string_view;

private:
  struct State {
    std::string root;
    bool embedded = false;
    std::string preludePath;
  };
  [[nodiscard]] static auto state() -> State&;
  [[nodiscard]] static auto resolve() -> State;
  [[nodiscard]] static auto normalize(const std::string& path) -> std::string;
  [[nodiscard]] static auto findEmbedded(std::string_view fileName) -> const EmbeddedFile*;
  struct SourceHashes {
    std::mutex mutex;
    std::unordered_map<std::string, uint64_t> byPath;
  };
  [[nodiscard]] static auto sourceHashes() -> SourceHashes&;
  /** Remembers the hash of stdlib file \p path, read as \p contents (see sourceHash). */
  static auto recordSourceHash(const std::string& path, llvm::StringRef contents) -> uint64_t;
};

} // namespace lesma
