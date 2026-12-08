#!/usr/bin/env bash
# Builds build/version.dll (the host) with the bundled llvm-mingw.
#   ./build.sh            build
#   ./build.sh install    build, then copy version.dll and plugins/ next to the game exe
# Every build also writes build/version.sym.dll: the same code unstripped, for tools/symbolize.py.
set -euo pipefail
cd "$(dirname "$0")"
CXX=tools/llvm-mingw/bin/x86_64-w64-mingw32-clang++
AS=third_party/angelscript
# Strict warnings for our code; AngelScript is a system include so its own warnings stay out of the way.
FLAGS="-std=c++20 -O2 -g1 -Wall -Wextra -Wshadow -Wconversion -Wno-sign-conversion -isystem $AS/include -isystem $AS/add_on"
mkdir -p build/as build/host
# AngelScript is compiled once; delete build/as to rebuild it.
if [ ! -f build/as/.done ]; then
  for f in $AS/source/*.cpp $AS/add_on/scriptstdstring/scriptstdstring.cpp $AS/add_on/scriptstdstring/scriptstdstring_utils.cpp $AS/add_on/scriptarray/scriptarray.cpp $AS/add_on/scriptbuilder/scriptbuilder.cpp; do
    $CXX -std=c++17 -O2 -w -I$AS/include -c "$f" -o build/as/$(basename "$f" .cpp).o
  done
  touch build/as/.done
fi
rm -f build/host/*.o                  # no stale objects from renamed or removed sources
# SVT-AV1 (BSD 3-Clause Clear), the recorder's AV1 software encoder: built once from its pinned release source; delete
# build/svtav1 to rebuild it. Needs git, CMake and NASM, from PATH or extracted to tools/cmake and tools/nasm.
SVT_TAG=v4.3.0
SVT_COMMIT=e3d63405f9ba8219913a7276c2c47d10e5d022fe
SVT=build/svtav1
if [ ! -f $SVT/libSvtAv1Enc.a ]; then
  CMAKE=$(command -v cmake || echo tools/cmake/bin/cmake.exe)
  NASM=$(command -v nasm || echo tools/nasm/nasm.exe)
  ROOT=$(pwd -W 2>/dev/null || pwd)
  rm -rf $SVT && mkdir -p $SVT
  git clone -q -c advice.detachedHead=false --depth 1 --branch $SVT_TAG https://gitlab.com/AOMediaCodec/SVT-AV1.git $SVT/src
  [ "$(git -C $SVT/src rev-parse HEAD)" = "$SVT_COMMIT" ] || { echo "SVT-AV1 $SVT_TAG is not commit $SVT_COMMIT"; exit 1; }
  "$CMAKE" -S $SVT/src -B $SVT/out -G "MinGW Makefiles" -DCMAKE_MAKE_PROGRAM="$ROOT/tools/llvm-mingw/bin/mingw32-make.exe" \
    -DCMAKE_C_COMPILER="$ROOT/tools/llvm-mingw/bin/x86_64-w64-mingw32-clang.exe" \
    -DCMAKE_CXX_COMPILER="$ROOT/tools/llvm-mingw/bin/x86_64-w64-mingw32-clang++.exe" \
    -DCMAKE_ASM_NASM_COMPILER="$(cd "$(dirname "$NASM")" && (pwd -W 2>/dev/null || pwd))/$(basename "$NASM")" \
    -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF -DBUILD_APPS=OFF -DBUILD_TESTING=OFF -DEXCLUDE_HASH=ON \
    -DSVT_AV1_LTO=OFF > $SVT/configure.log
  "$CMAKE" --build $SVT/out -j "$(nproc)" > $SVT/build.log
  cp $SVT/src/Bin/Release/libSvtAv1Enc.a $SVT/
fi
for f in src/host/*.cpp src/proxy/exports.cpp; do
  $CXX $FLAGS -isystem $SVT/src/Source/API -c "$f" -o build/host/$(basename "$f" .cpp).o
done
$CXX -c src/proxy/exports.S -o build/host/exports_stubs.o
$CXX -shared -static -o build/version.sym.dll build/host/*.o build/as/*.o $SVT/libSvtAv1Enc.a src/proxy/version.def -lkernel32 -luser32 -lws2_32 -lshell32 -lole32 -luuid -lwindowscodecs -lbcrypt -ld3d11 -lmfplat -lmfreadwrite -lmfuuid -lwmcodecdspuuid -lmmdevapi -lruntimeobject
tools/llvm-mingw/bin/llvm-strip -o build/version.dll build/version.sym.dll
echo "built build/version.dll ($(stat -c %s build/version.dll) bytes)"
if [ "${1:-}" = "install" ]; then
  # The game's Binaries\Win64 folder; set BALLEST_GAME_DIR if Steam keeps it somewhere else.
  GAME="${BALLEST_GAME_DIR:-/c/Program Files (x86)/Steam/steamapps/common/Ballest of Them All/Ballest/Binaries/Win64}"
  cp build/version.dll "$GAME/version.dll"
  # Only the plugins that ship with the host are replaced: ones installed from the registry, and the kill switch
  # (plugins/DISABLED), stay as they are.
  mkdir -p "$GAME/plugins"
  for dir in plugins/*/; do
    name=$(basename "$dir")
    rm -rf "$GAME/plugins/$name" && cp -r "$dir" "$GAME/plugins/$name"
  done
  echo "installed version.dll and the bundled plugins to $GAME"
fi
