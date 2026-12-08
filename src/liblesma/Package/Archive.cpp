#include "liblesma/Package/Archive.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <system_error>
#include <utility>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#ifdef LESMA_HAS_ZLIB
#include <zlib.h>
#endif

#include "liblesma/Package/PackageError.h"

namespace lesma {

namespace fs = std::filesystem;

constexpr std::uint64_t MEBIBYTE = 1024ULL * 1024U;

// ---------------------------------------------------------------------------------------------
// TarExtractor

TarExtractor::TarExtractor(fs::path destination, bool stripTopDirectory, ArchiveLimits limits)
    : destination(std::move(destination)), stripTopDirectory(stripTopDirectory), limits(limits) {
  header.reserve(BLOCK);
}

TarExtractor::~TarExtractor() { closeFile(); }

auto TarExtractor::fail(const std::string& message) -> void {
  throw PackageError(PackageErrorKind::Integrity, "invalid package archive: " + message);
}

auto TarExtractor::parseOctal(std::string_view field) -> std::optional<std::uint64_t> {
  if (!field.empty() && (static_cast<unsigned char>(field.front()) & 0x80U) != 0) {
    // GNU base-256: big-endian, the first byte's top bit is the marker (negative values have
    // the next bit set too, and are not sizes).
    if ((static_cast<unsigned char>(field.front()) & 0x40U) != 0) {
      return std::nullopt;
    }
    std::uint64_t value = static_cast<unsigned char>(field.front()) & 0x3FU;
    for (std::size_t i = 1; i < field.size(); ++i) {
      if (value > (UINT64_MAX >> 8U)) {
        return std::nullopt;
      }
      value = (value << 8U) | static_cast<unsigned char>(field[i]);
    }
    return value;
  }
  std::size_t i = 0;
  while (i < field.size() && field[i] == ' ') {
    ++i;
  }
  std::uint64_t value = 0;
  bool digits = false;
  for (; i < field.size() && field[i] >= '0' && field[i] <= '7'; ++i) {
    if (value > (UINT64_MAX >> 3U)) {
      return std::nullopt;
    }
    value = (value << 3U) | static_cast<std::uint64_t>(field[i] - '0');
    digits = true;
  }
  for (; i < field.size(); ++i) {
    if (field[i] != ' ' && field[i] != '\0') {
      return std::nullopt;
    }
  }
  return digits ? std::optional(value) : std::optional<std::uint64_t>(0);
}

auto TarExtractor::headerString(std::string_view field) -> std::string {
  return std::string(field.substr(0, field.find('\0')));
}

auto TarExtractor::checksumMatches(std::string_view block) -> bool {
  auto stored = parseOctal(block.substr(148, 8));
  if (!stored) {
    return false;
  }
  std::uint64_t unsignedSum = 0;
  std::int64_t signedSum = 0;
  for (std::size_t i = 0; i < BLOCK; ++i) {
    bool const inField = i >= 148 && i < 156;
    unsignedSum += inField ? ' ' : static_cast<unsigned char>(block[i]);
    signedSum += inField ? ' ' : static_cast<signed char>(block[i]);
  }
  return *stored == unsignedSum || static_cast<std::int64_t>(*stored) == signedSum;
}

auto TarExtractor::sanitizePath(std::string_view raw, bool strip, std::string& topDirectory,
                                std::size_t maxBytes) -> std::string {
  std::string const shown(raw.substr(0, 200));
  if (raw.size() > maxBytes) {
    fail("a path is longer than " + std::to_string(maxBytes) + " bytes");
  }
  if (raw.empty()) {
    fail("an entry has no name");
  }
  if (raw.front() == '/') {
    fail("absolute path '" + shown + "'");
  }
  for (char const c : raw) {
    auto const byte = static_cast<unsigned char>(c);
    if (byte < 0x20U || byte == 0x7FU || c == '\\') {
      fail("path with a control character or backslash: '" + shown + "'");
    }
  }
  std::vector<std::string_view> components;
  std::string_view rest = raw;
  while (!rest.empty()) {
    std::size_t const slash = rest.find('/');
    std::string_view const part = rest.substr(0, slash);
    rest = slash == std::string_view::npos ? std::string_view() : rest.substr(slash + 1);
    if (part.empty() || part == ".") {
      continue;
    }
    if (part == "..") {
      fail("path with a '..' component: '" + shown + "'");
    }
    components.push_back(part);
  }
  if (components.empty()) {
    fail("an entry names the archive's root: '" + shown + "'");
  }
  std::size_t first = 0;
  if (strip) {
    if (topDirectory.empty()) {
      topDirectory = std::string(components.front());
    } else if (components.front() != topDirectory) {
      fail("entries outside the top-level directory '" + topDirectory + "': '" + shown + "'");
    }
    first = 1;
  }
  std::string path;
  for (std::size_t i = first; i < components.size(); ++i) {
    if (!path.empty()) {
      path += '/';
    }
    path += components[i];
  }
  return path;
}

auto TarExtractor::parsePaxRecords(std::string_view data)
    -> std::vector<std::pair<std::string, std::string>> {
  std::vector<std::pair<std::string, std::string>> records;
  while (!data.empty()) {
    // "<length> <key>=<value>\n", the length counting the whole record.
    std::size_t const space = data.find(' ');
    if (space == std::string_view::npos || space == 0 || space > 20) {
      fail("malformed pax header");
    }
    std::uint64_t length = 0;
    for (char const c : data.substr(0, space)) {
      if (c < '0' || c > '9') {
        fail("malformed pax header");
      }
      length = (length * 10U) + static_cast<std::uint64_t>(c - '0');
    }
    if (length <= space + 1 || length > data.size() || data[length - 1] != '\n') {
      fail("malformed pax header");
    }
    std::string_view const record = data.substr(space + 1, length - space - 2);
    std::size_t const equals = record.find('=');
    if (equals == std::string_view::npos) {
      fail("malformed pax header");
    }
    records.emplace_back(std::string(record.substr(0, equals)),
                         std::string(record.substr(equals + 1)));
    data.remove_prefix(length);
  }
  return records;
}

auto TarExtractor::applyMetadata() -> void {
  switch (metadataKind) {
  case MetadataKind::PaxGlobal:
    // Defaults for every later entry; GitHub's holds only `comment=<commit>`. A global `path`
    // would rename every entry to one name: nothing legitimate does it, so it is ignored.
    (void) parsePaxRecords(metadata);
    break;
  case MetadataKind::PaxLocal:
    for (auto& [key, value] : parsePaxRecords(metadata)) {
      if (key == "path") {
        pendingPath = std::move(value);
      } else if (key == "size") {
        std::uint64_t size = 0;
        if (value.empty() || value.size() > 19 ||
            !std::ranges::all_of(value, [](char c) -> bool { return c >= '0' && c <= '9'; })) {
          fail("malformed pax size");
        }
        for (char const c : value) {
          size = (size * 10U) + static_cast<std::uint64_t>(c - '0');
        }
        pendingSize = size;
      }
    }
    break;
  case MetadataKind::GnuLongName:
    pendingPath = headerString(metadata);
    break;
  case MetadataKind::GnuLongLink:
    break;
  }
  metadata.clear();
}

auto TarExtractor::closeFile() -> void {
  if (fd >= 0) {
    ::close(fd);
    fd = -1;
  }
}

auto TarExtractor::startFile(const std::string& path, std::uint64_t size, bool executable) -> void {
  if (path.empty()) {
    fail("a file at the top level, outside the top-level directory");
  }
  if (size > limits.maxUnpackedBytes - result.bytes) {
    fail("the files are larger than the limit of " +
         std::to_string(limits.maxUnpackedBytes / MEBIBYTE) + " MB");
  }
  fs::path const target = destination / path;
  std::error_code ec;
  fs::create_directories(target.parent_path(), ec);
  if (ec) {
    // A file already holds the place of a directory (`a` then `a/b`), or the disk refuses.
    throw PackageError(PackageErrorKind::Integrity,
                       "invalid package archive: cannot create the directory of '" + path +
                           "': " + ec.message());
  }
  // Written by the owner only while extracting; read-only once complete (finishFile).
  fd = ::open( // NOLINT(cppcoreguidelines-pro-type-vararg): POSIX open takes the mode so
      target.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (fd < 0) {
    int const error = errno;
    if (error == EEXIST) {
      fail("'" + path + "' appears twice (or twice in different case)");
    }
    throw PackageError(PackageErrorKind::Io,
                       "cannot create " + target.string() + ": " + std::strerror(error));
  }
  currentPath = path;
  fileExecutable = executable;
  remaining = size;
  result.bytes += size;
  result.files += 1;
  if (size == 0) {
    finishFile();
    afterEntryData();
  } else {
    state = State::Data;
  }
}

auto TarExtractor::writeToFile(std::string_view bytes) -> void {
  while (!bytes.empty()) {
    ssize_t const written = ::write(fd, bytes.data(), bytes.size());
    if (written < 0) {
      if (errno == EINTR) {
        continue;
      }
      throw PackageError(PackageErrorKind::Io, "cannot write " +
                                                   (destination / currentPath).string() + ": " +
                                                   std::strerror(errno));
    }
    bytes.remove_prefix(static_cast<std::size_t>(written));
  }
}

auto TarExtractor::finishFile() -> void {
  mode_t const mode = fileExecutable ? 0555 : 0444;
  if (::fchmod(fd, mode) != 0) {
    int const error = errno;
    closeFile();
    throw PackageError(PackageErrorKind::Io, "cannot set the mode of " +
                                                 (destination / currentPath).string() + ": " +
                                                 std::strerror(error));
  }
  closeFile();
}

auto TarExtractor::afterEntryData() -> void {
  state = padding > 0 ? State::Padding : State::Header;
}

auto TarExtractor::processHeader() -> void {
  if (std::ranges::all_of(header, [](char c) -> bool { return c == '\0'; })) {
    // Two zero blocks end the archive; GitHub pads to a 10 KiB record after them.
    if (++zeroBlocks == 2) {
      state = State::End;
    }
    return;
  }
  zeroBlocks = 0;
  std::string_view const block(header);
  if (!checksumMatches(block)) {
    fail("a header's checksum does not match (corrupt or not a tar archive)");
  }
  if (++entries > limits.maxEntries) {
    fail("more than " + std::to_string(limits.maxEntries) + " entries");
  }
  auto headerSize = parseOctal(block.substr(124, 12));
  if (!headerSize) {
    fail("malformed entry size");
  }
  std::uint64_t const size = pendingSize.value_or(*headerSize);
  char const type = block[156];
  std::string_view const magic = block.substr(257, 6);
  std::string name = headerString(block.substr(0, 100));
  // POSIX ustar splits long names into prefix/name; GNU's "ustar  " uses those bytes otherwise.
  if (magic == std::string_view("ustar\0", 6)) {
    std::string const prefix = headerString(block.substr(345, 155));
    if (!prefix.empty()) {
      name = prefix + "/" + name;
    }
  }
  auto mode = parseOctal(block.substr(100, 8));
  bool const executable = mode.has_value() && (*mode & 0111U) != 0;
  padding = (BLOCK - (size % BLOCK)) % BLOCK;
  remaining = size;

  if (type == 'x' || type == 'g' || type == 'L' || type == 'K') {
    if (size > limits.maxMetadataBytes) {
      fail("a metadata header is larger than " + std::to_string(limits.maxMetadataBytes) +
           " bytes");
    }
    switch (type) {
    case 'x':
      metadataKind = MetadataKind::PaxLocal;
      break;
    case 'g':
      metadataKind = MetadataKind::PaxGlobal;
      break;
    case 'L':
      metadataKind = MetadataKind::GnuLongName;
      break;
    default:
      metadataKind = MetadataKind::GnuLongLink;
      break;
    }
    metadata.clear();
    if (size == 0) {
      applyMetadata();
      afterEntryData();
    } else {
      state = State::Metadata;
    }
    return;
  }

  std::string const rawPath = pendingPath.has_value() ? *pendingPath : name;
  pendingPath.reset();
  pendingSize.reset();
  std::string const path =
      sanitizePath(rawPath, stripTopDirectory, result.topDirectory, limits.maxPathBytes);

  switch (type) {
  case '0':
  case '\0':
  case '7':
    startFile(path, size, executable);
    return;
  case '5':
    if (!path.empty()) {
      std::error_code ec;
      fs::create_directories(destination / path, ec);
      if (ec) {
        fail("cannot create the directory '" + path + "': " + ec.message());
      }
    }
    break;
  case '1':
  case '2':
  case '3':
  case '4':
  case '6':
    result.skipped.push_back(path);
    break;
  default:
    fail("unsupported entry type '" + std::string(1, type) + "' for '" + path + "'");
  }
  if (remaining > 0) {
    state = State::Skip;
  } else {
    afterEntryData();
  }
}

auto TarExtractor::write(std::string_view bytes) -> void {
  streamBytes += bytes.size();
  if (streamBytes > limits.maxStreamBytes()) {
    fail("the archive is larger than the limit of " +
         std::to_string(limits.maxStreamBytes() / MEBIBYTE) + " MB");
  }
  while (!bytes.empty()) {
    switch (state) {
    case State::Header: {
      std::size_t const take = std::min(BLOCK - header.size(), bytes.size());
      header.append(bytes.substr(0, take));
      bytes.remove_prefix(take);
      if (header.size() == BLOCK) {
        processHeader();
        header.clear();
      }
      break;
    }
    case State::Data:
    case State::Skip:
    case State::Metadata: {
      auto const take = static_cast<std::size_t>(std::min<std::uint64_t>(remaining, bytes.size()));
      if (state == State::Data) {
        writeToFile(bytes.substr(0, take));
      } else if (state == State::Metadata) {
        metadata.append(bytes.substr(0, take));
      }
      bytes.remove_prefix(take);
      remaining -= take;
      if (remaining == 0) {
        if (state == State::Data) {
          finishFile();
        } else if (state == State::Metadata) {
          applyMetadata();
        }
        afterEntryData();
      }
      break;
    }
    case State::Padding: {
      auto const take = static_cast<std::size_t>(std::min<std::uint64_t>(padding, bytes.size()));
      bytes.remove_prefix(take);
      padding -= take;
      if (padding == 0) {
        state = State::Header;
      }
      break;
    }
    case State::End:
      // Trailing zero records; the stream limit above bounds them.
      return;
    }
  }
}

auto TarExtractor::finish() -> ExtractionResult {
  bool const complete = state == State::End || (state == State::Header && header.empty() &&
                                                !pendingPath && !pendingSize && entries > 0);
  if (!complete) {
    closeFile();
    fail(entries == 0 ? "the archive is empty" : "the archive is truncated");
  }
  return result;
}

auto TarExtractor::extractTarGz(std::string_view archive, const fs::path& destination,
                                bool stripTopDirectory, const ArchiveLimits& limits)
    -> ExtractionResult {
  TarExtractor tar(destination, stripTopDirectory, limits);
  GzipDecoder gzip([&tar](std::string_view piece) -> void { tar.write(piece); },
                   limits.maxStreamBytes());
  gzip.write(archive);
  gzip.finish();
  return tar.finish();
}

// ---------------------------------------------------------------------------------------------
// GzipDecoder

#ifdef LESMA_HAS_ZLIB
struct GzipDecoder::State {
  z_stream stream{};
  bool ended = false;
  bool started = false;
};

GzipDecoder::GzipDecoder(Sink sink, std::uint64_t maxOutputBytes)
    : state(std::make_unique<State>()), sink(std::move(sink)), maxOutputBytes(maxOutputBytes) {
  // 16 + MAX_WBITS: a gzip wrapper, not zlib's.
  if (inflateInit2(&state->stream, 16 + MAX_WBITS) != Z_OK) {
    throw PackageError(PackageErrorKind::Io, "cannot start decompressing (out of memory)");
  }
}

GzipDecoder::~GzipDecoder() { inflateEnd(&state->stream); }

auto GzipDecoder::write(std::string_view compressed) -> void {
  z_stream& stream = state->stream;
  // zlib takes a non-const pointer but does not write through it.
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-const-cast,cppcoreguidelines-pro-type-reinterpret-cast)
  stream.next_in = reinterpret_cast<Bytef*>(const_cast<char*>(compressed.data()));
  stream.avail_in = static_cast<uInt>(compressed.size());
  std::array<char, 65536> buffer{};
  while (true) {
    if (state->ended) {
      if (stream.avail_in == 0) {
        return;
      }
      // Another gzip member follows (concatenated streams are one gzip file).
      inflateReset(&stream);
      state->ended = false;
    }
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): zlib's byte type
    stream.next_out = reinterpret_cast<Bytef*>(buffer.data());
    stream.avail_out = static_cast<uInt>(buffer.size());
    int const status = inflate(&stream, Z_NO_FLUSH);
    if (status == Z_NEED_DICT || status == Z_DATA_ERROR || status == Z_MEM_ERROR ||
        status == Z_STREAM_ERROR) {
      throw PackageError(PackageErrorKind::Integrity,
                         std::string("invalid package archive: corrupt gzip data (") +
                             (stream.msg != nullptr ? stream.msg : "inflate failed") + ")");
    }
    state->started = true;
    std::size_t const out = buffer.size() - stream.avail_out;
    produced += out;
    if (produced > maxOutputBytes) {
      throw PackageError(PackageErrorKind::Integrity,
                         "invalid package archive: it decompresses to more than " +
                             std::to_string(maxOutputBytes / MEBIBYTE) + " MB");
    }
    if (out > 0) {
      sink(std::string_view(buffer.data(), out));
    }
    if (status == Z_STREAM_END) {
      state->ended = true;
      continue;
    }
    if (stream.avail_in == 0 && stream.avail_out != 0) {
      return;
    }
    if (status == Z_BUF_ERROR) {
      return;
    }
  }
}

auto GzipDecoder::finish() -> void {
  if (!state->ended) {
    throw PackageError(PackageErrorKind::Integrity,
                       state->started ? "invalid package archive: the gzip data is truncated"
                                      : "invalid package archive: no gzip data");
  }
}
#else
struct GzipDecoder::State {};

GzipDecoder::GzipDecoder(Sink sink, std::uint64_t maxOutputBytes)
    : sink(std::move(sink)), maxOutputBytes(maxOutputBytes) {
  throw PackageError(PackageErrorKind::Unavailable,
                     "packages cannot be downloaded in this build (no gzip support)");
}

GzipDecoder::~GzipDecoder() = default;

auto GzipDecoder::write(std::string_view /*compressed*/) -> void {}

auto GzipDecoder::finish() -> void {}
#endif

} // namespace lesma
