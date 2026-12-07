#!/bin/bash

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" &>/dev/null && pwd)
REPO_ROOT=$(cd -- "${SCRIPT_DIR}/.." &>/dev/null && pwd)

# Print a filesystem path relative to REPO_ROOT (falls back to the original path if outside).
repo_relative_path() {
  local p="$1"
  local dir base ap
  dir=$(dirname -- "$p")
  base=$(basename -- "$p")
  ap=$(cd "$dir" 2>/dev/null && printf '%s/%s' "$(pwd)" "$base" || printf '%s' "$p")
  case "$ap" in
  "${REPO_ROOT}/"*) printf '%s\n' "${ap#"${REPO_ROOT}/"}" ;;
  "${REPO_ROOT}") printf '%s\n' "." ;;
  *) printf '%s\n' "$p" ;;
  esac
}

# int_setting VALUE DEFAULT: VALUE as a decimal number, or DEFAULT if it is not one.
int_setting() {
  case "$1" in
  '' | *[!0-9]*) printf '%s' "$2" ;;
  *) printf '%s' "$((10#$1))" ;;
  esac
}

# Parallelism: default to CPU count, override with LESMA_TEST_JOBS (e.g. 1 for serial).
NUM_JOBS=$(int_setting "${LESMA_TEST_JOBS:-$(getconf _NPROCESSORS_ONLN 2>/dev/null || echo 4)}" 4)
if [ "${NUM_JOBS}" -lt 1 ]; then
  NUM_JOBS=1
fi

fail_count=0
success_count=0
failed_tests=()

# Wall-clock limit per compiler invocation (seconds). Use 0 to disable. Override with LESMA_TEST_TIMEOUT.
LESMA_TEST_TIMEOUT=$(int_setting "${LESMA_TEST_TIMEOUT:-}" 2)
# Success tests hide JIT program stdout by default. Set LESMA_TEST_VERBOSE=1 to print it.
LESMA_TEST_VERBOSE=$(int_setting "${LESMA_TEST_VERBOSE:-}" 0)
# LESMA_TEST_COMPILE=1 also builds each success test with `lesma compile` and runs the executable
# (expects exit 0). Off by default for fast local iteration (~4x slower); ctest and CI turn it on.
LESMA_TEST_COMPILE=$(int_setting "${LESMA_TEST_COMPILE:-}" 0)
# LESMA_TEST_FILTER=<substring> runs only tests whose file name contains it (e.g. "closure").
# Timeout for running each compiled executable. macOS assesses every freshly linked binary on its
# first launch, which takes seconds when many start at once, so this is much larger than
# LESMA_TEST_TIMEOUT. The AOT stage checks correctness, not speed.
LESMA_TEST_AOT_TIMEOUT=$(int_setting "${LESMA_TEST_AOT_TIMEOUT:-}" 20)
# --arc-debug compiles the stdlib from source instead of using its shipped objects, so a run
# under LESMA_TEST_ARC=1 gets its own limit.
LESMA_TEST_ARC_TIMEOUT=$(int_setting "${LESMA_TEST_ARC_TIMEOUT:-}" 10)
LESMA_TEST_FILTER="${LESMA_TEST_FILTER:-}"
# LESMA_TEST_RELEASE=1 runs (and, with LESMA_TEST_COMPILE=1, compiles) every test with --release
# instead of the default debug build.
[ "${LESMA_TEST_RELEASE:-0}" = 1 ] || LESMA_TEST_RELEASE=0

# LESMA_TEST_WASM=1 tests the WebAssembly target instead of the host: every test is built with
# `lesma compile --target wasm` and the module run in Node (tools/wasm/run.mjs; Node 24+ for
# 64-bit memories). Tests named in tests/lesma/wasm-skip.txt need what a WebAssembly module does
# not have (threads, a file system) and are skipped.
[ "${LESMA_TEST_WASM:-0}" = 1 ] || LESMA_TEST_WASM=0
LESMA_TEST_WASM_SKIP=" $(sed -e 's/#.*//' "${REPO_ROOT}/tests/lesma/wasm-skip.txt" 2>/dev/null | tr '\n' ' ') "

# LESMA_TEST_ARC=1 runs each success test with `--arc-debug` and fails it unless every reference-
# counted object was freed by exit ("[arc] live objects: 0"). A program that ends with exit(...)
# prints no count and is not checked, nor one that ends while a task still runs ("not counted").
# Tests named in tests/lesma/arc-leak-skip.txt (known leaks) run as usual, without the check.
[ "${LESMA_TEST_ARC:-0}" = 1 ] || LESMA_TEST_ARC=0
LESMA_TEST_ARC_SKIP=" $(sed -e 's/#.*//' "${REPO_ROOT}/tests/lesma/arc-leak-skip.txt" 2>/dev/null | tr '\n' ' ') "

# Watchdog timeout must not reuse a process exit code. The old LESMA_TEST_TIMEOUT_EXIT=124 matched
# GNU timeout but collided with forwarded codes: Driver returns LesmaError::getExitCode() (uint8_t,
# LesmaError.h) from Driver.cpp; src/cli/main.cpp forwards that to std::_Exit. Any 0–255 can be a
# real JIT/compiler exit. Timeouts are indicated only by LESMA_WATCHDOG_TIMED_OUT=1 (see
# run_with_watchdog).

# exec_quietly QUIET CMD [ARGS...]: replace this (sub)shell with CMD.
# QUIET: "out" = drop stdout; "all" = drop stdout+stderr; "file:PATH" = stdout to PATH;
# anything else = keep both.
exec_quietly() {
  local quiet="$1"
  shift
  case "${quiet}" in
  all) exec "$@" >/dev/null 2>&1 ;;
  out) exec "$@" >/dev/null ;;
  file:*) exec "$@" >"${quiet#file:}" ;;
  *) exec "$@" ;;
  esac
}

# run_with_watchdog QUIET CMD [ARGS...]: run CMD under the LESMA_TEST_TIMEOUT watchdog.
#
# CMD runs in a process group of its own (job control, `set -m`), and the watchdog signals the
# whole group: a test program may fork (a server in a child process), and killing only the
# compiler would leave that child running, holding the suite's stdout and stderr open, so anything
# reading them through a pipe (ctest, `| tee`) would wait forever. Whatever is left in the group
# once CMD exits (a child a failed test never stopped) is killed too. The watchdogs are process
# groups as well, so stopping one stops its `sleep`, and they write nowhere.
run_with_watchdog() {
  local cpid kpid hard_pid ret timeout_flag

  LESMA_WATCHDOG_TIMED_OUT=0

  timeout_flag=$(mktemp "${TMPDIR:-/tmp}/lesma-test-timeout.XXXXXX") || return 1

  set -m
  # The subshell execs CMD, so $! is CMD itself and the leader of its process group. Job control
  # does not give background jobs /dev/null as stdin, so do it here (a test must never wait for
  # input, or be stopped for reading from the terminal).
  exec_quietly "$@" </dev/null &
  cpid=$!

  kpid=
  hard_pid=
  if [ "${LESMA_TEST_TIMEOUT}" -gt 0 ]; then
    # Watchdog: after LESMA_TEST_TIMEOUT, SIGTERM then SIGKILL after ~1s if still alive.
    (
      sleep "${LESMA_TEST_TIMEOUT}"
      if kill -0 "${cpid}" 2>/dev/null; then
        printf '1' >"${timeout_flag}"
        kill -TERM -- "-${cpid}" 2>/dev/null || true
        i=0
        while [ "${i}" -lt 10 ] && kill -0 "${cpid}" 2>/dev/null; do
          sleep 0.1
          i=$((i + 1))
        done
        kill -KILL -- "-${cpid}" 2>/dev/null || true
      fi
    ) </dev/null >/dev/null 2>&1 &
    kpid=$!

    # Hard ceiling so wait on cpid cannot block without bound if signal delivery misbehaves.
    (
      sleep $((LESMA_TEST_TIMEOUT + 5))
      if kill -0 "${cpid}" 2>/dev/null; then
        printf '1' >"${timeout_flag}"
        kill -KILL -- "-${cpid}" 2>/dev/null || true
      fi
    ) </dev/null >/dev/null 2>&1 &
    hard_pid=$!
  fi
  set +m

  # 2>/dev/null: bash would report a job killed by a signal ("Terminated: 15") on stderr.
  wait "${cpid}" 2>/dev/null
  ret=$?

  # Anything CMD started and left behind.
  kill -KILL -- "-${cpid}" 2>/dev/null || true
  local watchdog
  for watchdog in ${kpid} ${hard_pid}; do
    kill -KILL -- "-${watchdog}" 2>/dev/null || true
    wait "${watchdog}" 2>/dev/null || true
  done

  if [ -s "${timeout_flag}" ]; then
    LESMA_WATCHDOG_TIMED_OUT=1
  fi
  rm -f "${timeout_flag}"

  return "${ret}"
}

# test_compiler FILE MODE COMPILER [QUIET] [EXTRA_ARGS...]: `lesma MODE --no-warnings EXTRA FILE`.
test_compiler() {
  local file="$1"
  local mode="$2"
  local compiler_path="$3"
  local quiet="${4:-}"
  shift $(($# < 4 ? $# : 4))
  if [ "${LESMA_TEST_RELEASE}" -eq 1 ]; then
    set -- --release "$@"
  fi
  run_with_watchdog "${quiet}" "${compiler_path}" "${mode}" --no-warnings "$@" "${file}"
}

# Writes one status line to result_file only.
# quiet modes: "out" = drop subprocess stdout (JIT program output); "all" = drop stdout+stderr.
# Lines: pass NAME EXPECT_FAIL | fail-run NAME EXPECT GOT | fail-expect NAME
#        | fail-compile NAME GOT | fail-binary NAME GOT | fail-timeout NAME | fail-leak NAME LIVE
run_single_test() {
  local file="$1"
  local expected_to_fail="$2"
  local compiler_path="$3"
  local result_file="$4"
  local name bin ret quiet=out result arc_out live

  name=$(basename -s .les "${file}")
  result="pass ${name} ${expected_to_fail}"

  if [ "${expected_to_fail}" -eq 1 ]; then
    quiet=all
  elif [ "${LESMA_TEST_VERBOSE}" -eq 1 ]; then
    quiet=
  fi
  if [ "${LESMA_TEST_WASM}" -eq 1 ]; then
    # The module stands in for the JIT run: a test expected to fail may fail in either step.
    bin="${AOT_DIR}/${name}.wasm"
    test_compiler "${file}" "compile" "${compiler_path}" "${quiet}" --target wasm -o "${bin}"
    ret=$?
    if [ "${LESMA_WATCHDOG_TIMED_OUT}" -eq 0 ] && [ "${ret}" -eq 0 ]; then
      LESMA_TEST_TIMEOUT="${LESMA_TEST_AOT_TIMEOUT}" run_with_watchdog "${quiet}" \
        node "${REPO_ROOT}/tools/wasm/run.mjs" "${bin}"
      ret=$?
    elif [ "${expected_to_fail}" -eq 0 ] && [ "${LESMA_WATCHDOG_TIMED_OUT}" -eq 0 ]; then
      result="fail-compile ${name} ${ret}"
    fi
    rm -f "${bin}"
    if [ "${LESMA_WATCHDOG_TIMED_OUT}" -eq 1 ]; then
      result="fail-timeout ${name}"
    elif [ "${expected_to_fail}" -eq 1 ]; then
      [ "${ret}" -ne 0 ] || result="fail-expect ${name}"
    elif [ "${ret}" -ne 0 ] && [ "${result#fail-compile}" = "${result}" ]; then
      result="fail-binary ${name} ${ret}"
    fi
    write_result "${result}" "${result_file}"
    return
  fi
  if [ "${LESMA_TEST_ARC}" -eq 1 ] && [ "${expected_to_fail}" -eq 0 ] &&
    [ "${LESMA_TEST_ARC_SKIP#* "${name}" }" = "${LESMA_TEST_ARC_SKIP}" ]; then
    # The live-object count is the last line the program prints (stdout).
    arc_out="${AOT_DIR}/${name}.arc.out"
    LESMA_TEST_TIMEOUT="${LESMA_TEST_ARC_TIMEOUT}" test_compiler "${file}" "run" \
      "${compiler_path}" "file:${arc_out}" --arc-debug
    ret=$?
    live=$(sed -n 's/^\[arc\] live objects: \([-0-9]*\).*/\1/p' "${arc_out}" | tail -n 1)
    [ "${LESMA_TEST_VERBOSE}" -eq 1 ] && cat "${arc_out}"
    rm -f "${arc_out}"
  else
    test_compiler "${file}" "run" "${compiler_path}" "${quiet}"
    ret=$?
  fi

  if [ "${LESMA_WATCHDOG_TIMED_OUT}" -eq 1 ]; then
    result="fail-timeout ${name}"
  elif [ "${expected_to_fail}" -eq 1 ]; then
    [ "${ret}" -ne 0 ] || result="fail-expect ${name}"
  elif [ "${ret}" -ne 0 ]; then
    result="fail-run ${name} 0 ${ret}"
  elif [ -n "${live}" ] && [ "${live}" != 0 ]; then
    result="fail-leak ${name} ${live}"
  elif [ "${LESMA_TEST_COMPILE}" -eq 1 ]; then
    # Ahead-of-time path: object emission, linking, and imported module initializers.
    bin="${AOT_DIR}/${name}"
    test_compiler "${file}" "compile" "${compiler_path}" all -o "${bin}"
    ret=$?
    if [ "${LESMA_WATCHDOG_TIMED_OUT}" -eq 0 ] && [ "${ret}" -eq 0 ]; then
      # Temporary assignment: bash applies it only while the function runs.
      LESMA_TEST_TIMEOUT="${LESMA_TEST_AOT_TIMEOUT}" run_with_watchdog out "${bin}"
      ret=$?
      [ "${ret}" -eq 0 ] || result="fail-binary ${name} ${ret}"
    else
      result="fail-compile ${name} ${ret}"
    fi
    [ "${LESMA_WATCHDOG_TIMED_OUT}" -eq 0 ] || result="fail-timeout ${name}"
    rm -f "${bin}"
  fi
  write_result "${result}" "${result_file}"
}

# write_result LINE FILE: the suite's collector polls for FILE and reads it as soon as it exists, so
# it must appear whole: written beside it, then renamed into place (a rename is atomic).
write_result() {
  printf '%s\n' "$1" >"$2.partial"
  mv -f "$2.partial" "$2"
}

result_path_for_file() {
  local file="$1"
  local base
  base=$(printf '%s' "${file}" | tr '/' '_')
  printf '%s' "${base}.result"
}

# process_result_line LINE FILE: count and print one result; failures are kept for the summary.
process_result_line() {
  local line="$1"
  local file="$2"
  local detail summary
  # shellcheck disable=SC2086
  set -- ${line}
  printf 'Testing %s\n' "$2"
  case "$1" in
  pass)
    success_count=$((success_count + 1))
    if [ "$3" -eq 1 ]; then
      printf '  %s\n' "Fail succeeded"
    elif [ "${LESMA_TEST_COMPILE}" -eq 1 ] || [ "${LESMA_TEST_WASM}" -eq 1 ]; then
      printf '  %s\n' "Run and compile succeeded"
    else
      printf '  %s\n' "Run succeeded"
    fi
    return
    ;;
  fail-compile)
    detail="Compile failed with exit code $3"
    summary="compile failed (exit $3)"
    ;;
  fail-binary)
    detail="Compiled executable failed, expected 0, got $3"
    summary="compiled executable failed (expected 0, got $3)"
    ;;
  fail-run)
    detail="Run failed, expected $3, got $4"
    summary="run failed (expected $3, got $4)"
    ;;
  fail-expect)
    detail="Run succeeded but was expected to fail"
    summary="expected failure but run succeeded"
    ;;
  fail-leak)
    detail="Run succeeded but $3 objects were still alive at exit (--arc-debug)"
    summary="leaked $3 objects (LESMA_TEST_ARC; tests/lesma/arc-leak-skip.txt lists known leaks)"
    ;;
  fail-timeout)
    detail="Timed out after ${LESMA_TEST_TIMEOUT}s (LESMA_TEST_TIMEOUT)"
    summary="timed out after ${LESMA_TEST_TIMEOUT}s"
    ;;
  *)
    printf 'Internal error: bad result line: %s\n' "${line}" >&2
    exit 1
    ;;
  esac
  fail_count=$((fail_count + 1))
  printf '  %s\n' "${detail}"
  failed_tests+=("$(repo_relative_path "${file}"): ${summary}")
}

# Run tests with up to NUM_JOBS concurrent compiler processes, but print each result as soon as
# it is the next line in file order (stable ordering, progressive output).
run_suite_parallel() {
  local tmpdir="$1"
  local expected_to_fail="$2"
  shift 2
  local -a files=("$@")
  local n=${#files[@]}
  local next_to_start=0
  local printed=0
  local -a pids=()
  local file rp line newp pid

  if [ "${n}" -eq 0 ]; then
    return 0
  fi

  while [ "${printed}" -lt "${n}" ]; do
    newp=()
    for pid in "${pids[@]}"; do
      if kill -0 "${pid}" 2>/dev/null; then
        newp+=("${pid}")
      fi
    done
    pids=("${newp[@]}")

    while [ "${next_to_start}" -lt "${n}" ] && [ "${#pids[@]}" -lt "${NUM_JOBS}" ]; do
      file="${files[$next_to_start]}"
      (
        rp="${tmpdir}/$(result_path_for_file "${file}")"
        run_single_test "${file}" "${expected_to_fail}" "${compiler_path}" "${rp}"
      ) &
      pids+=($!)
      next_to_start=$((next_to_start + 1))
    done

    while [ "${printed}" -lt "${n}" ]; do
      file="${files[$printed]}"
      rp="${tmpdir}/$(result_path_for_file "${file}")"
      if [ ! -f "${rp}" ]; then
        break
      fi
      line=$(cat "${rp}")
      process_result_line "${line}" "${file}"
      printed=$((printed + 1))
    done

    if [ "${printed}" -ge "${n}" ]; then
      break
    fi
    sleep 0.05
  done
}

# Default: first arg, or auto-detect from common build layouts
if [ $# -gt 0 ]; then
  compiler_path="$1"
else
  ROOT="${SCRIPT_DIR}/.."
  if [ -x "${ROOT}/build/Debug/lesma" ]; then
    compiler_path="${ROOT}/build/Debug/lesma"
  elif [ -x "${ROOT}/build/lesma" ]; then
    compiler_path="${ROOT}/build/lesma"
  else
    printf 'Error: lesma binary not found. Build the project first, or pass the path:\n  %s <path-to-lesma>\n' "$(basename "$0")" >&2
    exit 1
  fi
fi

TMPDIR_RESULTS=$(mktemp -d)
trap 'rm -rf "${TMPDIR_RESULTS}"' EXIT
AOT_DIR="${TMPDIR_RESULTS}/aot"
mkdir -p "${AOT_DIR}"

# LESMA_TEST_DIR: the directory holding success/ and failure/ (default tests/lesma); the
# watchdog's self-test (scripts/test_watchdog.sh) points it at programs that hang.
TESTS_DIR="${LESMA_TEST_DIR:-${REPO_ROOT}/tests/lesma}"
shopt -s nullglob
success_files=("${TESTS_DIR}"/success/*.les)
failure_files=("${TESTS_DIR}"/failure/*.les)
shopt -u nullglob

# keep_matching FILES...: sets `filtered` to the files whose name contains LESMA_TEST_FILTER
# (bash 3.2 on macOS has no mapfile, so the array is rebuilt by hand).
keep_matching() {
  local f
  filtered=()
  for f in "$@"; do
    case "$(basename -- "${f}")" in *"${LESMA_TEST_FILTER}"*) filtered+=("${f}") ;; esac
  done
}
if [ -n "${LESMA_TEST_FILTER}" ]; then
  keep_matching "${success_files[@]}"
  success_files=("${filtered[@]}")
  keep_matching "${failure_files[@]}"
  failure_files=("${filtered[@]}")
fi
if [ "${LESMA_TEST_WASM}" -eq 1 ]; then
  # skip_wasm FILES...: sets `filtered` to the files not named in wasm-skip.txt.
  skip_wasm() {
    local f
    filtered=()
    for f in "$@"; do
      case "${LESMA_TEST_WASM_SKIP}" in *" $(basename -s .les -- "${f}") "*) ;; *) filtered+=("${f}") ;; esac
    done
  }
  skip_wasm "${success_files[@]}"
  printf 'Note: WebAssembly target (run in Node); %d tests skipped (tests/lesma/wasm-skip.txt).\n' \
    "$((${#success_files[@]} - ${#filtered[@]}))"
  success_files=("${filtered[@]}")
  skip_wasm "${failure_files[@]}"
  failure_files=("${filtered[@]}")
elif [ "${LESMA_TEST_COMPILE}" -eq 0 ]; then
  printf 'Note: JIT only; set LESMA_TEST_COMPILE=1 to also compile and run executables.\n'
fi
if [ "${LESMA_TEST_ARC}" -eq 1 ]; then
  printf 'Note: success tests run with --arc-debug and must free every object by exit.\n'
fi

run_suite_parallel "${TMPDIR_RESULTS}" 0 "${success_files[@]}"

run_suite_parallel "${TMPDIR_RESULTS}" 1 "${failure_files[@]}"

printf 'Tests:\n'
printf '  fail:    %d\n' "${fail_count}"
printf '  success: %d\n' "${success_count}"
if [ "${fail_count}" -gt 0 ]; then
  printf 'Failed tests summary:\n'
  printf '  - %s\n' "${failed_tests[@]}"
  exit 1
fi
exit 0