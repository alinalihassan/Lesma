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

# One LSP message: a Content-Length header, a blank line, the JSON body.
message() {
  printf 'Content-Length: %d\r\n\r\n%s' "${#1}" "$1"
}

output=$({
  message '{"jsonrpc":"2.0","id":1,"method":"initialize","params":{"processId":null,"rootUri":null,"capabilities":{}}}'
  message '{"jsonrpc":"2.0","method":"initialized","params":{}}'
  message '{"jsonrpc":"2.0","method":"exit"}'
} | "${LESMA}" lsp)
status=$?

if [ "${status}" -ne 0 ]; then
  echo "FAIL: lesma lsp exited with ${status}" >&2
  exit 1
fi
for expected in '"id":1' '"capabilities"' '"positionEncoding":"utf-8"'; do
  if [[ "${output}" != *"${expected}"* ]]; then
    echo "FAIL: the initialize response lacks ${expected}:" >&2
    echo "${output}" >&2
    exit 1
  fi
done
echo "lesma lsp: ok"
