#!/usr/bin/env bash
# Installs the Ballest plugin manager's recording build (Git Bash on Windows, or bash on Linux and the Steam Deck).
#
#   ./install.sh                 finds the game, downloads the latest release, checks it, installs it
#   ./install.sh --from-build    installs what ./build.sh made here instead, and PB Recorder's scripts if its repository
#                                is in ../ballest-PB-Recorder, or in PB_RECORDER_DIR (developers)
#   ./install.sh --game "<dir>"  the game's Ballest\Binaries\Win64 folder, if it cannot be found
#   ./install.sh --dry-run       shows what it would do, changes nothing
#
# The game is found through Steam (tools/find_game.sh). The download is checked against the SHA-256 published
# with it before anything is copied. Plugins installed from the in-game browser, and
# plugins\DISABLED, are left alone. Nothing here needs administrator rights or sudo.
set -euo pipefail

REPO="winterkid09/ballest-plugin-manager"
FROM_BUILD=0 DRY_RUN=0 GAME=""

while [ $# -gt 0 ]; do
  case "$1" in
    --from-build) FROM_BUILD=1 ;;
    --dry-run) DRY_RUN=1 ;;
    --game) GAME="$2"; shift ;;
    -h|--help) sed -n '2,12p' "$0"; exit 0 ;;
    *) echo "unknown option: $1" >&2; exit 2 ;;
  esac
  shift
done

say() { printf '%s\n' "$*"; }
fail() { printf 'install: %s\n' "$*" >&2; exit 1; }
run() { if [ $DRY_RUN = 1 ]; then say "  (dry run) $*"; else "$@"; fi; }

. "$(dirname "$0")/tools/find_game.sh"
locate_game

# --- what to install --------------------------------------------------------------------------------------------
# A path as a PowerShell single-quoted string: a ' in it (a Windows user name like "Josh's PC") is doubled, or it
# would end the string early.
ps_path() { printf "'%s'" "$(cygpath -w "$1" | sed "s/'/''/g")"; }

# Unpacks zip $1 into folder $2: PowerShell on Windows; elsewhere the first of unzip, bsdtar or Python that is there
# (on a Steam Deck, installing a missing one needs sudo and an unlocked system, so any of the three will do).
unpack() {
  if [ $ON_WINDOWS = 1 ]; then
    powershell -NoProfile -Command "Expand-Archive -LiteralPath $(ps_path "$1") -DestinationPath $(ps_path "$2") -Force"
  elif command -v unzip >/dev/null; then
    unzip -q -o "$1" -d "$2"
  elif command -v bsdtar >/dev/null; then
    bsdtar -xf "$1" -C "$2"
  elif command -v python3 >/dev/null; then
    python3 -m zipfile -e "$1" "$2"
  else
    fail "found none of unzip, bsdtar or python3 to unpack the release; unzip it by hand (see the README)"
  fi
}
WORK=$(mktemp -d)
trap 'rm -rf "$WORK"' EXIT

if [ $FROM_BUILD = 1 ]; then
  HERE=$(cd "$(dirname "$0")" && pwd)
  bash "$HERE/tools/package.sh" folder || fail "nothing to install; run ./build.sh first"
  RELEASE="$HERE/build/release/files"
  RECORDER=${PB_RECORDER_DIR:-$HERE/../ballest-PB-Recorder}
  if [ -f "$RECORDER/info.toml" ]; then
    mkdir -p "$RELEASE/plugins/pb-recorder"
    cp "$RECORDER/info.toml" "$RECORDER/icon.png" "$RECORDER/LICENSE" "$RELEASE/plugins/pb-recorder/"
    # the scripts info.toml lists, in their folders
    sed -n 's/^files = \[\(.*\)\].*/\1/p' "$RECORDER/info.toml" | tr -d '\r" ' | tr ',' '\n' | while IFS= read -r file; do
      mkdir -p "$RELEASE/plugins/pb-recorder/$(dirname "$file")"
      cp "$RECORDER/$file" "$RELEASE/plugins/pb-recorder/$file"
    done
  fi
  say "installing this checkout's build"
else
  say "looking up the latest release of $REPO"
  # the latest release; before there is one, the newest test release (GitHub's "latest" leaves those out)
  releases="https://api.github.com/repos/$REPO/releases"
  api=$(curl -fsSL "$releases/latest" 2>/dev/null) || api=$(curl -fsSL "$releases?per_page=1") || fail "could not reach GitHub"
  tag=$(printf '%s' "$api" | sed -n 's/^[[:space:]]*"tag_name":[[:space:]]*"\([^"]*\)".*/\1/p' | head -1)
  zip_url=$(printf '%s' "$api" | sed -n 's/^[[:space:]]*"browser_download_url":[[:space:]]*"\([^"]*\.zip\)".*/\1/p' | head -1)
  [ -n "$tag" ] || fail "there is no release yet"
  [ -n "$zip_url" ] || fail "release $tag has no zip"
  say "latest release: $tag"
  curl -fsSL -o "$WORK/release.zip" "$zip_url" || fail "download failed: $zip_url"
  expected=$(curl -fsSL "$zip_url.sha256" | cut -d' ' -f1) || fail "download failed: $zip_url.sha256"
  [ "$(sha256sum "$WORK/release.zip" | cut -d' ' -f1)" = "$expected" ] ||
    fail "the download does not match its SHA-256; not installing"
  RELEASE="$WORK/release"
  mkdir -p "$RELEASE"
  unpack "$WORK/release.zip" "$RELEASE" || fail "could not unpack the release"
  [ -f "$RELEASE/version.dll" ] || fail "the release zip has no version.dll"
fi

# --- install ----------------------------------------------------------------------------------------------------
say "installing into $GAME"
for file in version.dll libpyrowave-shared-1.dll THIRD-PARTY-NOTICES.txt; do
  [ ! -f "$RELEASE/$file" ] || run cp "$RELEASE/$file" "$GAME/$file"
done
run mkdir -p "$GAME/plugins"
for dir in "$RELEASE/plugins"/*/; do
  name=$(basename "$dir")
  run rm -rf "$GAME/plugins/$name"
  run cp -r "$dir" "$GAME/plugins/$name"
  say "  plugins/$name"
done
[ -f "$GAME/dwmapi.dll" ] && say "note: dwmapi.dll (UE4SS) is also installed; the plugin manager does not need it"
if [ $ON_WINDOWS = 0 ]; then
  # Proton loads its own version.dll unless told to prefer the game folder's (docs/host.md, "Under Proton").
  say ""
  say "one more step under Proton: in Steam, open Ballest's Properties and set its Launch Options to"
  say ""
  say "  WINEDLLOVERRIDES=\"version=n,b\" %command%"
  say ""
  say "without it the game starts without the plugin manager"
fi
say "done: start Ballest and click 'plugins' in the footer; PB Recorder is under browse"
