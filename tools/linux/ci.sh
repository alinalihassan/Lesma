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
  ./vcpkg/bootstrap-vcpkg.sh -disableMetrics
  cmake --preset Release_Dist_CI
  cmake --build --preset Release_Dist_CI
  if [ -n "${LESMA_VERSION_CHECK:-}" ]; then
    test "$(./build/Release/lesma --version)" = "$LESMA_VERSION_CHECK"
  fi
  (cd build/Release && ctest -C Release --rerun-failed --output-on-failure)
  ninja -C build/Release package
  ;;
*)
  echo "usage: tools/linux/ci.sh toolchain|wasm|build" >&2
  exit 1
  ;;
esac
