#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace lesma {

/** What an archive may contain. Exceeding a limit is PackageErrorKind::Integrity. */
struct ArchiveLimits {
  /** Total size of the files' contents. */
  std::uint64_t maxUnpackedBytes = 256ULL * 1024U * 1024U;
  /** Entries of any kind, metadata headers included. */
  std::uint64_t maxEntries = 50000;
  /** A path, after pax or GNU long names. */
  std::size_t maxPathBytes = 4096;
  /** One pax or GNU long-name header's payload. */
  std::uint64_t maxMetadataBytes = 1024ULL * 1024U;

  /** Everything the tar stream may hold: contents, headers, padding and metadata. Bounds the
   *  decompressed size, so a gzip bomb stops here too. */
  [[nodiscard]] auto maxStreamBytes() const -> std::uint64_t {
    return maxUnpackedBytes + (maxEntries * 2048U) + (4U * maxMetadataBytes);
  }
};

/** What an extraction wrote and left out. */
struct ExtractionResult {
  /** Regular files written. */
  std::uint64_t files = 0;
  /** Their total size. */
  std::uint64_t bytes = 0;
  /** The top-level directory that was stripped (`repo-1.2.0`), when stripping. */
  std::string topDirectory;
  /** Entries not written: symbolic and hard links, devices, FIFOs (paths after stripping). */
  std::vector<std::string> skipped;
};

/** Extracts a tar stream into a directory as its bytes arrive (`write`), without holding the
 *  archive in memory. Reads POSIX ustar, pax extended headers (`path`, `size`) and GNU long
 *  names (`L`); pax global headers (GitHub's `comment=<commit>`) are read and ignored.
 *
 *  Built for archives from the network, so it trusts nothing:
 *  - a path that is absolute, has a `..` component, a backslash or a control character, or that
 *    is longer than the limit, rejects the archive (no entry ever lands outside the destination);
 *  - with \p stripTopDirectory (GitHub archives: `repo-<ref>/...`) every entry must sit in one
 *    common top-level directory, which is removed;
 *  - symbolic links, hard links, devices and FIFOs are skipped (recorded in the result), so
 *    nothing written can point elsewhere; other entry types (GNU sparse files, ...) reject it;
 *  - files are created exclusively (`O_EXCL | O_NOFOLLOW`: a second entry for the same path,
 *    also one differing only in case on a case-insensitive file system, rejects the archive)
 *    with mode 0444, or 0555 when the entry had an execute bit: modes are otherwise ignored, so
 *    nothing is setuid, setgid, sticky or writable; directories are 0755 (umask applied);
 *  - entry count, total size and metadata size are limited (ArchiveLimits); header checksums are
 *    verified; a stream that ends inside an entry is truncated and rejected.
 *  Errors are PackageError (Integrity, or Io when the file system refuses); the destination is
 *  then left partially written, for the caller to remove. */
class TarExtractor {
public:
  TarExtractor(std::filesystem::path destination, bool stripTopDirectory,
               ArchiveLimits limits = {});
  ~TarExtractor();
  TarExtractor(const TarExtractor&) = delete;
  TarExtractor(TarExtractor&&) = delete;
  auto operator=(const TarExtractor&) -> TarExtractor& = delete;
  auto operator=(TarExtractor&&) -> TarExtractor& = delete;

  /** The next bytes of the stream. */
  auto write(std::string_view bytes) -> void;
  /** The stream is complete: checks it did not end inside an entry. */
  auto finish() -> ExtractionResult;

  /** Extracts the `.tar.gz` \p archive (in memory) into \p destination, as a download would. */
  [[nodiscard]] static auto extractTarGz(std::string_view archive,
                                         const std::filesystem::path& destination,
                                         bool stripTopDirectory, const ArchiveLimits& limits = {})
      -> ExtractionResult;

  /** \p raw as a path relative to the destination (top directory stripped when \p strip, `.`
   *  and empty components dropped); empty for the top directory itself. Throws PackageError
   *  (Integrity) for a hostile path. \p topDirectory is set by the first entry when empty. */
  [[nodiscard]] static auto sanitizePath(std::string_view raw, bool strip,
                                         std::string& topDirectory, std::size_t maxBytes)
      -> std::string;

private:
  enum class State : std::uint8_t { Header, Data, Skip, Metadata, Padding, End };
  enum class MetadataKind : std::uint8_t { PaxLocal, PaxGlobal, GnuLongName, GnuLongLink };
  static constexpr std::size_t BLOCK = 512;

  auto processHeader() -> void;
  auto applyMetadata() -> void;
  auto startFile(const std::string& path, std::uint64_t size, bool executable) -> void;
  auto finishFile() -> void;
  auto closeFile() -> void;
  auto writeToFile(std::string_view bytes) -> void;
  auto afterEntryData() -> void;
  [[nodiscard]] static auto parseOctal(std::string_view field) -> std::optional<std::uint64_t>;
  [[nodiscard]] static auto headerString(std::string_view field) -> std::string;
  [[nodiscard]] static auto checksumMatches(std::string_view block) -> bool;
  [[nodiscard]] static auto parsePaxRecords(std::string_view data)
      -> std::vector<std::pair<std::string, std::string>>;
  [[noreturn]] static auto fail(const std::string& message) -> void;

  std::filesystem::path destination;
  bool stripTopDirectory;
  ArchiveLimits limits;
  ExtractionResult result;

  State state = State::Header;
  std::string header;
  std::uint64_t remaining = 0;
  std::uint64_t padding = 0;
  std::uint64_t streamBytes = 0;
  std::uint64_t entries = 0;
  int zeroBlocks = 0;
  int fd = -1;
  bool fileExecutable = false;
  std::string currentPath;
  MetadataKind metadataKind = MetadataKind::PaxLocal;
  std::string metadata;
  std::optional<std::string> pendingPath;
  std::optional<std::uint64_t> pendingSize;
};

/** Decompresses a gzip stream as its bytes arrive, handing the output to a sink in pieces.
 *  zlib, statically linked; in the compiler built for the web every use throws
 *  PackageErrorKind::Unavailable. Corrupt data or more than \p maxOutputBytes of output is
 *  PackageErrorKind::Integrity. */
class GzipDecoder {
public:
  using Sink = std::function<void(std::string_view)>;

  GzipDecoder(Sink sink, std::uint64_t maxOutputBytes);
  ~GzipDecoder();
  GzipDecoder(const GzipDecoder&) = delete;
  GzipDecoder(GzipDecoder&&) = delete;
  auto operator=(const GzipDecoder&) -> GzipDecoder& = delete;
  auto operator=(GzipDecoder&&) -> GzipDecoder& = delete;

  auto write(std::string_view compressed) -> void;
  /** The input is complete: checks the gzip stream ended. */
  auto finish() -> void;

private:
  struct State;
  std::unique_ptr<State> state;
  Sink sink;
  std::uint64_t maxOutputBytes;
  std::uint64_t produced = 0;
};

} // namespace lesma
