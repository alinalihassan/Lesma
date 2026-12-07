#!/usr/bin/env bash
# Build the compiler itself as WebAssembly, so a browser can compile and run Lesma programs with
# no server: `lesma.js` + `lesma.wasm` (the CLI, built with Emscripten; the language server too,
# which the playground's editor runs in a worker) and `lesma-sysroot.bin` /
# `.json` (what it needs on its virtual disk: the C runtime programs link and the stdlib's
# objects). tools/wasm/compiler.mjs drives them; programs it compiles run through
# tools/wasm/runtime.mjs.
#
#   scripts/build-web.sh            # everything; output in build/Web/dist
#   scripts/build-web.sh --install  # the same, then copy it to tools/docs/public/lesma (the playground)
#   scripts/build-web.sh llvm       # only LLVM and LLD for Emscripten (once per toolchain revision)
#   scripts/build-web.sh --prefix   # print that LLVM's install prefix and exit
#
# LLVM goes to $LESMA_TOOLCHAIN_DIR/llvm-<version>-r<revision>-Emscripten-wasm32 (WebAssembly
# backend only, no threads). LESMA_LLVM_JOBS sets its build parallelism.
set -euo pipefail

REPO_ROOT=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." &>/dev/null && pwd)
# shellcheck source=../tools/llvm/toolchain.env
source "${REPO_ROOT}/tools/llvm/toolchain.env"

TOOLCHAIN_DIR="${LESMA_TOOLCHAIN_DIR:-${HOME}/.lesma/toolchain}"
PREFIX="${TOOLCHAIN_DIR}/llvm-${LLVM_VERSION}-r${LESMA_LLVM_REVISION}-Emscripten-wasm32"
if [ "${1:-}" = "--prefix" ]; then
  echo "${PREFIX}"
  exit 0
fi

# The Emscripten SDK and the C runtime of compiled programs.
"${REPO_ROOT}/scripts/build-wasm-runtime.sh"
EMSDK=$("${REPO_ROOT}/scripts/build-wasm-runtime.sh" --emsdk)
WASM_RUNTIME=$("${REPO_ROOT}/scripts/build-wasm-runtime.sh" --prefix)
# shellcheck disable=SC1091
source "${EMSDK}/emsdk_env.sh" >/dev/null 2>&1
EMSCRIPTEN_CMAKE="${EMSDK}/upstream/emscripten/cmake/Modules/Platform/Emscripten.cmake"

build_llvm() {
  local stamp="${PREFIX}/lesma-toolchain.stamp"
  if [ -f "${stamp}" ]; then
    echo "LLVM ${LLVM_VERSION} for Emscripten is installed in ${PREFIX}"
    return
  fi
  local tarball="llvm-project-${LLVM_VERSION}.src.tar.xz"
  local downloads="${TOOLCHAIN_DIR}/downloads"
  local work="${TOOLCHAIN_DIR}/work/llvm-${LLVM_VERSION}-r${LESMA_LLVM_REVISION}-emscripten"
  mkdir -p "${downloads}"
  if [ ! -f "${downloads}/${tarball}" ]; then
    curl -fL --retry 3 -o "${downloads}/${tarball}.part" \
      "https://github.com/llvm/llvm-project/releases/download/llvmorg-${LLVM_VERSION}/${tarball}"
    mv "${downloads}/${tarball}.part" "${downloads}/${tarball}"
  fi
  if [ "$(shasum -a 256 "${downloads}/${tarball}" | cut -d' ' -f1)" != "${LLVM_SHA256}" ]; then
    echo "error: ${tarball} does not match LLVM_SHA256 in tools/llvm/toolchain.env" >&2
    exit 1
  fi
  rm -rf "${work}"
  mkdir -p "${work}"
  echo "Extracting ${tarball}"
  tar -xJf "${downloads}/${tarball}" -C "${work}" \
    "llvm-project-${LLVM_VERSION}.src/llvm" "llvm-project-${LLVM_VERSION}.src/lld" \
    "llvm-project-${LLVM_VERSION}.src/cmake" "llvm-project-${LLVM_VERSION}.src/third-party" \
    "llvm-project-${LLVM_VERSION}.src/libunwind/include" "llvm-project-${LLVM_VERSION}.src/libc"
  local src="${work}/llvm-project-${LLVM_VERSION}.src"
  # As scripts/build-llvm.sh, for a compiler that runs in a browser tab: optimized for size, one
  # thread (no SharedArrayBuffer needed), and only the backend programs are compiled for. The
  # table generators run during the build, so LLVM builds them for this machine first. The
  # compiler is linked with WebAssembly exceptions (it throws; LLVM does not), which fixes how
  # setjmp/longjmp (LLD's crash recovery) must be compiled as well.
  cmake -G Ninja -S "${src}/llvm" -B "${work}/build" \
    -DCMAKE_TOOLCHAIN_FILE="${EMSCRIPTEN_CMAKE}" \
    -DCMAKE_C_FLAGS="-fwasm-exceptions" \
    -DCMAKE_CXX_FLAGS="-fwasm-exceptions" \
    -DCMAKE_BUILD_TYPE=MinSizeRel \
    -DCMAKE_INSTALL_PREFIX="${PREFIX}" \
    -DLLVM_ENABLE_PROJECTS=lld \
    -DLLVM_TARGETS_TO_BUILD="WebAssembly" \
    -DLLVM_HOST_TRIPLE=wasm32-unknown-emscripten \
    -DLLVM_DEFAULT_TARGET_TRIPLE=wasm64-unknown-emscripten \
    -DLLVM_ENABLE_THREADS=OFF \
    -DBUILD_SHARED_LIBS=OFF \
    -DLLVM_BUILD_LLVM_DYLIB=OFF \
    -DLLVM_LINK_LLVM_DYLIB=OFF \
    -DLLVM_ENABLE_ASSERTIONS=OFF \
    -DLLVM_ENABLE_RTTI=ON \
    -DLLVM_ENABLE_EH=OFF \
    -DLLVM_ENABLE_PIC=OFF \
    -DLLVM_ENABLE_ZLIB=OFF \
    -DLLVM_ENABLE_ZSTD=OFF \
    -DLLVM_ENABLE_Z3_SOLVER=OFF \
    -DLLVM_ENABLE_LIBXML2=OFF \
    -DLLVM_ENABLE_LIBEDIT=OFF \
    -DLLVM_ENABLE_LIBPFM=OFF \
    -DLLVM_ENABLE_CURL=OFF \
    -DLLVM_ENABLE_HTTPLIB=OFF \
    -DLLVM_ENABLE_FFI=OFF \
    -DLLVM_ENABLE_BINDINGS=OFF \
    -DLLVM_ENABLE_BACKTRACES=OFF \
    -DLLVM_ENABLE_CRASH_OVERRIDES=OFF \
    -DLLVM_BUILD_TOOLS=OFF \
    -DLLVM_BUILD_UTILS=OFF \
    -DLLVM_INCLUDE_TOOLS=ON \
    -DLLVM_INCLUDE_UTILS=OFF \
    -DLLVM_INCLUDE_TESTS=OFF \
    -DLLVM_INCLUDE_EXAMPLES=OFF \
    -DLLVM_INCLUDE_BENCHMARKS=OFF \
    -DLLVM_INCLUDE_DOCS=OFF \
    -DLLD_BUILD_TOOLS=OFF
  ninja -C "${work}/build" ${LESMA_LLVM_JOBS:+-j "${LESMA_LLVM_JOBS}"} install
  printf 'llvm=%s\nrevision=%s\nemscripten=%s\n' "${LLVM_VERSION}" "${LESMA_LLVM_REVISION}" \
    "${EMSCRIPTEN_VERSION}" >"${stamp}"
  rm -rf "${work}"
  echo "Installed LLVM ${LLVM_VERSION} for Emscripten in ${PREFIX}"
}

build_llvm
if [ "${1:-}" = "llvm" ]; then
  exit 0
fi

# The compiler: the same CLI, built by Emscripten (its vcpkg packages too).
BUILD="${REPO_ROOT}/build/Web"
DIST="${BUILD}/dist"
cmake -G Ninja -S "${REPO_ROOT}" -B "${BUILD}" \
  -DCMAKE_TOOLCHAIN_FILE="${REPO_ROOT}/vcpkg/scripts/buildsystems/vcpkg.cmake" \
  -DVCPKG_CHAINLOAD_TOOLCHAIN_FILE="${EMSCRIPTEN_CMAKE}" \
  -DVCPKG_TARGET_TRIPLET=wasm32-emscripten \
  -DCMAKE_BUILD_TYPE=MinSizeRel \
  -DLLVM_DIR="${PREFIX}/lib/cmake/llvm" \
  -DLLD_DIR="${PREFIX}/lib/cmake/lld" \
  -DLESMA_BUILD_CLI=ON -DLESMA_BUILD_TESTS=OFF -DLESMA_BUILD_LSP=ON -DLESMA_BUILD_BENCHMARKS=OFF \
  -DLESMA_USE_MIMALLOC=OFF -DLESMA_PREBUILD_STDLIB=OFF
cmake --build "${BUILD}" --target lesmac

# What the page serves: the compiler, the two modules that drive it and run its output, and the
# compiler's virtual disk (made by running the compiler just built, in Node).
rm -rf "${DIST}"
mkdir -p "${DIST}"
cp "${BUILD}/lesma.js" "${BUILD}/lesma.wasm" "${DIST}/"
cp "${REPO_ROOT}/tools/wasm/compiler.mjs" "${REPO_ROOT}/tools/wasm/runtime.mjs" \
  "${REPO_ROOT}/tools/wasm/playground-worker.mjs" "${REPO_ROOT}/tools/wasm/lsp-worker.mjs" \
  "${REPO_ROOT}/tools/wasm/demo.html" "${DIST}/"
node "${REPO_ROOT}/tools/wasm/build-sysroot.mjs" "${DIST}" "${WASM_RUNTIME}/wasm"
ls -l "${DIST}"

if [ "${1:-}" = "--install" ]; then
  PLAYGROUND="${REPO_ROOT}/tools/docs/public/lesma"
  rm -rf "${PLAYGROUND}"
  mkdir -p "${PLAYGROUND}"
  cp "${DIST}"/* "${PLAYGROUND}/"
  # The page loads the gzipped compiler the index names (lesma.wasm.gz).
  rm "${PLAYGROUND}/lesma.wasm"
  echo "Installed the compiler for the web in ${PLAYGROUND}"
fi
