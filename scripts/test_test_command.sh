#!/bin/bash
# `lesma test`: finding the files with @test functions, running them, and what it reports when
# tests pass, fail, crash, end the program or run over their time. The failing tests are written
# to a temporary directory, so `lesma test` in the repository finds only passing ones.
# Usage: test_test_command.sh [lesma]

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
LESMA=$(cd "$(dirname -- "${LESMA}")" && pwd)/$(basename -- "${LESMA}")

WORK=$(mktemp -d "${TMPDIR:-/tmp}/lesma-test-command.XXXXXX") || exit 1
WORK=$(cd "${WORK}" && pwd -P)
trap 'rm -rf "${WORK}"' EXIT

fail_count=0
# expect NAME EXPECTED_EXIT DIR CMD... -- WANTED...: run CMD in DIR; its exit code must be
# EXPECTED_EXIT and its output must contain every WANTED (a WANTED starting with ! must not be in
# it).
expect() {
  local name="$1" want_exit="$2" dir="$3"
  shift 3
  local command=()
  while [ "$#" -gt 0 ] && [ "$1" != "--" ]; do
    command+=("$1")
    shift
  done
  shift
  local out code
  out=$(cd "${dir}" && "${command[@]}" 2>&1)
  code=$?
  local problem=""
  if [ "${code}" -ne "${want_exit}" ]; then
    problem="exit ${code}, expected ${want_exit}"
  fi
  for wanted in "$@"; do
    if [[ "${wanted}" == !* ]]; then
      if [[ "${out}" == *"${wanted:1}"* ]]; then
        problem="${problem:+${problem}; }output contains '${wanted:1}'"
      fi
    elif [[ "${out}" != *"${wanted}"* ]]; then
      problem="${problem:+${problem}; }output lacks '${wanted}'"
    fi
  done
  if [ -n "${problem}" ]; then
    echo "FAIL: ${name} (${problem})"
    echo "${out}" | sed 's/^/    /'
    fail_count=$((fail_count + 1))
  else
    echo "ok: ${name}"
  fi
}

# The repository's own tests of the test module pass.
expect "passing tests" 0 "${REPO_ROOT}" "${LESMA}" test tests/lesma/testing -- \
  "tests/lesma/testing/matchers.les:" "set up" "✓ numbers [" "✓ strings [" "✓ asynchronous [" \
  "» not yet: a slow test (skip)" "✎ division (todo)" " 0 fail" "Ran 10 tests across 1 file."

mkdir -p "${WORK}/project/src" "${WORK}/project/build" "${WORK}/project/.hidden" \
  "${WORK}/project/node_modules/lib" "${WORK}/empty"
cat >"${WORK}/project/src/failing.les" <<'EOF'
from test import expect, assert, fail

print("top level of failing.les")

@test
func passesFirst() {
  expect(1).toBe(1)
}

@test
func wrongSum() {
  print("output of wrongSum")
  expect(2 + 2).toBe(5)
}

@test
func indexOutOfRange() {
  let xs = [1, 2]
  print(xs[5])
}

@test
func endsTheProgram() {
  exit(0)
}

@test
func runsForever() {
  var n = 0
  while n >= 0 {
    n = 1
  }
}

@test
func assertWithMessage() {
  assert(1 > 2, "one is not more than two")
}

@test
func failsOnPurpose() {
  fail("not written yet")
}

@test
func wrongList() {
  expect([1, 2]).toContain(3)
}

@test
func wrongText() {
  expect("lesma").toStartWith("x")
}

@test
func passesLast() {
  expect("ok").toBe("ok")
}
EOF
cat >"${WORK}/project/src/broken.les" <<'EOF'
@test
func broken() {
  let x: int = "not a number"
}
EOF
cat >"${WORK}/project/src/notes.les" <<'EOF'
// A file that only mentions @test in a comment has no tests and is not listed.
print("not a test file")
EOF
# Hidden directories and node_modules are not searched.
for dir in .hidden node_modules/lib; do
  printf '@test\nfunc hidden() {\n  exit(1)\n}\n' >"${WORK}/project/${dir}/hidden.les"
done

expect "failing tests" 1 "${WORK}/project" "${LESMA}" test --timeout 300 -- \
  "src/failing.les:" "src/broken.les:" "✓ passesFirst [" \
  "output of wrongSum" "✗ wrongSum [" "Expected: 5" "Received: 4" \
  "at src/failing.les:13:3" "13 |   expect(2 + 2).toBe(5)" \
  "Index out of range" "✗ indexOutOfRange [" "the test ended the program (exit code 1)" \
  "✗ endsTheProgram [" "the test ended the program (exit code 0)" \
  "✗ runsForever [" "timed out after 300 ms (--timeout)" \
  "assert failed: one is not more than two" "not written yet" \
  "Expected to contain: 3" 'Expected to start with: "x"' "✓ passesLast [" \
  "error: src/broken.les stopped before its tests ran" \
  "✗ src/failing.les > wrongSum" "✗ src/broken.les (error)" \
  " 2 pass" " 8 fail" " 1 error" "Ran 10 tests across 2 files." \
  "!hidden" "!notes.les" "!not a test file"

# The top-level code's output is shown once, though the file runs again after each failure.
out=$(cd "${WORK}/project" && "${LESMA}" test --timeout 300 src/failing.les 2>&1)
count=$(grep -c "top level of failing.les" <<<"${out}")
if [ "${count}" -ne 1 ]; then
  echo "FAIL: top-level output shown ${count} times"
  fail_count=$((fail_count + 1))
else
  echo "ok: top-level output shown once"
fi

expect "a file given by name" 1 "${WORK}" "${LESMA}" test --timeout 300 project/src/failing.les -- \
  "project/src/failing.les:" "!broken.les" "Ran 10 tests across 1 file."
expect "-t runs the tests whose name contains it" 0 "${WORK}/project" "${LESMA}" test -t pass src/failing.les -- \
  "✓ passesFirst" "✓ passesLast" "!wrongSum" " 2 pass" " 0 fail"
expect "-t that matches nothing" 1 "${WORK}/project" "${LESMA}" test -t nothing-like-this src/failing.les -- \
  'No test name contains "nothing-like-this"'
expect "--release" 0 "${WORK}/project" "${LESMA}" test --release -t pass src/failing.les -- " 2 pass"
expect "-j 1" 1 "${WORK}/project" "${LESMA}" test -j 1 --timeout 300 -- " 8 fail" " 1 error"
# A program's @main is not called under `lesma test`: its tests run after the top-level code.
mkdir -p "${WORK}/program"
cat >"${WORK}/program/app.les" <<'EOF2'
from test import expect

@main
func run() -> int {
  print("main ran")
  return 3
}

@test
func runsWithoutMain() {
  expect(1 + 1).toBe(2)
}
EOF2
expect "@main is not called" 0 "${WORK}/program" "${LESMA}" test -- "✓ runsWithoutMain" "!main ran"
expect "no tests" 1 "${WORK}/empty" "${LESMA}" test -- "No tests found"
expect "a path that is not there" 1 "${WORK}" "${LESMA}" test missing -- "missing: no such file"

# In a Git work tree, what Git ignores is not searched.
if command -v git >/dev/null 2>&1; then
  (cd "${WORK}/project" && git init -q . && printf 'src/broken.les\n' >.gitignore)
  expect "files Git ignores are left out" 1 "${WORK}/project" "${LESMA}" test --timeout 300 -- \
    "src/failing.les:" "!broken.les" "!hidden" " 8 fail" "!error"
  expect "a subdirectory of a work tree" 1 "${WORK}/project/src" "${LESMA}" test --timeout 300 -- \
    "failing.les:" "!broken.les" " 8 fail"
fi

if [ "${fail_count}" -ne 0 ]; then
  echo "${fail_count} check(s) failed"
  exit 1
fi
echo "all lesma test checks passed"
