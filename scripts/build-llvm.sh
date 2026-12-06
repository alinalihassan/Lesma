#!/usr/bin/env bash
# Build the LLVM and LLD that Lesma links statically, as Rust, Swift and Zig build their own:
# a pinned source release (tools/llvm/toolchain.env), static libraries only, the AArch64, X86 and
# WebAssembly targets, and no optional host libraries (zlib, zstd, z3, libxml2, libedit, ...), so the compiler
# depends on nothing beyond the C/C++ runtime of the system.
#
#   scripts/build-llvm.sh            # build and install (skipped when already installed)
#   scripts/build-llvm.sh --prefix   # print the install prefix and exit
#
# The prefix is $LESMA_TOOLCHAIN_DIR (default ~/.lesma/toolchain) /
# llvm-<version>-r<revision>-<os>-<arch>: shared by every checkout and worktree, and found by
# CMakeLists.txt without configuration. LESMA_LLVM_JOBS sets the build parallelism.
set -euo pipefail

REPO_ROOT=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." &>/dev/null && pwd)
# shellcheck source=../tools/llvm/toolchain.env
source "${REPO_ROOT}/tools/llvm/toolchain.env"

TOOLCHAIN_DIR="${LESMA_TOOLCHAIN_DIR:-${HOME}/.lesma/toolchain}"
PREFIX="${TOOLCHAIN_DIR}/llvm-${LLVM_VERSION}-r${LESMA_LLVM_REVISION}-$(uname -s)-$(uname -m)"
if [ "${1:-}" = "--prefix" ]; then
  echo "${PREFIX}"
  exit 0
fi
STAMP="${PREFIX}/lesma-toolchain.stamp"
# Linux executables link compiler-rt's builtins (what libgcc provides for GCC: 128-bit integer
# and float helpers, ...) instead of the host's libgcc.
BUILTINS_STAMP="${PREFIX}/lesma-builtins.stamp"
need_builtins=0
if [ "$(uname -s)" = "Linux" ] && [ ! -f "${BUILTINS_STAMP}" ]; then
  need_builtins=1
fi
if [ -f "${STAMP}" ] && [ "${need_builtins}" -eq 0 ]; then
  echo "LLVM ${LLVM_VERSION} (revision ${LESMA_LLVM_REVISION}) is installed in ${PREFIX}"
  exit 0
fi

TARBALL="llvm-project-${LLVM_VERSION}.src.tar.xz"
URL="https://github.com/llvm/llvm-project/releases/download/llvmorg-${LLVM_VERSION}/${TARBALL}"
DOWNLOADS="${TOOLCHAIN_DIR}/downloads"
WORK="${TOOLCHAIN_DIR}/work/llvm-${LLVM_VERSION}-r${LESMA_LLVM_REVISION}"
mkdir -p "${DOWNLOADS}"

sha256() {
  if command -v sha256sum >/dev/null; then sha256sum "$1" | cut -d' ' -f1; else shasum -a 256 "$1" | cut -d' ' -f1; fi
}
if [ ! -f "${DOWNLOADS}/${TARBALL}" ] || [ "$(sha256 "${DOWNLOADS}/${TARBALL}")" != "${LLVM_SHA256}" ]; then
  echo "Downloading ${URL}"
  curl -fL --retry 3 -o "${DOWNLOADS}/${TARBALL}.part" "${URL}"
  mv "${DOWNLOADS}/${TARBALL}.part" "${DOWNLOADS}/${TARBALL}"
fi
if [ "$(sha256 "${DOWNLOADS}/${TARBALL}")" != "${LLVM_SHA256}" ]; then
  echo "error: ${TARBALL} does not match LLVM_SHA256 in tools/llvm/toolchain.env" >&2
  exit 1
fi

rm -rf "${WORK}"
mkdir -p "${WORK}"
echo "Extracting ${TARBALL}"
# Only what the build needs: llvm, lld and the shared cmake/third-party directories.
tar -xJf "${DOWNLOADS}/${TARBALL}" -C "${WORK}" \
  "llvm-project-${LLVM_VERSION}.src/llvm" "llvm-project-${LLVM_VERSION}.src/lld" \
  "llvm-project-${LLVM_VERSION}.src/cmake" "llvm-project-${LLVM_VERSION}.src/third-party" \
  "llvm-project-${LLVM_VERSION}.src/libunwind/include" "llvm-project-${LLVM_VERSION}.src/libc" \
  "llvm-project-${LLVM_VERSION}.src/compiler-rt"
SRC="${WORK}/llvm-project-${LLVM_VERSION}.src"

if [ "${need_builtins}" -eq 1 ]; then
  echo "Building compiler-rt builtins"
  cmake -G Ninja -S "${SRC}/compiler-rt/lib/builtins" -B "${WORK}/builtins" \
    -DCMAKE_BUILD_TYPE=Release \
    -DCMAKE_INSTALL_PREFIX="${PREFIX}" \
    -DCOMPILER_RT_BUILD_BUILTINS=ON \
    -DCOMPILER_RT_DEFAULT_TARGET_ONLY=ON \
    -DCMAKE_C_COMPILER_TARGET="$("${CC:-cc}" -dumpmachine)" \
    -DCMAKE_ASM_COMPILER_TARGET="$("${CC:-cc}" -dumpmachine)" \
    -DCOMPILER_RT_BAREMETAL_BUILD=OFF \
    -DCOMPILER_RT_INSTALL_LIBRARY_DIR="${PREFIX}/lib/lesma-runtime" \
    -DLLVM_CMAKE_DIR="${SRC}/llvm/cmake/modules"
  ninja -C "${WORK}/builtins" ${LESMA_LLVM_JOBS:+-j "${LESMA_LLVM_JOBS}"} install
  mkdir -p "${PREFIX}"
  printf 'llvm=%s\n' "${LLVM_VERSION}" >"${BUILTINS_STAMP}"
fi
if [ -f "${STAMP}" ]; then
  rm -rf "${WORK}"
  echo "LLVM ${LLVM_VERSION} (revision ${LESMA_LLVM_REVISION}) is installed in ${PREFIX}"
  exit 0
fi

extra=()
if [ "$(uname -s)" = "Darwin" ]; then
  extra+=("-DCMAKE_OSX_DEPLOYMENT_TARGET=${LESMA_MACOS_DEPLOYMENT_TARGET}")
fi

cmake -G Ninja -S "${SRC}/llvm" -B "${WORK}/build" \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX="${PREFIX}" \
  -DLLVM_ENABLE_PROJECTS=lld \
  -DLLVM_TARGETS_TO_BUILD="AArch64;X86;WebAssembly" \
  -DBUILD_SHARED_LIBS=OFF \
  -DLLVM_BUILD_LLVM_DYLIB=OFF \
  -DLLVM_LINK_LLVM_DYLIB=OFF \
  -DLLVM_ENABLE_ASSERTIONS=OFF \
  -DLLVM_ENABLE_RTTI=ON \
  -DLLVM_ENABLE_EH=OFF \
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
  -DLLVM_BUILD_TOOLS=OFF \
  -DLLVM_BUILD_UTILS=OFF \
  -DLLVM_INCLUDE_TOOLS=ON \
  -DLLVM_INCLUDE_TESTS=OFF \
  -DLLVM_INCLUDE_EXAMPLES=OFF \
  -DLLVM_INCLUDE_BENCHMARKS=OFF \
  -DLLVM_INCLUDE_DOCS=OFF \
  -DLLD_BUILD_TOOLS=OFF \
  "${extra[@]}"

ninja -C "${WORK}/build" ${LESMA_LLVM_JOBS:+-j "${LESMA_LLVM_JOBS}"} install
printf 'llvm=%s\nrevision=%s\n' "${LLVM_VERSION}" "${LESMA_LLVM_REVISION}" >"${STAMP}"
rm -rf "${WORK}"
echo "Installed LLVM ${LLVM_VERSION} (revision ${LESMA_LLVM_REVISION}) in ${PREFIX}"
