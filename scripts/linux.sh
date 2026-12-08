#!/usr/bin/env bash
# Build and test Lesma on Linux from a Mac, with Apple's `container` (lightweight Linux VMs on
# Apple silicon, macOS 26+). One-time setup:
#
#   brew install container
#   container system start      # first start offers to install the default Linux kernel
#   scripts/linux.sh image      # build the toolchain image (tools/linux/Containerfile)
#
# Commands (CONFIG is debug, asan or release; default debug):
#   image                build or rebuild the toolchain image
#   toolchain            build the pinned static LLVM/LLD (scripts/build-llvm.sh) for Linux, once;
#                        builds then use it instead of the image's apt.llvm.org LLVM
#   build [CONFIG]       configure (first time) and build in the container
#   test  [CONFIG]       build, then run scripts/run_tests.sh against the Linux compiler;
#                        LESMA_TEST_FILTER / _COMPILE / _RELEASE / _JOBS / _TIMEOUT pass through
#   unit  [CONFIG] [..]  build, then run the gtest binary (extra args go to it)
#   run   CONFIG CMD...  build, then run a shell command in the container (from /src)
#   shell [CONFIG]       interactive shell: repository at /src, build tree at /build/CONFIG
#   clean [CONFIG]       delete that build tree (all of them without CONFIG)
#
# The repository is mounted at /src, so a run always sees the working tree as it is. Build trees
# and a Linux checkout of vcpkg (the submodule's binary is a macOS one) live in the volumes
# lesma-linux-build and lesma-linux-vcpkg, so later runs are incremental.
#
# Environment: LESMA_LINUX_CPUS (default: all cores), LESMA_LINUX_MEMORY (default: half the
# Mac's RAM, at most 32G), LESMA_LINUX_JOBS (default: one per 1.5G of VM memory),
# LESMA_LINUX_LLVM (LLVM major version for `image`, default 23).
set -euo pipefail

REPO="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
LLVM_VERSION="${LESMA_LINUX_LLVM:-23}"
IMAGE="lesma-linux:llvm${LLVM_VERSION}"
BUILD_VOLUME="lesma-linux-build"
VCPKG_VOLUME="lesma-linux-vcpkg"
TOOLCHAIN_VOLUME="lesma-linux-toolchain"
CPUS="${LESMA_LINUX_CPUS:-$(sysctl -n hw.ncpu 2>/dev/null || echo 4)}"
# Half the Mac's RAM (at most 32G): a Debug compile of the larger Codegen files takes ~0.7G per job,
# and the VM has no swap, so an 8G VM running a job per core thrashed.
HOST_GB=$(($(sysctl -n hw.memsize 2>/dev/null || echo 17179869184) / 1073741824))
MEM_GB=$((HOST_GB / 2 > 32 ? 32 : HOST_GB / 2))
MEMORY="${LESMA_LINUX_MEMORY:-${MEM_GB}G}"
# One build job per ~1.5G of VM memory, at most one per CPU.
JOBS=$((MEM_GB * 2 / 3))
JOBS=$((JOBS < 1 ? 1 : (JOBS > CPUS ? CPUS : JOBS)))
JOBS="${LESMA_LINUX_JOBS:-$JOBS}"

die() {
  echo "linux.sh: $*" >&2
  exit 1
}

require_container() {
  command -v container >/dev/null 2>&1 ||
    die "Apple's container CLI is not installed: brew install container && container system start"
  container system status >/dev/null 2>&1 ||
    die "the container system service is not running: container system start"
}

ensure_volume() {
  container volume inspect "$1" >/dev/null 2>&1 || container volume create "$1" >/dev/null
}

ensure_image() {
  container image inspect "$IMAGE" >/dev/null 2>&1 ||
    die "image $IMAGE not found: run scripts/linux.sh image"
}

config_flags() {
  case "$1" in
  debug) echo "-DCMAKE_BUILD_TYPE=Debug" ;;
  asan) echo "-DCMAKE_BUILD_TYPE=Debug -DLESMA_SANITIZE_ADDRESS=ON" ;;
  release) echo "-DCMAKE_BUILD_TYPE=Release" ;;
  *) die "unknown config '$1' (debug, asan or release)" ;;
  esac
}

# Runs a bash snippet in the container after making sure vcpkg and the build tree for CONFIG are
# set up and TARGETS are built. Usage: in_container CONFIG "TARGETS" "SNIPPET" [-it]
in_container() {
  local config="$1" targets="$2" snippet="$3" tty="${4:-}"
  local flags
  flags="$(config_flags "$config")"
  require_container
  ensure_image
  ensure_volume "$BUILD_VOLUME"
  ensure_volume "$VCPKG_VOLUME"
  ensure_volume "$TOOLCHAIN_VOLUME"
  local tty_args=()
  if [[ -n "$tty" ]]; then
    tty_args=(--interactive --tty)
  elif [[ -t 1 ]]; then
    tty_args=(--tty)
  fi
  local env_args=()
  local var
  for var in LESMA_TEST_FILTER LESMA_TEST_COMPILE LESMA_TEST_RELEASE LESMA_TEST_JOBS \
    LESMA_TEST_TIMEOUT LESMA_TEST_AOT_TIMEOUT ASAN_OPTIONS; do
    if [[ -n "${!var:-}" ]]; then
      env_args+=(--env "$var=${!var}")
    fi
  done
  # The vcpkg submodule's commit and git directory are resolved here: in a git worktree the
  # submodule's `.git` points outside the checkout, where the container cannot follow it.
  local vcpkg_commit vcpkg_git
  vcpkg_commit="$(git -C "$REPO/vcpkg" rev-parse HEAD)"
  vcpkg_git="$(git -C "$REPO/vcpkg" rev-parse --absolute-git-dir)"
  container run --rm ${tty_args[@]+"${tty_args[@]}"} --cpus "$CPUS" --memory "$MEMORY" \
    --volume "$REPO:/src" --volume "$BUILD_VOLUME:/build" --volume "$VCPKG_VOLUME:/opt/vcpkg" \
    --volume "$vcpkg_git:/vcpkg-git" --env "VCPKG_COMMIT=$vcpkg_commit" \
    --volume "$TOOLCHAIN_VOLUME:/toolchain" --env "LESMA_TOOLCHAIN_DIR=/toolchain" \
    --env "LESMA_CACHE_DIR=/build/.object-cache" --env "CONFIG=$config" \
    --env "CMAKE_FLAGS=$flags" --env "TARGETS=$targets" --env "CMAKE_BUILD_PARALLEL_LEVEL=$JOBS" ${env_args[@]+"${env_args[@]}"} \
    --workdir /src "$IMAGE" bash -c '
set -euo pipefail
# A Linux vcpkg at the submodule'"'"'s commit, with its binary cache, in the vcpkg volume.
VCPKG=/opt/vcpkg/vcpkg
if [[ ! -d "$VCPKG/.git" ]]; then
  git clone --quiet --no-checkout /vcpkg-git "$VCPKG"
fi
if [[ "$(git -C "$VCPKG" rev-parse HEAD)" != "$VCPKG_COMMIT" ]]; then
  git -C "$VCPKG" fetch --quiet /vcpkg-git HEAD
  git -C "$VCPKG" checkout --quiet "$VCPKG_COMMIT"
  rm -f "$VCPKG/vcpkg"
fi
[[ -x "$VCPKG/vcpkg" ]] || "$VCPKG/bootstrap-vcpkg.sh" -disableMetrics
export VCPKG_DEFAULT_BINARY_CACHE=/opt/vcpkg/binary-cache
mkdir -p "$VCPKG_DEFAULT_BINARY_CACHE"
B="/build/$CONFIG"
# The pinned LLVM, once built (scripts/linux.sh toolchain), wins over the image'"'"'s apt LLVM.
if [[ -f "$(/src/scripts/build-llvm.sh --prefix)/lesma-toolchain.stamp" ]]; then
  unset LLVM_DIR LLD_DIR
  if [[ -f "$B/CMakeCache.txt" ]] && ! grep -q "^LLVM_DIR:PATH=/toolchain/" "$B/CMakeCache.txt"; then
    rm -f "$B/CMakeCache.txt"
  fi
fi
if [[ ! -f "$B/CMakeCache.txt" ]]; then
  # shellcheck disable=SC2086
  cmake -S /src -B "$B" -G Ninja \
    -DCMAKE_TOOLCHAIN_FILE="$VCPKG/scripts/buildsystems/vcpkg.cmake" \
    -DLESMA_BUILD_CLI=ON -DLESMA_BUILD_LSP=ON -DLESMA_BUILD_TESTS=ON \
    -DLESMA_BUILD_BENCHMARKS=OFF $CMAKE_FLAGS
fi
if [[ -n "$TARGETS" ]]; then
  # shellcheck disable=SC2086
  cmake --build "$B" --target $TARGETS
fi
'"$snippet"
}

cmd="${1:-}"
shift || true
case "$cmd" in
image)
  require_container
  # Certificates an administrator added to the System keychain (TLS-inspecting proxies): without
  # them, HTTPS from the container (apt.llvm.org, vcpkg downloads) fails certificate checks.
  security find-certificate -a -p /Library/Keychains/System.keychain \
    >"$REPO/tools/linux/host-ca.pem" 2>/dev/null || : >"$REPO/tools/linux/host-ca.pem"
  container build --tag "$IMAGE" --build-arg "LLVM_VERSION=$LLVM_VERSION" \
    --file "$REPO/tools/linux/Containerfile" "$REPO/tools/linux"
  ;;
toolchain)
  in_container debug "" "LESMA_LLVM_JOBS=$JOBS ./scripts/build-llvm.sh"
  ;;
build)
  in_container "${1:-debug}" "lesmac tests" ""
  ;;
test)
  config="${1:-debug}"
  extra=""
  if [[ "$config" == "asan" ]]; then
    extra="export ASAN_OPTIONS=\"\${ASAN_OPTIONS:-detect_container_overflow=0}\";"
  fi
  in_container "$config" "lesmac" "$extra ./scripts/run_tests.sh \"/build/$config/lesma\""
  ;;
unit)
  config="${1:-debug}"
  shift || true
  args=""
  for a in "$@"; do args+=" $(printf '%q' "$a")"; done
  in_container "$config" "tests" "\"/build/$config/tests\"$args"
  ;;
run)
  config="${1:-debug}"
  shift || true
  in_container "$config" "lesmac" "$*"
  ;;
shell)
  config="${1:-debug}"
  in_container "$config" "" 'echo "Lesma Linux shell: repo at /src, build tree at /build/$CONFIG"; exec bash' -it
  ;;
clean)
  require_container
  if [[ -n "${1:-}" ]]; then
    config_flags "$1" >/dev/null
    ensure_volume "$BUILD_VOLUME"
    container run --rm --volume "$BUILD_VOLUME:/build" "$IMAGE" rm -rf "/build/$1"
  else
    container volume rm "$BUILD_VOLUME" >/dev/null 2>&1 || true
  fi
  ;;
*)
  sed -n '2,25p' "${BASH_SOURCE[0]}" | sed 's/^# \{0,1\}//'
  [[ -z "$cmd" || "$cmd" == "help" || "$cmd" == "-h" || "$cmd" == "--help" ]] || exit 1
  ;;
esac
