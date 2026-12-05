#pragma once

#include <cstdint>
#include <string_view>

namespace lesma {

/** How a program is built, as Cargo's profiles: `Debug` (the default) is unoptimized and compiles
 *  fastest; `Release` (`--release`) is fully optimized. The only place they become LLVM levels
 *  is Codegen::runOptimizationPipeline / Codegen::codegenOptLevelFor. */
enum class BuildProfile : std::uint8_t {
  Debug,
  Release,
};

/** "debug" / "release" (cache keys, the names of the stdlib's objects). */
[[nodiscard]] constexpr auto buildProfileName(BuildProfile profile) -> std::string_view {
  return profile == BuildProfile::Release ? "release" : "debug";
}

} // namespace lesma
