#!/usr/bin/env bash
# Builds build/version.dll (the host) with the bundled llvm-mingw.
#   ./build.sh            build
#   ./build.sh install    build, then copy version.dll and plugins/ next to the game exe
#   ./build.sh pyrowave  build the optional PyroWave runtime DLL from pinned upstream source
# Every build also writes build/version.sym.dll: the same code unstripped, for tools/symbolize.py.
set -euo pipefail
cd "$(dirname "$0")"
if [ "${1:-}" = "pyrowave" ]; then
  exec bash tools/build_pyrowave.sh
fi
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
# Fetches one library's pinned release and builds it with CMake into build/<name>/<its library>: once, and again when the
# pin changes (delete build/<name> to rebuild it). Needs git, CMake and NASM, from PATH or extracted to tools/cmake and
# tools/nasm. On Linux the same llvm-mingw cross-compiles (its ubuntu release, in tools/llvm-mingw).
ROOT=$(pwd -W 2>/dev/null || pwd)
if [ "${OS:-}" = Windows_NT ]; then
  EXE=.exe
  CMAKE_PLATFORM=(-G "MinGW Makefiles" -DCMAKE_MAKE_PROGRAM="$ROOT/tools/llvm-mingw/bin/mingw32-make.exe")
else
  EXE=
  CMAKE_PLATFORM=(-G "Unix Makefiles" -DCMAKE_SYSTEM_NAME=Windows -DCMAKE_SYSTEM_PROCESSOR=AMD64)
fi
cmake_library() {   # name, tag, commit, repository, the library in its build, CMake options...
  local name=$1 tag=$2 commit=$3 url=$4 library=$5 dir=build/$1 cmake
  shift 5
  if [ -f "$dir/$(basename "$library")" ] && [ "$(cat "$dir/commit" 2>/dev/null)" = "$commit" ]; then return; fi
  cmake=$(command -v cmake || echo tools/cmake/bin/cmake.exe)
  rm -rf "$dir" && mkdir -p "$dir"
  git clone -q -c advice.detachedHead=false --depth 1 --branch "$tag" "$url" "$dir/src"
  [ "$(git -C "$dir/src" rev-parse HEAD)" = "$commit" ] || { echo "$name $tag is not commit $commit"; exit 1; }
  "$cmake" -S "$dir/src" -B "$dir/out" "${CMAKE_PLATFORM[@]}" \
    -DCMAKE_C_COMPILER="$ROOT/tools/llvm-mingw/bin/x86_64-w64-mingw32-clang$EXE" \
    -DCMAKE_CXX_COMPILER="$ROOT/tools/llvm-mingw/bin/x86_64-w64-mingw32-clang++$EXE" \
    -DCMAKE_BUILD_TYPE=Release -DBUILD_SHARED_LIBS=OFF "$@" > "$dir/configure.log"
  "$cmake" --build "$dir/out" -j "$(nproc)" > "$dir/build.log"
  cp "$dir/$library" "$dir/"
  echo "$commit" > "$dir/commit"
}
# SVT-AV1-HDR (BSD 3-Clause Clear), the recorder's AV1 software encoder: a fork of SVT-AV1 tuned for how the picture looks,
# with the same API.
SVT=build/svtav1
NASM=$(command -v nasm || echo tools/nasm/nasm.exe)
NASM="$(cd "$(dirname "$NASM")" && (pwd -W 2>/dev/null || pwd))/$(basename "$NASM")"
cmake_library svtav1 v4.3.1 421c65909eeb3703d5e8a7fda21a38374dc7565d https://github.com/juliobbv-p/svt-av1-hdr.git \
  src/Bin/Release/libSvtAv1Enc.a -DCMAKE_ASM_NASM_COMPILER="$NASM" -DBUILD_APPS=OFF -DBUILD_TESTING=OFF \
  -DEXCLUDE_HASH=ON -DSVT_AV1_LTO=OFF
# Opus (BSD), the recorder's other audio encoder.
OPUS=build/opus
cmake_library opus v1.6.1 22244de5a79bd1d6d623c32e72bf1954b56235be https://github.com/xiph/opus.git \
  out/libopus.a -DOPUS_BUILD_TESTING=OFF -DOPUS_BUILD_PROGRAMS=OFF
# FLAME (LGPL, third_party/flame), the recorder's MP3 encoder: compiled once; delete build/flame to rebuild it.
FLAME=third_party/flame
if [ ! -f build/flame/libflame.a ]; then
  rm -rf build/flame && mkdir -p build/flame
  printf '%s\n' $FLAME/libmp3lame/*.c $FLAME/libmp3lame/vector/*.c | xargs -P "$(nproc)" -I{} sh -c \
    'tools/llvm-mingw/bin/x86_64-w64-mingw32-clang -O3 -ffast-math -fomit-frame-pointer -w -DHAVE_CONFIG_H \
      -I'$FLAME' -I'$FLAME'/include -I'$FLAME'/libmp3lame -c {} -o build/flame/$(basename {} .c).o'
  tools/llvm-mingw/bin/llvm-ar rcs build/flame/libflame.a build/flame/*.o
fi
# One compiler per processor core.
printf '%s\n' src/host/*.cpp src/host/recorder/*.cpp src/proxy/exports.cpp | xargs -P "$(nproc)" -I{} sh -c \
  "$CXX $FLAGS -isystem $SVT/src/Source/API -isystem $FLAME/include -isystem $OPUS/src/include -c {} -o build/host/\$(basename {} .cpp).o"
$CXX -c src/proxy/exports.S -o build/host/exports_stubs.o
$CXX -shared -static -o build/version.sym.dll build/host/*.o build/as/*.o $SVT/libSvtAv1Enc.a build/flame/libflame.a $OPUS/libopus.a src/proxy/version.def -lkernel32 -luser32 -lws2_32 -lshell32 -lole32 -luuid -lwindowscodecs -lbcrypt -ld3d11 -lmfplat -lmfreadwrite -lmfuuid -lwmcodecdspuuid -lmmdevapi -lruntimeobject -lgdi32 -ld2d1 -ldwrite -ldxgi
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
  if [ -f build/pyrowave/libpyrowave-shared-1.dll ]; then
    cp build/pyrowave/libpyrowave-shared-1.dll "$GAME/libpyrowave-shared-1.dll"
    cp THIRD-PARTY-NOTICES.txt "$GAME/THIRD-PARTY-NOTICES.txt"
  fi
  echo "installed version.dll and the bundled plugins to $GAME"
fi
