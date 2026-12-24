#!/usr/bin/env bash
# Puts what players install into build/release: the recording build, its PyroWave runtime, the bundled plugins, PB
# Recorder and the licences.
#   tools/package.sh           build/release/ballest-pb-recorder-<version>.zip and its .sha256, for a GitHub release of
#                              PB Recorder (install.sh downloads them)
#   tools/package.sh folder    only the folder build/release/files (what ./install.sh --from-build installs)
# Needs ./build.sh and ./build.sh pyrowave run first, and ballest-PB-recorder checked out next to this repo (or its folder in
# PB_RECORDER_DIR). The version is the one in PB Recorder's info.toml.
set -euo pipefail
cd "$(dirname "$0")/.."
RECORDER=${PB_RECORDER_DIR:-../ballest-PB-recorder}
OUT=build/release FILES=build/release/files
fail() { printf 'package: %s\n' "$*" >&2; exit 1; }

[ -f build/version.dll ] || fail "no build/version.dll; run ./build.sh first"
PYROWAVE=build/pyrowave/libpyrowave-shared-1.dll
if [ ! -f "$PYROWAVE" ]; then
  [ "${1:-}" = folder ] || fail "no $PYROWAVE; run ./build.sh pyrowave first"
  echo "note: without PyroWave (./build.sh pyrowave builds it)" >&2
fi
if [ ! -f "$RECORDER/info.toml" ]; then
  [ "${1:-}" = folder ] || fail "no PB Recorder in $RECORDER"
  echo "note: without PB Recorder (not found in $RECORDER)" >&2
fi

rm -rf "$OUT"
mkdir -p "$FILES/plugins"
cp build/version.dll THIRD-PARTY-NOTICES.txt "$FILES/"
cp LICENSE "$FILES/LICENSE.txt"
[ ! -f "$PYROWAVE" ] || cp "$PYROWAVE" "$FILES/"
cp -r plugins/hello-world plugins/plugin-manager "$FILES/plugins/"
if [ -f "$RECORDER/info.toml" ]; then
  mkdir "$FILES/plugins/pb-recorder"
  # the scripts info.toml lists, in their folders
  sed -n 's/^files = \[\(.*\)\].*/\1/p' "$RECORDER/info.toml" | tr -d '\r" ' | tr ',' '\n' | while IFS= read -r file; do
    mkdir -p "$FILES/plugins/pb-recorder/$(dirname "$file")"
    cp "$RECORDER/$file" "$FILES/plugins/pb-recorder/$file"
  done
  cp "$RECORDER/info.toml" "$RECORDER/LICENSE" "$FILES/plugins/pb-recorder/"
fi
[ "${1:-}" != folder ] || exit 0

VERSION=$(sed -n 's/^version = "\(.*\)".*/\1/p' "$RECORDER/info.toml")
ZIP=ballest-pb-recorder-$VERSION.zip
PYTHON=$(command -v python3 || command -v python) || fail "needs Python to write the zip"
(cd "$FILES" && "$PYTHON" -m zipfile -c "../$ZIP" ./*)
(cd "$OUT" && sha256sum "$ZIP" > "$ZIP.sha256")
echo "packed $OUT/$ZIP"
