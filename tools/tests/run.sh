#!/usr/bin/env bash
# Offline tests (no game): builds the host first, then
#   asrun          builds tools/tests/asrun (runs a plugin's script tests without the game: asrun <plugin> <test.as>)
#   ascheck        compiles every plugin folder given (default: the bundled ones) against the host's real API
#   models_test    parses model texts: material statements (game materials, set, animate, plugin assets), rigs
#   codec_test     round-trips bounded packed text and verifies its digest and refusal cases
#   modcontainer_test  the gate on plugin-shipped cooked containers (set MOD_UTOC and MOD_NAME, else skipped)
#   release_files_test the registry's release_files rules (review_guard.py, registry.py)
#   ghostdata_test parses the ghost replays the game cached and checks their routes against a reference
#                  (needs the game's GhostSwarmCache and a ghosts.js from Will's viewer: skipped when missing)
#   tools/tests/run.sh [plugin folder]...
set -euo pipefail
cd "$(dirname "$0")/../.."
./build.sh > /dev/null
CXX=tools/llvm-mingw/bin/x86_64-w64-mingw32-clang++
AS=third_party/angelscript
LIBS="build/svtav1/libSvtAv1Enc.a -lkernel32 -luser32 -lws2_32 -lshell32 -lole32 -luuid -lwindowscodecs -lbcrypt -ld3d11 -lmfplat -lmfreadwrite -lmfuuid -lwmcodecdspuuid -lmmdevapi -lruntimeobject"
OBJS=$(ls build/host/*.o | grep -v "/main.o\|/exports.o\|/exports_stubs.o")
$CXX -std=c++20 -O1 -isystem $AS/include -isystem $AS/add_on -c tools/tests/ascheck.cpp -o build/ascheck.o
$CXX -static -o build/ascheck.exe build/ascheck.o $OBJS build/as/*.o $LIBS
$CXX -std=c++20 -O1 -isystem $AS/include -isystem $AS/add_on -c tools/tests/asrun.cpp -o build/asrun.o
$CXX -static -o build/asrun.exe build/asrun.o $OBJS build/as/*.o $LIBS
$CXX -std=c++20 -O1 -isystem $AS/include -isystem $AS/add_on -c tools/tests/codec_test.cpp -o build/codec_test.o
$CXX -static -o build/codec_test.exe build/codec_test.o $OBJS build/as/*.o $LIBS
build/codec_test.exe
$CXX -std=c++20 -O1 -static -o build/recording_test.exe tools/tests/recording_test.cpp -lshell32
build/recording_test.exe
$CXX -std=c++20 -O1 -static -o build/buffered_stream_test.exe tools/tests/buffered_stream_test.cpp build/host/buffered_stream.o -lole32 -luuid
build/buffered_stream_test.exe
$CXX -std=c++20 -O1 -isystem $AS/include -isystem $AS/add_on -c tools/tests/models_test.cpp -o build/models_test.o
$CXX -static -o build/models_test.exe build/models_test.o $OBJS build/as/*.o $LIBS
build/models_test.exe
$CXX -std=c++20 -O1 -static -o build/modcontainer_test.exe tools/tests/modcontainer_test.cpp src/host/modcontainer.cpp
build/modcontainer_test.exe
python tools/tests/release_files_test.py
$CXX -std=c++17 -O2 -static -o build/ghostdata_test.exe tools/tests/ghostdata_test.cpp src/host/ghostdata.cpp src/host/json.cpp
if [ $# -eq 0 ]; then set -- plugins/*/; fi
build/ascheck.exe "$@" | grep -v "info: Compiling"
if [ "${RECORDING_TEST:-0}" = 1 ]; then
  $CXX -std=c++20 -O2 -static -o build/native_capture_test.exe tools/tests/native_capture_test.cpp build/host/native_capture.o build/host/svt_av1.o build/host/buffered_stream.o build/host/mkv.o $LIBS -lwinmm -lgdi32
  build/native_capture_test.exe 320 180 24 mp4
  build/native_capture_test.exe 320 180 24 mkv
  build/native_capture_test.exe 320 180 24 mp4 2 av1
  build/native_capture_test.exe 320 180 24 mkv 2 av1
  build/native_capture_test.exe 320 180 24 mkv 2 raw
  $CXX -std=c++20 -O2 -static -o build/vmaf_capture_test.exe tools/tests/vmaf_capture_test.cpp build/host/native_capture.o build/host/svt_av1.o build/host/buffered_stream.o build/host/mkv.o $LIBS -lwinmm -lgdi32
  if [ "${VMAF_CAPTURE_TEST:-0}" = 1 ]; then
    build/vmaf_capture_test.exe "${VMAF_WIDTH:-1280}" "${VMAF_HEIGHT:-720}" "${VMAF_FPS:-60}" "${VMAF_MBPS:-3}" "${VMAF_SECONDS:-8}"
  fi
fi
CACHE="$LOCALAPPDATA/Ballest/Saved/GhostSwarmCache/v1"
REF="${GHOSTS_JS:-}"
if [ -d "$CACHE" ] && [ -n "$REF" ]; then
  for dir in "$CACHE"/*/; do build/ghostdata_test.exe "$(cygpath -w "$dir")" "$REF" | tail -1; done
else
  echo "ghostdata_test skipped (set GHOSTS_JS to Will's ghosts.js, with the game's ghost cache present)"
fi
