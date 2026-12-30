# Changelog

What the recording build adds to the stock [Ballest plugin manager](https://github.com/AnythingGoes-ballest/ballest-plugin-manager).
Versions are [PB Recorder](https://github.com/winterkid09/ballest-PB-Recorder)'s, which this build is made for; the format is
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/).

## [Unreleased]

### Added

- `Recording::ShowStatusDuringGameplay`: the recorder's status can be hidden while playing, and then shows only with the
  cursor.
- `Recording::ShowInputOverlay`: the game's input overlay can show only while playing, only in recordings, or in both, whatever
  the player's own setting for it is.
- `Recording::FrozenEncoder`: tells a plugin that a video encoder hung again, so that it can choose another.
- `Recording::PauseReencode`, `ReencodesPaused` and `ReencodeStoppedAt`: a re-encode can be paused, and goes on where it was. The icon
  `"plus"` for buttons.
- The log says after every recording how long the game's longest frame was.
- `TextArea.SetLineColor` and `TextArea.ScrollToLine`: a scrolling text box can show lines in other colours and go to one.
- The re-encoder's log lines have a source of their own, `re-encoder`, and what costs a run or a re-encode is an `error`, no
  longer a `warn`. The log also has each attempt's settings and stop rules, how each recording and re-encode ended, and why a
  finished run was not recorded. The last 5000 lines are kept for the game, up from 1000.

- `UI::Window.ShowRecorderStatus` and `UI::Window.collapsed`: a menu with the recorder's status in its header, which collapses
  to a small bar over the game that recordings don't show.

### Changed

- The recorder's status is a bar above the game's timer, no longer an icon at the bottom left.

### Fixed

- Switching to another re-encode started the file being made over. It now goes on where it was, unless the game was closed or
  memory ran short in between.
- A source recording saved with `Recording::SaveSource` was still deleted when its re-encode finished. It is now kept.
- A re-encode with the intro failed with "video frame has the wrong size for the encoder" when the recording's first picture
  came a few milliseconds late.
- A recording at a frame rate the computer can't manage nearly stood still: every missed frame was encoded again as a copy of
  the one before, which put the recorder further behind. Missed frames are now left out.
- A recorder that can't keep up goes straight down to a frame rate it managed, instead of one step a run.
- A recorder that hung, in the graphics driver for example, stayed on "Starting" until it was turned off and on, and lost
  every run until then. It is now noticed after 15 seconds, or when a run is reset, and replaced, up to three times, and the log says what hung.
- The recorder hung when a graphics card's encoder didn't return from being closed at the end of an attempt, seen with AMD's
  H.264. It is now closed on a thread of its own, and left behind after 0.3 seconds. The next attempt is recorded as usual.
- PyroWave was closed and opened again on the graphics card after every attempt, and a discarded video's memory was freed all
  at once. Both kept the recorder busy when a run was restarted.

## [1.0.0-beta.2] - 2026-12-24

Shown in the game as 0.40.2.2.

### Added

- The game can offer a new version of this build as an update. A plugin's `min_host` can ask for one, such as `0.40.2.2`.
- `Recording::SetSingleFolder`, `FilesToMove` and `MoveFiles`: recordings directly in the output folder instead of a folder
  for each map, and moving the existing ones between the two.
- `Settings::Ask` and `Answer`: a plugin's question over its settings page.

### Changed

- Every recording and re-encode has a name of its own: `Src00` for the source, `Enc01` and up for its re-encodes, then the
  encoder. Nothing is written over; older videos keep their names.

### Fixed

- "Slow down re-encoder" paused re-encodes that were already waiting or running.
- PyroWave recordings that couldn't keep up never lowered the frame rate or the resolution.
- Changed recording settings weren't used for as long as the player kept restarting.
- `install.sh --from-build` left out PB Recorder's icon.

## [1.0.0-beta.1] - 2026-12-24

Based on the stock plugin manager 0.40.2.

### Added

- `Recording::` script API: records the game window and the game's own sound, keeps the run in memory, and saves it when
  the game accepts a personal best (`src/host/recorder`).
- Recording with the graphics card's H.264, H.265 or AV1 encoder, or with PyroWave.
- The graphics card's AV1 encoder is set for speed in recordings and for quality in re-encodes.
- Re-encoding to MP4 within a file size, with H.264, H.265, AV1 or SVT-AV1-HDR on the processor. It pauses or slows down
  during runs, continues after a restart and splits what doesn't fit one file.
- Every file of a run has a name of its own that says what it is and what made it: `..._Src00_SW_PYW.mkv` for the recording,
  `..._Enc01_HW_AV1.mp4`, `..._Enc02_...` for its re-encodes.
- MP3 (FLAME), Opus and AAC sound.
- A history of recordings and their re-encodes, kept across game starts, with a title card and a slideshow of each run.
- Map intros, rules for when to discard a recording early and for which source recordings to keep.
- A question when the game is closed while a re-encode is under way.
- `UI::Button.size` and the window parts the PB Recorder window needs.
- `UI::Window.handle`: a drag handle along a menu's top, with a chevron that shrinks the menu. The menu remembers where it
  was left and can't leave the screen.
- The recorder's status can be dragged anywhere on the game's window and stays there.
- Offline tests of the recorder, and the host now builds and tests on Linux too.

### Changed

- `install.sh` installs this build. PB Recorder is installed in the game, under browse.

### Fixed

- The plugins' footer buttons went missing after entering a map from another one.
- A long list on a plugin's settings page (Screen Filters' Filter, for one) opened upwards and was cut off at the top. It
  now opens on the side with more room and scrolls when it doesn't fit.
