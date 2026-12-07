#pragma once

#include <cstdint>
#include <stdexcept>
#include <string>

namespace lesma {

/** Why a package operation failed: the CLI can word its advice (retry, check the name, set a
 *  token, go online) from the kind; `what()` is the whole message for the user. */
enum class PackageErrorKind : std::uint8_t {
  /** Malformed input: a package name, a version, a requirement, a URL. */
  Invalid,
  /** The repository, tag or file does not exist, or is private. */
  NotFound,
  /** A transfer failed: DNS, TLS, connection, timeout, an HTTP error other than "not found". */
  Network,
  /** Downloads cannot happen in this build or on this machine (no libcurl, the web compiler). */
  Unavailable,
  /** Offline mode and the package is not in the store. */
  Offline,
  /** Downloaded or stored content is not what it must be: a content hash mismatch, a hostile or
   *  corrupt archive, a size limit exceeded. */
  Integrity,
  /** No set of versions satisfies the requirements. */
  Resolution,
  /** The file system refused (permissions, disk full). */
  Io,
};

/** A package operation that failed. Messages never contain credentials. */
class PackageError : public std::runtime_error {
public:
  PackageError(PackageErrorKind kind, const std::string& message)
      : std::runtime_error(message), errorKind(kind) {}

  [[nodiscard]] auto kind() const -> PackageErrorKind { return errorKind; }

private:
  PackageErrorKind errorKind;
};

} // namespace lesma
