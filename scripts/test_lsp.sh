#!/bin/bash
# `lesma lsp` answers on stdin/stdout: the language server is part of the compiler executable, so
# this checks that a build has it and that it starts. Usage: test_lsp.sh [lesma]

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

# One LSP message: a Content-Length header (in bytes), a blank line, the JSON body.
message() {
  local LC_ALL=C
  printf 'Content-Length: %d\r\n\r\n%s' "${#1}" "$1"
}

# Runs a session: initialize (offering the encodings in $1, a JSON array or "null"), then the
# messages in $2, then shutdown (unless $3 is "no-shutdown") and exit. Sets output and status.
session() {
  local general=''
  if [ "$1" != null ]; then
    general="\"general\":{\"positionEncodings\":$1}"
  fi
  output=$({
    message "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"processId\":null,\"rootUri\":null,\"capabilities\":{${general}}}}"
    message '{"jsonrpc":"2.0","method":"initialized","params":{}}'
    for body in "${@:4}"; do
      message "${body}"
    done
    if [ "$3" != no-shutdown ]; then
      message '{"jsonrpc":"2.0","id":99,"method":"shutdown"}'
    fi
    message '{"jsonrpc":"2.0","method":"exit"}'
  } | "${LESMA}" lsp)
  status=$?
}

fail() {
  echo "FAIL: $1" >&2
  echo "${output}" >&2
  exit 1
}

expect() {
  for expected in "$@"; do
    [[ "${output}" == *"${expected}"* ]] || fail "the server's answers lack ${expected}"
  done
}

# The body of the answer to request $1 (the server writes JSON keys in no particular order).
answer() {
  local body
  while IFS= read -r body; do
    if [[ "${body}" =~ \"id\":$1[,}] ]]; then
      echo "${body}"
      return
    fi
  done < <(printf '%s' "${output}" | tr -d '\r' | sed 's/Content-Length/\nContent-Length/g' | grep '^{')
}

# Request $1's answer holds an LSP position at line $2, character $3.
expect_position() {
  local body
  body=$(answer "$1")
  [[ "${body}" =~ \{\"character\":$3,\"line\":$2\} || "${body}" =~ \{\"line\":$2,\"character\":$3\} ]] ||
    fail "the answer to request $1 has no position at line $2, character $3"
}

# A file whose second line has a two-byte character, a four-byte one (two UTF-16 code units) and
# then a use of `total`: its column differs in every encoding.
uri='file:///lsp-test/main.les'
source='let total = 1\nlet s = \"é😀\" + \"${total}\"\n'
open="{\"jsonrpc\":\"2.0\",\"method\":\"textDocument/didOpen\",\"params\":{\"textDocument\":{\"uri\":\"${uri}\",\"languageId\":\"lesma\",\"version\":1,\"text\":\"${source}\"}}}"
# References of `total` (at its declaration) include the use on line 1.
references="{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"textDocument/references\",\"params\":{\"textDocument\":{\"uri\":\"${uri}\"},\"position\":{\"line\":0,\"character\":5},\"context\":{\"includeDeclaration\":false}}}"

# A client that names no encoding gets UTF-16, the protocol's default; `shutdown` is answered and
# the server exits with 0.
session null "" "" "${open}" "${references}"
[ "${status}" -eq 0 ] || fail "lesma lsp exited with ${status} after shutdown"
expect '"capabilities"' '"positionEncoding":"utf-16"'
[[ "$(answer 99)" == *'"result":null'* ]] || fail "shutdown was not answered"
# `total` on line 1 comes after `let s = "` (9 characters), é (2 bytes, 1 UTF-16 unit, 1 code
# point), 😀 (4, 2, 1) and `" + "${` (7): byte 22, UTF-16 unit 19, code point 18.
expect_position 2 1 19

# The client's first encoding wins.
session '["utf-8","utf-16"]' "" "" "${open}" "${references}"
expect '"positionEncoding":"utf-8"'
expect_position 2 1 22
session '["utf-32","utf-8"]' "" "" "${open}" "${references}"
expect '"positionEncoding":"utf-32"'
expect_position 2 1 18

# `exit` without `shutdown` exits with 1.
session null "" no-shutdown
[ "${status}" -eq 1 ] || fail "lesma lsp exited with ${status} on exit without shutdown, not 1"

echo "lesma lsp: ok"
