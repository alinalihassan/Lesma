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
# Nothing here may download or touch the real package store.
export LESMA_PACKAGES_DIR="${WORK}/store" LESMA_PACKAGE_HOST="file://${WORK}/no-mirror"
mkdir -p "${WORK}/empty" "${WORK}/broken"
echo '{ "name": "broken" }' >"${WORK}/broken/les.jsonc"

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

# Packages: an app with path dependencies (packages/), and projects the compiler rejects
# (package-errors/). Compiling writes build/ into the app, so these work on a copy.
cp -R "${REPO_ROOT}/tests/lesma/projects/packages" "${WORK}/packages"
APP="${WORK}/packages/app"
APP_OUTPUT=$'box of 3, bump 1\n2\nlesma\n42\n ab ab\nDOTTED!\nALIASED!\n12\n7'
expect "packages: run" 0 "${APP_OUTPUT}" "${APP}" "${LESMA}" run
expect "packages: run --release" 0 "${APP_OUTPUT}" "${APP}" "${LESMA}" run --release
expect "packages: a source file of the project" 0 "${APP_OUTPUT}" "${WORK}/packages" "${LESMA}" run app/main.les
expect "packages: compile" 0 "" "${APP}" "${LESMA}" compile
expect "packages: the executable runs" 0 "${APP_OUTPUT}" "${APP}" ./build/app
expect "packages: compile --release" 0 "" "${APP}" "${LESMA}" compile --release -o "${WORK}/app-release"
expect "packages: the release executable runs" 0 "${APP_OUTPUT}" "${WORK}" ./app-release
if "${LESMA}" run --help 2>&1 | grep -q -- --arc-debug; then
  expect "packages: nothing leaks" 0 "[arc] live objects: 0" "${APP}" "${LESMA}" run --arc-debug
fi
expect "packages: a library is not run" 1 'a package with only "lib" is imported by other projects' "${WORK}/packages/utils" "${LESMA}" run

ERRORS="${REPO_ROOT}/tests/lesma/projects/package-errors"
expect "packages: a dependency's dependency is not visible" 1 'No module named `utils`: it is neither a dependency of package `undeclared`' "${ERRORS}/undeclared" "${LESMA}" run
expect "packages: another package's file" 1 'leaves package `private-file`' "${ERRORS}/private-file" "${LESMA}" run
expect "packages: a package inside the project" 1 'reaches into package `inner`' "${ERRORS}/reach-into" "${LESMA}" run
expect "packages: a dependency named like a stdlib module" 1 'dependency "math": `math` is a standard library module' "${ERRORS}/stdlib-name" "${LESMA}" run
expect "packages: a missing path" 1 'dependency "gone": directory not found' "${ERRORS}/missing-path" "${LESMA}" run
expect "packages: an unknown export" 1 'Package `shapes` has no export `nothing`: it exports `geometry`' "${ERRORS}/unknown-export" "${LESMA}" run
expect "packages: dotted import of no dependency" 1 '`math` is not a dependency of package `not-a-dependency`' "${ERRORS}/not-a-dependency" "${LESMA}" run
expect "packages: a package without lib" 1 'Package `dep` cannot be imported: its les.jsonc has no "lib"' "${ERRORS}/no-lib" "${LESMA}" run
# GitHub dependencies are scripts/test_packages.sh's; here only that --offline never downloads.
expect "packages: --offline with an empty store" 1 'were considered; run `lesma install` online' "${ERRORS}/not-installed" "${LESMA}" compile --offline -o "${WORK}/never"
expect "packages: versions are minimums" 1 'ranges and operators such as' "${ERRORS}/range" "${LESMA}" run

if [ "${fail_count}" -ne 0 ]; then
  echo "${fail_count} project test(s) failed"
  exit 1
fi
echo "All project tests passed"
