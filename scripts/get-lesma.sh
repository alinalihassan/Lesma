#!/bin/bash
# Installs a Lesma release into ~/.lesma (bin/lesma, lib/lesma, stdlib), replacing any earlier one,
# and offers to add ~/.lesma/bin to PATH.
#
#   get-lesma.sh                     # the latest release
#   get-lesma.sh --version v1.1.0    # a given release
#   get-lesma.sh --non-interactive   # add to PATH without asking
set -euo pipefail

REPO=alinalihassan/Lesma
NON_INTERACTIVE=0
VERSION=latest
while [ "$#" -gt 0 ]; do
  case "$1" in
    --non-interactive) NON_INTERACTIVE=1; shift ;;
    --version) VERSION=${2:?--version needs a tag, such as v1.1.0}; shift 2 ;;
    *) echo "Unknown flag: $1"; exit 1 ;;
  esac
done

ask() {
  if [ "$NON_INTERACTIVE" -eq 1 ]; then
    return 0
  fi
  while true; do
    read -rp "$1 [Y/n] " answer || answer=
    case $(echo "$answer" | tr "[:upper:]" "[:lower:]") in
      y|yes|"") return 0 ;;
      n|no) return 1 ;;
    esac
  done
}

# The release archive for this machine: Lesma-<system>-<processor>.tar.gz, as CPack names it
# (Lesma-Darwin-arm64, Lesma-Linux-x86_64, Lesma-Linux-aarch64).
case $(uname -s) in
  Linux | Darwin) SYSTEM=$(uname -s) ;;
  *) echo "Lesma runs on macOS and Linux only."; exit 1 ;;
esac
PROCESSOR=$(uname -m)
[ "$PROCESSOR" = arm64 ] && [ "$SYSTEM" = Linux ] && PROCESSOR=aarch64
ARCHIVE="Lesma-${SYSTEM}-${PROCESSOR}.tar.gz"

if [ "$VERSION" = latest ]; then
  BASE="https://github.com/${REPO}/releases/latest/download"
else
  BASE="https://github.com/${REPO}/releases/download/${VERSION}"
fi

WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

echo "Downloading ${ARCHIVE} (${VERSION})"
if ! curl -fsSL -o "$WORK/$ARCHIVE" "$BASE/$ARCHIVE"; then
  echo "The release has no archive for this machine (${ARCHIVE})."
  echo "Build Lesma from source instead: https://lesma.dev/docs/getting-started/build-from-source"
  exit 1
fi

# Every release publishes SHA256SUMS beside its archives.
if curl -fsSL -o "$WORK/SHA256SUMS" "$BASE/SHA256SUMS"; then
  expected=$(grep " ${ARCHIVE}\$" "$WORK/SHA256SUMS" | cut -d ' ' -f 1)
  if command -v sha256sum > /dev/null; then
    actual=$(sha256sum "$WORK/$ARCHIVE" | cut -d ' ' -f 1)
  else
    actual=$(shasum -a 256 "$WORK/$ARCHIVE" | cut -d ' ' -f 1)
  fi
  if [ -z "$expected" ] || [ "$expected" != "$actual" ]; then
    echo "The archive's checksum does not match the release's SHA256SUMS; nothing was installed."
    exit 1
  fi
fi

# Replace the previous installation, keeping the object cache and anything else in ~/.lesma.
echo "Installing into $HOME/.lesma"
mkdir -p "$HOME/.lesma"
rm -rf "$HOME/.lesma/bin" "$HOME/.lesma/lib" "$HOME/.lesma/stdlib"
tar -xzf "$WORK/$ARCHIVE" --strip-components=1 -C "$HOME/.lesma"
"$HOME/.lesma/bin/lesma" --version | sed 's/^/Installed Lesma /'

if [[ ":$PATH:" == *":$HOME/.lesma/bin:"* ]]; then
  exit 0
fi
if ask "Add Lesma to PATH?"; then
  added=0
  for rc in "$HOME/.bashrc" "$HOME/.zshrc"; do
    if [ -f "$rc" ]; then
      echo 'export PATH="$PATH:$HOME/.lesma/bin"' >> "$rc"
      echo "Added Lesma to PATH in $rc; open a new shell or run: source $rc"
      added=1
    fi
  done
  if [ "$added" -eq 0 ]; then
    echo "No ~/.bashrc or ~/.zshrc found: add $HOME/.lesma/bin to your PATH."
  fi
fi
