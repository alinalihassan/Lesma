#!/bin/bash
# The compiler's command-line behaviour around a program rather than in it: which warnings it
# shows for a project with dependencies (the CLI and the language server), when it colors its
# messages, what it reports for a program that calls `exit`, and a `@main` function's exit
# code. Uses the realworld packages (tests/lesma/projects/realworld). Usage: test_cli.sh [lesma]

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
# A warning of the cli package's own (the fixture itself has none).
cat >>"${RW}/cli/src/lib.les" <<'EOF'

export func warnedHelper() {
  let unusedInCli = 1
}
EOF
DEP_WARNING="Unused variable 'unusedInCli'"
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

# --- Colors and streams --------------------------------------------------------------------------
# Diagnostics go to stderr, colored only when it is a terminal (or forced).
ESC=$'\033['
printf 'let unused = 1\nprint("program output")\n' >"${WORK}/color.les"
# colors NAME WANT(yes|no) CMD...: whether CMD's stdout and stderr, through a pipe, hold escapes.
colors() {
  local name="$1" want="$2"
  shift 2
  local out ok=0
  out=$(cd "${WORK}" && "$@" 2>&1)
  if [ "${want}" = yes ] && [[ "${out}" == *"${ESC}"* ]]; then
    ok=1
  elif [ "${want}" = no ] && [[ "${out}" != *"${ESC}"* && "${out}" == *"Unused variable"* ]]; then
    ok=1
  fi
  report "colors: ${name}" "${ok}" "${out}"
}
colors "none through a pipe" no "${LESMA}" run color.les
colors "NO_COLOR" no env NO_COLOR=1 CLICOLOR_FORCE=1 "${LESMA}" run color.les
colors "CLICOLOR_FORCE=1" yes env CLICOLOR_FORCE=1 "${LESMA}" run color.les
colors "FORCE_COLOR=1" yes env FORCE_COLOR=1 "${LESMA}" run color.les
colors "FORCE_COLOR=0 forces nothing" no env FORCE_COLOR=0 "${LESMA}" run color.les
colors "--color=always" yes env NO_COLOR=1 "${LESMA}" run --color=always color.les
colors "--color always (before the subcommand)" yes "${LESMA}" --color always run color.les
colors "--color=never" no env CLICOLOR_FORCE=1 "${LESMA}" run --color=never color.les
colors "--color after the source file is the program's" no "${LESMA}" run color.les --color=always
expect "--color with a bad value" 1 "--color: sometimes is not one of auto, always, never" \
  "${WORK}" "${LESMA}" run --color=sometimes color.les
out=$(cd "${WORK}" && "${LESMA}" run color.les 2>"${WORK}/stderr.txt")
ok=0
[[ "${out}" == "program output" ]] && grep -q "Unused variable" "${WORK}/stderr.txt" &&
  ! grep -qF "${ESC}" "${WORK}/stderr.txt" && ok=1
report "diagnostics go to stderr, uncolored in a file; stdout is the program's" "${ok}" \
  "stdout: ${out}"$'\n'"stderr: $(cat "${WORK}/stderr.txt")"
# On a terminal (script(1) gives the command one): colored.
if [ "$(uname)" = Darwin ]; then
  out=$(cd "${WORK}" && script -q /dev/null "${LESMA}" run color.les </dev/null 2>&1)
else
  out=$(cd "${WORK}" && script -qec "'${LESMA}' run color.les" /dev/null </dev/null 2>&1)
fi
ok=0
[[ "${out}" == *"${ESC}"* ]] && ok=1
report "colors: on a terminal" "${ok}" "${out}"

# --- Reports of a program that calls exit ------------------------------------------------------
# `lesma run` runs the program in the compiler's process: its `exit` must not lose -t,
# --time-trace or --time-passes.
printf 'print("leaving")\nexit(3)\n' >"${WORK}/exits.les"
expect "-t reports when the program calls exit" 3 "Total ->" "${WORK}" \
  "${LESMA}" run -t exits.les
expect "-t reports the program's run" 3 "Execution ->" "${WORK}" "${LESMA}" run -t exits.les
rm -f "${WORK}/trace.json"
out=$(cd "${WORK}" && "${LESMA}" run --time-trace trace.json exits.les 2>&1)
code=$?
ok=0
[ "${code}" -eq 3 ] && python3 -c '
import json, sys
events = json.load(open(sys.argv[1]))["traceEvents"]
names = {e.get("name") for e in events}
# An event shorter than the trace granularity (20 us) is only counted in its total: a run that
# prints a line into a pipe and exits can be that short (aarch64 Linux), so the totals are checked.
sys.exit(0 if {"Total Typecheck", "Total Execution"} <= names else 1)' "${WORK}/trace.json" && ok=1
report "--time-trace is written when the program calls exit (exit ${code})" "${ok}" "${out}"
expect "--time-passes reports when the program calls exit" 3 "Pass execution timing report" \
  "${WORK}" env LESMA_NO_CACHE=1 "${LESMA}" run --release --time-passes exits.les
expect "the program's output comes first" 3 $'leaving\n' "${WORK}" "${LESMA}" run -t exits.les

# --- The exit code of a `@main` function -------------------------------------------------------
# Its result is the program's exit code, under `lesma run` and in a compiled executable, sync or
# async, after the end-of-program work (the leak check still counts).
printf 'var log: list<str> = []\n@main\nfunc run() -> int {\n  log.push("x")\n  return 3\n}\n' \
  >"${WORK}/main_code.les"
printf 'async func three() -> int {\n  return 3\n}\n@main\nasync func run() -> int {\n  return await three()\n}\n' \
  >"${WORK}/main_async.les"
expect "@main's result is the exit code" 3 "" "${WORK}" "${LESMA}" run main_code.les
expect "@main's program is leak-checked" 3 "live objects: 0" "${WORK}" \
  "${LESMA}" run --arc-debug main_code.les
expect "an async @main is awaited for the exit code" 3 "" "${WORK}" "${LESMA}" run main_async.les
expect "a compiled @main program exits with its result" 0 "" "${WORK}" \
  "${LESMA}" compile main_code.les -o main_code
expect "the executable's exit code" 3 "" "${WORK}" ./main_code

# --- A list index out of range stops the program, also when optimized ------------------------
# Release builds keep list headers in registers and fold bounds checks into loop conditions: the
# checks that remain must still report.
printf 'var xs = [1, 2, 3, 4]\nvar sum = 0\nfor i in range(3, -2, -1) {\n  sum += xs[i]\n}\nprint(sum)\n' \
  >"${WORK}/negative_index.les"
printf 'var xs = [1.0, 2.0]\nvar i = 0\nwhile i <= xs.len() {\n  xs[i] = 0.5\n  i += 1\n}\n' \
  >"${WORK}/index_is_len.les"
for program in negative_index index_is_len; do
  expect "${program}: the run stops with the message" 1 "Index out of range" "${WORK}" \
    "${LESMA}" run --release "${program}.les"
  expect "${program}: compiled with --release" 0 "" "${WORK}" \
    "${LESMA}" compile --release "${program}.les" -o "${program}"
  expect "${program}: the executable stops with the message" 1 "Index out of range" "${WORK}" \
    "./${program}"
done

# --- The object cache is hit on a second build --------------------------------------------------
# A program's module must be the same IR every time: functions copied in from the stdlib's IR
# for inlining once declared what they use in pointer order, so the second build missed.
printf 'import thread\nlet t = thread.spawn(func() -> int { return 2 })\nprint(t.join())\n' \
  >"${WORK}/cached.les"
CACHE="${WORK}/object-cache"
(cd "${WORK}" && LESMA_CACHE_DIR="${CACHE}" "${LESMA}" run --release cached.les >/dev/null 2>&1)
first=$(ls "${CACHE}" 2>/dev/null | sort)
(cd "${WORK}" && LESMA_CACHE_DIR="${CACHE}" "${LESMA}" run --release cached.les >/dev/null 2>&1)
second=$(ls "${CACHE}" 2>/dev/null | sort)
ok=0
[ -n "${first}" ] && [ "${first}" = "${second}" ] && ok=1
report "a second --release build of the same program reuses its objects" "${ok}" \
  "first: ${first}"$'\n'"second: ${second}"

if [ "${fail_count}" -ne 0 ]; then
  echo "${fail_count} CLI test(s) failed"
  exit 1
fi
echo "All CLI tests passed"
