# Changelog

What the recording build adds to the stock [Ballest plugin manager](https://github.com/AnythingGoes-ballest/ballest-plugin-manager).
Versions are [PB Recorder](https://github.com/winterkid09/ballest-PB-Recorder)'s, which this build is made for; the format is
[Keep a Changelog](https://keepachangelog.com/en/1.1.0/).

## [1.0.0-beta.4] - 2026-12-30

Shown in the game as 0.40.7.8.

### Added

- `Recording::RequestClip`: keeps the run being recorded however it ends, with its source. `Recording::HistoryClip` tells such a
  run from the others, and `host:achievement-clip.png` is its icon.
  `RenameClip` and `ClipName`: the player's own name for one.
- The title card has the day of the run in its upper right corner, as 2026-12-28.
- The title card says "Former WR" for a world record that has been beaten by the time the re-encode starts. One recorded by an earlier
  version gets a new card for that, with its date.
- The title card of a run in the Daily challenge has a calendar icon before the map's name.
- `Recording::HistoryDaily`: the day of the Daily challenge a recorded run was raced in.
- `Recording::HistoryMaps` and `HistoryRuns`: the recordings by map, with a search. `MapRank` gives the player's place on a map's
  leaderboard, and `PlayMap` starts the map. Each Daily challenge counts as a map of its
  own, and is started as the Daily until it is over (`DailyOn`). Out of a Daily, `PlayMap` goes through the main menu.
- `Recording::FindMap`: looks for the map of a recording from before maps were kept, on the workshop and among the game's own, by its name
  and the player's times. This also happens by itself the first time a plugin lists its maps.
- `Recording::LockHistory` and `HistoryLocked`: a locked recording or re-encode is neither deleted nor cancelled. The icons
  `"lock"` and `"unlock"` for buttons.
- `Window.StartBox` and `EndBox`: rounded boxes on a card. The line of `SetCardFrame` follows the card's rounded corners.
- A new personal best cancels the re-encodes of slower runs on the same map and leaderboard that a personal best had started. Those
  the player asked for, clips and locked ones go on. `Recording::SetCancelRules` turns this off, and can have the source of any
  cancelled re-encode deleted with it.
- `Recording::Play`: a window that plays a recording or re-encode over the game. It can be dragged, snaps to edges and corners,
  resizes in the video's shape, and has a bar to scrub. During a run on the same map it starts over with the run and keeps to the
  race clock, silent unless `Recording::SetPlaybackSound` allows sound. Recordings hear nothing of it, and show
  it only with `Recording::SetPlaybackInRecordings`. While the game is paused in the countdown the video plays on its own.
  `Recording::PlaybackProblem` says when it stuttered or slowed the game down. The icon `"watch"` for buttons.

### Changed

- The title card says the place beside a top 10 run's icon, "TOP 2" to "TOP 10", instead of "Top 10" for all of them.
- Based on the stock plugin manager 0.40.7 (was 0.40.2). From its changes: a custom ball finishes at the same moment as the
  game's own, and is no longer left charred after the laser. The race's own ghost comes back after a plugin's playback, also
  with the game's update of December 29. Looking up thousands of pieces in the editor is fast.
- `Recording::HistoryReencodes` lists the finished ones in the order they were finished, then those to come in the order they will
  be made. Those of an earlier version's history are put in that order too. A card's picture is at the top of the card.

### Fixed

- The name of a plugin's setting that is too long for its box is wrapped instead of running out of it and under the reset button.
- In a Daily challenge, WR, Top 10 and PB go by the Daily's own leaderboard for the output criteria, the stop rules and the
  sizes of kept sources. They could go by the map's usual leaderboard and personal best, which discarded a run that was good
  only in the Daily.

## [1.0.0-beta.3] - 2026-12-30

Shown in the game as 0.40.2.3.

### Added

- `Recording::ShowStatusDuringGameplay`: the recorder's status can be hidden while playing, and then shows only with the
  cursor.
- `Recording::ShowInputOverlay`: the game's input overlay can show only while playing, only in recordings, or in both, whatever
  the player's own setting for it is.
- `Recording::FrozenEncoder`: tells a plugin that a video encoder hung again, so that it can choose another.
- `Recording::PauseReencode`, `ReencodesBusy` and `ReencodeStoppedAt`: a re-encode can be paused, and goes on where it was. The icons
  `"plus"` and `"folder"` for buttons.
- `Recording::HistoryDropped`: how many frames a recording is missing. The log says it for every recording, as a warning above 2%.
- `Recording::ShowHistoryFile`, `Recording::TimeText` and `Text.SetTooltip`.
- The log says after every recording how long the game's longest frame was.
- `TextArea.SetLineColor` and `TextArea.ScrollToLine`: a scrolling text box can show lines in other colours and go to one.
- The re-encoder's log lines have a source of their own, `re-encoder`, and what costs a run or a re-encode is an `error`, no
  longer a `warn`. The log also has each attempt's settings and stop rules, how each recording and re-encode ended, and why a
  finished run was not recorded. The last 5000 lines are kept for the game, up from 1000.
- `UI::Window.ShowRecorderStatus` and `UI::Window.collapsed`: a menu with the recorder's status in its header, which collapses
  to a small bar over the game that recordings don't show. It can be shown without the status, and be kept in its place; one that
  is moved to the bottom of the screen opens upwards, and one that lies against the screen's edge has its header there.

### Changed

- The recorder's status is a bar above the game's timer, no longer an icon at the bottom left.
- Closing the game no longer asks about re-encodes: they are stopped, and go on at the next start, with (CPU) AV1 after the
  frames that were finished. It only asks when a recording could not be saved.
- File names and the log have a run's time with 15 decimals, and the title card cuts it off after the thousandths as the game does.
- An encoder that makes the picture a few lines larger, as many graphics cards do for 1080 lines, is no longer logged as a warning.

### Fixed

- Pictures in a plugin's window could stay blank, or crash the game, after the game had cleared pictures it held unused.
- A click on an open dropdown list also moved a slider under it.
- Switching to another re-encode started the file being made over. It now goes on where it was, also after the
  game was closed when it is (CPU) AV1.
- A source recording saved with `Recording::SaveSource` was still deleted when its re-encode finished. It is now kept.
- A re-encode with the intro failed with "video frame has the wrong size for the encoder" when the recording's first picture
  came a few milliseconds late.
- A recording at a frame rate the computer can't manage nearly stood still: every missed frame was encoded again as a copy of
  the one before, which put the recorder further behind. Missed frames are now left out.
- A recorder that can't keep up goes straight down to about the frame rate it managed, but never past 120 fps: from
  there on each step is tried.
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
