#!/bin/bash
# Self-test of run_tests.sh's watchdog: tests that hang (in a forked child too, and ignoring
# SIGTERM) must be killed and reported as timed out, a child a test leaves behind must not
# outlive it, and the suite must finish even when its output goes through a pipe (as under ctest,
# which waits until every process holding the pipe has exited). Usage: test_watchdog.sh [lesma]

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" &>/dev/null && pwd)
REPO_ROOT=$(cd -- "${SCRIPT_DIR}/.." &>/dev/null && pwd)

LESMA="${1:-}"
if [ -z "${LESMA}" ]; then
  for candidate in "${REPO_ROOT}/build/Debug/lesma" "${REPO_ROOT}/build/lesma"; do
    if [ -x "${candidate}" ]; then
      LESMA="${candidate}"
      break
    fi
  done
fi
if [ ! -x "${LESMA}" ]; then
  echo "lesma binary not found; pass its path as the first argument" >&2
  exit 1
fi

WORK=$(mktemp -d "${TMPDIR:-/tmp}/lesma-watchdog-test.XXXXXX") || exit 1
WORK=$(cd "${WORK}" && pwd -P)
# Every process these tests start has WORK in its command line, so leftovers can be found by it.
leftovers() { pgrep -f "${WORK}/tests/" 2>/dev/null; }
cleanup() {
  leftovers | xargs kill -KILL 2>/dev/null
  rm -rf "${WORK}"
}
trap cleanup EXIT
mkdir -p "${WORK}/tests/success" "${WORK}/tests/failure"

# Both processes wait forever.
cat >"${WORK}/tests/success/hang_forked.les" <<'EOF'
func extern fork() -> int32

func extern pause() -> int32

fork()
while true {
  pause()
}
EOF
# Ignores SIGTERM (so the watchdog has to escalate to SIGKILL), in the child too.
cat >"${WORK}/tests/success/hang_ignoring_term.les" <<'EOF'
func extern fork() -> int32

func extern pause() -> int32

func extern signal(sig: int32, handler: *int8) -> *int8

signal(15 as int32, 1 as *int8)
fork()
while true {
  pause()
}
EOF
# Passes, but leaves a child behind that would wait forever.
cat >"${WORK}/tests/success/leaves_child.les" <<'EOF'
func extern fork() -> int32

func extern pause() -> int32

if fork() == 0 as int32 {
  while true {
    pause()
  }
}
EOF
# A failure test that hangs is a timeout too, not an expected failure.
cp "${WORK}/tests/success/hang_forked.les" "${WORK}/tests/failure/hang_expected_to_fail.les"

start=$(date +%s)
# Through a pipe, under a limit of our own: a watchdog that leaves a process holding the pipe makes
# `cat` (and this script) wait, which is the bug this checks for.
LESMA_TEST_DIR="${WORK}/tests" LESMA_TEST_TIMEOUT=1 LESMA_TEST_COMPILE=0 LESMA_TEST_FILTER="" \
  "${BASH:-bash}" "${SCRIPT_DIR}/run_tests.sh" "${LESMA}" 2>&1 | cat >"${WORK}/out.txt" &
suite=$!
(
  sleep 60
  kill -KILL "${suite}" 2>/dev/null
) >/dev/null 2>&1 &
limit=$!
wait "${suite}"
kill "${limit}" 2>/dev/null
wait "${limit}" 2>/dev/null
elapsed=$(($(date +%s) - start))

failures=0
# check MESSAGE CMD...: a failure unless CMD succeeds.
check() {
  local message="$1"
  shift
  if ! "$@"; then
    printf 'FAIL: %s\n' "${message}"
    failures=$((failures + 1))
  fi
}
check "expected exactly one passing test (leaves_child)" grep -q 'success: 1$' "${WORK}/out.txt"
check "expected three failures (the hanging tests)" grep -q 'fail:    3$' "${WORK}/out.txt"
for name in hang_forked hang_ignoring_term hang_expected_to_fail; do
  check "${name} should be reported as timed out" grep -q "${name}.les: timed out" "${WORK}/out.txt"
done
check "the suite took ${elapsed}s (it should stop each hanging test after ~2s)" \
  [ "${elapsed}" -lt 30 ]
sleep 0.5
left=$(leftovers | tr '\n' ' ')
check "processes left running: ${left}" [ -z "${left}" ]

if [ "${failures}" -gt 0 ]; then
  printf -- '--- run_tests.sh output ---\n'
  cat "${WORK}/out.txt"
  exit 1
fi
printf 'Watchdog self-test passed (%ss)\n' "${elapsed}"
