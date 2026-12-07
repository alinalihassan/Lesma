#!/bin/bash
# `lesma run` / `lesma compile` on a project (a directory with a les.jsonc): the CLI behavior that
# run_tests.sh, which always passes a source file, does not reach. Usage: test_project.sh [lesma]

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

PROJECT="${REPO_ROOT}/tests/lesma/projects/hello"
WORK=$(mktemp -d "${TMPDIR:-/tmp}/lesma-project-test.XXXXXX") || exit 1
trap 'rm -rf "${WORK}"' EXIT
mkdir -p "${WORK}/empty" "${WORK}/broken" "${WORK}/legacy"
echo '{ "name": "broken" }' >"${WORK}/broken/les.jsonc"
echo '{ "name": "legacy", "version": "0.1.0" }' >"${WORK}/legacy/les.json"

fail_count=0
# expect NAME EXPECTED_EXIT EXPECTED_OUTPUT_SUBSTRING DIR CMD...: run CMD in DIR.
expect() {
  local name="$1" want_exit="$2" want_out="$3" dir="$4"
  shift 4
  local out code
  out=$(cd "${dir}" && "$@" 2>&1)
  code=$?
  if [ "${code}" -ne "${want_exit}" ] || [[ "${out}" != *"${want_out}"* ]]; then
    echo "FAIL: ${name} (exit ${code}, expected ${want_exit} and output containing '${want_out}')"
    echo "${out}" | sed 's/^/    /'
    fail_count=$((fail_count + 1))
  else
    echo "ok: ${name}"
  fi
}

GREETING="hello from a project"
# The program prints its greeting, then its argument count (the entry file counts as one).
expect "run in the project directory" 0 "${GREETING}"$'\n1' "${PROJECT}" "${LESMA}" run
expect "run in a subdirectory" 0 "${GREETING}" "${PROJECT}/src" "${LESMA}" run --release
expect "run a project directory" 0 "${GREETING}" "${WORK}" "${LESMA}" run "${PROJECT}"
expect "run a les.jsonc" 0 "${GREETING}" "${WORK}" "${LESMA}" run "${PROJECT}/les.jsonc"
expect "program arguments after --" 0 $'\n3' "${PROJECT}" "${LESMA}" run -- --release b
expect "program arguments after a directory" 0 $'\n2' "${WORK}" "${LESMA}" run "${PROJECT}" -- a
expect "a source file still runs" 0 $'\n3' "${PROJECT}" "${LESMA}" run src/main.les a b
expect "-- after a source file is the separator" 0 $'\n3' "${PROJECT}" "${LESMA}" run src/main.les -- a b
expect "only the first -- is the separator" 0 $'\n3' "${PROJECT}" "${LESMA}" run src/main.les -- -- b
# Compiling writes into the project, so it works on a copy.
cp -R "${PROJECT}" "${WORK}/hello"
expect "compile from a subdirectory" 0 "" "${WORK}/hello/src" "${LESMA}" compile
expect "the executable is build/<name> in the project" 0 "${GREETING}" "${WORK}/hello" ./build/hello-project
expect "nothing is written beside the sources" 1 "" "${WORK}/hello" test -e src/hello-project -o -e src/build
expect "compile again into the existing build directory" 0 "" "${WORK}" "${LESMA}" compile hello --release
expect "compile -o" 0 "" "${WORK}/hello" "${LESMA}" compile -o "${WORK}/custom"
expect "the -o executable runs" 0 "${GREETING}" "${WORK}" ./custom
expect "no project" 1 "no source file given, and no les.jsonc" "${WORK}/empty" "${LESMA}" run
expect "no project (compile)" 1 "no source file given, and no les.jsonc" "${WORK}/empty" "${LESMA}" compile
expect "directory without a les.jsonc" 1 "no les.jsonc in" "${WORK}" "${LESMA}" run empty
expect "invalid les.jsonc" 1 'missing required field "version"' "${WORK}/broken" "${LESMA}" run
expect "a les.json says to rename it" 1 "now named les.jsonc" "${WORK}/legacy" "${LESMA}" run
expect "a les.json directory says to rename it" 1 "now named les.jsonc" "${WORK}" "${LESMA}" run legacy
expect "a les.json file says to rename it" 1 "now named les.jsonc" "${WORK}" "${LESMA}" run legacy/les.json

if [ "${fail_count}" -ne 0 ]; then
  echo "${fail_count} project test(s) failed"
  exit 1
fi
echo "All project tests passed"
