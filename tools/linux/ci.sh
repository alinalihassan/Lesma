#!/bin/bash
# CI's Linux build, run inside the toolchain image (tools/linux/Containerfile: Debian bookworm, so
# the compiler needs glibc 2.36 or newer) with the repository at /src and the pinned toolchains
# under $LESMA_TOOLCHAIN_DIR. See the linux job in .github/workflows/ci.yaml.
#
#   tools/linux/ci.sh toolchain   # the pinned LLVM/LLD and compiler-rt builtins (scripts/build-llvm.sh)
#   tools/linux/ci.sh wasm        # the C runtime of WebAssembly programs (scripts/build-wasm-runtime.sh)
#   tools/linux/ci.sh build       # configure, build, test and package (build/Release/Lesma-Linux-*.tar.gz)
set -euo pipefail
cd "$(dirname "$0")/../.."

case "${1:-}" in
toolchain)
  ./scripts/build-llvm.sh
  ;;
wasm)
  ./scripts/build-wasm-runtime.sh
  ;;
build)
  # The image's apt LLVM only compiles the compiler; it links the pinned one (as scripts/linux.sh).
  unset LLVM_DIR LLD_DIR
  # The compiler's own objects go through ccache when CI mounts a cache (CCACHE_DIR); the
  # toolchains above are cached whole instead.
  if [ -n "${CCACHE_DIR:-}" ] && command -v ccache > /dev/null; then
    export CMAKE_C_COMPILER_LAUNCHER=ccache CMAKE_CXX_COMPILER_LAUNCHER=ccache
    ccache --zero-stats > /dev/null
  fi
  ./vcpkg/bootstrap-vcpkg.sh -disableMetrics
  cmake --preset Release_Dist_CI
  cmake --build --preset Release_Dist_CI
  # A release build (LESMA_RELEASE_VERSION, which CMake reads) reports exactly that version.
  if [ -n "${LESMA_RELEASE_VERSION:-}" ]; then
    test "$(./build/Release/lesma --version)" = "$LESMA_RELEASE_VERSION"
  fi
  (cd build/Release && ctest -C Release --rerun-failed --output-on-failure)
  ninja -C build/Release package
  if [ -n "${CMAKE_CXX_COMPILER_LAUNCHER:-}" ]; then
    ccache --show-stats
  fi
  ;;
*)
  echo "usage: tools/linux/ci.sh toolchain|wasm|build" >&2
  exit 1
  ;;
esac
