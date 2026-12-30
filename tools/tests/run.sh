#!/usr/bin/env bash
# Offline tests (no game): builds the host first, then builds every test at once and runs them. On Linux the tests run
# under Wine (Debian and Ubuntu: apt install wine64).
#   ascheck        compiles every plugin folder given (default: the bundled ones) against the host's real API
#   asrun          runs a plugin's script tests without the game: here PB Recorder's, when it is checked out next to this repo
#   models_test    parses model texts: material statements (game materials, set, animate, plugin assets), rigs
#   codec_test     round-trips bounded packed text and verifies its digest and refusal cases
#   modcontainer_test  the gate on plugin-shipped cooked containers (set MOD_UTOC and MOD_NAME, else skipped)
#   release_files_test the registry's release_files rules (review_guard.py, registry.py)
#   ghostdata_test parses the ghost replays the game cached and checks their routes against a reference
#                  (needs the game's GhostSwarmCache and a ghosts.js from Will's viewer: skipped when missing)
#   the rest       the recorder (src/host/recorder): each test's first lines say what it checks
#   tools/tests/run.sh [plugin folder]...
# RECORDING_TEST=1 also records a real window (needs Windows and a graphics card); VMAF_CAPTURE_TEST=1 measures that.
set -euo pipefail
cd "$(dirname "$0")/../.."
./build.sh > /dev/null
export CXX=tools/llvm-mingw/bin/x86_64-w64-mingw32-clang++
AS=third_party/angelscript
O=build/host T=tools/tests OUT=build/tests
LIBS="build/svtav1/libSvtAv1Enc.a build/flame/libflame.a build/opus/libopus.a -lkernel32 -luser32 -lws2_32 -lshell32 -lole32 -luuid -lwindowscodecs -lbcrypt -ld3d11 -lmfplat -lmfreadwrite -lmfuuid -lwmcodecdspuuid -lmmdevapi -lruntimeobject -lgdi32 -ld2d1 -ldwrite -ldxgi"
INCLUDES="-isystem $AS/include -isystem $AS/add_on -isystem build/svtav1/src/Source/API -isystem build/opus/src/include"
mkdir -p $OUT/log

# The whole host but its entry points and the objects named: a test brings its own version of those.
host_without() {
  local skip="main|exports|exports_stubs" name
  for name in "$@"; do skip="$skip|$name"; done
  ls $O/*.o | grep -vE "/($skip)\.o$" | tr '\n' ' '
  echo "build/as/*.o"
}
HOST=$(host_without)
CAPTURE=$(for part in native_capture capture_loop reencode frame_scaler video_encoder game_audio capture_check window_capture \
  capture_format_utils svt_av1 audio_encoder buffered_stream mkv pyrowave_mkv_reader history kept_frames history_preview json input_overlay playback_inlay; do echo "$O/$part.o"; done | tr '\n' ' ')

# Runs a Windows program: as it is on Windows, under Wine elsewhere. Wine gets an environment of its own, since a
# large one (a CI runner's) can crash it.
if [ "${OS:-}" = Windows_NT ]; then
  run_exe() { "$@"; }
else
  WINE=$(command -v wine64 || echo /usr/lib/wine/wine64)
  WINE_HOME=$PWD/build/wine
  mkdir -p "$WINE_HOME/run"
  run_exe() { env -i HOME="$WINE_HOME" WINEPREFIX="$WINE_HOME/prefix" XDG_RUNTIME_DIR="$WINE_HOME/run" WINEDEBUG=-all PATH=/usr/bin:/bin "$WINE" "$@"; }
  run_exe wineboot -i > /dev/null 2>&1 || true        # makes the prefix once, before the tests share it
fi

FAILED=()
finish() {   # name, exit code: prints a passed test's last line, a failed one's whole output
  if [ "$2" = 0 ]; then echo "ok    $1: $(tail -1 "$OUT/log/$1.txt" | tr -d '\r')"
  else echo "FAIL  $1"; sed 's/^/      /' "$OUT/log/$1.txt"; FAILED+=("$1"); fi
}

# --- build -----------------------------------------------------------------------------------------------------------
BUILDS=()
program() { BUILDS+=("$CXX -std=c++20 -O1 -static $INCLUDES -o $OUT/$1.exe $T/$1.cpp $2 $LIBS"); }    # name, objects and sources
program ascheck "$HOST"
program asrun "$HOST"
program codec_test "$HOST"
program models_test "$HOST"
program modcontainer_test "src/host/modcontainer.cpp"
program ghostdata_test "$O/ghostdata.o $O/json.o"
program reencode_segments_test "$HOST"
program pyrowave_capability_test "$HOST"
program pyrowave_mkv_reader_test "$HOST"
program audio_encoder_test "$HOST"
program history_test "$(host_without log)"
program close_guard_test "$(host_without log)"
program intro_test "$(host_without reencode)"
program reencode_pause_test "$(host_without reencode log)"
program recording_test "$O/history.o $O/kept_frames.o $O/json.o $O/audio_encoder.o"
program capture_stop_test "src/host/recorder/capture_loop.cpp $O/history.o $O/kept_frames.o $O/json.o $O/buffered_stream.o $O/capture_format_utils.o $O/input_overlay.o $O/playback_inlay.o"
program buffered_stream_test "$O/buffered_stream.o"
program capture_format_utils_test "$O/capture_format_utils.o"
program input_overlay_test "$O/input_overlay.o $O/capture_format_utils.o"
program placement_test ""
program playback_rules_test ""
program playback_inlay_test "$O/playback_inlay.o $O/capture_format_utils.o"
program run_time_test ""
program record_check_test "$O/record_check.o"
program status_window_test "$(host_without status_window)"
program hitch_watch_test ""
program left_behind_test ""
program reencode_plan_test ""
program reencode_search_test ""
program encoder_support_test ""
if [ "${RECORDING_TEST:-0}" = 1 ]; then
  program native_capture_test "$CAPTURE -lwinmm"
  program vmaf_capture_test "$CAPTURE -lwinmm"
fi
printf '%s\0' "${BUILDS[@]}" | xargs -0 -P "$(nproc)" -I{} sh -c '{}'

# --- run -------------------------------------------------------------------------------------------------------------
TESTS="codec_test models_test modcontainer_test reencode_segments_test pyrowave_capability_test pyrowave_mkv_reader_test
  audio_encoder_test history_test close_guard_test intro_test reencode_pause_test recording_test capture_stop_test buffered_stream_test
  capture_format_utils_test input_overlay_test placement_test playback_rules_test playback_inlay_test run_time_test record_check_test status_window_test hitch_watch_test left_behind_test reencode_plan_test reencode_search_test encoder_support_test"
# One at a time: some of them check that something waits only so long.
for name in $TESTS; do
  code=0; run_exe $OUT/$name.exe > $OUT/log/$name.txt 2>&1 || code=$?
  finish $name $code
done
PYTHON=$(command -v python || command -v python3)
code=0; "$PYTHON" $T/release_files_test.py > $OUT/log/release_files_test.txt 2>&1 || code=$?
finish release_files_test $code
if [ $# -eq 0 ]; then
  set -- plugins/*/
  [ -d ../ballest-PB-Recorder ] && set -- "$@" ../ballest-PB-Recorder
fi
code=0; run_exe $OUT/ascheck.exe "$@" > $OUT/log/ascheck.txt 2>&1 || code=$?
finish ascheck $code
if [ -d ../ballest-PB-Recorder ]; then
  code=0; run_exe $OUT/asrun.exe ../ballest-PB-Recorder $T/pb_recorder_test.as > $OUT/log/asrun.txt 2>&1 || code=$?
  finish asrun $code
fi
if [ "${RECORDING_TEST:-0}" = 1 ]; then
  for options in "24 mp4" "24 mkv" "24 mp4 2 av1" "24 mkv 2 av1" "24 mkv 2 raw"; do
    run_exe $OUT/native_capture_test.exe 320 180 $options
  done
  if [ "${VMAF_CAPTURE_TEST:-0}" = 1 ]; then
    run_exe $OUT/vmaf_capture_test.exe "${VMAF_WIDTH:-1280}" "${VMAF_HEIGHT:-720}" "${VMAF_FPS:-60}" "${VMAF_MBPS:-3}" "${VMAF_SECONDS:-8}"
  fi
fi
CACHE="${LOCALAPPDATA:-}/Ballest/Saved/GhostSwarmCache/v1"
REF="${GHOSTS_JS:-}"
if [ -d "$CACHE" ] && [ -n "$REF" ]; then
  for dir in "$CACHE"/*/; do run_exe $OUT/ghostdata_test.exe "$(cygpath -w "$dir")" "$REF" | tail -1; done
else
  echo "skip  ghostdata_test (set GHOSTS_JS to Will's ghosts.js, with the game's ghost cache present)"
fi
if [ ${#FAILED[@]} -gt 0 ]; then echo "failed: ${FAILED[*]}"; exit 1; fi
echo "all tests passed"
