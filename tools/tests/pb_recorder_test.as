// Every Auto box is loaded and saved through kAutoBoxes, each under a key of its own.
void TestAutoBoxes()
{
    if (kAutoBoxes.length() != 11) Fail("kAutoBoxes has " + kAutoBoxes.length() + " Auto boxes, not 11");
    for (uint i = 0; i < kAutoBoxes.length(); i++)
        for (uint j = 0; j < i; j++)
            if (kAutoBoxes[i].key == kAutoBoxes[j].key) Fail("two Auto boxes are saved as " + kAutoBoxes[i].key);
}

void TestStopTime(const string &in choice, const string &in box, const string &in now)
{
    Storage::Set("stop_time", choice);
    Storage::Set("auto_stop_time", box);
    LoadStopTime();
    if (stopTimeKey != now) Fail("The timer limit stored as '" + choice + "', Auto '" + box + "' is " + stopTimeKey + ", not " + now);
}

// At launch the recorder is what "Start recorder at game launch" says, however it was left.
void TestAtLaunch(bool setting, bool left)
{
    StartAtLaunch = setting;
    RecorderEnabled = left;
    SetAtLaunch();
    if (RecorderEnabled != setting) Fail("Start recorder at game launch " + setting + ", left " + left + ": the recorder is " + RecorderEnabled);
}

// Any key or controller button may be the clip key, but for the two that leave it as it was.
void TestClipKey()
{
    if (!CanBeClipKey(Input::F8) || !CanBeClipKey(Input::PadL3) || !CanBeClipKey(Input::MouseBack)) Fail("A key that can't be the clip key");
    if (CanBeClipKey(Input::None) || CanBeClipKey(Input::Escape) || CanBeClipKey(Input::MouseLeft)) Fail("Escape or a click as the clip key");
    if (ClipKeyText() != "Not set") Fail("Without a clip key the button says " + ClipKeyText());
    clipKey = Input::F8;
    if (ClipKeyText() != "F8") Fail("The clip key shows as " + ClipKeyText());
    clipKey = Input::None;
}

void TestRunTitle()
{
    if (RunTitle(false, "", 27.184) != "00:27.184") Fail("A run is called " + RunTitle(false, "", 27.184));
    if (RunTitle(true, "", 0) != "Clip" || RunTitle(true, "Save", 0) != "Save") Fail("A clip that never finished is called " + RunTitle(true, "", 0));
    if (RunTitle(true, "Save", 27.184) != "Save, 00:27.184") Fail("A finished clip is called " + RunTitle(true, "Save", 27.184));
}

void Test()
{
    TestAutoBoxes();
    TestAtLaunch(false, true);
    TestAtLaunch(false, false);
    TestAtLaunch(true, false);
    TestAtLaunch(true, true);
    TestClipKey();
    TestRunTitle();
    width = 1920;
    height = 1080;
    fps.value = 60;
    pyrowave = true;
    if (AutoMegabits() != 150) Fail("PyroWave Auto at 1080p60");
    fps.value = 200;
    if (AutoMegabits() != 498) Fail("PyroWave Auto must scale beyond 150 Mbps");
    fps.value = 240;
    if (AutoMegabits() != 598) Fail("PyroWave Auto at 1080p240");
    pyrowave = false;
    codec = 0;
    width = 7680;
    height = 4320;
    if (AutoMegabits() != 150) Fail("Standard encoder Auto limit changed");
    pyrowave = true;
    if (AutoMegabits() != 2000) Fail("PyroWave Auto exceeds its supported limit");
    MemoryCeilingPercent = 90;      // 90% of 48 GiB is 43.2 GiB; used (20) + the buffer crosses it past 23.2 GB
    if (BufferWarning(220, 48, 28)) Fail("Buffer warning activates too early");
    if (!BufferWarning(240, 48, 28)) Fail("Buffer warning must activate at the memory ceiling");
    if (!BufferWarning(260, 48, 28)) Fail("Buffer warning remains active above the memory ceiling");
    double minutes = BufferMinutes(10, 100);
    if (minutes < 1.43 || minutes > 1.44) Fail("Buffer duration estimate is incorrect");

    // An encoder that keeps freezing is left out, also as the last resort.
    encoder = kEncoderKeys.find("h265");
    frozenEncoders = array<string> = {"pyrowave", "h264"};
    if (EncoderWorks("h264") || EncoderWorks("pyrowave")) Fail("A frozen encoder still counts as working");
    if (AutoEncoderIndex() == kEncoderKeys.find("h264")) Fail("Auto goes back to a frozen encoder");
    frozenEncoders = array<string>();

    // A long map, with PyroWave picked by hand: the frame rate goes down first, then the picture, until it fits in memory.
    fpsCeilingSource = 1;
    fpsCeiling = 120;
    presetW = array<int> = {3840, 2560, 1920, 1600, 1280, 960};
    presetH = array<int> = {2160, 1440, 1080, 900, 720, 540};
    pyrowave = true;
    autoEncoder.on = false;
    usableGiB = 16;                 // 1080p120 takes 2.1 GiB a minute
    LongMap(5 * 60, 0, 0, "Five minutes fit");
    LongMap(9 * 60, 60, 0, "Nine minutes at 60 fps");
    LongMap(20 * 60, 60, 900, "Twenty minutes at 900p");
    LongMap(30 * 60, 60, 720, "Thirty minutes at 720p");
    LongMap(3 * 3600, 60, 720, "Never under 720p60");
    LongMap(7.5 * 60, 60, 0, "Going back up takes room to spare");
    LongMap(6 * 60, 0, 0, "Back to normal on a shorter map");
    LongMap(0, 0, 0, "An unknown length changes nothing");
    autoFps.on = false;
    fps.value = 120;
    LongMap(9 * 60, 0, 900, "A frame rate set by hand stays");
    autoFps.on = true;
    const array<int> ceilings = {600, 144, 120, 75, 20}, records = {120, 120, 120, 75, 30};
    for (uint i = 0; i < ceilings.length(); i++)
    {
        fpsCeiling = ceilings[i];
        if (AutoFps() != records[i]) Fail("Auto frame rate with a ceiling of " + ceilings[i]);
    }
    fpsCeiling = 600;
    LongMap(5 * 60, 0, 0, "Auto counts with its own 120 fps, not the game's 600");
    LongMap(9 * 60, 60, 0, "And goes down from there");
    fpsCeiling = 120;
    autoRes.on = false;
    width = 1920;
    height = 1080;
    LongMap(3 * 3600, 60, 0, "A resolution set by hand stays");
    autoRes.on = true;
    autoBitrate.on = false;
    LongMap(3 * 3600, 0, 0, "With a bitrate set by hand a smaller picture saves nothing");
    autoBitrate.on = true;
    autoEncoder.on = true;
    LongMap(3 * 3600, 0, 0, "An Auto encoder changes instead");
    pyrowave = false;
    autoEncoder.on = false;
    LongMap(3 * 3600, 0, 0, "The other encoders take little memory");
    autoEncoder.on = true;
    expectedLength = 0;
    usableGiB = -1;

    // The Re-encode tab. Frame rates: the recording's divided by a whole number, 24 or more, lowest first.
    if (FpsChoices(60) != array<int> = {30, 60}) Fail("Frame rates for 60");
    if (FpsChoices(120) != array<int> = {24, 30, 40, 60, 120}) Fail("Frame rates for 120 must reach 24");
    if (FpsChoices(144) != array<int> = {24, 36, 48, 72, 144}) Fail("Frame rates for 144");
    if (FpsChoices(50) != array<int> = {25, 50}) Fail("Frame rates for 50");
    if (FpsChoices(45) != array<int> = {45}) Fail("A recording under twice the minimum has only its own rate");
    if (FpsChoices(30) != array<int> = {30}) Fail("Frame rates for 30");
    if (FpsChoices(24) != array<int> = {24}) Fail("Frame rates for 24");
    // Auto: the highest up to 120.
    if (AutoReFps(FpsChoices(60)) != 60) Fail("Auto frame rate at 60");
    if (AutoReFps(FpsChoices(120)) != 120) Fail("Auto frame rate at 120");
    if (AutoReFps(FpsChoices(144)) != 72) Fail("Auto frame rate at 144 must be 72, the highest up to 120");
    if (AutoReFps(FpsChoices(240)) != 120) Fail("Auto frame rate at 240");
    if (AutoReFps(FpsChoices(600)) != 120) Fail("Auto frame rate at 600");
    if (AutoReFps(FpsChoices(30)) != 30) Fail("Auto frame rate at 30");
    // Audio: only the options up to the recording's, each with its label.
    if (AudioTooltip(32) != "32kbps: bad") Fail("Audio (i) at 32");
    if (AudioTooltip(128) != "32kbps: bad\n64kbps: poor\n96kbps: low\n128kbps: standard") Fail("Audio (i) at 128");
    if (AudioTooltip(100) != "32kbps: bad\n64kbps: poor\n96kbps: low") Fail("Audio (i) lists only options up to the recording's");
    if (AudioTooltip(320) != "32kbps: bad\n64kbps: poor\n96kbps: low\n128kbps: standard\n160kbps: good\n192kbps: very good\n"
                             "256kbps: great\n320kbps: amazing")
        Fail("Audio (i) at 320");
    // AAC only makes 96 to 192 kb/s: nothing else is offered, and another choice goes to the nearest.
    const array<int> aacKbps = {96, 128, 160, 192}, aac128 = {96, 128}, aac64 = {96}, mp3Low = {32, 64, 96, 128};
    if (AudioChoices(320) != kAudioKbps || AudioChoices(128) != mp3Low) Fail("Every other codec's bitrates");
    audioCodec = kAudioCodecKeys.find("aac");
    if (AudioChoices(320) != aacKbps || AudioChoices(128) != aac128 || AudioChoices(64) != aac64) Fail("AAC's bitrates");
    if (AudioTooltip(160) != "96kbps: low\n128kbps: standard\n160kbps: good") Fail("Audio (i) with AAC");
    if (AudioPick(aacKbps, 320) != 3 || AudioPick(aacKbps, 32) != 0 || AudioPick(aacKbps, 160) != 2) Fail("The nearest bitrate AAC makes");
    audioCodec = 0;
    // Audio options: a new profile is on Auto, which is FLAME at 192 kb/s.
    if (!autoAudio.on || audioKbps != 192 || kAudioCodecKeys[audioCodec] != "mp3") Fail("The default audio codec must be Auto, MP3 (FLAME)");
    // Sizes: the Record tab's list, cut to the recording's size; Auto is the recording's own.
    array<int> ws, hs;
    array<string> names;
    ReResOptions(3840, 2160, 1920, 1080, ws, hs, names);
    if (ws != array<int> = {1920, 1600, 1280, 960} || hs != array<int> = {1080, 900, 720, 540})
        Fail("Re-encode sizes for a 4K game and a 1080p recording");
    if (names[0] != "1080p (1920x1080)") Fail("Re-encode size names follow the Record tab's");
    ReResOptions(1920, 1080, 1920, 1080, ws, hs, names);
    if (ws[0] != 1920 || ws.length() != 4) Fail("Re-encode sizes for a 1080p game");
    ReResOptions(1920, 1080, 1280, 720, ws, hs, names);
    if (ws != array<int> = {1280, 960} || hs != array<int> = {720, 540}) Fail("Re-encode sizes under a 720p recording");
    ReResOptions(1920, 1080, 1000, 600, ws, hs, names);
    if (ws != array<int> = {960} || hs != array<int> = {540}) Fail("Re-encode sizes for an odd recording size");
    ReResOptions(1920, 1080, 800, 450, ws, hs, names);
    if (ws != array<int> = {800} || hs != array<int> = {450}) Fail("A recording that is no tier has only its own size");
    ReResOptions(3840, 2160, 1920, 1080, ws, hs, names);
    if (ReResPick(ws, hs, 1920, 1080) != 0 || ReResPick(ws, hs, 1280, 720) != 2) Fail("Picking a listed size");
    if (ReResPick(ws, hs, 1280, 800) != 2) Fail("A size that is not listed falls to the nearest one under its height");
    if (ReResPick(ws, hs, 640, 360) != 3) Fail("A size under every one listed takes the smallest");
    if (ReResPick(ws, hs, 0, 0) != 0) Fail("No size wanted takes the largest");
    // Codecs.
    if (kReencoderNames.length() != 5 || kReencoderKeys.length() != 5 || kReencoderTips.length() != 5) Fail("Five re-encode codecs");
    if (kReencoderNames[0] != "(GPU) H.264 (AVC)" || kReencoderNames[1] != "(CPU) H.264 (AVC)"
        || kReencoderNames[2] != "(GPU) H.265 (HEVC)" || kReencoderNames[3] != "(GPU) AV1" || kReencoderNames[4] != "(CPU) AV1")
        Fail("Re-encode codec names");
    if (kReencoderKeys[3] != "av1-hw" || kReencoderKeys[4] != "av1-sw" || !HardwareOfKey(kReencoderKeys[0])
        || HardwareOfKey(kReencoderKeys[1]) || CodecOfKey(kReencoderKeys[2]) != 1)
        Fail("Re-encode codec keys");
    if (kAutoReencoderKeys != array<string> = {"av1-sw", "av1-hw", "h265-hw", "h264-hw"})
        Fail("Auto codec order is CPU AV1, GPU AV1, GPU H.265, GPU H.264");
    if (!ReencoderWorks("av1-sw", 1920, 1080, 120) || !ReencoderWorks("av1-sw", 3840, 2160, 480)
        || ReencoderWorks("av1-sw", 1920, 1080, 600))
        Fail("CPU AV1 works on any computer, up to 480 fps");
    // The settings that moved off the tab: their defaults.
    if (!ReencodeAfterRun || !ReencodeFromMemory || ReencodeDuringGameplay != "Pause re-encoder")
        Fail("Re-encode settings must default to on, on and Pause re-encoder");
    if (kSlowDownChoice != "Slow down re-encoder") Fail("The slow down choice");

    // In H.265 a re-encode is held to 300 fps, never raised to it.
    if (ReFpsOptions(600, 1) != array<int> = {24, 25, 30, 40, 50, 60, 75, 100, 120, 150, 200, 300}) Fail("H.265 frame rates for 600");
    if (ReFpsOptions(600, 3) != FpsChoices(600)) Fail("Other codecs keep every frame rate");
    if (ReFpsOptions(360, 1) != array<int> = {24, 30, 36, 40, 45, 60, 72, 90, 120, 180}) Fail("H.265 frame rates for 360");
    if (ReFpsOptions(300, 1) != FpsChoices(300)) Fail("A recording at 300 is not limited");
    if (ReFpsOptions(120, 1) != FpsChoices(120)) Fail("A recording under 300 is not limited");
    if (ReFpsOptions(307, 1) != array<int> = {307}) Fail("A rate with nothing at or under 300 keeps its own");
    if (AutoReFps(ReFpsOptions(600, 1)) != 120) Fail("Auto frame rate in H.265");

    // The size prediction's slider runs on a log scale from 1 second to 3 hours and starts at a minute.
    if (SecondsAt(0) != 1 || SecondsAt(1000) != 10800) Fail("The run length slider spans 1 second to 3 hours");
    if (SecondsAt(kPreviewDefault) != 60) Fail("The run length slider starts at a minute");
    if (SecondsAt(500) < 103 || SecondsAt(500) > 105) Fail("The run length slider is logarithmic");
    if (kPreviewExtraSeconds != 5.0) Fail("The prediction adds the countdown (1 s) and the results (4 s)");
    if (!MapIntro) Fail("The map intro is on by default");
    if (!ShowStatusDuringGameplay) Fail("The recorder's status shows during gameplay by default");
    // A place saved when the slider started at 10 seconds keeps its run length.
    if (SecondsAt(PreviewPositionFromOld(0)) != 10 || SecondsAt(PreviewPositionFromOld(257)) != 60
        || SecondsAt(PreviewPositionFromOld(1000)) != 10800)
        Fail("A saved run length moves to the new slider");
    if (Clock(60) != "01:00" || Clock(9) != "00:09" || Clock(66) != "01:06" || Clock(3599) != "59:59") Fail("Run length as minutes:seconds");
    if (Clock(3600) != "1:00:00" || Clock(10800) != "3:00:00" || Clock(3666) != "1:01:06") Fail("Run length from an hour up");
    if (Megabytes(9.8) != "9.80" || Megabytes(0.05) != "0.05" || Megabytes(100) != "100.00" || Megabytes(12.344) != "12.34")
        Fail("Megabytes to the hundredth");

    // The quality range's slider offers every VMAF from 60 to 95, lowest first.
    array<int> vmaf = VmafChoices();
    if (vmaf.length() != 36 || vmaf[0] != 60 || vmaf[35] != 95 || vmaf[30] != 90) Fail("The quality range offers 60 to 95");

    // Discard source recording when: the stops, and the sizes held in order.
    const array<int> stops = KeepStops();
    if (stops.length() != 48 || stops[0] != 0 || stops[1] != 10 || stops[9] != 90 || stops[10] != 100 || stops[19] != 1024
        || stops[28] != 10240 || stops[45] != 921600 || stops[46] != 1048576 || stops[47] != kKeepAll)
        Fail("The source size stops");
    for (uint i = 1; i < stops.length(); i++)
        if (stops[i] <= stops[i - 1]) Fail("The source size stops ascend");
    // What a size discards: 0 kept nothing, so it is "Always"; kKeepAll kept everything.
    if (DiscardText(0) != "Always" || DiscardText(90) != "> 90 MB" || DiscardText(1024) != "> 1 GB" || DiscardText(921600) != "> 900 GB"
        || DiscardText(1048576) != "> 1 TB" || DiscardText(kKeepAll) != "Never")
        Fail("The source size texts");
    // PB, Bronze, Silver, Gold, Author, Top 10, WR.
    if (kKeepNames.length() != 7 || kKeepKeys.length() != 7) Fail("Seven source sizes");
    // A top 10 place's own icon, and the plain one where the place isn't known.
    if (AchievementPicture(WithPlace("top10", 4)) != "host:achievement-top10-4.png" || WithPlace("top10", 10) != "top10-10"
        || WithPlace("top10", 0) != "top10" || WithPlace("wr", 1) != "wr" || WithPlace("gold", 0) != "gold")
        Fail("The achievement icons");
    if (kKeepDefaults != array<int> = {1024, 1024, 1024, 1024, 1024, 10240, 102400}) Fail("The default source sizes");
    if (WithKeepSize(kKeepDefaults, 2, 20480) != array<int> = {1024, 1024, 20480, 20480, 20480, 20480, 102400})
        Fail("A raised size raises the more impressive ones under it, and no others");
    if (WithKeepSize(kKeepDefaults, 5, 10) != array<int> = {1024, 1024, 1024, 1024, 1024, 1024, 102400})
        Fail("A size stops at the less impressive ones");
    if (WithKeepSize(kKeepDefaults, 0, kKeepNone) != array<int> = {0, 1024, 1024, 1024, 1024, 10240, 102400})
        Fail("The first size can be anything");
    if (WithKeepSize(kKeepDefaults, 6, kKeepAll) != array<int> = {1024, 1024, 1024, 1024, 1024, 10240, kKeepAll})
        Fail("A world record's size can be anything over the others");
    // A profile from before: "Delete original file" off kept everything, on gets the defaults.
    const string kept = Storage::Get("keep_pb", "");
    if (kept == "")
    {
        DeleteOriginalAfterReencode = false;
        LoadKeepSizes();
        for (uint i = 0; i < keepMb.length(); i++)
            if (keepMb[i] != kKeepAll) Fail("Delete original file off must keep every source");
        DeleteOriginalAfterReencode = true;
        LoadKeepSizes();
        if (keepMb != kKeepDefaults) Fail("Delete original file on becomes the defaults");
    }
    else Fail("The test profile already has source sizes");

    // Stop recording the current run when.
    array<int> delays;
    array<string> delayTexts;
    StopDelays(delays, delayTexts);
    if (delays.length() != 144 || delayTexts.length() != 144) Fail("Stops of the pause and free-cam sliders");
    if (delays[0] != 0 || delayTexts[0] != "Instantly" || delays[143] != kNever || delayTexts[143] != "Never")
        Fail("The pause and free-cam sliders run from Instantly to Never");
    if (delays[59] != 59 || delayTexts[59] != "59s" || delays[60] != 60 || delayTexts[60] != "1m" || delays[118] != 3540
        || delayTexts[118] != "59m" || delays[119] != 3600 || delayTexts[119] != "1h" || delayTexts[141] != "23h"
        || delays[142] != 86400 || delayTexts[142] != "1d")
        Fail("The pause and free-cam sliders go by seconds, minutes and hours");
    if (delays.find(10) < 0 || delays.find(600) < 0 || delays.find(60) < 0) Fail("The default delays must be stops of the sliders");
    if (kTimeLimitKeys.length() != kTimeLimitNames.length() || stopTimeKey != "auto"
        || kTimeLimitNames[kTimeLimitKeys.find("top10")] != "Top 10" || kTimeLimitNames[kTimeLimitKeys.find("pb")] != "PB"
        || kTimeLimitNames[kTimeLimitKeys.find("custom")] != "Custom")
        Fail("Timer limits");
    for (uint i = 0; i < kSaveKeys.length(); i++)
        if (kTimeLimitKeys.find(kSaveKeys[i]) < 0) Fail("Auto has no time to show for " + kSaveKeys[i]);
    if (StopTimeText("gold", 65.007) != "01:05.007" || StopTimeText("pb", 0) != "--:--.---" || StopTimeText("auto", 0) != "--:--.---"
        || StopTimeText("never", 0) != "Never")
        Fail("The timer's readout");
    if (!CommitStopTime("1:23.5") || stopTimeKey != "custom" || stopCustomMs != 83500) Fail("A time set by hand is Custom");
    // What older versions stored: Auto as a box beside the choice, and before that as a choice of its own.
    TestStopTime("pb", "1", "auto");
    TestStopTime("pb", "0", "pb");
    TestStopTime("custom", "0", "custom");
    TestStopTime("gold", "", "gold");
    TestStopTime("save", "", "auto");
    TestStopTime("auto", "1", "auto");
    TestStopTime("nonsense", "0", "auto");
    stopCustomMs = 60000;
    if (ParseTimeLimit("83.5") != 83500 || ParseTimeLimit("1:23.5") != 83500 || ParseTimeLimit("1:02:03.456") != 3723456
        || ParseTimeLimit("0.05") != 50 || ParseTimeLimit("90") != 90000 || ParseTimeLimit(RunTime(65.007)) != 65007
        || ParseTimeLimit("24:00:00") != 86400000)
        Fail("Reading a custom time");
    const array<string> notTimes = {"", ":", "abc", "0", "1:60", "1:2:3:4", "1.", "1.2345", "-5", "24:00:01", "1:.5", "999999999"};
    for (uint i = 0; i < notTimes.length(); i++)
        if (ParseTimeLimit(notTimes[i]) != -1) Fail("Not a time: '" + notTimes[i] + "'");

    // The Debug tab: whose a log line is, and how bad.
    if (KindOf("[12:58:21.960] [info] [recorder] Attempt 3 begins") != kFromRecorder
        || KindOf("[12:58:21.960] [warn] [pb-recorder] a] [error] [b") != (kFromRecorder | kWarning)
        || KindOf("[12:58:21.960] [error] [re-encoder] Re-encode failed: x") != (kFromReencoder | kError)
        || KindOf("[12:58:21.960] [warn] [host] recording: x") != (kFromRecorder | kWarning)
        || KindOf("[12:58:21.960] [warn] [host] a recording: x") != kWarning || KindOf("") != 0 || KindOf("no line") != 0)
        Fail("Whose a log line is");
    if (MessageAt("[12:58:21.960] [warn] [recorder] message") != 33) Fail("Where a log line's message begins");
    if (!ShowsLine(kFromRecorder, 0) || ShowsLine(kFromReencoder | kError, 0) || !ShowsLine(kFromReencoder, 1) || !ShowsLine(kFromReencoder, kBothFilter)
        || ShowsLine(kWarning, kBothFilter) || !ShowsLine(kWarning, 3) || !ShowsLine(0, kEverythingFilter))
        Fail("What the log's dropdown shows");

    if (PlaybackHint("") != "" || PlaybackHint("stutter") == "" || PlaybackHint("slow") == "" || PlaybackHint("slow") == PlaybackHint("stutter"))
        Fail("The hint under a run whose video was too much");

    // The History tab's texts.
    if (RunTime(27.184) != "00:27.184" || RunTime(65.007) != "01:05.007" || RunTime(3723.05) != "1:02:03.050" || RunTime(0) != "00:00.000")
        Fail("A run's time in the history");
    // Cut off after the thousandths, as in the game, but a limit is never shown shorter than it is.
    if (RunTime(52.6129) != "00:52.612" || RunTime(59.9999) != "00:59.999" || LimitTime(52.6121) != "00:52.613" || LimitTime(27.184) != "00:27.184"
        || LimitTime(65.007) != "01:05.007")
        Fail("A run's time cut off, and a limit rounded up");
    if (!HasMoreDigits(52.612345678) || HasMoreDigits(27.184) || HasMoreDigits(65.007) || HasMoreDigits(12)) Fail("Whether a time has more digits");
    if (DroppedText(443, 1303) != "443 frames dropped (34%)" || DroppedText(1, 1000) != "1 frame dropped (0.1%)" || DroppedText(1, 90000) != "1 frame dropped (under 0.1%)"
        || DroppedText(25, 1000) != "25 frames dropped (2.5%)" || DroppedText(0, 1000) != "" || DroppedText(0, 0) != "")
        Fail("A recording's dropped frames");
    if (StopTimeProblem(40, 45.5, "gold") != "Will discard a Gold unless faster than 00:40.000"
        || StopTimeProblem(40.0001, 45.5, "author") != "Will discard an Author unless faster than 00:40.001"
        || StopTimeProblem(45.5, 45.5, "gold") != "" || StopTimeProblem(50, 45.5, "gold") != "" || StopTimeProblem(0, 45.5, "gold") != ""
        || StopTimeProblem(40, 0, "wr") != "")
        Fail("The warning about a time limit below the output criteria");
    if (DateText("2026-12-23 05:17") != "2026-12-23 @ 05:17 AM" || DateText("2027-01-01 00:05") != "2027-01-01 @ 12:05 AM"
        || DateText("2026-08-02 12:00") != "2026-08-02 @ 12:00 PM" || DateText("2026-11-12 23:59") != "2026-11-12 @ 11:59 PM"
        || DateText("2026-10-11 13:30") != "2026-10-11 @ 01:30 PM" || DateText("") != "")
        Fail("A date in the history");
    if (Size(12.344) != "12.34 MB" || Size(1536) != "1.50 GB") Fail("A file's size in the history");
    if (ReencodeStateText(1, "queued") != "Queued" || ReencodeStateText(1, "failed") != "Failed" || ReencodeStateText(1, "running") != "In progress"
        || ReencodeStateText(1, "stopped") != "Paused") Fail("A re-encode's state in the history");
    const array<string> states = {"saving", "memory", "disk", "removed", "lost"};
    for (uint i = 0; i < states.length(); i++)
    {
        Source source;
        source.state = states[i];
        if (source.Available() != (states[i] == "memory" || states[i] == "disk")) Fail("A source that can be re-encoded: " + states[i]);
        for (uint k = 0; k < i; k++)
            if (SourceStateText(states[i]) == SourceStateText(states[k]) && SourceStateText(states[i]) != "") Fail("Every source state has its own text");
        // With the file there the button says it, and with it gone the missing button does.
        if ((SourceStateText(states[i]) == "") != (states[i] == "disk" || states[i] == "removed")) Fail("A source state to tell: " + states[i]);
    }
    if (VideoText(1080, 120, "(GPU) H.265 (HEVC)") != "1080p, 120 fps, (GPU) H.265" || VideoText(720, 60, "H.264 (AVC)") != "720p, 60 fps, H.264"
        || VideoText(2160, 30, "PyroWave") != "2160p, 30 fps, PyroWave" || VideoText(1080, 60, "(CPU) AV1") != "1080p, 60 fps, (CPU) AV1")
        Fail("What a file is in the history");
    if (Shortened("Park", 4) != "Park" || Shortened("Parks", 4) != "Park..." || Shortened("P\u00e4rk", 4) != "P\u00e4rk"
        || Shortened("P\u00e4rks", 2) != "P\u00e4...")
        Fail("A long map name in the history");

    // The map cards' texts, and what is kept of clicks on them.
    if (Thousands(7) != "7" || Thousands(999) != "999" || Thousands(1204) != "1,204" || Thousands(1234567) != "1,234,567") Fail("Thousands");
    if (SpotText(37, 1204) != "#37 of 1,204" || SpotText(1500, 0) != "#1,500" || SpotText(0, 1204) != "" || SpotText(-1, 0) != "...")
        Fail("The place on the leaderboard");
    if (SearchNote(0) == "" || SearchNote(kSearchResults) != "" || SearchNote(kSearchResults + 3).findFirst("3 more") < 0)
        Fail("What the search says");
    ToggleRun(5);
    ToggleRun(6);
    if (runOpened != 6) Fail("Opening a run closes the one opened before");
    ToggleRun(6);
    if (runOpened != 0) Fail("Closing a run");
    const array<uint> alone = {4}, bestIsNewest = {9, 7, 3}, clipIsNewest = {7, 9, 3};
    if (NewestIsOther(alone) || NewestIsOther(bestIsNewest) || !NewestIsOther(clipIsNewest)) Fail("The newest run starts open when it isn't the best");
    if (ImproveHint("", false) == ImproveHint("2026-12-30", false) || ImproveHint("2026-12-30", false) == ImproveHint("2026-12-30", true))
        Fail("What Play again does for a Daily");
    if (FindHint("several").findFirst("Several") != 0 || FindHint("failed") == FindHint("none") || FindHint("searching") == FindHint(""))
        Fail("What Find map says");
    MapView view;
    view.run = 8;
    mapViews.insertLast(view);
    if (ViewOf(array<uint> = {7, 8}) !is view || ViewOf(array<uint> = {7}) !is null) Fail("A map card's view is found by any of its runs");
    const array<uint> none, heights = {8, 10, 1, 30, 2, 3};
    const array<uint> starts = PageStarts(heights);
    if (PageStarts(none).length() != 1 || starts.length() != 4 || starts[1] != 2 || starts[2] != 3 || starts[3] != 4) Fail("Where the pages start");
    pageStarts = starts;
    if (PageOf(0) != 0 || PageOf(1) != 0 || PageOf(2) != 1 || PageOf(3) != 2 || PageOf(5) != 3) Fail("The page a map is on");
    if (PageTyped("3", 5, 0) != 2 || PageTyped("99", 5, 0) != 4 || PageTyped("0", 5, 1) != 1 || PageTyped("", 5, 1) != 1 || PageTyped("x", 5, 1) != 1)
        Fail("The page typed");
}

void LongMap(double seconds, int wantFps, int wantHeight, const string &in what)
{
    expectedLength = seconds;
    RefreshLongMap();
    if (longMapFps != wantFps || longMapH != wantHeight) Fail(what + ": " + longMapFps + " fps, " + longMapH + "p");
}
