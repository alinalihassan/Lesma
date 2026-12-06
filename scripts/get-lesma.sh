#!/bin/bash

# Parse command-line flags
NON_INTERACTIVE=0
while [ "$#" -gt 0 ]; do
  case "$1" in
    --non-interactive)
      NON_INTERACTIVE=1
      shift
      ;;
    *)
      echo "Unknown flag: $1"
      exit 1
      ;;
  esac
done

ask() {
  if [ "$NON_INTERACTIVE" -eq 1 ]; then
    return 0
  fi

  while true; do
    read -rp "$1 [Y/n] " answer
    case $(echo "$answer" | tr "[A-Z]" "[a-z]") in
      y|yes|"" ) return 0;;
      n|no     ) return 1;;
    esac
  done
}

# Exit if any command fails
set -e

# The release archive for this machine: Lesma-<system>-<processor>.tar.gz, as CPack names it
# (Lesma-Darwin-arm64, Lesma-Linux-x86_64, ...).
case $(uname -s) in
  Linux | Darwin)
    SYSTEM=$(uname -s)
    ;;
  *)
    echo "Lesma is not yet supported on Windows or other operating systems."
    exit 1
    ;;
esac
PROCESSOR=$(uname -m)
ARCHIVE="Lesma-${SYSTEM}-${PROCESSOR}.tar.gz"

# Download the latest release's archive for the platform
echo "Downloading the latest Lesma release"
RELEASE_URL=$(curl -fsSL https://api.github.com/repos/alinalihassan/Lesma/releases/latest \
  | grep "browser_download_url.*/${ARCHIVE}\"" \
  | cut -d '"' -f 4 \
  | head -n 1)
if [ -z "$RELEASE_URL" ]; then
  echo "The latest release has no archive for this machine (${ARCHIVE})."
  echo "Build Lesma from source instead: https://github.com/alinalihassan/Lesma#readme"
  exit 1
fi
curl -fsSL -o "$ARCHIVE" "$RELEASE_URL"

# Create Directory
echo "Creating directory at $HOME/.lesma"
mkdir -p "$HOME/.lesma"

# Untar in .lesma folder and remove tmp files
echo "Unzipped binary and standard library files"
for z in Lesma-*.tar.gz; do
  tar -xf "$z" --strip-components=1 -C "$HOME/.lesma"
  rm "$z"
done

# Add directory to PATH
if [[ ":$PATH:" == *":$HOME/.lesma/bin:"* ]]; then
  echo "Lesma already in PATH"
else
  if ask "Would you like to add Lesma to PATH?" >/dev/null; then
    if [ -f "$HOME/.bashrc" ]; then
      echo "export PATH=\$PATH:\$HOME/.lesma/bin" >> "$HOME/.bashrc"
      echo "Added Lesma to PATH in .bashrc, please run 'source ~/.bashrc' to reload shell"
    fi

    if [ -f "$HOME/.zshrc" ]; then
      echo "export PATH=\$PATH:\$HOME/.lesma/bin" >> "$HOME/.zshrc"
      echo "Added Lesma to PATH in .zshrc, please run 'source ~/.zshrc' to reload shell"
    fi

    if [[ ! -f "$HOME/.zshrc" && ! -f "$HOME/.bashrc" ]]; then
      echo "No suitable shell found, please add $HOME/.lesma to PATH"
    fi
  fi
fi
