#!/usr/bin/env bash
# The C runtime of Lesma's WebAssembly programs: Emscripten's libc, allocator and compiler-rt
# builtins for 64-bit WebAssembly, in the "standalone" flavour whose only link to the host is WASI. `lesma
# compile --target wasm` links them with its own LLD (linkWasmExecutable in Backend/Linker.cpp), so no
# Emscripten is needed to use the compiler, only to build these once.
#
#   scripts/build-wasm-runtime.sh            # install emsdk if needed, build and install
#   scripts/build-wasm-runtime.sh --prefix   # print the install prefix and exit
#   scripts/build-wasm-runtime.sh --emsdk    # print the emsdk directory and exit
#
# The prefix is $LESMA_TOOLCHAIN_DIR (default ~/.lesma/toolchain) /
# wasm-runtime-<emscripten version>-r<revision>, found by CMakeLists.txt without configuration.
# The Emscripten SDK goes to $LESMA_TOOLCHAIN_DIR/emsdk (scripts/build-web.sh uses it too).
set -euo pipefail

REPO_ROOT=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/.." &>/dev/null && pwd)
# shellcheck source=../tools/llvm/toolchain.env
source "${REPO_ROOT}/tools/llvm/toolchain.env"

TOOLCHAIN_DIR="${LESMA_TOOLCHAIN_DIR:-${HOME}/.lesma/toolchain}"
PREFIX="${TOOLCHAIN_DIR}/wasm-runtime-${EMSCRIPTEN_VERSION}-r${LESMA_WASM_RUNTIME_REVISION}"
EMSDK="${TOOLCHAIN_DIR}/emsdk"
case "${1:-}" in
  --prefix) echo "${PREFIX}"; exit 0 ;;
  --emsdk) echo "${EMSDK}"; exit 0 ;;
esac

if [ ! -x "${EMSDK}/emsdk" ]; then
  git clone --depth 1 https://github.com/emscripten-core/emsdk.git "${EMSDK}"
fi
if [ ! -f "${EMSDK}/upstream/emscripten/emscripten-version.txt" ] ||
  ! grep -q "\"${EMSCRIPTEN_VERSION}\"" "${EMSDK}/upstream/emscripten/emscripten-version.txt"; then
  (cd "${EMSDK}" && git pull -q --ff-only || true)
  "${EMSDK}/emsdk" install "${EMSCRIPTEN_VERSION}"
  "${EMSDK}/emsdk" activate "${EMSCRIPTEN_VERSION}"
fi
if [ -f "${PREFIX}/wasm/host-imports.txt" ]; then
  echo "The WebAssembly runtime (Emscripten ${EMSCRIPTEN_VERSION}) is installed in ${PREFIX}"
  exit 0
fi

# shellcheck disable=SC1091
source "${EMSDK}/emsdk_env.sh" >/dev/null 2>&1
# Emscripten builds a system library the first time a link needs it: link one program the way
# Lesma's are linked (optimized libraries, standalone, 64-bit memory).
WORK=$(mktemp -d)
trap 'rm -rf "${WORK}"' EXIT
printf '#include <stdio.h>\nint main(void) { puts("ok"); return 0; }\n' >"${WORK}/probe.c"
emcc -O2 -sSTANDALONE_WASM -sALLOW_MEMORY_GROWTH "${WORK}/probe.c" -o "${WORK}/probe.wasm"

SYSROOT_LIB="$(em-config CACHE)/sysroot/lib/wasm32-emscripten"
rm -rf "${PREFIX}"
mkdir -p "${PREFIX}/wasm"
for lib in crt1.o libstandalonewasm-nocatch-memgrow.a libstubs.a libc.a libdlmalloc.a libclang_rt.builtins.a; do
  cp "${SYSROOT_LIB}/${lib}" "${PREFIX}/wasm/${lib}"
done
# Lesma's own part of the runtime: what the host gives a program, such as files, commands and HTTP
# (tools/wasm/syscalls.c), and what compiled code calls of the native runtime (tools/wasm/kernels.c).
emcc -O2 -c "${REPO_ROOT}/tools/wasm/syscalls.c" -o "${PREFIX}/wasm/lesma-syscalls.o"
emcc -O2 -c "${REPO_ROOT}/tools/wasm/kernels.c" -o "${PREFIX}/wasm/lesma-kernels.o"
# What the C library asks of the host besides WASI: told when the memory has grown (the linker
# is given this list of symbols that may stay undefined, as imports).
printf 'emscripten_notify_memory_growth\n' >"${PREFIX}/wasm/host-imports.txt"
cp "${EMSDK}/upstream/emscripten/LICENSE" "${PREFIX}/wasm/LICENSE.emscripten"
echo "Installed the WebAssembly runtime (Emscripten ${EMSCRIPTEN_VERSION}) in ${PREFIX}"
