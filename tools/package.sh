#!/usr/bin/env bash
# Puts what players install into build/release: the recording build, its PyroWave runtime, the bundled plugins and the
# licences. PB Recorder isn't in it: players get it from the plugin manager's browse page.
#   tools/package.sh           build/release/ballest-plugin-manager.zip and its .sha256 (install.sh downloads them) and
#                              version.dll (the in-game update downloads it), for a GitHub release of this repository
#   tools/package.sh folder    only the folder build/release/files (what ./install.sh --from-build installs)
# Needs ./build.sh and ./build.sh pyrowave run first.
set -euo pipefail
cd "$(dirname "$0")/.."
OUT=build/release FILES=build/release/files
fail() { printf 'package: %s\n' "$*" >&2; exit 1; }

[ -f build/version.dll ] || fail "no build/version.dll; run ./build.sh first"
PYROWAVE=build/pyrowave/libpyrowave-shared-1.dll
if [ ! -f "$PYROWAVE" ]; then
  [ "${1:-}" = folder ] || fail "no $PYROWAVE; run ./build.sh pyrowave first"
  echo "note: without PyroWave (./build.sh pyrowave builds it)" >&2
fi

rm -rf "$OUT"
mkdir -p "$FILES/plugins"
cp build/version.dll THIRD-PARTY-NOTICES.txt "$FILES/"
cp LICENSE "$FILES/LICENSE.txt"
[ ! -f "$PYROWAVE" ] || cp "$PYROWAVE" "$FILES/"
cp -r plugins/hello-world plugins/plugin-manager "$FILES/plugins/"
[ "${1:-}" != folder ] || exit 0

ZIP=ballest-plugin-manager.zip
PYTHON=$(command -v python3 || command -v python) || fail "needs Python to write the zip"
(cd "$FILES" && "$PYTHON" -m zipfile -c "../$ZIP" ./*)
(cd "$OUT" && sha256sum "$ZIP" > "$ZIP.sha256")
cp build/version.dll "$OUT/"
echo "packed $OUT/$ZIP and $OUT/version.dll"
