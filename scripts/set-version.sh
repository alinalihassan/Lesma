#!/bin/bash
# Sets the Lesma version (vcpkg.json's "version", which CMake reads as the project version and
# `lesma --version` prints). Used by the release workflow: scripts/set-version.sh 0.19.0
set -euo pipefail
cd "$(dirname "$0")/.."
version=${1:?usage: scripts/set-version.sh MAJOR.MINOR.PATCH}
if ! [[ "$version" =~ ^[0-9]+\.[0-9]+\.[0-9]+$ ]]; then
  echo "'$version' is not a MAJOR.MINOR.PATCH version" >&2
  exit 1
fi
# Only the package's own "version" (the first one): dependencies use "version>=".
VERSION=$version perl -pi -e 's/"version": "[^"]*"/"version": "$ENV{VERSION}"/ if !$done && ($done = /"version": "/)' vcpkg.json
grep -q "\"version\": \"$version\"" vcpkg.json
