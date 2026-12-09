#pragma once

#include <memory>
#include <optional>
#include <string>
#include <vector>

#include <llvm/ADT/StringRef.h>
#include <llvm/Support/MemoryBuffer.h>
#include <llvm/Target/TargetMachine.h>

#include "liblesma/Backend/BackendSupport.h"

namespace lesma::backend {

/// The cache of compiled objects (`$LESMA_CACHE_DIR`, default `~/.lesma/cache`): a module whose
/// IR was compiled before, by this compiler for this target and profile, is not optimized and
/// code-generated again.
class ObjectCache {
public:
  using Objects = std::vector<std::unique_ptr<llvm::MemoryBuffer>>;

  /// The cache file of the module with this \p bitcode compiled as \p machine and \p profile
  /// say; none when the cache is disabled (`LESMA_NO_CACHE`).
  [[nodiscard]] static auto pathFor(llvm::StringRef bitcode, const llvm::TargetMachine& machine,
                                    BuildProfile profile, bool arcDebug, bool arcTrace)
      -> std::optional<std::string>;
  /// The objects in the cache file \p path; none when it is missing or not a whole cache file.
  [[nodiscard]] static auto read(const std::string& path) -> std::optional<Objects>;
  /// Writes \p objects as the cache file \p path (through a temporary file, so a reader never
  /// sees half of one); false when that failed, which only costs the next build its hit.
  static auto write(const std::string& path, const Objects& objects) -> bool;

private:
  static constexpr char MAGIC[8] = {'L', 'S', 'M', 'O', 'B', 'J', '0', '3'};
};

} // namespace lesma::backend
