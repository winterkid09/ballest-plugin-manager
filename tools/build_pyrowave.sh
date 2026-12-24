#!/usr/bin/env bash
# Builds build/pyrowave/libpyrowave-shared-1.dll, the optional PyroWave runtime, from pinned sources: on Windows, or on
# Linux with the same llvm-mingw. Run it as ./build.sh pyrowave.
set -euo pipefail

ROOT=$(cd "$(dirname "$0")/.." && pwd)
PYROWAVE_COMMIT=a32b05e03d70826b19d4d11ff74fe166ed74371b
GRANITE_COMMIT=53090429539bf3404250d18fe58db971f0907c04
SOURCE="$ROOT/build/pyrowave-src"
BUILD="$ROOT/build/pyrowave-build"
OUTPUT="$ROOT/build/pyrowave"
CC="$ROOT/tools/llvm-mingw/bin/x86_64-w64-mingw32-clang"
CXX="$CC++"
if [ "${OS:-}" = Windows_NT ]; then
  CC=$CC.exe CXX=$CXX.exe
  MAKE="$ROOT/tools/llvm-mingw/bin/mingw32-make.exe"
  GENERATOR=(-G "MinGW Makefiles" -DCMAKE_MAKE_PROGRAM="$MAKE")
else
  GENERATOR=(-G "Unix Makefiles")
fi
CMAKE=$(command -v cmake || echo "$ROOT/tools/cmake/bin/cmake.exe")

for tool in "$CMAKE" "$CC" "$CXX" ${MAKE:+"$MAKE"}; do
  [ -f "$tool" ] || { echo "missing build tool: $tool" >&2; exit 1; }
done

if [ -d "$SOURCE" ]; then
  [ -d "$SOURCE/.git" ] || { echo "$SOURCE exists but is not a git checkout" >&2; exit 1; }
  [ -z "$(git -C "$SOURCE" status --porcelain --untracked-files=no)" ] || {
    echo "$SOURCE has local changes; refusing to overwrite them" >&2
    exit 1
  }
  if [ -d "$SOURCE/Granite/.git" ]; then
    [ -z "$(git -C "$SOURCE/Granite" status --porcelain --untracked-files=no)" ] || {
      echo "$SOURCE/Granite has local changes; refusing to overwrite them" >&2
      exit 1
    }
  fi
else
  git clone -q https://github.com/Themaister/pyrowave.git "$SOURCE"
fi

git -C "$SOURCE" fetch -q origin "$PYROWAVE_COMMIT"
git -C "$SOURCE" checkout -q --detach "$PYROWAVE_COMMIT"
(cd "$SOURCE" && ./checkout_granite.sh)

actual_pyrowave=$(git -C "$SOURCE" rev-parse HEAD)
actual_granite=$(git -C "$SOURCE/Granite" rev-parse HEAD)
[ "$actual_pyrowave" = "$PYROWAVE_COMMIT" ] || { echo "unexpected PyroWave revision: $actual_pyrowave" >&2; exit 1; }
[ "$actual_granite" = "$GRANITE_COMMIT" ] || { echo "unexpected Granite revision: $actual_granite" >&2; exit 1; }

"$CMAKE" -S "$SOURCE" -B "$BUILD" "${GENERATOR[@]}" \
  -DCMAKE_C_COMPILER="$CC" \
  -DCMAKE_CXX_COMPILER="$CXX" \
  -DCMAKE_SYSTEM_NAME=Windows \
  -DCMAKE_SYSTEM_PROCESSOR=x86_64 \
  -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_RUNTIME_OUTPUT_DIRECTORY="$BUILD/bin" \
  -DCMAKE_SHARED_LINKER_FLAGS=-static \
  -DPYROWAVE_DEVEL=OFF \
  -DPYROWAVE_UTILS=OFF
"$CMAKE" --build "$BUILD" --target pyrowave-shared --parallel

DLL="$BUILD/bin/libpyrowave-shared-1.dll"
[ -f "$DLL" ] || { echo "PyroWave build did not produce $DLL" >&2; exit 1; }
mkdir -p "$OUTPUT"
cp "$DLL" "$OUTPUT/libpyrowave-shared-1.dll"
echo "built $OUTPUT/libpyrowave-shared-1.dll from PyroWave $PYROWAVE_COMMIT"
