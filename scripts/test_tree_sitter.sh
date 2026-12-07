#!/bin/bash
# Checks the tree-sitter grammar (tools/tree-sitter-lesma) against the language: the committed
# parser is generated from grammar.js, the grammar's own tests pass (test/corpus, test/highlight),
# and every Lesma program in the repository parses without an error: the test programs, the
# standard library, the benchmarks, the docs' examples and the runnable code blocks of the docs.
#
# Usage: scripts/test_tree_sitter.sh     (needs the tree-sitter CLI: $TREE_SITTER, else on PATH)

set -euo pipefail

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" &>/dev/null && pwd)
REPO_ROOT=$(cd -- "${SCRIPT_DIR}/.." &>/dev/null && pwd)
GRAMMAR_DIR="${REPO_ROOT}/tools/tree-sitter-lesma"
TREE_SITTER="${TREE_SITTER:-tree-sitter}"

if ! command -v "${TREE_SITTER}" >/dev/null; then
  echo "tree-sitter CLI not found: install it (brew install tree-sitter-cli, cargo install" \
    "tree-sitter-cli or npm install -g tree-sitter-cli) or set TREE_SITTER" >&2
  exit 1
fi

cd "${GRAMMAR_DIR}"
scratch=$(mktemp -d)
trap 'rm -rf "${scratch}"' EXIT

# The CLI writes the same grammar.json and node-types.json from the same grammar.js, whatever
# its version (parser.c also records the generator's), so a change there means the committed
# parser is stale. ABI 14 loads in every editor that uses tree-sitter.
cp src/grammar.json src/node-types.json "${scratch}/"
"${TREE_SITTER}" generate --abi 14
if ! cmp -s src/grammar.json "${scratch}/grammar.json" ||
  ! cmp -s src/node-types.json "${scratch}/node-types.json"; then
  echo "FAIL: tools/tree-sitter-lesma/src was not generated from grammar.js; commit what" \
    "tree-sitter generate --abi 14 wrote there" >&2
  exit 1
fi

"${TREE_SITTER}" test

# The runnable ```les blocks of the docs (not the `nocheck` ones), one file each.
python3 - "${REPO_ROOT}/tools/docs/content" "${scratch}" <<'EOF'
import pathlib, re, sys
content, out = pathlib.Path(sys.argv[1]), pathlib.Path(sys.argv[2])
for page in content.rglob("*.mdx"):
    blocks = re.findall(r"^```les([^\n]*)\n(.*?)^```", page.read_text(), re.S | re.M)
    for i, (info, code) in enumerate(blocks):
        if "nocheck" not in info:
            (out / f"{page.stem}-{i}.les").write_text(code)
EOF

{
  find "${REPO_ROOT}/tests/lesma/success" "${REPO_ROOT}/tests/lesma/projects" \
    "${REPO_ROOT}/src/stdlib" "${REPO_ROOT}/benchmark" "${REPO_ROOT}/tools/docs/public/examples" \
    -name '*.les'
  find "${scratch}" -name '*.les'
} >"${scratch}/files.txt"

if ! "${TREE_SITTER}" parse --quiet --stat --paths "${scratch}/files.txt"; then
  echo "FAIL: the programs above do not parse with the tree-sitter grammar" >&2
  exit 1
fi
echo "tree-sitter grammar: ok ($(wc -l <"${scratch}/files.txt" | tr -d ' ') programs)"
