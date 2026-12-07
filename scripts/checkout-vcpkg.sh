#!/bin/bash
# Checks out the vcpkg submodule as CI needs it, fast: a treeless partial clone of the pinned commit
# (commits only; git fetches the trees vcpkg reads on demand), about 8 s where the full history
# takes about 45. vcpkg needs the history, not just the commit, because the builtin-baseline makes
# it check out older port versions. Run from the repository root after a checkout without
# submodules.
set -euo pipefail
cd "$(dirname "$0")/.."
commit=$(git rev-parse HEAD:vcpkg)
url=$(git config -f .gitmodules submodule.vcpkg.url)
rm -rf vcpkg
git init -q vcpkg
git -C vcpkg remote add origin "$url"
git -C vcpkg fetch -q --filter=tree:0 origin "$commit"
git -C vcpkg checkout -q --detach FETCH_HEAD
echo "vcpkg at $commit (treeless clone)"
