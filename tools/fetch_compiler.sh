#!/usr/bin/env bash
# Puts the pinned llvm-mingw in tools/llvm-mingw on Linux (x86_64), checked against its SHA-256. On Windows, extract the
# release's ucrt-x86_64 zip there instead.
set -euo pipefail
cd "$(dirname "$0")"
RELEASE=20251216 SHA256=db561734a05eb4a0695d5e901aadd6c1cda74bba4c9e102b677f81c6fd59849a
[ ! -d llvm-mingw ] || { echo "tools/llvm-mingw is already there"; exit 0; }
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT
curl -fsSLo "$WORK/archive" \
  "https://github.com/mstorsjo/llvm-mingw/releases/download/$RELEASE/llvm-mingw-$RELEASE-ucrt-ubuntu-22.04-x86_64.tar.xz"
echo "$SHA256  $WORK/archive" | sha256sum -c --quiet
mkdir "$WORK/files"
tar -xJf "$WORK/archive" -C "$WORK/files" --strip-components=1
mv "$WORK/files" llvm-mingw
echo "llvm-mingw $RELEASE is in tools/llvm-mingw"
