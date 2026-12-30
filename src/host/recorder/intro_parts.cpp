#include "intro_parts.hpp"

#include <windows.h>

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "../cosmetics.hpp"
#include "../engine.hpp"
#include "../game.hpp"
#include "../log.hpp"
#include "../race.hpp"
#include "../steam.hpp"
#include "../tracks.hpp"
#include "../ux.hpp"
#include "../widgets.hpp"
#include "../workshop.hpp"
#include "history.hpp"
#include "record_check.hpp"

namespace introparts {
namespace {
using eng::Obj;
using recording::Bytes;
using recording::intro::Image;
using recording::intro::Line;
using recording::intro::Parts;
using ui::widgets::Vec2;

// A map's name and maker are read from the race UI, which fills them in over its first moments; a picture of the game's
// own is loaded by then too.
constexpr double kSettleSeconds = 1.0;

struct LinearColor { float r, g, b, a; };
constexpr LinearColor kWhite{1, 1, 1, 1}, kNone{0, 0, 0, 0};

std::string gMap;                   // what the parts below are for (Signature)
std::shared_ptr<const Parts> gParts;
std::string gSeen;
double gSeenAt = 0;
eng::Weak gTexture;                 // the picture of one of the game's own tracks

std::string Player() { return steam::PersonaName(steam::OwnSteamId()); }
std::string Signature(const race::Track& track) { return track.key + "\n" + track.name + "\n" + track.author + (track.daily ? "\ndaily" : ""); }

// Draws with the game's canvas into a texture of width x height, black to begin with, and reads it back: blue, green,
// red and alpha, a byte each. Empty if the game wouldn't.
Bytes Drawn(int width, int height, const std::function<void(Obj canvas)>& draw) {
    Obj world = game::PlayerController(), lib = eng::FindCdo("KismetRenderingLibrary");
    if (!world || !lib) return {};
    eng::Params create(eng::FunctionOn(lib, "CreateRenderTarget2D"));
    create.Set("WorldContextObject", world);
    create.Set("Width", static_cast<int32_t>(width));
    create.Set("Height", static_cast<int32_t>(height));
    create.Set("Format", uint8_t{2});                               // RTF_RGBA8
    create.Set("ClearColor", LinearColor{0, 0, 0, 1});
    create.Set("bAutoGenerateMipMaps", uint8_t{0});
    create.Set("bSupportUAVs", uint8_t{0});
    if (!eng::Invoke(lib, create)) return {};
    Obj target = create.ReturnObj();
    if (!target) return {};
    struct Release {                                                // let go however this ends
        Obj lib, target;
        ~Release() { eng::Call(lib, "ReleaseRenderTarget2D", target); }
    } release{lib, target};
    eng::Params begin(eng::FunctionOn(lib, "BeginDrawCanvasToRenderTarget"));
    begin.Set("WorldContextObject", world);
    begin.Set("TextureRenderTarget", target);
    if (!eng::Invoke(lib, begin)) return {};
    size_t contextSize = 0;
    const uint8_t* contextBytes = begin.Get("Context", &contextSize);
    const std::vector<uint8_t> context(contextBytes, contextBytes ? contextBytes + contextSize : contextBytes);
    if (Obj canvas = begin.GetObj("Canvas")) draw(canvas);
    eng::Params end(eng::FunctionOn(lib, "EndDrawCanvasToRenderTarget"));
    end.Set("WorldContextObject", world);
    if (!context.empty()) end.Set("Context", context.data(), context.size());
    eng::Invoke(lib, end);
    // The array the game fills is its own memory, which the host can't free: the same one is handed back each time, so
    // the game reuses it.
    static struct Array {
        uint8_t* data;
        int32_t num, max;
    } samples{};
    eng::Params read(eng::FunctionOn(lib, "ReadRenderTarget"));     // (it waits for the drawing to be done)
    read.Set("WorldContextObject", world);
    read.Set("TextureRenderTarget", target);
    read.Set("bNormalize", uint8_t{0});
    if (!read.Set("OutSamples", samples)) return {};
    const bool invoked = eng::Invoke(lib, read);
    size_t size = 0;
    const uint8_t* out = read.Get("OutSamples", &size);
    if (invoked && out && size == sizeof samples) std::memcpy(&samples, out, sizeof samples);
    if (!invoked || !read.ReturnBool() || !samples.data || samples.num != width * height) return {};
    return Bytes(samples.data, samples.data + static_cast<size_t>(samples.num) * 4);
}

void DrawTexture(Obj canvas, Obj texture, Vec2 at, Vec2 size, const LinearColor& tint) {
    eng::Params draw(eng::FunctionOn(canvas, "K2_DrawTexture"));
    draw.Set("RenderTexture", texture);
    draw.Set("ScreenPosition", at);
    draw.Set("ScreenSize", size);
    draw.Set("CoordinatePosition", Vec2{0, 0});
    draw.Set("CoordinateSize", Vec2{1, 1});
    draw.Set("RenderColor", tint);
    draw.Set("BlendMode", uint8_t{0});                              // opaque
    draw.Set("Rotation", 0.0f);
    draw.Set("PivotPoint", Vec2{0, 0});
    eng::Invoke(canvas, draw);
}

// --- the names ---------------------------------------------------------------------------------------------------------

// The canvas draws a font at the size and in the face its asset names; both are set for the drawing and put back.
class FontLook {
public:
    explicit FontLook(Obj font) : font_(font) {
        const Obj cls = eng::ClassOf(font);
        size_ = eng::FindProp(cls, "LegacyFontSize");
        face_ = eng::FindProp(cls, "LegacyFontName");
        whole_ = size_ && eng::KindOf(size_) == "IntProperty";
        ok_ = size_ && face_ && size_.size == 4 && face_.size == static_cast<int32_t>(sizeof keptFace_);
        if (!ok_) return;
        std::memcpy(keptSize_, font_ + size_.offset, sizeof keptSize_);
        std::memcpy(keptFace_, font_ + face_.offset, sizeof keptFace_);
    }
    ~FontLook() {
        if (!ok_) return;
        std::memcpy(font_ + size_.offset, keptSize_, sizeof keptSize_);
        std::memcpy(font_ + face_.offset, keptFace_, sizeof keptFace_);
    }
    FontLook(const FontLook&) = delete;
    FontLook& operator=(const FontLook&) = delete;
    bool Ok() const { return ok_; }
    bool Set(int points, const wchar_t* face) {
        const int32_t length = static_cast<int32_t>(std::wcslen(face)) + 1;
        const eng::Params made = eng::Call(eng::FindCdo("KismetStringLibrary"), "Conv_StringToName", eng::FString{face, length, length});
        size_t size = 0;
        const uint8_t* name = made.Return(&size);
        if (!ok_ || !name || size != sizeof keptFace_) return false;
        const float real = static_cast<float>(points);
        const int32_t number = points;
        std::memcpy(font_ + size_.offset, whole_ ? static_cast<const void*>(&number) : &real, 4);
        std::memcpy(font_ + face_.offset, name, size);
        return true;
    }

private:
    Obj font_;
    eng::Prop size_, face_;
    uint8_t keptSize_[4]{}, keptFace_[8]{};
    bool whole_ = false, ok_ = false;
};

void DrawString(Obj canvas, Obj font, const std::wstring& text, Vec2 at) {
    const int32_t length = static_cast<int32_t>(text.size()) + 1;
    eng::Params draw(eng::FunctionOn(canvas, "K2_DrawText"));
    draw.Set("RenderFont", font);
    draw.Set("RenderText", eng::FString{text.c_str(), length, length});
    draw.Set("ScreenPosition", at);
    draw.Set("Scale", Vec2{1, 1});
    draw.Set("RenderColor", kWhite);
    draw.Set("Kerning", 0.0f);
    draw.Set("ShadowColor", kNone);
    draw.Set("ShadowOffset", Vec2{0, 0});
    draw.Set("bCentreX", uint8_t{0});
    draw.Set("bCentreY", uint8_t{0});
    draw.Set("bOutlined", uint8_t{0});
    draw.Set("OutlineColor", kNone);
    eng::Invoke(canvas, draw);
}

struct Wanted {
    std::wstring text;
    const wchar_t* face;            // of the game's font
    Line* line;
    int points;                     // the size it is tried at
};
constexpr int kSheetWidth = 2048, kRowHeight = 320, kPoints = kTextPoints, kSmallestPoints = 11, kInset = 16;
constexpr size_t kSheetNames = 8;

// Words in the game's font, a few to a sheet. Each has a row of it, and one more holds a capital H, which says where that
// font's letters stand and how tall a capital is. A word too long for the sheet is drawn again at half the size.
void DrawNames(std::vector<Wanted> waiting) {
    Obj font = ux::Font();
    if (!font) return;
    FontLook look(font);
    if (!look.Ok()) {
        hostlog::Warn("intro: the game's font has no size and face to set");
        return;
    }
    double baseline = 0, cap = 0;   // of the H, for kPoints
    while (!waiting.empty()) {
        const size_t taken = std::min(waiting.size(), kSheetNames);
        std::vector<Wanted> names(waiting.begin(), waiting.begin() + static_cast<std::ptrdiff_t>(taken));
        waiting.erase(waiting.begin(), waiting.begin() + static_cast<std::ptrdiff_t>(taken));
        const size_t rows = names.size() + 1;
        const Bytes sheet = Drawn(kSheetWidth, static_cast<int>(rows) * kRowHeight, [&](Obj canvas) {
            for (size_t i = 0; i < names.size(); ++i)
                if (look.Set(names[i].points, names[i].face))
                    DrawString(canvas, font, names[i].text, {kInset, static_cast<double>(i) * kRowHeight});
            if (look.Set(kPoints, L"Regular")) DrawString(canvas, font, L"H", {kInset, static_cast<double>(names.size()) * kRowHeight});
        });
        if (sheet.empty()) return;
        Bytes cover(sheet.size() / 4);
        for (size_t i = 0; i < cover.size(); ++i) cover[i] = sheet[i * 4 + 1];
        const auto inked = [&](unsigned row, unsigned from) {
            const uint8_t* at = &cover[static_cast<size_t>(row) * kSheetWidth];
            return std::any_of(at + from, at + kSheetWidth, [](uint8_t c) { return c >= 128; });
        };
        const unsigned last = static_cast<unsigned>(names.size()) * kRowHeight;
        int top = -1, bottom = -1;
        for (int y = 0; y < kRowHeight; ++y)
            if (inked(last + static_cast<unsigned>(y), 0)) {
                if (top < 0) top = y;
                bottom = y + 1;
            }
        if (top < 0 || bottom - top < 8) {
            hostlog::Warn("intro: the game drew no text");
            return;
        }
        baseline = bottom;
        cap = bottom - top;
        for (size_t i = 0; i < names.size(); ++i) {
            const unsigned row = static_cast<unsigned>(i) * kRowHeight;
            bool cut = false;
            for (unsigned y = 0; y < kRowHeight && !cut; ++y) cut = inked(row + y, kSheetWidth - 4);
            if (cut && names[i].points / 2 >= kSmallestPoints) {
                names[i].points /= 2;
                waiting.push_back(names[i]);
                continue;
            }
            const double size = static_cast<double>(names[i].points) / kPoints;
            *names[i].line = recording::intro::CutLine(cover, kSheetWidth, row, kRowHeight, baseline * size, cap * size);
            names[i].line->indent -= kInset;
        }
    }
}

// --- the picture -------------------------------------------------------------------------------------------------------

// The workshop's picture of a custom map: the file beside it, or the game's cached one (which may start a download, so
// asking early helps). "" for a map that was never published.
std::string PictureFile(const race::Track& track) {
    static const std::string kCustom = "custom:";
    if (!track.custom || !track.image.empty()) return track.image;
    const uint64_t id = track.key.rfind(kCustom, 0) == 0 ? std::strtoull(track.key.c_str() + kCustom.size(), nullptr, 10) : 0;
    return id ? workshop::Image(id) : "";
}
// The picture of one of the game's own tracks, a texture of the game's, asked for in full detail.
eng::Weak LoadedTexture(const race::Track& track) {
    static const std::string kOfficial = "map:";
    if (track.custom || track.key.rfind(kOfficial, 0) != 0) return {};
    const std::string path = tracks::Image(track.key.substr(kOfficial.size()));
    Obj texture = path.empty() ? nullptr : cosmetics::LoadAsset(eng::Widen(path));
    if (!texture || !eng::IsA(texture, eng::FindClass("Texture2D"))) return {};
    if (eng::FindFunction(eng::ClassOf(texture), "SetForceMipLevelsToBeResident")) {
        eng::Params stream(eng::FunctionOn(texture, "SetForceMipLevelsToBeResident"));
        stream.Set("Seconds", 30.0f);
        stream.Set("CinematicTextureGroups", int32_t{0});
        eng::Invoke(texture, stream);
    }
    return eng::MakeWeak(texture);
}
Image TexturePicture(const eng::Weak& loaded) {
    Obj texture = eng::Get(loaded);
    if (!texture) return {};
    const int32_t w = eng::Call(texture, "Blueprint_GetSizeX").ReturnAs<int32_t>(), h = eng::Call(texture, "Blueprint_GetSizeY").ReturnAs<int32_t>();
    if (w < 16 || h < 16 || w > 16384 || h > 16384) return {};
    const double scale = std::min({1.0, 1280.0 / w, 960.0 / h});
    const int width = std::max(1, static_cast<int>(w * scale)), height = std::max(1, static_cast<int>(h * scale));
    // Below the picture, a strip of half-bright white: how it comes back says whether the canvas already stored the
    // colours as a screen shows them (about 188) or left them linear (128), which is then put right here.
    constexpr int kStrip = 8;
    Obj plain = cosmetics::LoadAsset(L"/Engine/EngineResources/WhiteSquareTexture.WhiteSquareTexture");
    Bytes pixels = Drawn(width, height + kStrip, [&](Obj canvas) {
        DrawTexture(canvas, texture, {0, 0}, {static_cast<double>(width), static_cast<double>(height)}, kWhite);
        if (plain) DrawTexture(canvas, plain, {0, static_cast<double>(height)}, {static_cast<double>(width), kStrip}, {0.5f, 0.5f, 0.5f, 1});
    });
    if (pixels.empty()) return {};
    const uint8_t half = pixels[(static_cast<size_t>(height + kStrip / 2) * static_cast<size_t>(width) + static_cast<size_t>(width) / 2) * 4 + 1];
    pixels.resize(static_cast<size_t>(width) * static_cast<size_t>(height) * 4);
    if (half > 100 && half < 158) {
        uint8_t shown[256];
        for (int i = 0; i < 256; ++i) {
            const double v = i / 255.0;
            shown[i] = static_cast<uint8_t>(std::lround(255 * (v <= 0.0031308 ? 12.92 * v : 1.055 * std::pow(v, 1 / 2.4) - 0.055)));
        }
        for (uint8_t& p : pixels) p = shown[p];
    }
    return {static_cast<unsigned>(width), static_cast<unsigned>(height), std::move(pixels)};
}

// The player's Steam avatar; empty until Steam has it.
Image Avatar() {
    uint32_t w = 0, h = 0;
    Bytes pixels;
    if (!steam::Avatar(steam::OwnSteamId(), w, h, pixels)) return {};
    for (size_t i = 0; i + 3 < pixels.size(); i += 4) std::swap(pixels[i], pixels[i + 2]);
    return {w, h, std::move(pixels)};
}

// Texts to have drawn together, each into its words.
class Writing {
public:
    void Add(const std::string& text, const wchar_t* face, recording::intro::Text& words) {
        const std::vector<std::wstring> split = recording::intro::Words(eng::Widen(text));
        words.assign(split.size(), Line());
        for (size_t i = 0; i < split.size(); ++i) names_.push_back({split[i], face, &words[i], kPoints});
    }
    // In the game's font, or in Windows' where that fails: how many words that was.
    int Draw() {
        DrawNames(names_);
        int windows = 0;
        for (const Wanted& name : names_)
            if (name.line->Empty()) {
                *name.line = recording::intro::WindowsLine(name.text, std::wcscmp(name.face, L"Regular") == 0);
                ++windows;
            }
        return windows;
    }

private:
    std::vector<Wanted> names_;
};

std::shared_ptr<const Parts> PartsOf(const race::Track& track, const eng::Weak& texture) {
    auto parts = std::make_shared<Parts>();
    parts->file = eng::Widen(PictureFile(track));
    if (parts->file.empty()) parts->picture = TexturePicture(texture);
    parts->avatar = Avatar();
    if (track.daily) ux::PictureBytes("achievement-daily-256.png", &parts->nameIcon, &parts->nameIconSize);
    Writing writing;
    writing.Add(track.name, L"Regular", parts->name);
    writing.Add("Ran By", L"Semilight", parts->ranBy);
    writing.Add(Player(), L"Semilight", parts->player);
    if (!track.author.empty()) writing.Add("Map by " + track.author, L"Semilight", parts->mapBy);
    const int windows = writing.Draw();
    hostlog::Info("intro: parts of \"" + track.name + "\" gathered, picture " +
                  (!parts->file.empty() ? "from " + eng::Narrow(parts->file.c_str(), static_cast<int>(parts->file.size()))
                   : parts->picture.Empty() ? "none" : "from the game (" + std::to_string(parts->picture.width) + "x" +
                                                          std::to_string(parts->picture.height) + ")") +
                  (parts->avatar.Empty() ? ", no avatar yet" : "") +
                  (windows ? "; " + std::to_string(windows) + " word(s) in Windows' font" : ""));
    return parts;
}
void Gather(const race::Track& track) {
    gParts = PartsOf(track, gTexture);
    gMap = Signature(track);
}

// The card of an older recording, made anew for a re-encode that waits for it (recordcheck::CardParts).
struct Older {
    uint64_t id = 0, workshop = 0;
    recording::history::Source source;
    race::Track track;
    eng::Weak texture;
    double since = 0;
};
Older gOlder;
constexpr double kOlderPatience = 10;       // seconds for Steam to have the map's maker, its picture and the player's
constexpr double kOlderRunPatience = 25;    // for a moment between runs, then

void StartOlder(uint64_t id) {
    gOlder = {};
    gOlder.id = id;
    gOlder.since = game::Seconds();
    if (!recording::history::Find(id, gOlder.source)) return;
    race::Track& track = gOlder.track;
    track.key = recording::history::MapKey(id);
    track.name = gOlder.source.track;
    track.custom = track.key.rfind("custom:", 0) == 0;
    track.daily = !gOlder.source.daily.empty();
    gOlder.workshop = recording::history::WorkshopId(track.key);
    gOlder.texture = LoadedTexture(track);
}
}  // namespace

void OlderFrame() {
    const uint64_t wanted = recording::recordcheck::CardWanted();
    if (!wanted) {
        if (gOlder.id) gOlder = {};
        return;
    }
    if (wanted != gOlder.id) StartOlder(wanted);
    const double waited = game::Seconds() - gOlder.since;
    if (gOlder.source.id != wanted) return recording::recordcheck::CardMade(wanted, nullptr);
    bool ready = waited >= kSettleSeconds && !Avatar().Empty();
    if (gOlder.workshop) {
        workshop::BoardName(gOlder.workshop);       // (has Steam asked about the map, if it wasn't yet)
        const steam::Details* item = workshop::Item(gOlder.workshop);
        gOlder.track.author = item ? workshop::Name(item->owner) : "";
        ready = ready && !gOlder.track.author.empty() && !PictureFile(gOlder.track).empty();
    }
    if (!ready && waited < kOlderPatience) return;
    if ((race::Active() || race::Countdown()) && waited < kOlderRunPatience) return;
    const recording::history::Source& run = gOlder.source;
    const auto parts = WithRun(*PartsOf(gOlder.track, gOlder.texture), run.achievement, run.rank, run.time, run.recordedAt, run.clip);
    recording::recordcheck::CardMade(wanted, parts);
}

void Frame() {
    if (!race::OnTrack()) return;
    const race::Track& track = race::CurrentTrack();
    if (track.key.empty() || track.name.empty()) return;
    const std::string map = Signature(track);
    if (map != gSeen) {
        const bool opened = gSeen.substr(0, gSeen.find('\n')) != track.key;
        gSeen = map;
        gSeenAt = game::Seconds();
        if (map == gMap) return;
        if (opened || !eng::Get(gTexture)) gTexture = LoadedTexture(track);
        PictureFile(track);
        Avatar();       // (has Steam fetch it)
    }
    if (map == gMap || game::Seconds() - gSeenAt < kSettleSeconds || race::Active() || race::Countdown()) return;
    Gather(track);
}

std::shared_ptr<const Parts> Now() {
    const race::Track& track = race::CurrentTrack();
    if (track.key.empty() || track.name.empty()) return nullptr;
    const std::string map = Signature(track);
    // One without a picture is tried again: a workshop picture may have been downloaded since.
    if (map != gMap || (gParts->file.empty() && gParts->picture.Empty() && !PictureFile(track).empty())) {
        if (map != gSeen) gTexture = LoadedTexture(track);
        Gather(track);
    } else if (gParts->avatar.Empty()) {
        if (Image avatar = Avatar(); !avatar.Empty()) {
            auto whole = std::make_shared<Parts>(*gParts);
            whole->avatar = std::move(avatar);
            gParts = std::move(whole);
        }
    }
    return gParts;
}

std::shared_ptr<const Parts> WithRun(const Parts& parts, recording::Achievement achievement, int rank, double seconds,
                                     int64_t at, bool clip) {
    static constexpr struct { const char *name, *icon; } kRuns[] = {
        {}, {"Personal Best", "achievement-pb-256.png"}, {"Bronze Medal", "achievement-bronze-256.png"},
        {"Silver Medal", "achievement-silver-256.png"}, {"Gold Medal", "achievement-gold-256.png"},
        {"Author Medal", "achievement-author-256.png"}, {"TOP 10", "achievement-top10-256.png"},
        {"World Record", "achievement-wr-256.png"}, {}};
    auto whole = std::make_shared<Parts>(parts);
    Writing writing;
    const auto& run = kRuns[static_cast<size_t>(achievement)];
    if (run.name || clip) {
        const bool placed = achievement == recording::Achievement::Top10 && rank >= 2 && rank <= 10;
        const auto label = [clip](std::string name) { return !clip ? name : name.empty() ? "Clip" : name + " Clip"; };
        writing.Add(label(placed ? "TOP " + std::to_string(rank) : run.name ? run.name : ""), L"Semilight", whole->achievement);
        if (achievement == recording::Achievement::WorldRecord) writing.Add(label("Former WR"), L"Semilight", whole->former);
        size_t size = 0;
        const unsigned char* data = nullptr;
        std::string icon = clip ? "achievement-clip-256.png" : run.icon;
        if (placed && !clip) icon = "achievement-top10-" + std::to_string(rank) + "-256.png";
        if (ux::PictureBytes(icon.c_str(), &data, &size)) {
            whole->icon = data;
            whole->iconSize = size;
        }
    }
    const auto add = [&](const std::wstring& text, recording::intro::Text& words) {
        writing.Add(eng::Narrow(text.c_str(), static_cast<int>(text.size())), L"Semilight", words);
    };
    if (seconds > 0) add(recording::intro::TimeText(seconds), whole->time);
    add(recording::intro::DateText(at), whole->date);
    writing.Draw();
    return whole;
}

std::vector<Line> Lines(const std::vector<std::wstring>& texts) {
    std::vector<Line> lines(texts.size());
    std::vector<Wanted> wanted;
    for (size_t i = 0; i < texts.size(); ++i) wanted.push_back({texts[i], L"Semilight", &lines[i], kPoints});
    DrawNames(std::move(wanted));
    return lines;
}

}  // namespace introparts
