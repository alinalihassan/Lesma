#!/bin/bash
# The compiler's command-line behaviour around a program rather than in it: which warnings it
# shows for a project with dependencies (the CLI and the language server). Uses the realworld
# packages (tests/lesma/projects/realworld). Usage: test_cli.sh [lesma]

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

WORK=$(mktemp -d "${TMPDIR:-/tmp}/lesma-cli-test.XXXXXX") || exit 1
WORK=$(cd "${WORK}" && pwd -P)
trap 'rm -rf "${WORK}"' EXIT

fail_count=0
report() { # report NAME OK OUTPUT
  if [ "$2" = 1 ]; then
    echo "ok: $1"
  else
    echo "FAIL: $1"
    printf '%s\n' "$3" | sed 's/^/    /'
    fail_count=$((fail_count + 1))
  fi
}
# expect NAME EXPECTED_EXIT EXPECTED_OUTPUT_SUBSTRING DIR CMD...: run CMD in DIR (stdout and
# stderr together, through a pipe).
expect() {
  local name="$1" want_exit="$2" want_out="$3" dir="$4"
  shift 4
  local out code ok=0
  out=$(cd "${dir}" && "$@" 2>&1)
  code=$?
  if [ "${code}" -eq "${want_exit}" ] && [[ "${out}" == *"${want_out}"* ]]; then
    ok=1
  fi
  report "${name} (exit ${code}, expected ${want_exit})" "${ok}" "${out}"
}
# expect_not NAME UNWANTED_OUTPUT_SUBSTRING DIR CMD...: CMD exits 0 without printing it.
expect_not() {
  local name="$1" unwanted="$2" dir="$3"
  shift 3
  local out code ok=0
  out=$(cd "${dir}" && "$@" 2>&1)
  code=$?
  if [ "${code}" -eq 0 ] && [[ "${out}" != *"${unwanted}"* ]]; then
    ok=1
  fi
  report "${name} (exit ${code})" "${ok}" "${out}"
}

# --- Warnings of dependencies ------------------------------------------------------------------
# `warn` depends on `cli`, whose lib.les has a warning of its own; warn's main.les has another.
cp -R "${REPO_ROOT}/tests/lesma/projects/realworld" "${WORK}/realworld"
RW="${WORK}/realworld"
mkdir -p "${RW}/warn"
cat >"${RW}/warn/les.jsonc" <<'EOF'
{ "name": "warn", "version": "0.1.0", "dependencies": { "cli": { "path": "../cli" } } }
EOF
cat >"${RW}/warn/main.les" <<'EOF'
import cli

func main() {
  let unused = 1
  print(cli.app("warn", "0.1.0", "Warns").name)
}

main()
EOF
# A file of the cli package itself: there, cli's warnings are the user's.
cat >"${RW}/cli/src/check.les" <<'EOF'
import "lib.les"

print("checked")
EOF
DEP_WARNING="Unused non-exported class field 'call'"
ROOT_WARNING="Unused variable 'unused'"
expect "the root package's warnings are shown" 0 "${ROOT_WARNING}" "${RW}/warn" "${LESMA}" run
expect_not "a dependency's warnings are hidden" "${DEP_WARNING}" "${RW}/warn" "${LESMA}" run
expect_not "a dependency's warnings are hidden (compile)" "${DEP_WARNING}" "${RW}/warn" \
  "${LESMA}" compile -o "${WORK}/warn-app"
expect "--dependency-warnings shows them" 0 "${DEP_WARNING}" "${RW}/warn" \
  "${LESMA}" run --dependency-warnings
expect "a file of the dependency shows its package's warnings" 0 "${DEP_WARNING}" "${RW}" \
  "${LESMA}" run cli/src/check.les
expect_not "the todo app builds without its dependencies' warnings" "${DEP_WARNING}" \
  "${RW}/todo" "${LESMA}" run -- list
printf 'let unused = 1\nprint("loose")\n' >"${WORK}/loose.les"
expect "a file outside any project keeps its warnings" 0 "Unused variable 'unused'" "${WORK}" \
  "${LESMA}" run loose.les
expect "a source file of the project is built as the project" 0 "${ROOT_WARNING}" "${RW}" \
  "${LESMA}" run warn/main.les
expect_not "... so its dependencies' warnings are hidden too" "${DEP_WARNING}" "${RW}" \
  "${LESMA}" run warn/main.les

# A dependency's les.jsonc is its author's business too.
python3 - "${RW}/cli/les.jsonc" <<'PY'
import sys
path = sys.argv[1]
text = open(path).read()
open(path, "w").write(text.replace('"name": "cli",', '"name": "cli",\n  "bogus": 1,', 1))
PY
expect_not "a dependency's manifest warnings are hidden" 'unknown field "bogus"' "${RW}/warn" \
  "${LESMA}" run
expect "--dependency-warnings shows them" 0 'unknown field "bogus"' "${RW}/warn" \
  "${LESMA}" run --dependency-warnings
expect "the package's own manifest warnings are shown" 0 'unknown field "bogus"' "${RW}" \
  "${LESMA}" run cli/src/check.les

# The language server: the edited file's warnings, whichever package it is in, but no warnings
# published for another package's files.
lsp_message() {
  printf 'Content-Length: %d\r\n\r\n%s' "${#1}" "$1"
}
json_string() { # the contents of file $1 as a JSON string
  python3 -c 'import json, sys; print(json.dumps(open(sys.argv[1]).read()))' "$1"
}
lsp_open() { # lsp_open FILE: the server's output for opening FILE
  local uri="file://$1"
  {
    lsp_message '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"processId":null,"rootUri":null,"capabilities":{}}}'
    lsp_message '{"jsonrpc":"2.0","method":"initialized","params":{}}'
    lsp_message "{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"${uri}\",\"languageId\":\"lesma\",\"version\":1,\"text\":$(json_string "$1")}}}"
    lsp_message '{"jsonrpc":"2.0","id":2,"method":"shutdown"}'
    lsp_message '{"jsonrpc":"2.0","method":"exit"}'
  } | "${LESMA}" lsp
}
out=$(lsp_open "${RW}/warn/main.les")
ok=0
[[ "${out}" == *"${ROOT_WARNING}"* && "${out}" != *"${DEP_WARNING}"* ]] && ok=1
report "lsp: the edited file's warnings, not a dependency's" "${ok}" "${out}"
out=$(lsp_open "${RW}/cli/src/lib.les")
ok=0
[[ "${out}" == *"${DEP_WARNING}"* ]] && ok=1
report "lsp: a dependency's file shows its own warnings when edited" "${ok}" "${out}"

if [ "${fail_count}" -ne 0 ]; then
  echo "${fail_count} CLI test(s) failed"
  exit 1
fi
echo "All CLI tests passed"
