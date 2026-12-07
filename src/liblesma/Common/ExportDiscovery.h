#pragma once

#include <string>
#include <vector>

namespace lesma {

/** Result of scanning a module for `export` top-level names (`import *`). */
struct ExportDiscoveryResult {
  std::vector<std::string> names;
  /** Non-empty if the file could not be read or parsed; \p names may be empty. */
  std::string failureMessage;
};

/** Parse the module \p absolutePath and return its exported top-level names, or a failure
 *  message. */
auto discoverExportedTopLevelNames(const std::string& absolutePath) -> ExportDiscoveryResult;

} // namespace lesma
