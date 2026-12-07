#!/bin/bash
# The package manager end to end: `lesma init/add/remove/update/install` and builds of projects
# with GitHub dependencies, against a `file://` package mirror made from the fixture packages in
# tests/lesma/packages. Never touches the network or the real ~/.lesma.
# Usage: test_packages.sh [lesma]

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
FIXTURES="${REPO_ROOT}/tests/lesma/packages"

WORK=$(mktemp -d "${TMPDIR:-/tmp}/lesma-packages-test.XXXXXX") || exit 1
WORK=$(cd "${WORK}" && pwd -P)
cleanup() {
  chmod -R u+w "${WORK}" 2>/dev/null
  rm -rf "${WORK}"
}
trap cleanup EXIT
MIRROR="${WORK}/mirror"
export LESMA_PACKAGE_HOST="file://${MIRROR}"
export LESMA_PACKAGES_DIR="${WORK}/store"
export LESMA_CACHE_DIR="${WORK}/cache"
export HOME="${WORK}/home" # anything that still reached for ~/.lesma would land here
unset LESMA_GITHUB_TOKEN GITHUB_TOKEN
export COPYFILE_DISABLE=1 # no AppleDouble `._*` entries in the archives macOS tar makes
mkdir -p "${MIRROR}" "${HOME}"

if command -v shasum >/dev/null; then
  SHA1=(shasum -a 1)
else
  SHA1=(sha1sum)
fi

# publish REPO VERSION [FIXTURE]: the fixture directory (default <repo>-<version>) as tag
# v<VERSION> of lesma-test/<repo>, laid out as GitHubSource reads a mirror: a dumb-HTTP
# `info/refs` and the commit's archive with one top-level directory, as GitHub's have. The
# commit ids are made up: only their consistency matters.
publish() {
  local repo="$1" version="$2" fixture="${3:-$1-$2}"
  local sha
  sha=$(printf '%s %s %s' "${repo}" "${version}" "${fixture}" | "${SHA1[@]}" | cut -d' ' -f1)
  local staging="${WORK}/staging/${repo}-${version}"
  rm -rf "${staging}"
  mkdir -p "${staging}" "${MIRROR}/lesma-test/${repo}.git/info" "${MIRROR}/lesma-test/${repo}/tar.gz"
  cp -R "${FIXTURES}/${fixture}/." "${staging}/"
  tar -czf "${MIRROR}/lesma-test/${repo}/tar.gz/${sha}" -C "${WORK}/staging" "${repo}-${version}"
  printf '%s\trefs/tags/v%s\n' "${sha}" "${version}" >>"${MIRROR}/lesma-test/${repo}.git/info/refs"
  echo "${sha}"
}

fail_count=0
OUT=""
# expect NAME EXPECTED_EXIT EXPECTED_OUTPUT_SUBSTRING DIR CMD...: run CMD in DIR.
expect() {
  local name="$1" want_exit="$2" want_out="$3" dir="$4"
  shift 4
  local code
  OUT=$(cd "${dir}" && "$@" 2>&1)
  code=$?
  if [ "${code}" -ne "${want_exit}" ] || [[ "${OUT}" != *"${want_out}"* ]]; then
    echo "FAIL: ${name} (exit ${code}, expected ${want_exit} and output containing '${want_out}')"
    echo "${OUT}" | sed 's/^/    /'
    fail_count=$((fail_count + 1))
  else
    echo "ok: ${name}"
  fi
}
# check NAME CONDITION...: a shell test.
check() {
  local name="$1"
  shift
  if "$@"; then
    echo "ok: ${name}"
  else
    echo "FAIL: ${name}"
    fail_count=$((fail_count + 1))
  fi
}
contains() { [[ "$1" == *"$2"* ]]; }
lacks() { [[ "$1" != *"$2"* ]]; }

publish greet 1.0.0 >/dev/null
publish greet 2.0.0 >/dev/null
publish deco 0.3.0 >/dev/null
publish local 1.0.0 >/dev/null

APP="${WORK}/app"
expect "init" 0 "Created app" "${WORK}" "${LESMA}" init app
expect "init refuses to overwrite" 1 "already exists" "${WORK}" "${LESMA}" init app
expect "init --lib" 0 "src/lib.les" "${WORK}" "${LESMA}" init --lib mylib
check "a library's les.jsonc names its lib" grep -q '"lib": "src/lib.les"' "${WORK}/mylib/les.jsonc"
expect "a new project runs" 0 "Hello, world!" "${APP}" "${LESMA}" run
check "a project without GitHub dependencies has no les.lock" test ! -e "${APP}/les.lock"
check "...and no package store" test ! -e "${LESMA_PACKAGES_DIR}"

# A comment and a trailing comma that `add` must keep.
cat >"${APP}/les.jsonc" <<'EOF'
// The app of test_packages.sh.
{
  "name": "app",
  "version": "0.1.0", // keep this comment
  "dependencies": {},
}
EOF
expect "add the newest release" 0 "Added greet: lesma-test/greet@2.0.0 (locked 2.0.0)" "${APP}" \
  "${LESMA}" add lesma-test/greet
contains_line() { grep -qF -- "$2" "$1"; }
check "add keeps comments" contains_line "${APP}/les.jsonc" "// keep this comment"
check "add writes the requirement" contains_line "${APP}/les.jsonc" '"greet": "lesma-test/greet@2.0.0"'
check "add wrote les.lock" test -f "${APP}/les.lock"
expect "add a pinned version under another name" 0 "Added greet1: lesma-test/greet@1.0.0 (locked 1.0.0)" \
  "${APP}" "${LESMA}" add lesma-test/greet@1.0.0 --as greet1
expect "add rejects a used name" 1 "already has a dependency \`greet1\`" "${APP}" \
  "${LESMA}" add lesma-test/deco --as greet1
expect "add rejects a stdlib module's name" 1 "standard library module" "${APP}" \
  "${LESMA}" add lesma-test/deco --as math
expect "add rejects a version range" 1 "the version is a minimum" "${APP}" \
  "${LESMA}" add 'lesma-test/greet@^1.0.0'
expect "add of a missing repository" 1 "not found in the package mirror" "${APP}" \
  "${LESMA}" add lesma-test/nothing
check "a failed add leaves les.jsonc alone" lacks "$(cat "${APP}/les.jsonc")" "nothing"
expect "a package with a path dependency is rejected" 1 \
  "lesma-test/local 1.0.0 is a package from GitHub, which may not have path dependencies" \
  "${APP}" "${LESMA}" add lesma-test/local
check "...and les.jsonc is as before" lacks "$(cat "${APP}/les.jsonc")" "lesma-test/local"

# Two compatibility lines of one package in one program: each its own module and symbols.
cat >"${APP}/main.les" <<'EOF'
import greet
import greet1

print(greet.hello("world"))
print(greet1.hello("world"))
EOF
TWO_LINES=$'greet 2.0.0: hi world\ngreet 1.0.0: hello world'
LOCK_BEFORE=$(cat "${APP}/les.lock")
rm -rf "${LESMA_PACKAGES_DIR}"
expect "a build downloads what les.lock names" 0 "Downloaded lesma-test/greet 1.0.0" "${APP}" "${LESMA}" run
check "...and runs both lines" contains "${OUT}" "${TWO_LINES}"
check "...without changing les.lock" test "${LOCK_BEFORE}" = "$(cat "${APP}/les.lock")"
mv "${MIRROR}" "${MIRROR}.away"
expect "a second build needs no network" 0 "${TWO_LINES}" "${APP}" "${LESMA}" run
check "...and says nothing about packages" lacks "${OUT}" "les.lock"
check "...nor downloads" lacks "${OUT}" "Downloaded"
expect "--offline with a full store" 0 "${TWO_LINES}" "${APP}" "${LESMA}" run --offline
mv "${MIRROR}.away" "${MIRROR}"
expect "compile, then run the executable" 0 "" "${APP}" "${LESMA}" compile
expect "the executable runs both lines" 0 "${TWO_LINES}" "${APP}" ./build/app
expect "--release" 0 "${TWO_LINES}" "${APP}" "${LESMA}" run --release
if "${LESMA}" run --help 2>&1 | grep -q -- --arc-debug; then
  expect "--arc-debug frees everything" 0 "[arc] live objects: 0" "${APP}" "${LESMA}" run --arc-debug
fi

# A transitive dependency that forces an upgrade: deco needs greet@1.1.0, which the app's
# greet@1.0.0 line must then take (one version per line).
publish greet 1.1.0 >/dev/null
expect "add a package with a dependency" 0 "lesma-test/greet 1.0.0 → 1.1.0" "${APP}" \
  "${LESMA}" add lesma-test/deco
check "...which moved greet's 1.x line to 1.1.0" grep -q '"lesma-test/greet@1.1.0": {' "${APP}/les.lock"
check "...and dropped 1.0.0" lacks "$(cat "${APP}/les.lock")" '"lesma-test/greet@1.0.0": {'
check "les.lock records deco's dependency" grep -q '"lesma-test/greet@1.1.0": "1.1.0"' "${APP}/les.lock"
cat >"${APP}/main.les" <<'EOF'
import greet
import greet1
import deco

print(greet.hello("world"))
print(greet1.hello("world"))
print(deco.fancy("you"))
EOF
expect "the diamond builds" 0 $'greet 1.1.0: hello world\n*** greet 1.1.0: hello you ***' "${APP}" "${LESMA}" run

# Two builds at once (an editor's and a terminal's), with no les.lock and an empty store: both
# resolve, download and write les.lock; both succeed and leave one consistent lockfile.
cp "${APP}/les.lock" "${WORK}/lock.before-race"
rm -rf "${LESMA_PACKAGES_DIR}" "${APP}/les.lock"
(cd "${APP}" && "${LESMA}" run >"${WORK}/race1.out" 2>&1; echo $? >"${WORK}/race1.code") &
(cd "${APP}" && "${LESMA}" run >"${WORK}/race2.out" 2>&1; echo $? >"${WORK}/race2.code") &
wait
check "two concurrent builds both succeed" test "$(cat "${WORK}/race1.code")$(cat "${WORK}/race2.code")" = "00"
check "...and agree on les.lock" test "$(cat "${APP}/les.lock")" = "$(cat "${WORK}/lock.before-race")"
check "...leaving no temporary files" test -z "$(ls "${APP}" | grep tmp)"
expect "...and a usable store" 0 "*** greet 1.1.0: hello you ***" "${APP}" "${LESMA}" run --offline

# remove, and a remove that the next lines undo.
expect "remove" 0 "Removed deco (lesma-test/deco@0.3.0)" "${APP}" "${LESMA}" remove deco
check "remove drops deco from les.lock" lacks "$(cat "${APP}/les.lock")" "lesma-test/deco"
expect "remove of an unknown name" 1 "has no dependency \`nope\`" "${APP}" "${LESMA}" remove nope
printf 'import greet\nimport greet1\n\nprint(greet.hello("world"))\nprint(greet1.hello("world"))\n' >"${APP}/main.les"

# update: greet1's line has 1.1.0 already (forced above); publish 1.2.0 and 3.0.0.
publish greet 1.2.0 greet-1.1.0 >/dev/null
publish greet 3.0.0 greet-2.0.0 >/dev/null
expect "a build does not update by itself" 0 "greet 1.1.0: hello world" "${APP}" "${LESMA}" run
expect "update reports the change" 0 "lesma-test/greet 1.1.0 → 1.2.0" "${APP}" "${LESMA}" update greet1
check "...and the newer line" contains "${OUT}" "lesma-test/greet 3.0.0 available: lesma add lesma-test/greet@3.0.0"
check "update never crosses a line" grep -q '"lesma-test/greet@2.0.0": {' "${APP}/les.lock"
expect "update again is quiet about versions" 0 "" "${APP}" "${LESMA}" update greet1
check "...nothing changed" lacks "${OUT}" "→"
expect "add of a newer line replaces the requirement" 0 "Added greet: lesma-test/greet@3.0.0" \
  "${APP}" "${LESMA}" add lesma-test/greet@3.0.0
check "...in place" test "$(grep -c '"greet":' "${APP}/les.jsonc")" -eq 1

# --frozen with a stale lockfile: the manifest asks for more than les.lock has.
cp "${APP}/les.lock" "${WORK}/lock.good"
sed -i.bak 's|"lesma-test/greet@1.0.0"|"lesma-test/greet@1.2.0"|' "${APP}/les.jsonc"
cp "${APP}/les.lock" "${WORK}/lock.mid"
sed -i.bak 's|"lesma-test/greet@1.2.0": {|"lesma-test/greet@1.1.0": {|' "${APP}/les.lock"
expect "--frozen rejects a stale les.lock" 1 "does not match les.jsonc, and --frozen does not change it" \
  "${APP}" "${LESMA}" run --frozen
check "...saying what differs" contains "${OUT}" "requires lesma-test/greet@1.2.0, but les.lock has lesma-test/greet 1.1.0"
check "...and leaves it alone" grep -q '"lesma-test/greet@1.1.0": {' "${APP}/les.lock"
expect "without --frozen the build fixes it" 0 "Updated les.lock" "${APP}" "${LESMA}" run
expect "--frozen without a lockfile" 1 "there is no les.lock" "${APP}" \
  sh -c "mv les.lock les.lock.saved && '${LESMA}' install --frozen; code=\$?; mv les.lock.saved les.lock; exit \$code"

# --offline with an empty store names every missing package.
rm -rf "${LESMA_PACKAGES_DIR}"
expect "--offline with an empty store" 1 "not in the package store" "${APP}" "${LESMA}" run --offline
check "...naming each" contains "${OUT}" "lesma-test/greet 3.0.0"
expect "install downloads them" 0 "Downloaded lesma-test/greet 3.0.0" "${APP}" "${LESMA}" install
expect "install again is quiet" 0 "" "${APP}" "${LESMA}" install
check "...silent" test -z "${OUT}"

# A package changed in the store: install notices and downloads it again.
STORED="${LESMA_PACKAGES_DIR}/lesma-test/greet@3.0.0"
chmod u+w "${STORED}/lib.les"
echo '// changed' >>"${STORED}/lib.les"
expect "install repairs a changed package" 0 "was changed in the package store" "${APP}" "${LESMA}" install
check "...with the original files" lacks "$(cat "${STORED}/lib.les")" "// changed"
# A store record that disagrees with les.lock is an error a build reports.
INFO="${STORED}.info"
sed -i.bak 's|^hash sha256-.*|hash sha256-0000000000000000000000000000000000000000000000000000000000000000|' "${INFO}"
expect "a corrupted store record" 1 "content hash mismatch for lesma-test/greet@3.0.0" "${APP}" "${LESMA}" run
rm -rf "${STORED}" "${INFO}"

# A tampered archive: the mirror serves other files for the locked commit.
SHA=$(grep 'v3.0.0' "${MIRROR}/lesma-test/greet.git/info/refs" | cut -f1)
cp "${MIRROR}/lesma-test/greet/tar.gz/${SHA}" "${WORK}/greet-3.0.0.tar.gz"
rm -rf "${WORK}/staging/greet-3.0.0"
mkdir -p "${WORK}/staging/greet-3.0.0"
cp -R "${FIXTURES}/greet-2.0.0/." "${WORK}/staging/greet-3.0.0/"
echo '// tampered' >>"${WORK}/staging/greet-3.0.0/lib.les"
tar -czf "${MIRROR}/lesma-test/greet/tar.gz/${SHA}" -C "${WORK}/staging" greet-3.0.0
expect "a tampered archive is rejected" 1 "content hash mismatch" "${APP}" "${LESMA}" run
check "...and not installed" test ! -e "${STORED}"
cp "${WORK}/greet-3.0.0.tar.gz" "${MIRROR}/lesma-test/greet/tar.gz/${SHA}"

# A path dependency: added with --path, read in place, never locked.
cp -R "${FIXTURES}/greet-1.0.0" "${WORK}/localgreet"
sed -i.bak 's|"name": "greet"|"name": "localgreet"|' "${WORK}/localgreet/les.jsonc"
expect "add --path" 0 "Added localgreet: ../localgreet" "${APP}" "${LESMA}" add --path ../localgreet
check "...as a relative path" contains_line "${APP}/les.jsonc" '"localgreet": { "path": "../localgreet" }'
check "...not in les.lock" lacks "$(cat "${APP}/les.lock")" "localgreet"
expect "remove the path dependency" 0 "Removed localgreet (../localgreet)" "${APP}" "${LESMA}" remove localgreet

# Removing the last GitHub dependencies removes les.lock.
expect "remove a GitHub dependency" 0 "Removed greet" "${APP}" "${LESMA}" remove greet
expect "remove the last one" 0 "Removed les.lock" "${APP}" "${LESMA}" remove greet1
check "les.lock is gone" test ! -e "${APP}/les.lock"
check "les.jsonc keeps its comments" contains_line "${APP}/les.jsonc" "// The app of test_packages.sh."
expect "commands outside a project" 1 "create one with lesma init" "${WORK}" "${LESMA}" install

if [ "${fail_count}" -ne 0 ]; then
  echo "${fail_count} package test(s) failed"
  exit 1
fi
echo "All package tests passed"
