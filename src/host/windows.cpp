// Windows: rows of widgets anywhere on screen, in any map. Each is a plain UserWidget added to the viewport
// (the viewport keeps it alive) holding CanvasPanel > Border > [sidebar] + VerticalBox of views, each view a
// VerticalBox of rows (HorizontalBoxes). Built when the window is visible and a player controller exists, rebuilt
// after a map change or a layout change. Switching views only changes visibility.
#include <windows.h>

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <map>
#include <set>

#include "cosmetics.hpp"
#include "createpage.hpp"
#include "editor.hpp"
#include "hub.hpp"
#include "game.hpp"
#include "input.hpp"
#include "log.hpp"
#include "manager.hpp"
#include "placement.hpp"
#include "plugins.hpp"
#include "recorder/recorder_status.hpp"
#include "storage.hpp"
#include "ui.hpp"
#include "ux.hpp"
#include "widgets.hpp"

using eng::Obj;
namespace w = ui::widgets;

namespace ui {
namespace {
const ui::Color kClearIdle{0.7f, 0.7f, 0.7f, 1};    // a text box's x when the pointer isn't on it
}  // namespace

namespace {

std::vector<std::unique_ptr<Window>> gWindows;
float gSimulatedSlider = -1;
bool gListOpen = false;                         // the window being synced has a dropdown whose list is open, or was a frame ago
bool gTyping = false;
constexpr int kEnterKey = 0x0D;             // VK_RETURN
constexpr int kFocusAttempts = 60;          // frames to keep asking for keyboard focus
constexpr Color kButtonColor{0.15f, 0.15f, 0.15f, 1};
constexpr Color kWhite{1, 1, 1, 1};
constexpr Color kInputBackground{0.08f, 0.08f, 0.1f, 1};

// The pictures made from files, most recently used last. The game keeps each one alive for as long as it is in here, and it
// is forgotten here the moment it no longer has to: one looked up while the game was already taking it down (nothing had
// shown it for a while) showed up blank, and could crash the game when it was drawn.
class FilePictures {
public:
    Obj Find(const std::string& path) {
        for (size_t i = kept_.size(); i-- > 0;) {
            if (kept_[i].path != path) continue;
            Obj texture = eng::Get(kept_[i].texture);
            std::rotate(kept_.begin() + static_cast<std::ptrdiff_t>(i), kept_.begin() + static_cast<std::ptrdiff_t>(i) + 1, kept_.end());
            if (!texture) kept_.pop_back();
            return texture;
        }
        return nullptr;
    }
    void Keep(const std::string& path, Obj texture) {
        if (kept_.size() >= kMost) {
            cosmetics::LetGo(eng::Get(kept_.front().texture));
            kept_.erase(kept_.begin());
        }
        cosmetics::KeepAlive(texture);
        kept_.push_back({path, eng::MakeWeak(texture)});
    }

private:
    static constexpr size_t kMost = 120;            // (a slideshow has 30)
    struct Kept {
        std::string path;
        eng::Weak texture;
    };
    std::vector<Kept> kept_;
};
FilePictures gFiles;

// A card's colour: its own (SetCardStyle) or the window's card colour.
Color CardColorOf(const Window& win, size_t card) {
    return card < win.cardColor.size() && win.cardColor[card].a >= 0 ? win.cardColor[card] : win.cardBackground;
}

// A card with a thin line around it that follows its rounded corners (SetCardFrame).
Obj Framed(Obj tree, Obj card, const Window::Frame& frame) {
    ux::OutlineBrush(card, "Background", 1, frame.color);
    Obj box = frame.width > 0 ? w::Spawn("SizeBox", tree) : nullptr;
    if (!box) return card;
    eng::Call(box, "SetWidthOverride", frame.width);
    w::AddChild(box, card);
    return box;
}

// Whether a row is in a card or in a box on it.
bool InCard(const Window& win, int row, size_t card) {
    for (int c = win.rowCard[static_cast<size_t>(row)]; c >= 0; c = win.cardParent[static_cast<size_t>(c)])
        if (static_cast<size_t>(c) == card) return true;
    return false;
}

// A PNG or JPG file as a texture, loaded once for as long as it is among the last ones used.
Obj LoadTexture(const std::string& path) {
    static std::map<std::string, eng::Weak> textures;
    if (const auto it = textures.find(path); it != textures.end())
        if (Obj cached = eng::Get(it->second)) return cached;
    if (Obj kept = gFiles.Find(path)) return kept;
    const std::wstring wide = eng::Widen(path);
    // A texture of the game's ("/Game/Maps/Screenshots/IMG_TheTower.IMG_TheTower"): loaded as an asset.
    if (path.rfind("/Game/", 0) == 0) {
        Obj asset = cosmetics::LoadAsset(wide);
        textures[path] = eng::MakeWeak(asset);
        if (!asset) hostlog::Warn("image could not be loaded: " + path);
        return asset;
    }
    // One of the host's own pictures ("host:achievement-gold.png").
    if (path.rfind(ui::kHostPicture, 0) == 0) {
        Obj own = ux::Picture(path.c_str() + ui::kHostPicture.size());
        textures[path] = eng::MakeWeak(own);
        return own;
    }
    if (path.empty() || GetFileAttributesW(wide.c_str()) == INVALID_FILE_ATTRIBUTES) return nullptr;
    const eng::FString file{wide.c_str(), static_cast<int32_t>(wide.size() + 1), static_cast<int32_t>(wide.size() + 1)};
    Obj texture = eng::Call(eng::FindCdo("KismetRenderingLibrary"), "ImportFileAsTexture2D", game::PlayerController(), file).ReturnObj();
    if (texture) gFiles.Keep(path, texture);
    else hostlog::Warn("image could not be loaded: " + path);
    return texture;
}

void ShowImage(Obj image, const std::string& path) {
    Obj texture = LoadTexture(path);
    if (image && texture) eng::Call(image, "SetBrushFromTexture", texture, uint8_t{0});
    // No picture (yet): a dark box rather than the image widget's plain white brush.
    if (image) eng::Call(image, "SetColorAndOpacity", texture ? ui::Color{1, 1, 1, 1} : ui::Color{0.02f, 0.022f, 0.03f, 1});
}

// An icon that is one of the host's own pictures (`pm-<name>.png`), tinted by the button's text colour.
bool OwnPicture(const std::string& icon) {
    for (const char* own : {"cog", "trash", "plus", "folder", "lock", "unlock", "watch"})
        if (icon == own) return true;
    return false;
}

// Play is a right-pointing triangle built from stacked bars; pause is two bars. Drawn from rectangles rather
// than glyphs the game's font may not have. Icons never take hits, so the button under them gets the click.
Obj BuildIconButton(Obj tree, Widget& item) {
    Obj button = w::Spawn("Button", tree), frame = w::Spawn("SizeBox", tree), overlay = w::Spawn("Overlay", tree);
    Obj pause = w::Spawn("HorizontalBox", tree), play = w::Spawn("VerticalBox", tree);
    Obj down = w::Spawn("VerticalBox", tree), up = w::Spawn("VerticalBox", tree);
    if (!button || !frame || !overlay || !pause || !play || !down || !up) return nullptr;
    w::Unfocusable(button);
    // Button.SetSize / SetCornerRadius / SetBackground / SetTextColor: a round button of any size
    // with the icon in the text colour, scaled to the button
    if (item.buttonRadius > 0) w::RoundButton(button, item.buttonRadius);
    eng::Call(button, "SetBackgroundColor", item.backgroundSet ? item.background : kButtonColor);
    const Color ink = item.colorSet ? item.color : kWhite;
    const bool arrow = item.text == "down" || item.text == "up";
    const bool sized = item.iconW > 0 && item.iconH > 0;
    eng::Call(frame, "SetWidthOverride", sized ? item.iconW : (arrow || (item.text != "cog" && OwnPicture(item.text)) ? 30.0f : 56.0f));
    eng::Call(frame, "SetHeightOverride", sized ? item.iconH : 22.0f);
    const float scale = sized ? item.iconH / 40.0f : 18.0f / 18.0f;   // icons drawn for a 40 px tall button when sized
    const float barW = sized ? 6.0f * scale : 5.0f, barH = sized ? 18.0f * scale : 18.0f, gap = sized ? 6.0f * scale : 5.0f;
    for (int i = 0; i < 2; ++i) w::AddToRow(pause, w::Block(tree, barW, barH, ink), i == 0 ? 0.0f : gap);
    // the triangle from 1 px rows (sized) or 2 px rows: a right-pointing triangle, its point at the middle row
    const int kRows = sized ? static_cast<int>(barH) : 9;
    const float rowH = sized ? 1.0f : 2.0f, maxW = sized ? barH * 0.9f : 17.5f;
    // optically centred: the triangle's mass sits left, so it is nudged right by a sixth of its width
    if (sized) eng::Call(play, "SetRenderTranslation", w::Vec2{maxW / 6.0f, 0.0f});
    for (int r = 0; r < kRows; ++r) {
        const float half = static_cast<float>(kRows - 1) / 2.0f;
        const float width = sized ? maxW * (1.0f - std::abs(static_cast<float>(r) - half) / (half + 0.5f)) : static_cast<float>(std::min(r, kRows - 1 - r) + 1) * 3.5f;
        if (Obj slot = eng::Call(play, "AddChildToVerticalBox", w::Block(tree, width < 1 ? 1 : width, rowH, ink)).ReturnObj())
            eng::Call(slot, "SetHorizontalAlignment", w::kAlignLeft);
    }
    // Arrows: rows of shrinking (down) or growing (up) width, centred.
    constexpr int kArrowRows = 6;
    for (int r = 0; r < kArrowRows; ++r)
        for (Obj box : {down, up}) {
            const int step = box == down ? kArrowRows - 1 - r : r;
            if (Obj slot = eng::Call(box, "AddChildToVerticalBox", w::Block(tree, 2.0f + 2.5f * static_cast<float>(step), 2, ink)).ReturnObj())
                eng::Call(slot, "SetHorizontalAlignment", w::kAlignCenter);
        }
    // the cog (the classic menu's way into its settings), the trash can, the plus and the folder: the plugin manager's own pictures
    Obj cogBox = w::Spawn("SizeBox", tree), cog = w::Spawn("Image", tree);
    if (cogBox && cog) {
        // a picture of the plugin's own (a .png file named as the icon) is as tall as the play icon
        const float side = sized ? item.iconH * 0.6f : 20.0f;
        // SetIconFill: the picture covers the whole button (its size, no padding around it)
        const bool fill = sized && item.iconFill;
        // (SetIconInset: that far in from the edges, the button's colour round it as a frame)
        const float inset = fill ? std::max(0.0f, std::min(item.iconInset, std::min(item.iconW, item.iconH) / 2 - 1)) : 0;
        eng::Call(cogBox, "SetWidthOverride", fill ? item.iconW - 2 * inset : side);
        eng::Call(cogBox, "SetHeightOverride", fill ? item.iconH - 2 * inset : side);
        w::AddChild(cogBox, cog);
        item.iconPicture = eng::MakeWeak(cog);
    }
    for (Obj icon : {pause, play, down, up, cogBox}) w::AddToOverlay(overlay, icon, w::kAlignCenter, w::kAlignCenter, {0, 0, 0, 0});
    w::AddChild(frame, overlay);
    Obj frameSlot = w::AddChild(button, frame);
    if (item.iconW > 0 && item.iconH > 0 && item.iconFill) {
        if (frameSlot) eng::Call(frameSlot, "SetPadding", w::Margin{0, 0, 0, 0});
        w::NoButtonPadding(button);
        // SetBackground with alpha 0: the picture is the whole button, with no box or outline behind it
        if (item.backgroundSet && item.background.a <= 0) w::Transparent(button);
    }
    item.main = eng::MakeWeak(button);
    item.iconA = eng::MakeWeak(play);
    item.iconB = eng::MakeWeak(pause);
    item.iconC = eng::MakeWeak(down);
    item.iconD = eng::MakeWeak(up);
    item.iconE = eng::MakeWeak(cogBox);
    item.shownText = "";                // never an icon name: the right icon (or none) is shown on the first sync
    return button;
}

void FontOf(Obj text, const Widget& item) {
    const std::string& font = !item.font.empty() ? item.font : (item.window ? item.window->font : item.font);
    const std::string& face = !item.font.empty() ? item.typeface : (item.window ? item.window->typeface : item.typeface);
    if (!font.empty()) w::SetFontFace(text, font, face);
}

// A slider given a colour (Slider.SetColor) shows it on the handle and, darker, on the bar.
Color SliderBar(const Color& c) { return {c.r * 0.5f, c.g * 0.5f, c.b * 0.5f, 1}; }

// A text area's lines, as text blocks in its scroll box. Blocks are used again, and hidden when there are too many. Returns
// the block that begins with the line to scroll to, or null.
Obj ShowLines(Obj outer, Obj scroll, Widget& item) {
    struct Run {
        std::string text;
        Color color;
    };
    std::vector<Run> runs;
    int line = 0, target = -1;
    bool joins = false;                 // the last run may take another line in the box's colour
    for (size_t at = 0; at <= item.text.size(); ++line) {
        size_t end = item.text.find('\n', at);
        if (end == std::string::npos) end = item.text.size();
        const std::string text = item.text.substr(at, end - at);
        const auto own = item.lineColors.find(line);
        const bool plain = own == item.lineColors.end();
        if (line == item.scrollLine) target = static_cast<int>(runs.size());
        if (plain && joins && line != item.scrollLine) runs.back().text += "\n" + text;
        else runs.push_back({text, plain ? item.color : own->second});
        joins = plain;
        at = end + 1;
    }
    const auto same = [](const Color& a, const Color& b) { return a.r == b.r && a.g == b.g && a.b == b.b && a.a == b.a; };
    for (size_t i = 0; i < std::max(runs.size(), item.lineBlocks.size()); ++i) {
        if (i >= item.lineBlocks.size()) {
            Obj text = w::Spawn("TextBlock", outer);
            if (!text) return nullptr;
            w::SetFontSize(text, item.size);
            eng::Call(text, "SetAutoWrapText", uint8_t{1});
            w::SetText(text, runs[i].text);
            w::SetTextColor(text, runs[i].color);
            w::AddChild(scroll, text);
            item.lineBlocks.push_back({eng::MakeWeak(text), runs[i].text, runs[i].color});
            continue;
        }
        Widget::LineBlock& block = item.lineBlocks[i];
        Obj text = eng::Get(block.text);
        const bool visible = i < runs.size();
        if (visible != block.visible) {
            w::SetVisibility(text, visible ? w::kHitTestInvisible : w::kCollapsed);
            block.visible = visible;
        }
        if (!visible) continue;
        if (block.shown != runs[i].text) {
            w::SetText(text, runs[i].text);
            block.shown = runs[i].text;
        }
        if (!same(block.color, runs[i].color)) {
            w::SetTextColor(text, runs[i].color);
            block.color = runs[i].color;
        }
    }
    item.shownText = item.text;
    item.linesDirty = false;
    return target >= 0 ? eng::Get(item.lineBlocks[static_cast<size_t>(target)].text) : nullptr;
}

Obj BuildWidget(Obj tree, Widget& item) {
    switch (item.kind) {
        case Kind::Text: {
            Obj text = w::Spawn("TextBlock", tree);
            w::SetVisibility(text, w::kHitTestInvisible);     // clicks go to what is under it (a drag surface)
            w::SetFontSize(text, item.size);
            FontOf(text, item);
            w::SetText(text, item.text);
            w::SetTextColor(text, item.color);
            if (item.justify) eng::Call(text, "SetJustification", item.justify);
            if (item.wrap && item.textWidth > 0) eng::Call(text, "SetAutoWrapText", uint8_t{1});
            item.main = eng::MakeWeak(text);
            item.shownText = item.text;
            item.colorDirty = false;
            Obj shown = text;
            if (item.strike) {          // the line is as wide as the text, not as its column: in a row that is only as wide
                Obj row = w::Spawn("HorizontalBox", tree), over = w::Spawn("Overlay", tree), line = w::Spawn("Border", tree),
                    thin = w::Spawn("SizeBox", tree);
                if (!row || !over || !line || !thin) return text;
                eng::Call(line, "SetBrushColor", item.color);
                eng::Call(thin, "SetHeightOverride", 2.0f);
                w::AddChild(thin, line);
                w::AddToOverlay(over, text, w::kAlignFill, w::kAlignCenter, {0, 0, 0, 0});
                w::AddToOverlay(over, thin, w::kAlignFill, w::kAlignCenter, {0, 0, 0, 0});
                w::AddToRow(row, over, 0);
                w::SetVisibility(row, w::kHitTestInvisible);
                item.label = eng::MakeWeak(line);
                shown = row;
            }
            if (item.textWidth <= 0) return shown;
            Obj box = w::Spawn("SizeBox", tree);                // a column: the same width whatever the text
            if (!box) return shown;
            eng::Call(box, "SetWidthOverride", item.textWidth);
            w::AddChild(box, shown);
            return box;
        }
        case Kind::Button: {
            Obj button = w::Spawn("Button", tree), text = w::Spawn("TextBlock", tree);
            if (!button || !text) return nullptr;
            w::Unfocusable(button);
            if (item.buttonRadius > 0) w::RoundButton(button, item.buttonRadius);
            eng::Call(button, "SetBackgroundColor", item.background);
            item.backgroundDirty = false;
            w::SetFontSize(text, item.size > 0 && item.size != 16 ? item.size : 15);
            FontOf(text, item);
            w::SetText(text, item.text);
            w::SetTextColor(text, item.colorSet ? item.color : kWhite);
            item.colorDirty = false;
            w::AddChild(button, text);
            item.main = eng::MakeWeak(button);
            item.label = eng::MakeWeak(text);
            item.shownText = item.text;
            return button;
        }
        case Kind::IconButton:
            return BuildIconButton(tree, item);
        case Kind::Slider: {
            Obj box = w::Spawn("SizeBox", tree), slider = w::Spawn("Slider", tree);
            if (!box || !slider) return nullptr;
            w::Unfocusable(slider);
            if (item.width > 0) eng::Call(box, "SetWidthOverride", item.width);     // 0: the rest of the row
            eng::Call(slider, "SetMinValue", 0.0f);
            eng::Call(slider, "SetMaxValue", 1.0f);
            eng::Call(slider, "SetSliderBarColor", item.colorSet ? SliderBar(item.color) : Color{0.4f, 0.4f, 0.4f, 1});
            eng::Call(slider, "SetSliderHandleColor", item.colorSet ? item.color : Color{0.55f, 0.85f, 0.0f, 1});    // the game's lime green
            item.colorDirty = false;
            w::AddChild(box, slider);
            item.main = eng::MakeWeak(slider);
            item.shownValue = -1;
            return box;
        }
        case Kind::Dropdown: {
            Obj box = w::Spawn("SizeBox", tree), combo = w::Spawn("ComboBoxString", tree);
            if (!box || !combo) return nullptr;
            w::Unfocusable(combo);
            // Left alone, the open list's text is black on the dark panel. The styles are read when the dropdown's
            // Slate widget is built, so they are set before it is on screen.
            {
                const Color text = item.colorSet ? item.color : kWhite;
                w::WriteSlateColor(combo, {"ForegroundColor"}, text);
                w::WriteSlateColor(combo, {"ItemStyle", "TextColor"}, text);
                w::WriteSlateColor(combo, {"ItemStyle", "SelectedTextColor"}, text);
            }
            if (item.styled) {
                // Dropdown.SetStyle: the box, its open list and their hover / press states in the plugin's colours
                const Color bg = item.background, hover = item.hoverBackground;
                for (const char* state : {"Normal", "Disabled"})
                    w::WriteSlateColor(combo, {"WidgetStyle", "ComboButtonStyle", "ButtonStyle", state, "TintColor"}, bg);
                for (const char* state : {"Hovered", "Pressed"})
                    w::WriteSlateColor(combo, {"WidgetStyle", "ComboButtonStyle", "ButtonStyle", state, "TintColor"}, hover);
                w::WriteSlateColor(combo, {"WidgetStyle", "ComboButtonStyle", "MenuBorderBrush", "TintColor"}, bg);
                for (const char* brush : {"EvenRowBackgroundBrush", "OddRowBackgroundBrush", "InactiveBrush"})
                    w::WriteSlateColor(combo, {"ItemStyle", brush, "TintColor"}, bg);
                for (const char* brush : {"EvenRowBackgroundHoveredBrush", "OddRowBackgroundHoveredBrush", "ActiveHoveredBrush",
                                          "InactiveHoveredBrush", "ActiveBrush", "SelectorFocusedBrush"})
                    w::WriteSlateColor(combo, {"ItemStyle", brush, "TintColor"}, hover);
                w::WriteSlateColor(combo, {"ItemStyle", "SelectedTextColor"}, item.selectedColor);
            }
            w::SetFontSize(combo, item.size > 0 && item.size != 16 ? item.size : 14, {"Font"});
            {
                const std::string& font = !item.font.empty() ? item.font : (item.window ? item.window->font : item.font);
                const std::string& face = !item.font.empty() ? item.typeface : (item.window ? item.window->typeface : item.typeface);
                if (!font.empty()) w::SetFontFace(combo, font, face, {"Font"});
            }
            // The open list's rows otherwise start flush with the list's own edge, left of where the closed box's
            // own chosen value sits (its ContentPadding). The padding value renders at roughly 2x in screen pixels
            // (21 measured as a ~42px shift), so 14 here nets a ~28px shift - 14px less than the original 21.
            w::IndentDropdownRows(combo, 14);
            // The arrow ended 16.5 units (33 px at 4K) inside the box's outline; the design has 21 px there: 10.5.
            w::MoveDropdownArrow(combo, -6);
            eng::Call(box, "SetWidthOverride", item.width);
            w::AddChild(box, combo);
            for (const auto& option : item.options) {
                const std::wstring ws = eng::Widen(option);
                eng::Call(combo, "AddOption", eng::FString{ws.c_str(), static_cast<int32_t>(ws.size() + 1), static_cast<int32_t>(ws.size() + 1)});
            }
            item.main = eng::MakeWeak(combo);
            item.shownSelected = -2;        // the selection is applied once it is on screen
            return box;
        }
        case Kind::Space: {
            Obj box = w::Spawn("SizeBox", tree);
            if (item.width > 0) eng::Call(box, "SetWidthOverride", item.width);
            item.main = eng::MakeWeak(box);
            return box;
        }
        case Kind::TextArea: {
            Obj box = w::Spawn("SizeBox", tree), scroll = w::Spawn("ScrollBox", tree);
            if (!box || !scroll) return nullptr;
            if (item.width > 0) eng::Call(box, "SetWidthOverride", item.width);
            if (item.height > 0) eng::Call(box, "SetHeightOverride", item.height);
            w::AddChild(box, scroll);
            item.main = eng::MakeWeak(scroll);
            item.lineBlocks.clear();
            ShowLines(tree, scroll, item);
            item.scrollToEnd = true;
            return box;
        }
        case Kind::TextInput: {
            Obj box = w::Spawn("SizeBox", tree), input = w::Spawn("EditableTextBox", tree);
            if (!box || !input) return nullptr;
            if (item.width > 0) eng::Call(box, "SetWidthOverride", item.width);
            eng::WriteBool(input, "ClearKeyboardFocusOnCommit", false);    // keep typing after Enter
            eng::WriteBool(input, "IsReadOnly", item.readOnly);             // still selectable and copyable
            item.readOnlyPending = false;
            // Left alone the typed text is light grey on a light box. Styles are read when the Slate widget is
            // built, so they are set before it is on screen.
            for (const char* member : {"ForegroundColor", "FocusedForegroundColor"}) w::WriteSlateColor(input, {"WidgetStyle", member}, kWhite);
            w::WriteSlateColor(input, {"WidgetStyle", "TextStyle", "ColorAndOpacity"}, kWhite);
            w::WriteSlateColor(input, {"WidgetStyle", "BackgroundColor"}, kInputBackground);
            w::SetFontSize(input, item.size, {"WidgetStyle", "TextStyle", "Font"});
            {
                const std::string& font = !item.font.empty() ? item.font : (item.window ? item.window->font : item.font);
                const std::string& face = !item.font.empty() ? item.typeface : (item.window ? item.window->typeface : item.typeface);
                if (!font.empty()) w::SetFontFace(input, font, face, {"WidgetStyle", "TextStyle", "Font"});
            }
            if (!item.text.empty()) w::SetHintText(input, item.text);
            item.main = eng::MakeWeak(input);
            Obj over = item.clearButton ? w::Spawn("Overlay", tree) : nullptr;
            Obj x = over ? w::Spawn("Button", tree) : nullptr, mark = x ? w::Spawn("TextBlock", tree) : nullptr;
            if (mark) {
                // an x at the box's right end, drawn as text on a transparent button
                Obj inputSlot = eng::Call(over, "AddChildToOverlay", input).ReturnObj();
                if (inputSlot) {
                    eng::Call(inputSlot, "SetHorizontalAlignment", w::kAlignFill);
                    eng::Call(inputSlot, "SetVerticalAlignment", w::kAlignFill);
                }
                w::Unfocusable(x);
                w::Transparent(x);
                w::SetFontSize(mark, item.size + 2);
                w::SetText(mark, "x");
                w::SetTextColor(mark, kClearIdle);
                // a rounded patch behind the x that lights up under the pointer, and the hand cursor
                Obj patch = w::Spawn("Border", tree);
                if (patch) {
                    w::RoundCorners(patch, 9);
                    eng::Call(patch, "SetBrushColor", Color{1, 1, 1, 0});
                    eng::Call(patch, "SetPadding", w::Margin{7, 0, 7, 1});
                    w::AddChild(patch, mark);
                    w::AddChild(x, patch);
                } else {
                    w::AddChild(x, mark);
                }
                eng::Call(x, "SetCursor", uint8_t{9});             // EMouseCursor::Hand
                item.iconB = eng::MakeWeak(mark);
                item.iconC = eng::MakeWeak(patch);
                w::AddToOverlay(over, x, w::kAlignEnd, w::kAlignCenter, w::Margin{0, 0, 4, 0});
                w::SetVisibility(x, item.typed.empty() ? w::kCollapsed : 0);
                item.iconA = eng::MakeWeak(x);
                w::AddChild(box, over);
            } else {
                w::AddChild(box, input);
            }
            // A rebuild (the window's layout changed: a dropdown got new options, say) keeps what was typed and the
            // typing itself: the text goes back in and the new box takes the keyboard focus the old one had.
            if (!item.pendingValue.empty()) item.valuePending = true;       // shown again after a rebuild
            if (item.focused) {
                item.focusRequested = true;
                item.focusAttempts = 0;
            }
            return box;
        }
        case Kind::CheckBox: {
            Obj row = w::Spawn("HorizontalBox", tree), box = w::Spawn("CheckBox", tree), text = w::Spawn("TextBlock", tree);
            if (!row || !box || !text) return nullptr;
            w::Unfocusable(box);
            eng::Call(box, "SetIsChecked", static_cast<uint8_t>(item.checked));
            w::SetFontSize(text, item.size);
            w::SetText(text, item.text);
            w::SetTextColor(text, item.colorSet ? item.color : kWhite);
            item.colorDirty = false;
            w::SetVisibility(text, w::kHitTestInvisible);
            w::AddToRow(row, box, 0);
            w::AddToRow(row, text, 4);
            item.main = eng::MakeWeak(box);
            item.label = eng::MakeWeak(text);
            item.shownChecked = item.checked;
            return row;
        }
        case Kind::Rect: {
            Obj rect = w::Spawn("Border", tree);
            if (!rect) return nullptr;
            eng::Call(rect, "SetBrushColor", item.color);
            w::SetVisibility(rect, w::kHitTestInvisible);
            item.colorDirty = false;
            item.main = eng::MakeWeak(rect);
            if (!item.placed) {                         // AddLine: in its row, as wide as the row, `height` tall
                Obj box = w::Spawn("SizeBox", tree);
                if (!box) return nullptr;
                eng::Call(box, "SetHeightOverride", item.height > 0 ? item.height : 1.0f);
                if (item.circle) {                      // AddCircle: as wide as it is tall, round
                    eng::Call(box, "SetWidthOverride", item.height);
                    w::RoundCorners(rect, item.height / 2);
                }
                w::AddChild(box, rect);
                return box;
            }
            return rect;
        }
        case Kind::Image: {
            Obj box = w::Spawn("SizeBox", tree), image = w::Spawn("Image", tree);
            if (!box || !image) return nullptr;
            if (item.width > 0) eng::Call(box, "SetWidthOverride", item.width);
            if (item.height > 0) eng::Call(box, "SetHeightOverride", item.height);
            ShowImage(image, item.text);
            w::SetVisibility(image, item.tooltip.empty() ? w::kHitTestInvisible : w::kVisible);     // a tooltip needs the mouse
            w::AddChild(box, image);
            item.main = eng::MakeWeak(image);
            item.shownText = item.text;
            return box;
        }
    }
    return nullptr;
}

void Forget(Window& win, bool keepSliderDrag = false) {
    win.host = win.border = win.slot = win.dragSurface = {};
    win.body = win.handleBox = win.handleGrip = win.handleLines = win.chevron = win.chevronIcon = win.handleRow = win.statusIcon = win.statusText = win.statusRoom = {};
    win.shownStatus = win.shownStatusPicture = "";
    win.listOpen = win.listWasOpen = false;
    win.hudApplied = false;
    win.dragging = win.pressed = win.placed = win.chevronPressed = win.handleLit = false;
    win.shownStatusWidth = win.shownStatusShift = win.shownStatusIndent = 0;
    win.measureIn = 0;
    win.viewBoxes.clear();
    win.rowBoxes.clear();
    win.rowShown.clear();
    win.cardOuters.clear();
    win.cardShown.clear();
    win.shownVisible = false;
    win.appliedView = -1;
    for (auto& item : win.items) {
        item->main = item->label = item->iconA = item->iconB = item->iconC = item->iconD = item->iconE = item->outer = {};
        item->wasPressed = item->focused = false;
        if (!keepSliderDrag || item->kind != Kind::Slider) item->dragging = false;
    }
}

Obj DockTarget(const Window& win) {
    switch (win.dock) {
        case Dock::Hub: return hub::DockPanel();
        case Dock::EditorDetails: return editor::DetailsContainer();
        case Dock::EditorTab: return editor::TabPage(win.editorTab);
        case Dock::CreatePage: return createpage::TabPage(win.createTab);
        default: return nullptr;
    }
}

bool SizedToScreen(const Window& win) { return win.screenWidth > 0 && win.screenHeight > 0; }
bool HasHandle(const Window& win) { return win.handle && win.dock == Dock::Screen && !SizedToScreen(win); }
bool HasStatus(const Window& win) { return win.statusHandle && HasHandle(win); }
// Its widgets are on the game's screen: a collapsed window with the recorder's status isn't there at all.
bool OnScreen(const Window& win) { return win.visible && !(win.collapsed && HasStatus(win)); }

constexpr float kHandleHeight = 20, kChevronWidth = 26, kChevronPicture = 20;
constexpr float kHandleRest = 0.6f;             // the lines' opacity until the pointer is on the strip

// With the recorder's status: as tall as the bar it is while collapsed.
float HandleHeight(const Window& win) { return HasStatus(win) ? static_cast<float>(placement::kBar.height) : kHandleHeight; }

// A window of a fixed size (SetRect) is that much under its handle.
w::Vec2 SlotSize(const Window& win) {
    const float handle = HasHandle(win) ? HandleHeight(win) : 0;
    return {win.rectWidth, win.collapsed ? handle : win.rectHeight + handle};
}

// What is in the middle of a handle: the lines, or with the recorder's status shown its picture and word.
bool HasLines(const Window& win) { return !HasStatus(win) || (!win.statusShown && win.statusMovable); }

// The recorder's picture and word (or the word alone), each where the collapsed bar has it.
Obj BuildStatus(Obj tree, Window& win) {
    Obj row = w::Spawn("HorizontalBox", tree), room = w::Spawn("SizeBox", tree), icon = w::Spawn("Image", tree), text = w::Spawn("TextBlock", tree);
    Obj words = w::Spawn("SizeBox", tree);
    if (!row || !room || !icon || !text || !words) return nullptr;
    const auto size = static_cast<float>(placement::kBar.iconSize);
    if (win.statusShown) {
        eng::Call(room, "SetWidthOverride", size);
        eng::Call(room, "SetHeightOverride", size);
        w::AddChild(room, icon);
        w::AddToRow(row, room, 0);
        win.statusIcon = eng::MakeWeak(icon);
    }
    w::SetFontSize(text, static_cast<float>(recstatus::TextSize()));
    w::SetFontFace(text, win.font, win.typeface);
    w::SetTextColor(text, kWhite);
    w::AddChild(words, text);
    w::AddToRow(row, words, win.statusShown ? static_cast<float>(placement::kBar.gap) : 0.0f);
    win.statusText = eng::MakeWeak(text);
    win.statusRoom = eng::MakeWeak(words);
    return row;
}

// The strip along a menu's top (its bottom when it opened upwards): two thin lines or the recorder's status in its middle and
// a chevron right of them, over a button that draws nothing and is what the player drags.
Obj BuildHandle(Obj tree, Window& win) {
    Obj box = w::Spawn("SizeBox", tree), over = w::Spawn("Overlay", tree), grip = w::Spawn("Button", tree);
    const bool bar = HasStatus(win), drawn = HasLines(win);
    const float height = HandleHeight(win);
    Obj row = w::Spawn("HorizontalBox", tree), lines = drawn ? w::Spawn("VerticalBox", tree) : BuildStatus(tree, win), balance = w::Spawn("SizeBox", tree);
    Obj chevron = w::Spawn("Button", tree), room = w::Spawn("SizeBox", tree), picture = w::Spawn("SizeBox", tree), icon = w::Spawn("Image", tree);
    if (!box || !over || !grip || !row || !lines || !balance || !chevron || !room || !picture || !icon) return nullptr;
    eng::Call(box, "SetHeightOverride", height);
    w::AddChild(box, over);
    w::Unfocusable(grip);
    w::Transparent(grip);
    w::AddToOverlay(over, grip, w::kAlignFill, w::kAlignFill, {0, 0, 0, 0});
    for (int i = 0; i < 2 && drawn; ++i)
        if (Obj slot = eng::Call(lines, "AddChildToVerticalBox", w::Block(tree, static_cast<float>(placement::kLinesWidth), 1, kWhite)).ReturnObj(); slot && i > 0)
            eng::Call(slot, "SetPadding", w::Margin{0, static_cast<float>(placement::kLinesGap), 0, 0});
    w::SetVisibility(lines, w::kHitTestInvisible);
    if (drawn) eng::Call(lines, "SetRenderOpacity", kHandleRest);
    // As wide as the chevron, so that the lines are in the window's middle. A bar has what it shows and its chevron in its
    // middle together, and so has the header it opens into: nothing moves then.
    eng::Call(balance, "SetWidthOverride", kChevronWidth);
    w::SetVisibility(balance, w::kHitTestInvisible);
    w::Unfocusable(chevron);
    w::Transparent(chevron);
    w::NoButtonPadding(chevron);
    eng::Call(room, "SetWidthOverride", kChevronWidth);
    eng::Call(room, "SetHeightOverride", height);
    eng::Call(picture, "SetWidthOverride", kChevronPicture);
    eng::Call(picture, "SetHeightOverride", kChevronPicture);
    ShowImage(icon, std::string(kHostPicture) + "pm-play.png");
    w::SetVisibility(icon, w::kHitTestInvisible);
    w::AddChild(picture, icon);
    Obj centre = w::Spawn("Overlay", tree);
    w::AddToOverlay(centre, picture, w::kAlignCenter, w::kAlignCenter, {0, 0, 0, 0});
    w::AddChild(room, centre);
    if (Obj slot = w::AddChild(chevron, room)) eng::Call(slot, "SetPadding", w::Margin{0, 0, 0, 0});
    constexpr float kRoom = (kChevronWidth - kChevronPicture) / 2;          // the chevron's button is that much wider on each side
    if (!bar) w::AddToRow(row, balance, 0);
    w::AddToRow(row, lines, 0);
    w::AddToRow(row, chevron, bar ? static_cast<float>(placement::kBar.gap) - kRoom : 0);
    w::SetVisibility(row, w::kSelfHitTestInvisible);
    w::AddToOverlay(over, row, w::kAlignCenter, w::kAlignCenter, {bar ? kRoom : 0, 0, 0, 0});
    if (bar && (win.headerX[win.upward] != 0 || win.headerY[win.upward] != 0))
        eng::Call(row, "SetRenderTranslation", w::Vec2{win.headerX[win.upward], win.headerY[win.upward]});
    win.handleRow = eng::MakeWeak(row);
    win.handleBox = eng::MakeWeak(box);
    win.handleGrip = eng::MakeWeak(grip);
    win.handleLines = eng::MakeWeak(lines);
    win.chevron = eng::MakeWeak(chevron);
    win.chevronIcon = eng::MakeWeak(icon);
    return box;
}

// Shows or hides everything under the handle. Shrunk, the window keeps its width.
void ApplyCollapsed(Window& win) {
    Obj body = eng::Get(win.body);
    if (!body) return;
    w::SetVisibility(body, win.collapsed ? w::kCollapsed : w::kSelfHitTestInvisible);
    eng::Call(eng::Get(win.handleBox), "SetMinDesiredWidth", win.collapsed ? win.fullWidth : 0.0f);
    eng::Call(eng::Get(win.chevronIcon), "SetRenderTransformAngle", win.collapsed ? 0.0f : win.upward ? -90.0f : 90.0f);    // (it points right as drawn)
    win.placed = false;
}

void Build(Window& win) {
    Obj host = nullptr, tree = nullptr, canvas = nullptr, dock = nullptr;
    if (win.dock != Dock::Screen) {
        // A section of the editor's details panel, or a row of the track hub: built into that panel's own widget tree.
        dock = DockTarget(win);
        if (!dock) return;
        tree = eng::OuterOf(dock);
    } else if (!w::NewScreen(game::PlayerController(), &host, &tree, &canvas)) {
        return;
    }
    Obj border = w::Spawn("Border", tree), column = w::Spawn("VerticalBox", tree);
    if (!border || !column) return;
    const bool sized = !dock && SizedToScreen(win);
    if (dock) {
        Obj slot = eng::Call(dock, "AddChildToVerticalBox", border).ReturnObj();
        if (!slot) return;
        eng::Call(slot, "SetPadding", win.dock == Dock::Hub         ? w::Margin{0, 0, 0, 8}
                                      : win.dock == Dock::EditorTab || win.dock == Dock::CreatePage ? w::Margin{0, 0, 0, 0}
                                                                    : w::Margin{0, 10, 0, 0});
        host = border;                          // what is removed when the section is rebuilt
    } else if (sized) {
        const double marginX = (1.0 - win.screenWidth) / 2, marginY = (1.0 - win.screenHeight) / 2;
        w::StretchOnCanvas(canvas, border, marginX, marginY, 1.0 - marginX, 1.0 - marginY);
    } else {
        win.slot = eng::MakeWeak(w::AddToCanvas(canvas, border, win.anchorX, win.anchorY, {win.pivotX, win.pivotY}, {win.offsetX, win.offsetY}));
        if (win.rectWidth > 0)
            if (Obj slot = eng::Get(win.slot)) {
                eng::Call(slot, "SetAutoSize", uint8_t{0});
                eng::Call(slot, "SetSize", SlotSize(win));
            }
        win.rectPending = false;
    }
    if (win.cornerRadius > 0) w::RoundCorners(border, win.cornerRadius);     // as cards are
    eng::Call(border, "SetBrushColor", win.background);
    w::Margin padding = sized ? w::Margin{16, 16, 16, 16} : w::Margin{12, 8, 12, 8};
    if (win.paddingX >= 0) padding.left = padding.right = win.paddingX;        // (each axis on its own: a negative keeps
    if (win.paddingY >= 0) padding.top = padding.bottom = win.paddingY;        // the default)

    // With a sidebar: HorizontalBox > [SizeBox > sidebar VerticalBox, rows VerticalBox (fills)].
    Obj content = column, sidebar = nullptr;
    if (win.sidebarWidth > 0) {
        Obj body = w::Spawn("HorizontalBox", tree), sideBox = w::Spawn("SizeBox", tree);
        sidebar = w::Spawn("VerticalBox", tree);
        if (!body || !sideBox || !sidebar) return;
        eng::Call(sideBox, "SetWidthOverride", win.sidebarWidth);
        w::AddChild(sideBox, sidebar);
        if (Obj slot = eng::Call(body, "AddChildToHorizontalBox", sideBox).ReturnObj())
            eng::Call(slot, "SetPadding", w::Margin{0, 0, 16, 0});
        w::FillSlot(eng::Call(body, "AddChildToHorizontalBox", column).ReturnObj());
        content = body;
    }
    // Placed items: a CanvasPanel laid over the rows, the same size.
    Obj placedLayer = nullptr;
    if (std::any_of(win.items.begin(), win.items.end(), [](const auto& i) { return i->placed && !i->retired; })) {
        Obj layer = w::Spawn("Overlay", tree);
        placedLayer = w::Spawn("CanvasPanel", tree);
        if (!layer || !placedLayer) return;
        w::AddToOverlay(layer, content, w::kAlignFill, w::kAlignFill, {0, 0, 0, 0});
        w::AddToOverlay(layer, placedLayer, w::kAlignFill, w::kAlignFill, {0, 0, 0, 0});
        w::SetVisibility(placedLayer, w::kHitTestInvisible);
        content = layer;
    }
    if (HasHandle(win)) {
        // The handle above everything else (under it when it opens upwards), from edge to edge; the window's padding is the
        // rest's.
        Obj stack = w::Spawn("VerticalBox", tree), handle = BuildHandle(tree, win);
        if (!stack || !handle) return;
        if (!win.upward) eng::Call(stack, "AddChildToVerticalBox", handle);
        Obj slot = eng::Call(stack, "AddChildToVerticalBox", content).ReturnObj();
        if (!slot) return;
        if (win.upward) eng::Call(stack, "AddChildToVerticalBox", handle);
        if (HasStatus(win) && (win.blocksClicks || win.movable)) {      // (what the border's own padding was, see below)
            padding.left += 4, padding.right += 4;
            (win.upward ? padding.top : padding.bottom) += 2;
        }
        eng::Call(slot, "SetPadding", win.upward ? w::Margin{padding.left, padding.top, padding.right, 2} : w::Margin{padding.left, 2, padding.right, padding.bottom});
        w::FillSlot(slot);
        win.body = eng::MakeWeak(content);
        padding = {0, 0, 0, 0};
        content = stack;
    }
    const bool movable = win.movable && !sized;
    if (win.blocksClicks || movable || dock) {
        // Border > Overlay > [a button that draws nothing and fills the window, the content]. The button takes
        // every click that lands on the window between widgets, so nothing underneath (the game's menus, or the
        // game itself) receives it. The padding goes on the content so the button reaches the window's edges.
        // A window docked in one of the game's panels always has it: the wheel over its texts and gaps then
        // scrolls the panel (a button leaves the wheel to its scroll box) instead of reaching the game's camera.
        Obj overlay = w::Spawn("Overlay", tree), blocker = w::Spawn("Button", tree);
        if (!overlay || !blocker) return;
        w::Unfocusable(blocker);
        w::Transparent(blocker);
        w::AddChild(border, overlay);
        if (HasStatus(win)) {
            // A border's own padding (4 at the sides, 2 above and under) would keep the header that much from where the
            // collapsed bar is: the rest of the window gets it instead.
            eng::Call(border, "SetPadding", w::Margin{0, 0, 0, 0});
        }
        w::AddToOverlay(overlay, blocker, w::kAlignFill, w::kAlignFill, {0, 0, 0, 0});
        if (movable) win.dragSurface = eng::MakeWeak(blocker);
        w::AddToOverlay(overlay, content, w::kAlignFill, w::kAlignFill, padding);
    } else {
        eng::Call(border, "SetPadding", padding);
        w::AddChild(border, content);
    }

    // The header (rows of view -1, shown with every view) above one VerticalBox per view, each taking all the
    // height; only the shown view is visible. The gap under the header is only there when it has rows.
    Obj headerBox = w::Spawn("VerticalBox", tree);
    if (!headerBox) return;
    bool hasHeader = false;
    for (size_t r = 0; r < win.rowView.size(); ++r) hasHeader = hasHeader || (!win.rowRetired[r] && win.rowView[r] < 0);
    if (Obj slot = eng::Call(column, "AddChildToVerticalBox", headerBox).ReturnObj())
        if (hasHeader) eng::Call(slot, "SetPadding", w::Margin{0, 0, 0, 12});
    std::vector<Obj> viewBoxes;
    for (int v = 0; v < win.views; ++v) {
        Obj box = w::Spawn("VerticalBox", tree);
        // A scrolling view is its rows in a ScrollBox that takes the height; it is what is shown and hidden.
        const bool scrolls = std::find(win.scrollingViews.begin(), win.scrollingViews.end(), v) != win.scrollingViews.end();
        Obj outer = scrolls ? w::Spawn("ScrollBox", tree) : box;
        if (scrolls && outer) w::AddChild(outer, box);
        w::FillSlot(eng::Call(column, "AddChildToVerticalBox", outer).ReturnObj());
        viewBoxes.push_back(box);
        win.viewBoxes.push_back(eng::MakeWeak(outer));
    }

    // A row that holds something with a fill height (a text area of height 0) takes the leftover height. The rows
    // of a card go into that card's column, inside a rounded box; the card sits in the view like one row.
    std::vector<Obj> rows(win.rowView.size(), nullptr), boxes(win.rowView.size(), nullptr);
    std::vector<int> rowsInView(static_cast<size_t>(win.views) + 1, 0);    // [0] is the header, [v + 1] view v
    std::vector<Obj> cardColumns(static_cast<size_t>(win.cards), nullptr), cardSlots(static_cast<size_t>(win.cards), nullptr);
    std::vector<int> rowsInCard(static_cast<size_t>(win.cards), 0);
    win.cardOuters.assign(static_cast<size_t>(win.cards), {});
    win.cardShown.assign(static_cast<size_t>(win.cards), -1);
    // The column of a card's rows, made with the card (and the one it is in) when its first row comes.
    const auto columnOf = [&](const auto& self, size_t ci, Obj parent, size_t viewSlot) -> Obj {
        Obj& cardColumn = cardColumns[ci];
        if (cardColumn) return cardColumn;
        const int within = win.cardParent[ci];
        Obj into = within >= 0 ? self(self, static_cast<size_t>(within), parent, viewSlot) : parent;
        if (!into) return nullptr;
        Obj box = w::Spawn("Border", tree);
        cardColumn = w::Spawn("VerticalBox", tree);
        if (!box || !cardColumn) return nullptr;
        w::RoundCorners(box, 10);
        eng::Call(box, "SetBrushColor", CardColorOf(win, ci));
        // Each of the two paddings on its own: -1 (any negative) keeps that one's default, 14 across, 10 down.
        const float padX = ci < win.cardPadX.size() && win.cardPadX[ci] >= 0 ? win.cardPadX[ci] : 14.0f;
        const float padY = ci < win.cardPadY.size() && win.cardPadY[ci] >= 0 ? win.cardPadY[ci] : 10.0f;
        eng::Call(box, "SetPadding", w::Margin{padX, padY, padX, padY});
        if (ci < win.cardPicture.size() && win.cardPicture[ci].width > 0) {
            Window::Picture& picture = win.cardPicture[ci];
            Obj sides = w::Spawn("HorizontalBox", tree), frame = w::Spawn("SizeBox", tree), image = w::Spawn("Image", tree);
            if (!sides || !frame || !image) return nullptr;
            eng::Call(frame, "SetWidthOverride", picture.width);
            eng::Call(frame, "SetHeightOverride", picture.height);
            ShowImage(image, picture.path);
            w::SetVisibility(image, picture.slides.empty() ? w::kHitTestInvisible : w::kVisible);
            picture.image = eng::MakeWeak(image);
            picture.slide = -1;
            w::AddChild(frame, image);
            // (at the top: a card can be much taller than its picture)
            if (Obj place = w::AddToRow(sides, frame, 0)) eng::Call(place, "SetVerticalAlignment", w::kAlignLeft);    // (vertically, the same number is the top)
            w::FillSlot(w::AddToRow(sides, cardColumn, padX));
            w::AddChild(box, sides);
        } else w::AddChild(box, cardColumn);
        const Window::Frame frame = ci < win.cardFrame.size() ? win.cardFrame[ci] : Window::Frame{};
        Obj outer = frame.on ? Framed(tree, box, frame) : box;
        Obj cardSlot = eng::Call(into, "AddChildToVerticalBox", outer).ReturnObj();
        if (!cardSlot) return nullptr;
        win.cardOuters[ci] = eng::MakeWeak(outer);
        if (frame.on && frame.width > 0) eng::Call(cardSlot, "SetHorizontalAlignment", w::kAlignLeft);
        cardSlots[ci] = cardSlot;
        if (ci < win.cardBoxes.size()) {
            win.cardBoxes[ci] = eng::MakeWeak(box);
            win.cardShownHover[ci] = false;
        }
        const bool first = within >= 0 ? rowsInCard[static_cast<size_t>(within)]++ == 0 : rowsInView[viewSlot]++ == 0;
        eng::Call(cardSlot, "SetPadding", w::Margin{frame.left, first ? 0.0f : within >= 0 ? 6.0f : 8.0f, 0, 0});
        return cardColumn;
    };
    for (size_t r = 0; r < rows.size(); ++r) {
        if (win.rowRetired[r]) continue;
        Obj row = w::Spawn("HorizontalBox", tree);
        const size_t viewSlot = static_cast<size_t>(win.rowView[r] + 1);
        Obj parent = win.rowView[r] < 0 ? headerBox : viewBoxes[viewSlot - 1];
        const int card = win.rowCard[r];
        bool firstInParent = rowsInView[viewSlot] == 0;
        if (card >= 0) {
            parent = columnOf(columnOf, static_cast<size_t>(card), parent, viewSlot);
            if (!parent) return;
            firstInParent = rowsInCard[static_cast<size_t>(card)]++ == 0;
        } else {
            rowsInView[viewSlot]++;
        }
        const auto ownSize = win.rowSizes.find(static_cast<int>(r));
        const Window::RowSize size = ownSize != win.rowSizes.end() ? ownSize->second : Window::RowSize{};
        Obj box = row;                          // what is shown, hidden and spaced: the row, or one that keeps it tall enough
        if (Obj tall = size.height > 0 ? w::Spawn("SizeBox", tree) : nullptr) {
            eng::Call(tall, "SetMinDesiredHeight", size.height);
            w::AddChild(tall, row);
            box = tall;
        }
        Obj slot = eng::Call(parent, "AddChildToVerticalBox", box).ReturnObj();
        if (!slot) return;
        const float rowGap = size.gap >= 0 ? size.gap : win.rowGap >= 0 ? win.rowGap : card >= 0 ? 4.0f : 8.0f;
        if (!firstInParent && rowGap > 0) eng::Call(slot, "SetPadding", w::Margin{0, rowGap, 0, 0});
        for (const auto& item : win.items)
            if (!item->retired && !item->inSidebar && item->row == static_cast<int>(r) && item->kind == Kind::TextArea && item->height <= 0) {
                w::FillSlot(slot);
                for (int c = card; c >= 0; c = win.cardParent[static_cast<size_t>(c)]) w::FillSlot(cardSlots[static_cast<size_t>(c)]);     // the card takes the height too
            }
        rows[r] = row;
        boxes[r] = box;
    }
    win.rowBoxes.assign(rows.size(), {});
    win.rowShown.assign(rows.size(), -1);
    for (size_t r = 0; r < rows.size(); ++r)
        if (boxes[r]) win.rowBoxes[r] = eng::MakeWeak(boxes[r]);
    std::vector<int> placedInRow(rows.size(), 0);
    int placedInSidebar = 0;
    for (auto& itemPtr : win.items) {
        Widget& item = *itemPtr;
        if (item.retired) continue;
        Obj widget = BuildWidget(tree, item);
        item.outer = eng::MakeWeak(widget);
        if (!item.tooltip.empty()) {
            w::SetToolTip(eng::Get(item.main), item.tooltip);
            if (item.kind == Kind::Text) w::SetVisibility(eng::Get(item.main), w::kVisible);     // a text lets the mouse through otherwise
        }
        item.normalVisibility = widget ? eng::Call(widget, "GetVisibility").ReturnAs<uint8_t>(0) : 0;
        if (widget && !item.enabled) eng::Call(widget, "SetIsEnabled", uint8_t{0});
        item.shownEnabled = item.enabled;
        item.shownVisible = true;
        if (!item.visible) {
            w::SetVisibility(widget, w::kCollapsed);
            item.shownVisible = false;
        }
        if (item.placed) {
            Obj slot = placedLayer && widget ? w::AddToCanvas(placedLayer, widget, 0, 0, {0, 0}, {item.px, item.py}) : nullptr;
            if (slot && item.kind == Kind::Rect) {
                eng::Call(slot, "SetAutoSize", uint8_t{0});
                eng::Call(slot, "SetSize", w::Vec2{item.pw, item.ph});
            }
            item.placedSlot = eng::MakeWeak(slot);
            item.placeDirty = false;
            continue;
        }
        if (item.inSidebar) {
            // One per line, as wide as the sidebar.
            Obj slot = sidebar && widget ? eng::Call(sidebar, "AddChildToVerticalBox", widget).ReturnObj() : nullptr;
            if (slot) {
                eng::Call(slot, "SetHorizontalAlignment", w::kAlignFill);
                if (placedInSidebar++ > 0) eng::Call(slot, "SetPadding", w::Margin{0, 6, 0, 0});
            }
            continue;
        }
        int& placed = placedInRow[static_cast<size_t>(item.row)];
        const float gap = placed++ == 0 ? 0.0f : item.gapBefore >= 0 ? item.gapBefore : (item.kind == Kind::Text ? 14.0f : 8.0f);
        Obj slot = w::AddToRow(rows[static_cast<size_t>(item.row)], widget, gap);
        const bool fillsWidth =
            ((item.kind == Kind::Space || item.kind == Kind::TextArea || item.kind == Kind::TextInput || item.kind == Kind::Image ||
              item.kind == Kind::Slider) &&
             item.width <= 0) ||
            (item.kind == Kind::Text && item.fill) || (item.kind == Kind::Rect && !item.circle);
        if (fillsWidth) w::FillSlot(slot);
        if (item.kind == Kind::TextArea && item.height <= 0) eng::Call(slot, "SetVerticalAlignment", w::kAlignFill);
    }
    w::SetVisibility(border, w::kSelfHitTestInvisible);
    if (!dock) eng::Call(host, "AddToViewport", static_cast<int32_t>(win.zOrder));
    win.dockedIn = eng::MakeWeak(dock);
    win.host = eng::MakeWeak(host);
    win.border = eng::MakeWeak(border);
    win.generation = game::Generation();
    win.shownVisible = true;
    win.layoutDirty = false;
    ApplyCollapsed(win);
    int live = 0;
    for (const auto& item : win.items) live += item->retired ? 0 : 1;
    hostlog::Info("window built with " + std::to_string(live) + " widgets");
}

std::string PositionKey(const Window& win, const char* axis) { return "window." + std::to_string(win.ordinal) + "." + axis; }
// Where the player moved a menu. One with the recorder's status has its own: it hangs from another place than before it
// had that, so what was saved for it then would put it somewhere else.
const char* MoveX(const Window& win) { return win.statusHandle ? "barx" : "movex"; }
const char* MoveY(const Window& win) { return win.statusHandle ? "bary" : "movey"; }

// How far the player moved it, where that counts.
float MovedX(const Window& win) { return HasStatus(win) && !win.statusMovable ? 0 : win.moveX; }
float MovedY(const Window& win) { return HasStatus(win) && !win.statusMovable ? 0 : win.moveY; }

// Puts the window where its plugin, a HUD layout and the player want it; one with a handle, moved as little as it takes
// to lie inside the screen, whatever its size is now (its tabs differ in height).
void PutInPlace(Window& win) {
    Obj slot = eng::Get(win.slot), border = eng::Get(win.border);
    if (!slot || !border || !HasHandle(win) || (HasStatus(win) && win.collapsed)) return;
    const bool fixed = win.rectWidth > 0;
    w::Vec2 size = fixed ? SlotSize(win) : eng::Call(border, "GetDesiredSize").ReturnAs<w::Vec2>({0, 0});
    if (!win.collapsed && size.x > 0 && size.y > 0) {
        win.fullWidth = static_cast<float>(size.x);
        win.fullHeight = static_cast<float>(size.y);
    }
    if (size.x <= 0 || size.y <= 0) size = {win.fullWidth, win.collapsed ? HandleHeight(win) : win.fullHeight};    // (just built: as before)
    // Shrunk, it hangs from where its top was, whatever its pivot.
    const double pivotY = win.collapsed ? 0 : win.pivotY;
    const double lift = win.collapsed ? win.pivotY * win.fullHeight : 0;
    const double movedX = MovedX(win), movedY = MovedY(win);
    double x = win.offsetX + win.hudX + movedX, y = win.offsetY + win.hudY + movedY - lift;
    if (win.upward && HasStatus(win)) y -= size.y - HandleHeight(win);      // (its handle is where the bar was, the rest above)
    double sw = 0, sh = 0;
    win.keepX = win.keepY = 0;
    if (size.x > 0 && game::ScreenSize(&sw, &sh)) {
        const double left = win.anchorX * sw + x - win.pivotX * size.x, top = win.anchorY * sh + y - pivotY * size.y;
        double keepX = placement::Inside(left, size.x, sw) - left, keepY = placement::Inside(top, size.y, sh) - top;
        // Opened where it doesn't fit, its handle goes to the screen's edge. (Dragged, it only stays inside.)
        if (HasStatus(win) && !win.dragging) {
            const double height = HandleHeight(win), bar = win.upward ? top + size.y - height : top;
            keepY = placement::OpenTop(bar, height, size.y, sh, win.upward) - top;
        }
        // Moved from where its plugin put it: onto a whole pixel, or its texts and lines are drawn between two.
        const double pixels = game::ViewportScale();
        if (pixels > 0 && (movedX != 0 || movedY != 0 || keepX != 0 || keepY != 0)) {
            keepX = std::floor((left + keepX) * pixels + 0.01) / pixels - left;
            keepY = std::floor((top + keepY) * pixels + 0.01) / pixels - top;
        }
        win.keepX = static_cast<float>(keepX);
        win.keepY = static_cast<float>(keepY);
        x += keepX;
        y += keepY;
    }
    if (win.placed && std::fabs(x - win.placedX) < 0.01 && std::fabs(y - win.placedY) < 0.01) return;
    if (!win.placed) {
        eng::Call(slot, "SetAlignment", w::Vec2{win.pivotX, pivotY});
        if (fixed) eng::Call(slot, "SetSize", SlotSize(win));
    }
    eng::Call(slot, "SetPosition", w::Vec2{x, y});
    win.placedX = static_cast<float>(x);
    win.placedY = static_cast<float>(y);
    win.placed = true;
}

// While the handle, or a movable window's drag surface, is held (it can only be pressed while the cursor is on screen),
// the window follows the mouse; the position is saved when it is let go. A press that doesn't move is only a click: what
// holding an open menu inside the screen moved it by is then not taken for its place, which is where its bar will be.
void Drag(Window& win) {
    Obj surface = eng::Get(win.dragSurface), grip = eng::Get(win.handleGrip), slot = eng::Get(win.slot);
    if (!slot || (!surface && !grip) || (HasStatus(win) && !win.statusMovable)) return;
    // A window with a handle keeps the player's move apart; a movable one without has only its offset.
    float& x = grip ? win.moveX : win.offsetX;
    float& y = grip ? win.moveY : win.offsetY;
    const bool pressed = (surface && eng::Call(surface, "IsPressed").ReturnBool()) || (grip && eng::Call(grip, "IsPressed").ReturnBool());
    if (!pressed) {
        win.pressed = false;
        if (win.dragging) {
            win.dragging = false;
            x += win.keepX;             // (dragged past the screen's edge: kept where it stopped)
            y += win.keepY;
            win.keepX = win.keepY = 0;
            hostlog::Info("window moved to " + std::to_string(static_cast<int>(x)) + ", " + std::to_string(static_cast<int>(y)));
            storage::Set(win.storageOwner, PositionKey(win, grip ? MoveX(win) : "x"), std::to_string(static_cast<int>(std::lround(x))));
            storage::Set(win.storageOwner, PositionKey(win, grip ? MoveY(win) : "y"), std::to_string(static_cast<int>(std::lround(y))));
        }
        return;
    }
    struct Vec2d {
        double x, y;
    };
    const Vec2d mouse = eng::Call(eng::FindCdo("WidgetLayoutLibrary"), "GetMousePositionOnViewport", game::PlayerController())
                            .ReturnAs<Vec2d>(Vec2d{-1, -1});
    if (mouse.x < 0) return;
    if (!win.pressed) {
        win.pressed = true;
        win.dragMouseX = mouse.x;
        win.dragMouseY = mouse.y;
        win.dragOffsetX = x + win.keepX;
        win.dragOffsetY = y + win.keepY;
    }
    if (!win.dragging) {
        if (std::hypot(mouse.x - win.dragMouseX, mouse.y - win.dragMouseY) <= placement::kClickSlack) return;
        win.dragging = true;
    }
    x = static_cast<float>(win.dragOffsetX + mouse.x - win.dragMouseX);
    y = static_cast<float>(win.dragOffsetY + mouse.y - win.dragMouseY);
    if (!grip) eng::Call(slot, "SetPosition", w::Vec2{win.offsetX + win.hudX, win.offsetY + win.hudY});
}

// The handle's chevron, and its lines brighter while the pointer is on the strip or drags it.
void SyncHandle(Window& win) {
    Obj chevron = eng::Get(win.chevron);
    if (!chevron) return;
    const bool pressed = eng::Call(chevron, "IsPressed").ReturnBool();
    if (win.chevronPressed && !pressed && eng::Call(chevron, "IsHovered").ReturnBool()) {
        win.collapsed = !win.collapsed;
        ApplyCollapsed(win);
    }
    win.chevronPressed = pressed;
    if (!HasLines(win)) {
        const recstatus::Shown now = recstatus::Now();
        const std::string& line = now.line.empty() || !win.statusShown ? win.statusOff : now.line;
        if (win.statusShown && now.picture != win.shownStatusPicture) ShowImage(eng::Get(win.statusIcon), std::string(kHostPicture) + now.picture);
        if (line != win.shownStatus) w::SetText(eng::Get(win.statusText), line);
        win.shownStatusPicture = now.picture;
        win.shownStatus = line;
        // As wide as in the bar, which leaves out the room the font has around a word, and its capitals as high up.
        const double width = recstatus::TextWidth(line);
        if (width != win.shownStatusWidth) {
            if (width > 0) eng::Call(eng::Get(win.statusRoom), "SetWidthOverride", static_cast<float>(width));
            else eng::Call(eng::Get(win.statusRoom), "ClearWidthOverride");
            win.shownStatusWidth = width;
        }
        const double shift = recstatus::TextShift(eng::Call(eng::Get(win.statusText), "GetDesiredSize").ReturnAs<w::Vec2>({0, 0}).y);
        const double indent = recstatus::TextIndent(line);
        if (std::fabs(shift - win.shownStatusShift) > 0.05 || std::fabs(indent - win.shownStatusIndent) > 0.05) {
            eng::Call(eng::Get(win.statusText), "SetRenderTranslation", w::Vec2{-indent, shift});
            win.shownStatusShift = shift;
            win.shownStatusIndent = indent;
        }
        return;
    }
    const bool lit = win.dragging || eng::Call(eng::Get(win.handleGrip), "IsHovered").ReturnBool();
    if (lit != win.handleLit) eng::Call(eng::Get(win.handleLines), "SetRenderOpacity", lit ? 1.0f : kHandleRest);
    win.handleLit = lit;
}

// Measures now and then where the header's picture came to, and moves the header by what it is off from where the collapsed
// bar has its own, so that nothing moves when the one becomes the other.
void AlignHeader(Window& win) {
    Obj icon = eng::Get(win.statusIcon), row = eng::Get(win.handleRow);
    if (!icon || !row || !HasStatus(win) || !OnScreen(win) || !win.placed || win.pressed || win.dragging) return;
    if (++win.measureIn < 6) return;
    win.measureIn = 0;
    const ux::Rect at = ux::Bounds(icon);
    double x = 0, y = 0;
    const double pixels = game::ViewportScale();
    if (!at.ok || pixels <= 0 || !recstatus::BarPicture(win, win.shownStatus, &x, &y)) return;
    // (only what stood still since the last time)
    const bool still = std::fabs(at.x - win.measuredX) < 0.01 && std::fabs(at.y - win.measuredY) < 0.01;
    win.measuredX = at.x;
    win.measuredY = at.y;
    const double offX = x + win.keepX - at.x, offY = y + win.keepY - at.y;
    if (!still || (std::fabs(offX) * pixels < 0.75 && std::fabs(offY) * pixels < 0.75) || std::fabs(offX) > 12 || std::fabs(offY) > 12) return;
    double &moveX = win.headerX[win.upward], &moveY = win.headerY[win.upward];
    moveX += offX;
    moveY += offY;
    if (std::fabs(moveX) > 12 || std::fabs(moveY) > 12) {      // (it doesn't follow: left as it is)
        moveX = moveY = 0;
        win.measureIn = -100000;
    }
    eng::Call(row, "SetRenderTranslation", w::Vec2{moveX, moveY});
    char text[128];
    std::snprintf(text, sizeof text, "the menu's header was %.2f, %.2f from its bar; moved there", -offX, -offY);
    hostlog::Info(text);
}

// Whether one of its dropdowns shows its list. Only for a window with the recorder's status, whose plugin collapses it at
// a click beside it, or with a slider, which would answer a click on a list over it.
void SyncLists(Window& win) {
    win.listWasOpen = win.listOpen;
    win.listOpen = false;
    if (!OnScreen(win)) return;
    if (!HasStatus(win) && std::none_of(win.items.begin(), win.items.end(), [](const auto& item) { return item->kind == Kind::Slider && !item->retired; }))
        return;
    for (const auto& item : win.items) {
        if (item->retired || item->kind != Kind::Dropdown || !item->visible || Folded(win, *item)) continue;
        if (const int view = win.rowView[static_cast<size_t>(item->row)]; view >= 0 && view != win.shownView) continue;
        if (eng::Call(eng::Get(item->main), "IsOpen").ReturnBool()) win.listOpen = true;
    }
}

// A HUD layout's offset, size and opacity, applied when they change or the window was rebuilt.
void ApplyHud(Window& win) {
    Obj slot = eng::Get(win.slot), border = eng::Get(win.border);
    if (!slot || !border) return;
    if (win.hudApplied && win.hudX == win.shownHudX && win.hudY == win.shownHudY && win.hudScale == win.shownHudScale &&
        win.hudOpacity == win.shownHudOpacity)
        return;
    if (!win.hudApplied && win.hudX == 0 && win.hudY == 0 && win.hudScale == 1 && win.hudOpacity == 1) return;
    if (!HasHandle(win)) eng::Call(slot, "SetPosition", w::Vec2{win.offsetX + win.hudX, win.offsetY + win.hudY});    // (else PutInPlace)
    eng::Call(border, "SetRenderScale", w::Vec2{win.hudScale, win.hudScale});
    eng::Call(border, "SetRenderOpacity", win.hudOpacity);
    win.shownHudX = win.hudX;
    win.shownHudY = win.hudY;
    win.shownHudScale = win.hudScale;
    win.shownHudOpacity = win.hudOpacity;
    win.hudApplied = true;
}

void Sync(Widget& item) {
    Obj main = eng::Get(item.main);
    if (!main) return;
    if (item.tooltipDirty) {
        w::SetToolTip(main, item.tooltip);
        if (item.kind == Kind::Image || item.kind == Kind::Text) w::SetVisibility(main, item.tooltip.empty() ? w::kHitTestInvisible : w::kVisible);
        item.tooltipDirty = false;
    }
    if (item.visible != item.shownVisible) {
        w::SetVisibility(eng::Get(item.outer), item.visible ? item.normalVisibility : w::kCollapsed);
        item.shownVisible = item.visible;
    }
    if (item.enabled != item.shownEnabled) {
        eng::Call(eng::Get(item.outer), "SetIsEnabled", static_cast<uint8_t>(item.enabled));
        item.shownEnabled = item.enabled;
        if (!item.enabled) {
            item.clickPending = false;
            item.changedPending = false;
            item.submitPending = false;
            item.wasPressed = false;
            item.dragging = false;
            item.keyRepeatAt = 0;
            item.hovered = false;
        }
    }
    if (item.placed && item.placeDirty) {
        if (Obj slot = eng::Get(item.placedSlot)) {
            eng::Call(slot, "SetPosition", w::Vec2{item.px, item.py});
            if (item.kind == Kind::Rect) eng::Call(slot, "SetSize", w::Vec2{item.pw, item.ph});
        }
        item.placeDirty = false;
    }
    switch (item.kind) {
        case Kind::Rect:
            if (item.colorDirty) {
                eng::Call(main, "SetBrushColor", item.color);
                item.colorDirty = false;
            }
            break;
        case Kind::Text:
            if (item.text != item.shownText) {
                w::SetText(main, item.text);
                item.shownText = item.text;
            }
            if (item.colorDirty) {
                w::SetTextColor(main, item.color);
                if (item.strike) eng::Call(eng::Get(item.label), "SetBrushColor", item.color);
                item.colorDirty = false;
            }
            break;
        case Kind::Button:
        case Kind::IconButton: {
            if (item.backgroundDirty) {
                eng::Call(main, "SetBackgroundColor", item.background);
                item.backgroundDirty = false;
            }
            if (item.colorDirty && item.kind == Kind::Button) {
                w::SetTextColor(eng::Get(item.label), item.color);
                item.colorDirty = false;
            }
            // An icon button's picture is tinted by its text colour (SetTextColor), and so are its drawn icons: each bar
            // of play, pause and the arrows (a size box holding a filled border, widgets::Block) gets the new colour.
            if (item.colorDirty && item.kind == Kind::IconButton && item.shownText == item.text) {
                if (Obj image = eng::Get(item.iconPicture)) eng::Call(image, "SetColorAndOpacity", item.color);
                for (const eng::Weak* drawn : {&item.iconA, &item.iconB, &item.iconC, &item.iconD}) {
                    Obj box = eng::Get(*drawn);
                    const int32_t n = box ? eng::Call(box, "GetChildrenCount").ReturnAs<int32_t>(0) : 0;
                    for (int32_t i = 0; i < n; ++i)
                        if (Obj bar = eng::Call(box, "GetChildAt", i).ReturnObj())
                            if (Obj fill = eng::Call(bar, "GetChildAt", int32_t{0}).ReturnObj()) eng::Call(fill, "SetBrushColor", item.color);
                }
                item.colorDirty = false;
            }
            if (item.text != item.shownText) {
                if (item.kind == Kind::Button) {
                    w::SetText(eng::Get(item.label), item.text);
                } else {
                    const std::string names[5] = {"play", "pause", "down", "up", "cog"};
                    const eng::Weak* icons[5] = {&item.iconA, &item.iconB, &item.iconC, &item.iconD, &item.iconE};
                    // "trash", "plus", "folder", "lock", "unlock", "watch" or any other name, a picture file, is shown where the cog is; "" shows no icon (a plain button)
                    const bool picture = !item.text.empty() && std::find(std::begin(names), std::end(names), item.text) == std::end(names);
                    if (Obj image = eng::Get(item.iconPicture)) {
                        if (OwnPicture(item.text)) {
                            if (Obj texture = ux::Picture(("pm-" + item.text + ".png").c_str()))
                                eng::Call(image, "SetBrushFromTexture", texture, uint8_t{0});
                            if (item.text != "cog") eng::Call(image, "SetColorAndOpacity", item.colorSet ? item.color : kWhite);
                        } else if (picture) {
                            ShowImage(image, item.text);
                            if (item.colorSet) eng::Call(image, "SetColorAndOpacity", item.color);
                        }
                    }
                    for (int n = 0; n < 5; ++n)
                        w::SetVisibility(eng::Get(*icons[n]), item.text == names[n] || (n == 4 && picture) ? w::kHitTestInvisible : w::kCollapsed);
                }
                item.shownText = item.text;
            }
            // A click is a press that ends while the pointer is still over the button.
            const bool pressed = eng::Call(main, "IsPressed").ReturnBool();
            item.hovered = eng::Call(main, "IsHovered").ReturnBool();
            if (item.wasPressed && !pressed && item.hovered) item.clickPending = true;
            item.wasPressed = pressed;
            break;
        }
        case Kind::Slider: {
            if (item.colorDirty) {                      // Slider.SetColor
                eng::Call(main, "SetSliderBarColor", SliderBar(item.color));
                eng::Call(main, "SetSliderHandleColor", item.color);
                item.colorDirty = false;
            }
            if (!item.enabled) {
                item.dragging = false;
                item.hovered = false;
                item.keyRepeatAt = 0;
                break;
            }
            // The pointer's position is compared with the slider's bounds (as Hovered does for windows).
            const ux::Rect r = ux::Bounds(main);
            double mx = 0, my = 0;
            const bool haveMouse = game::MousePosition(&mx, &my);
            item.hovered = eng::Call(main, "IsHovered").ReturnBool() ||
                           (r.ok && haveMouse && mx >= r.x && mx < r.Right() && my >= r.y && my < r.y + r.h);
            const int mouse = input::PrimaryButton();
            // (not a click on a dropdown's open list, or on the plugin manager, that lies over it)
            if (input::Pressed(mouse) && item.hovered && !gListOpen && !manager::IsOpen()) item.dragging = true;
            const bool held = input::Down(mouse);
            if (item.dragging && haveMouse && r.ok && r.w > 0) {
                item.value = static_cast<float>(std::clamp((mx - r.x) / r.w, 0.0, 1.0));
                eng::Call(main, "SetValue", item.value);
            }
            if (!held) item.dragging = false;
            // Arrow keys step the slider under the cursor (the slider itself never takes keyboard focus).
            if (item.step > 0 && item.hovered && !item.dragging && !gTyping) {
                const bool fresh = input::Pressed(VK_RIGHT) || input::Pressed(VK_UP) || input::Pressed(VK_LEFT) || input::Pressed(VK_DOWN);
                const int right = input::Down(VK_RIGHT) || input::Down(VK_UP) || input::Pressed(VK_RIGHT) || input::Pressed(VK_UP) ? 1 : 0;
                const int left = input::Down(VK_LEFT) || input::Down(VK_DOWN) || input::Pressed(VK_LEFT) || input::Pressed(VK_DOWN) ? 1 : 0;
                const unsigned long long now = GetTickCount64();
                if (right != left && (fresh || (item.keyRepeatAt && now >= item.keyRepeatAt))) {
                    item.value = std::clamp(item.value + (right ? item.step : -item.step), 0.0f, 1.0f);
                    item.keyRepeatAt = now + (fresh ? 400 : 50);
                } else if (right == left) {
                    item.keyRepeatAt = 0;
                }
            }
            if (gSimulatedSlider >= 0) {
                item.dragging = true;
                item.value = gSimulatedSlider;
            } else if (!item.dragging && item.value != item.shownValue) {
                eng::Call(main, "SetValue", item.value);
            }
            item.shownValue = item.value;
            break;
        }
        case Kind::Dropdown:
            item.hovered = item.enabled && eng::Call(main, "IsHovered").ReturnBool();
            if (item.selected != item.shownSelected) {
                eng::Call(main, "SetSelectedIndex", static_cast<int32_t>(item.selected));
                item.shownSelected = item.selected;
            } else if (item.enabled) {
                const int32_t index = eng::Call(main, "GetSelectedIndex").ReturnAs<int32_t>(item.selected);
                if (index >= 0 && index != item.selected) {
                    item.selected = item.shownSelected = index;
                    item.changedPending = true;
                }
            }
            break;
        case Kind::Space:
            break;
        case Kind::CheckBox: {
            if (item.colorDirty) {
                w::SetTextColor(eng::Get(item.label), item.color);
                item.colorDirty = false;
            }
            if (!item.enabled) break;
            const bool now = eng::Call(main, "IsChecked").ReturnBool();
            if (now != item.shownChecked) {             // the player clicked it
                item.checked = item.shownChecked = now;
                item.changedPending = true;
            } else if (item.checked != item.shownChecked) {
                eng::Call(main, "SetIsChecked", static_cast<uint8_t>(item.checked));
                item.shownChecked = item.checked;
            }
            break;
        }
        case Kind::Image:
            if (item.text != item.shownText) {
                ShowImage(main, item.text);
                item.shownText = item.text;
            }
            // SetHeightOf: what the dropdown asks for, known once it was laid out (0 before)
            if (Obj like = item.heightOf ? eng::Get(item.heightOf->main) : nullptr) {
                const auto height = static_cast<float>(eng::Call(like, "GetDesiredSize").ReturnAs<w::Vec2>({0, 0}).y);
                if (height > 1 && item.height > 0 && std::abs(height - item.height) > 0.25f) {
                    item.width *= height / item.height;
                    item.height = height;
                    eng::Call(eng::Get(item.outer), "SetWidthOverride", item.width);
                    eng::Call(eng::Get(item.outer), "SetHeightOverride", item.height);
                }
            }
            break;
        case Kind::TextArea: {
            // Follow new text only when already scrolled to the end, so reading further up is not interrupted.
            const float offset = eng::Call(main, "GetScrollOffset").ReturnAs<float>(0);
            const float end = eng::Call(main, "GetScrollOffsetOfEnd").ReturnAs<float>(0);
            const bool asked = item.scrollAsked != item.scrollDone;
            Obj target = nullptr;
            if (asked || item.linesDirty || item.text != item.shownText) {
                if (item.text != item.shownText && offset >= end - 2) item.scrollToEnd = true;
                target = ShowLines(eng::OuterOf(main), main, item);
            }
            if (asked) {
                // The line in the middle of the box. The scroll box does it once it has laid the lines out.
                item.scrollDone = item.scrollAsked;
                item.scrollToEnd = false;
                if (target && !eng::Call(main, "ScrollWidgetIntoView", target, uint8_t{0}, uint8_t{2}, 0.0f).Invoked()) {
                    const auto lines = static_cast<float>(1 + std::count(item.text.begin(), item.text.end(), '\n'));
                    eng::Call(main, "SetScrollOffset", end * static_cast<float>(item.scrollLine) / lines);
                }
            }
            if (item.scrollToEnd) {
                eng::Call(main, "ScrollToEnd");
                item.scrollToEnd = false;
            }
            break;
        }
        case Kind::TextInput: {
            if (!item.enabled) {
                item.focused = false;
                item.focusRequested = false;
                break;
            }
            item.focused = eng::Call(main, "HasKeyboardFocus").ReturnBool();
            if (!item.focused && item.deferredValuePending) {
                // Focus just lost (or never had it): a .value set while it was focused can be applied now.
                item.pendingValue = item.deferredValue;
                item.valuePending = true;
                item.deferredValuePending = false;
            }
            if (item.valuePending) {
                w::SetText(main, item.pendingValue);
                item.typed = item.pendingValue;
                item.valuePending = false;
            }
            if (item.readOnlyPending) {
                eng::Call(main, "SetIsReadOnly", static_cast<uint8_t>(item.readOnly));
                item.readOnlyPending = false;
            }
            if (item.focused) {
                item.typed = w::ReadText(main);         // live, for filtering as you type
                item.pendingValue = item.typed;         // and what a rebuild puts back
            }
            if (Obj x = eng::Get(item.iconA)) {
                // the x: shown while there is text, a click empties the box (a press ending over it)
                w::SetVisibility(x, item.typed.empty() ? w::kCollapsed : 0);
                const bool pressed = eng::Call(x, "IsPressed").ReturnBool();
                const bool over = eng::Call(x, "IsHovered").ReturnBool();
                if (over != item.hovered) {
                    w::SetTextColor(eng::Get(item.iconB), over ? Color{1, 1, 1, 1} : kClearIdle);
                    if (Obj patch = eng::Get(item.iconC)) eng::Call(patch, "SetBrushColor", Color{1, 1, 1, over ? 0.18f : 0.0f});
                    item.hovered = over;
                }
                if (item.wasPressed && !pressed && over) {
                    w::SetText(main, "");
                    item.typed.clear();
                    item.pendingValue.clear();
                    item.clearedPending = true;
                }
                item.wasPressed = pressed;
            }
            // Focus can only be taken once the box is on screen, so it is asked for until it sticks.
            if (item.focusRequested) {
                if (item.focused || ++item.focusAttempts > kFocusAttempts) item.focusRequested = false;
                else eng::Call(main, "SetKeyboardFocus");
            }
            if ((item.focused && input::Pressed(kEnterKey)) || item.submitRequested) {
                item.submitRequested = false;
                const std::string typed = w::ReadText(main);
                if (!typed.empty()) {
                    item.submitted = typed;
                    item.submitPending = true;
                    if (item.clearOnSubmit) {
                        // Emptied: what's typed is empty too (an unfocused box isn't read again until it has focus),
                        // and the x goes with the text.
                        w::SetText(main, "");
                        item.typed.clear();
                        item.pendingValue.clear();
                        if (Obj x = eng::Get(item.iconA)) w::SetVisibility(x, w::kCollapsed);
                    } else {
                        item.pendingValue = typed;              // kept, and shown again after a rebuild
                    }
                }
            }
            break;
        }
    }
}

}  // namespace

namespace {
void AddRow(Window* win, int view) {
    win->rowView.push_back(view);
    win->rowRetired.push_back(false);
    win->rowCard.push_back(win->openCard);
    win->rowFold.push_back(win->openFold);
    win->addRow = static_cast<int>(win->rowView.size()) - 1;
    win->layoutDirty = true;
}
}  // namespace

void NewRow(Window* win) { AddRow(win, win->rowView[static_cast<size_t>(win->addRow)]); }

int StartView(Window* win) {
    win->addingToSidebar = false;
    win->openCard = win->openFold = -1;
    AddRow(win, win->views++);
    return win->views - 1;
}

void SetScrolling(Window* win, int view, bool on) {
    auto& list = win->scrollingViews;
    const auto it = std::find(list.begin(), list.end(), view);
    if (on == (it != list.end())) return;
    if (on) list.push_back(view);
    else list.erase(it);
    win->layoutDirty = true;
}

void ShowView(Window* win, int view) {
    if (view >= 0 && view < win->views) win->shownView = view;
}

void ClearView(Window* win, int view) {
    if (view < 0 || view >= win->views) return;
    for (size_t r = 0; r < win->rowView.size(); ++r)
        if (win->rowView[r] == view) win->rowRetired[r] = true;
    for (auto& item : win->items)
        if (!item->inSidebar && win->rowView[static_cast<size_t>(item->row)] == view) item->retired = true;
    win->addingToSidebar = false;
    win->openCard = win->openFold = -1;
    AddRow(win, view);
}

bool RowEmpty(const Window* win, int row) {
    for (const auto& item : win->items)
        if (!item->retired && !item->inSidebar && item->row == row) return false;
    return true;
}

void StartHeader(Window* win) {
    win->addingToSidebar = false;
    win->openCard = win->openFold = -1;
    AddRow(win, -1);
}

int StartCard(Window* win, bool clickable) {
    win->addingToSidebar = false;
    win->openCard = win->cards++;
    win->cardClickable.push_back(clickable);
    win->cardParent.push_back(-1);
    win->cardBoxes.emplace_back();
    win->cardPressed.push_back(false);
    win->cardClickPending.push_back(false);
    win->cardShownHover.push_back(false);
    win->cardColor.push_back({0, 0, 0, -1});
    win->cardPadX.push_back(-1);
    win->cardPadY.push_back(-1);
    win->cardPicture.emplace_back();
    win->cardFrame.emplace_back();
    const int view = win->rowView[static_cast<size_t>(win->addRow)];
    if (RowEmpty(win, win->addRow) && win->rowCard[static_cast<size_t>(win->addRow)] < 0)
        win->rowCard[static_cast<size_t>(win->addRow)] = win->openCard;    // the empty row just started becomes the card's
    else
        AddRow(win, view);
    win->layoutDirty = true;
    return win->openCard;
}

void SetCardStyle(Window* win, int card, Color color, float padX, float padY) {
    if (card < 0 || static_cast<size_t>(card) >= win->cardColor.size()) return;
    const Color& was = win->cardColor[static_cast<size_t>(card)];
    if (was.r == color.r && was.g == color.g && was.b == color.b && was.a == color.a && win->cardPadX[static_cast<size_t>(card)] == padX &&
        win->cardPadY[static_cast<size_t>(card)] == padY)
        return;
    win->cardColor[static_cast<size_t>(card)] = color;
    win->cardPadX[static_cast<size_t>(card)] = padX;
    win->cardPadY[static_cast<size_t>(card)] = padY;
    win->layoutDirty = true;
}

void SetCardFrame(Window* win, int card, float left, float width, Color color) {
    if (card < 0 || static_cast<size_t>(card) >= win->cardFrame.size()) return;
    win->cardFrame[static_cast<size_t>(card)] = {true, std::max(left, 0.0f), std::max(width, 0.0f), color};
    win->layoutDirty = true;
}

void SetCardPicture(Window* win, int card, const std::string& path, float width, float height) {
    if (card < 0 || static_cast<size_t>(card) >= win->cardPicture.size()) return;
    Window::Picture& picture = win->cardPicture[static_cast<size_t>(card)];
    if (picture.path == path && picture.width == width && picture.height == height) return;
    picture.path = path;
    picture.width = width;
    picture.height = height;
    win->layoutDirty = true;
}

void SetCardSlideshow(Window* win, int card, const std::vector<std::string>& paths, float seconds) {
    if (card < 0 || static_cast<size_t>(card) >= win->cardPicture.size()) return;
    Window::Picture& picture = win->cardPicture[static_cast<size_t>(card)];
    picture.slideSeconds = std::max(seconds, 0.05f);
    if (picture.slides == paths) return;
    picture.slides = paths;
    // Only a picture that takes the mouse knows that it is over it.
    if (Obj image = eng::Get(picture.image)) {
        w::SetVisibility(image, paths.empty() ? w::kHitTestInvisible : w::kVisible);
        if (picture.slide >= 0) ShowImage(image, picture.path);
    }
    picture.slide = -1;
}

bool CardClicked(Window* win, int card) {
    if (card < 0 || static_cast<size_t>(card) >= win->cardClickPending.size() || !win->cardClickPending[static_cast<size_t>(card)]) return false;
    win->cardClickPending[static_cast<size_t>(card)] = false;
    return true;
}

int StartBox(Window* win) {
    EndBox(win);
    const int card = win->openCard;
    const size_t row = static_cast<size_t>(win->addRow);
    if (card >= 0 && !win->addingToSidebar && RowEmpty(win, win->addRow) && win->rowCard[row] == card) win->rowCard[row] = -1;     // (StartCard takes it)
    const int box = StartCard(win, false);
    win->cardParent[static_cast<size_t>(box)] = card;
    return box;
}

void EndBox(Window* win) {
    const int card = win->openCard >= 0 ? win->cardParent[static_cast<size_t>(win->openCard)] : -1;
    if (card < 0) return;
    const int box = win->openCard;
    win->openCard = card;
    // The empty row a NewRow left at the box's end is the card's next one, unless it is all there is in the box.
    if (RowEmpty(win, win->addRow) && std::count(win->rowCard.begin(), win->rowCard.end(), box) > 1) {
        win->rowCard[static_cast<size_t>(win->addRow)] = card;
        win->layoutDirty = true;
    } else NewRow(win);
}

void EndCard(Window* win) {
    EndBox(win);
    if (win->openCard < 0) return;
    const int card = win->openCard;
    win->openCard = -1;
    // After a card's last box nothing follows in it: the empty row there would only make it taller.
    if (RowEmpty(win, win->addRow) && std::count(win->cardParent.begin(), win->cardParent.end(), card) > 0) {
        win->rowCard[static_cast<size_t>(win->addRow)] = -1;
        win->layoutDirty = true;
        return;
    }
    AddRow(win, win->rowView[static_cast<size_t>(win->addRow)]);
}

int StartFold(Window* win, bool open) {
    win->addingToSidebar = false;
    win->openCard = -1;
    win->openFold = static_cast<int>(win->foldOpen.size());
    win->foldOpen.push_back(open);
    const size_t row = static_cast<size_t>(win->addRow);
    if (RowEmpty(win, win->addRow) && win->rowCard[row] < 0) win->rowFold[row] = win->openFold;     // the empty row just started
    else AddRow(win, win->rowView[row]);
    return win->openFold;
}

void EndFold(Window* win) {
    if (win->openFold < 0) return;
    win->openCard = win->openFold = -1;
    const size_t row = static_cast<size_t>(win->addRow);
    if (RowEmpty(win, win->addRow) && win->rowCard[row] < 0) win->rowFold[row] = -1;                // NewRow after the last one
    else AddRow(win, win->rowView[row]);
}

void SetFoldOpen(Window* win, int fold, bool open) {
    if (fold >= 0 && static_cast<size_t>(fold) < win->foldOpen.size()) win->foldOpen[static_cast<size_t>(fold)] = open;
}

bool Folded(const Window& win, const Widget& item) {
    if (item.inSidebar || item.placed || item.row < 0) return false;
    const int fold = win.rowFold[static_cast<size_t>(item.row)];
    return fold >= 0 && !win.foldOpen[static_cast<size_t>(fold)];
}

void StartSidebar(Window* win, float width) {
    win->sidebarWidth = width;
    win->addingToSidebar = true;
    win->layoutDirty = true;
}

void StartMain(Window* win) { win->addingToSidebar = false; }

namespace {
// Which of its plugin's windows it is, and so where its position is saved.
void NameStorage(Window* win, const std::string& pluginId) {
    win->storageOwner = pluginId;
    win->ordinal = 0;
    for (auto& other : gWindows) {
        if (other.get() == win) break;
        if (other->owner == win->owner) ++win->ordinal;
    }
}
}  // namespace

void SetHandle(Window* win, bool handle, const std::string& pluginId) {
    if (win->handle == handle) return;
    win->handle = handle;
    win->collapsed = false;
    win->layoutDirty = true;
    if (!handle) return;
    NameStorage(win, pluginId);
    win->moveX = static_cast<float>(std::atof(storage::Get(pluginId, PositionKey(*win, MoveX(*win)), "0").c_str()));
    win->moveY = static_cast<float>(std::atof(storage::Get(pluginId, PositionKey(*win, MoveY(*win)), "0").c_str()));
}

void SetStatusHandle(Window* win, const std::string& whenOff, bool status, bool movable, const std::string& pluginId) {
    win->statusOff = whenOff;
    if (win->statusHandle && (win->statusShown != status || win->statusMovable != movable)) win->layoutDirty = true;
    win->statusShown = status;
    win->statusMovable = movable;
    if (win->statusHandle) return;
    win->statusHandle = true;
    win->handle = false;                // (SetHandle then reads where this kind of handle was left)
    SetHandle(win, true, pluginId);
}

void SetCollapsed(Window* win, bool collapsed) {
    if (win->collapsed == collapsed || !win->handle) return;
    win->collapsed = collapsed;
    ApplyCollapsed(*win);
}

Window* StatusWindow() {
    for (auto& win : gWindows)
        if (win->visible && HasStatus(*win)) return win.get();
    return nullptr;
}

bool StatusPoint(const Window& win, double* x, double* y) {
    double sw = 0, sh = 0;
    if (!game::ScreenSize(&sw, &sh)) return false;
    *x = win.anchorX * sw + win.offsetX + win.hudX + MovedX(win) + (0.5 - win.pivotX) * win.fullWidth;
    *y = win.anchorY * sh + win.offsetY + win.hudY + MovedY(win) - win.pivotY * win.fullHeight;
    return true;
}

void MoveStatusPoint(Window& win, double x, double y, bool save) {
    double atX = 0, atY = 0;
    if (!StatusPoint(win, &atX, &atY)) return;
    win.moveX += static_cast<float>(x - atX);
    win.moveY += static_cast<float>(y - atY);
    if (!save) return;
    storage::Set(win.storageOwner, PositionKey(win, MoveX(win)), std::to_string(static_cast<int>(std::lround(win.moveX))));
    storage::Set(win.storageOwner, PositionKey(win, MoveY(win)), std::to_string(static_cast<int>(std::lround(win.moveY))));
    hostlog::Info("the recorder's bar moved to " + std::to_string(static_cast<int>(x)) + ", " + std::to_string(static_cast<int>(y)));
}

void SetMovable(Window* win, bool movable, const std::string& pluginId) {
    if (movable && !win->movable) {
        NameStorage(win, pluginId);
        if (!win->defaultKept) {        // (made movable again: offset is the player's place by now, not the plugin's)
            win->defaultOffsetX = win->offsetX;
            win->defaultOffsetY = win->offsetY;
            win->defaultKept = true;
        }
        if (storage::Has(pluginId, PositionKey(*win, "x")) && storage::Has(pluginId, PositionKey(*win, "y"))) {
            win->offsetX = static_cast<float>(std::atof(storage::Get(pluginId, PositionKey(*win, "x"), "0").c_str()));
            win->offsetY = static_cast<float>(std::atof(storage::Get(pluginId, PositionKey(*win, "y"), "0").c_str()));
        }
    }
    if (win->movable == movable) return;
    win->movable = movable;
    win->layoutDirty = true;
}

void ResetPositions(const std::string& pluginId) {
    for (auto& win : gWindows) {
        if (HasHandle(*win) && win->storageOwner == pluginId) {
            win->moveX = win->moveY = 0;            // (PutInPlace shows it on the next frame)
            storage::Erase(pluginId, PositionKey(*win, MoveX(*win)));
            storage::Erase(pluginId, PositionKey(*win, MoveY(*win)));
        }
        if (!win->movable || win->storageOwner != pluginId) continue;
        win->offsetX = win->defaultOffsetX;
        win->offsetY = win->defaultOffsetY;
        storage::Erase(pluginId, PositionKey(*win, "x"));
        storage::Erase(pluginId, PositionKey(*win, "y"));
        win->layoutDirty = true;
    }
}

// Only windows the player can really drag: a window sized to the screen (SetScreenSize) or docked in one of the game's
// panels ignores `movable`, so it has no position to reset.
bool HasMovable(const std::string& pluginId) {
    for (auto& win : gWindows)
        if ((win->movable || (win->handle && !(win->statusHandle && !win->statusMovable))) && win->storageOwner == pluginId && win->dock == Dock::Screen && !SizedToScreen(*win))
            return true;
    return false;
}

std::vector<HudWindow> HudWindows() {
    std::vector<HudWindow> out;
    std::map<int, int> counts;
    for (auto& win : gWindows) {
        const int n = counts[win->owner]++;
        if (win->dock != Dock::Screen || !OnScreen(*win) || !eng::Get(win->border)) continue;
        out.push_back({"Window/" + plugins::IdAt(win->owner) + "/" + std::to_string(n), plugins::NameAt(win->owner), win.get()});
    }
    return out;
}

Window* MakeWindow(int owner) {
    gWindows.push_back(std::make_unique<Window>());
    gWindows.back()->owner = owner;
    return gWindows.back().get();
}

Widget* AddWidget(Window* win, Kind kind, const std::string& text, float sizeOrWidth) {
    auto item = std::make_unique<Widget>();
    item->window = win;
    item->kind = kind;
    item->row = win->addRow;
    item->inSidebar = win->addingToSidebar;
    item->text = text;
    (kind == Kind::Text ? item->size : item->width) = sizeOrWidth;
    win->items.push_back(std::move(item));
    win->layoutDirty = true;
    return win->items.back().get();
}

Widget* AddPlaced(Window* win, Kind kind, const std::string& text, float size, float x, float y, float width, float height) {
    Widget* item = AddWidget(win, kind, text, kind == Kind::Text ? size : width);
    item->placed = true;
    item->px = x;
    item->py = y;
    item->pw = width;
    item->ph = height;
    return item;
}

void Place(Widget* item, float x, float y, float width, float height) {
    if (item->px == x && item->py == y && item->pw == width && item->ph == height) return;
    item->px = x;
    item->py = y;
    item->pw = width;
    item->ph = height;
    item->placeDirty = true;
}

void AddOption(Widget* dropdown, const std::string& option) {
    dropdown->options.push_back(option);
    dropdown->window->layoutDirty = true;
}

void ClearOptions(Widget* dropdown) {
    dropdown->options.clear();
    dropdown->selected = -1;
    dropdown->window->layoutDirty = true;       // the window is built again, the dropdown with the options it has
}

namespace {
// The slideshows of cards' pictures: the one under the mouse plays from its start, the others show their picture. Each slide's
// file is loaded as it comes up, and again only if the game has let go of it since.
void PlaySlides(Window& win) {
    const double now = game::Seconds();
    for (Window::Picture& picture : win.cardPicture) {
        if (picture.slides.empty()) continue;
        Obj image = eng::Get(picture.image);
        if (!image) continue;
        int slide = -1;
        if (eng::Call(image, "IsHovered").ReturnBool()) {
            if (picture.slide < 0) picture.slideSince = now;
            const double passed = (now - picture.slideSince) / picture.slideSeconds;
            slide = static_cast<int>(std::fmod(passed, static_cast<double>(picture.slides.size())));
        }
        if (slide == picture.slide) continue;
        ShowImage(image, slide < 0 ? picture.path : picture.slides[static_cast<size_t>(slide)]);
        picture.slide = slide;
    }
}
}  // namespace

namespace windows {

const std::vector<std::unique_ptr<Window>>& All() { return gWindows; }

void Frame() {
    gTyping = false;
    Obj typingWidget = nullptr;
    for (auto& winPtr : gWindows) {
        Window& win = *winPtr;
        // Built in an earlier map: those widgets went with it. Forgotten without being touched.
        if (win.host.o && win.generation != game::Generation()) Forget(win);
        // Docked into a panel that has been replaced (the editor was reopened): build it again in the new one.
        if (win.dock != Dock::Screen && eng::Get(win.host) && eng::Get(win.dockedIn) != DockTarget(win)) {
            eng::Call(eng::Get(win.host), "RemoveFromParent");
            Forget(win);
        }
        const bool built = eng::Get(win.host) != nullptr;
        if (OnScreen(win) && !win.wasOnScreen && HasStatus(win)) {      // it opens: down from its bar, or up
            double x = 0, y = 0, sw = 0, sh = 0;
            const bool upward = StatusPoint(win, &x, &y) && game::ScreenSize(&sw, &sh) &&
                                placement::OpensUpward(y, placement::kBar.height, win.fullHeight, sh);
            win.layoutDirty = win.layoutDirty || upward != win.upward;
            win.upward = upward;
        }
        win.wasOnScreen = OnScreen(win);
        if (OnScreen(win) && (!built || win.layoutDirty)) {
            if (built) {
                eng::Call(eng::Get(win.host), "RemoveFromParent");
                Forget(win, input::Down(input::PrimaryButton()));
            }
            if (game::PlayerController()) Build(win);
        }
        Obj border = eng::Get(win.border);
        // Not shown (hidden, or not built): nothing in it is under the mouse, has the keyboard or is being dragged.
        if (!border || !OnScreen(win))
            for (auto& item : win.items) item->hovered = item->focused = item->dragging = item->wasPressed = false;
        if (!border) continue;
        if (!win.visible && win.collapsed && !win.statusHandle) {        // closed while shrunk: it opens whole
            win.collapsed = false;
            ApplyCollapsed(win);
        }
        SyncHandle(win);                // (its chevron may collapse it)
        if (OnScreen(win) != win.shownVisible) {
            win.shownVisible = OnScreen(win);
            w::SetVisibility(border, win.shownVisible ? w::kSelfHitTestInvisible : w::kCollapsed);
        }
        SyncLists(win);
        gListOpen = win.listOpen || win.listWasOpen;
        Drag(win);
        if (win.rectPending)
            if (Obj slot = eng::Get(win.slot)) {
                eng::Call(slot, "SetPosition", w::Vec2{win.offsetX + win.hudX, win.offsetY + win.hudY});
                eng::Call(slot, "SetSize", SlotSize(win));
                win.rectPending = win.placed = false;
            }
        PutInPlace(win);
        AlignHeader(win);
        ApplyHud(win);
        // Shrunk to its handle: nothing in it is under the mouse, has the keyboard or is being dragged.
        const bool open = win.visible && !win.collapsed;
        if (win.collapsed)
            for (auto& item : win.items) item->hovered = item->focused = item->dragging = item->wasPressed = false;
        if (win.shownView != win.appliedView) {
            for (size_t v = 0; v < win.viewBoxes.size(); ++v)
                w::SetVisibility(eng::Get(win.viewBoxes[v]), static_cast<int>(v) == win.shownView ? w::kSelfHitTestInvisible : w::kCollapsed);
            win.appliedView = win.shownView;
        }
        if (open)
            for (auto& item : win.items) {
                if (item->retired) continue;
                // Widgets of hidden views are not synced; their text inputs cannot have focus.
                const int view = win.rowView[static_cast<size_t>(item->row)];
                if (!item->inSidebar && view >= 0 && view != win.shownView) {
                    item->focused = false;
                    continue;
                }
                // Nor are those of a closed fold: a slider would still answer the mouse where it last was.
                if (Folded(win, *item)) {
                    item->hovered = item->focused = item->dragging = item->wasPressed = false;
                    continue;
                }
                Sync(*item);
                gTyping = gTyping || item->focused;
                // A requested focus is given through the input mode too, which also keeps keys from the game.
                if (item->kind == Kind::TextInput && (item->focused || item->focusRequested) && !typingWidget)
                    typingWidget = eng::Get(item->main);
            }
        if (open) PlaySlides(win);
        if (open) {
            // Clickable cards: pressed and let go on the card, never on one of its buttons (they take their own
            // clicks); the card lightens under the cursor
            // (a press is taken by whatever is under it, the window's click catcher included, which then holds the
            // mouse: so the card's hover from before the press says where it began, and the pointer inside the card
            // when it is let go where it ended)
            const int mouse = input::PrimaryButton();
            double mx = 0, my = 0;
            const bool haveMouse = ux::Mouse(&mx, &my);
            for (size_t c = 0; c < win.cardBoxes.size(); ++c) {
                if (!win.cardClickable[c]) continue;
                Obj box = eng::Get(win.cardBoxes[c]);
                bool hovered = box && eng::Call(box, "IsHovered").ReturnBool();
                bool onButton = false;
                for (const auto& item : win.items)
                    if (!item->retired && item->hovered && item->row >= 0 && InCard(win, item->row, c))
                        onButton = true;
                hovered = hovered && !onButton;
                if (input::Pressed(mouse)) win.cardPressed[c] = win.cardShownHover[c] && !onButton;
                else if (!input::Down(mouse)) {
                    if (win.cardPressed[c] && haveMouse) {
                        const ux::Rect r = ux::Bounds(box);
                        if (r.ok && mx >= r.x && my >= r.y && mx <= r.x + r.w && my <= r.y + r.h) win.cardClickPending[c] = true;
                    }
                    win.cardPressed[c] = false;
                }
                if (input::Down(mouse)) hovered = win.cardShownHover[c];     // held: the highlight stays as it was
                if (box && hovered != win.cardShownHover[c]) {
                    Color tint = CardColorOf(win, c);
                    if (hovered && tint.a < 0.05f) tint = {1, 1, 1, 0.05f};     // a see-through card: a faint light box
                    else if (hovered) tint = {std::min(1.0f, tint.r * 1.6f + 0.012f), std::min(1.0f, tint.g * 1.6f + 0.012f), std::min(1.0f, tint.b * 1.6f + 0.014f), tint.a};
                    eng::Call(box, "SetBrushColor", tint);
                    win.cardShownHover[c] = hovered;
                }
            }
        }
        if (open && win.rowShown.size() == win.rowView.size()) {
            // A row whose widgets are all hidden takes no room, its gap above included (a collapsed box's slot
            // padding isn't counted); a row with nothing in it at all is left as it is.
            std::vector<int8_t> any(win.rowView.size(), -1);
            for (const auto& item : win.items)
                if (!item->retired && !item->inSidebar && !item->placed && item->row >= 0 && static_cast<size_t>(item->row) < any.size())
                    any[static_cast<size_t>(item->row)] = item->visible || any[static_cast<size_t>(item->row)] == 1 ? 1 : 0;
            std::vector<int8_t> cards(win.cardOuters.size(), -1);       // -1: no rows of its own any more, left as it is
            for (size_t r = 0; r < any.size(); ++r) {
                const int fold = win.rowFold[r];
                const bool folded = fold >= 0 && !win.foldOpen[static_cast<size_t>(fold)];
                if (!win.rowRetired[r])
                    for (int card = win.rowCard[r]; card >= 0 && static_cast<size_t>(card) < cards.size(); card = win.cardParent[static_cast<size_t>(card)])
                        cards[static_cast<size_t>(card)] = !folded || cards[static_cast<size_t>(card)] == 1 ? 1 : 0;
                const int8_t shown = any[r] == 0 || folded ? 0 : 1;
                if (shown == win.rowShown[r]) continue;
                // a row is built visible: only one that was collapsed here is set back
                if (Obj row = eng::Get(win.rowBoxes[r]); row && (shown == 0 || win.rowShown[r] == 0))
                    w::SetVisibility(row, shown ? w::kSelfHitTestInvisible : w::kCollapsed);
                win.rowShown[r] = shown;
            }
            for (size_t c = 0; c < cards.size(); ++c) {
                if (cards[c] < 0 || cards[c] == win.cardShown[c]) continue;
                if (Obj card = eng::Get(win.cardOuters[c]); card && (cards[c] == 0 || win.cardShown[c] == 0))
                    w::SetVisibility(card, cards[c] ? w::kVisible : w::kCollapsed);
                win.cardShown[c] = cards[c];
            }
        }
    }
    game::SetTypingWidget(typingWidget);
    gSimulatedSlider = -1;
    // Rows docked in the hub take height from the hub's pages, so the hub keeps its size on screen.
    double hubRows = 0;
    bool docked = false;
    for (auto& winPtr : gWindows)
        if (winPtr->dock == Dock::Hub && eng::Get(winPtr->border)) {
            docked = true;
            if (winPtr->visible) hubRows += eng::Call(eng::Get(winPtr->border), "GetDesiredSize").ReturnAs<w::Vec2>({0, 0}).y + 8;
        }
    if (docked) hub::SetDockedHeight(hubRows);
}

bool Typing() { return gTyping; }

bool Hovered(const Window* win) {
    Obj border = OnScreen(*win) ? eng::Get(win->border) : nullptr;
    if (!border) return false;
    if (win->listOpen || win->listWasOpen) return true;     // a click on an open list closed it before anyone could ask
    const ux::Rect r = ux::Bounds(border);
    double mx = 0, my = 0;
    if (!r.ok || !game::MousePosition(&mx, &my)) return false;
    return mx >= r.x && mx < r.Right() && my >= r.y && my < r.y + r.h;
}

void HideOwner(int owner) {
    for (auto& win : gWindows)
        if (win->owner == owner) win->visible = false;
}

void RemoveOwner(int owner) {
    for (auto it = gWindows.begin(); it != gWindows.end();) {
        if ((*it)->owner != owner) {
            ++it;
            continue;
        }
        if (Obj host = eng::Get((*it)->host)) eng::Call(host, "RemoveFromParent");
        it = gWindows.erase(it);
    }
}

// "label" is the first button with that label; "label#n" the nth (from 1), for cards that repeat a label.
bool SimulateClick(const std::string& label) {
    std::string wanted = label;
    int nth = 1;
    const size_t hash = label.rfind('#');
    if (hash != std::string::npos && hash + 1 < label.size() && std::isdigit(static_cast<unsigned char>(label[hash + 1]))) {
        wanted = label.substr(0, hash);
        nth = std::atoi(label.c_str() + hash + 1);
    }
    for (auto& win : gWindows)
        for (auto& item : win->items)
            if (!item->retired &&
                (item->kind == Kind::Button || item->kind == Kind::IconButton || item->kind == Kind::CheckBox) &&
                (item->text == wanted || wanted == "icon") && --nth == 0) {
                if (!item->enabled) return false;
                if (item->kind != Kind::CheckBox) return item->clickPending = true;
                item->checked = !item->checked;             // shown on the next refresh, as a click on it would
                return item->changedPending = true;
            }
    // "card" (or "card#2"...): the nth clickable card of a view on screen, in the order they were made
    if (wanted == "card")
        for (auto& win : gWindows) {
            if (!win->shownVisible || win->collapsed) continue;
            for (size_t c = 0; c < win->cardBoxes.size(); ++c) {
                if (!win->cardClickable[c]) continue;
                bool shownView = false;
                for (size_t r = 0; r < win->rowCard.size(); ++r)
                    if (win->rowCard[r] == static_cast<int>(c) && !win->rowRetired[r]) shownView = win->rowView[r] < 0 || win->rowView[r] == win->shownView;
                if (shownView && --nth == 0) return win->cardClickPending[c] = true;
            }
        }
    return false;
}

bool SimulateClickAt(double x, double y, std::string* what) {
    for (auto& win : gWindows) {            // a menu's chevron, which nothing covers
        const ux::Rect r = win->shownVisible ? ux::Bounds(eng::Get(win->chevron)) : ux::Rect{};
        if (!r.Has(x, y)) continue;
        win->collapsed = !win->collapsed;
        ApplyCollapsed(*win);
        if (what) *what = win->collapsed ? "the menu's chevron (shrunk)" : "the menu's chevron (whole)";
        return true;
    }
    // the smallest button there (one inside another's area is on top of it), in a window on screen
    Widget* best = nullptr;
    double bestArea = 1e18;
    for (auto& win : gWindows) {
        if (!win->shownVisible || win->collapsed) continue;
        for (auto& item : win->items) {
            if (item->retired || !item->enabled ||
                !(item->kind == Kind::Button || item->kind == Kind::IconButton || item->kind == Kind::CheckBox)) continue;
            if (!item->inSidebar && item->row >= 0) {
                const int view = win->rowView[static_cast<size_t>(item->row)];
                if (view >= 0 && view != win->shownView) continue;     // a view not on screen
            }
            if (!item->visible || Folded(*win, *item)) continue;
            const ux::Rect r = ux::Bounds(eng::Get(item->main));
            if (!r.ok || x < r.x || y < r.y || x > r.x + r.w || y > r.y + r.h || r.w * r.h >= bestArea) continue;
            best = item.get();
            bestArea = r.w * r.h;
        }
    }
    if (!best) {
        // no button there: a clickable card of a view on screen
        for (auto& win : gWindows) {
            if (!win->shownVisible || win->collapsed) continue;
            for (size_t c = 0; c < win->cardBoxes.size(); ++c) {
                if (!win->cardClickable[c]) continue;
                bool shownView = false;
                for (size_t r = 0; r < win->rowCard.size(); ++r)
                    if (win->rowCard[r] == static_cast<int>(c) && !win->rowRetired[r]) shownView = win->rowView[r] < 0 || win->rowView[r] == win->shownView;
                if (!shownView) continue;
                const ux::Rect r = ux::Bounds(eng::Get(win->cardBoxes[c]));
                if (!r.ok || x < r.x || y < r.y || x > r.x + r.w || y > r.y + r.h) continue;
                if (what) *what = "card " + std::to_string(c);
                win->cardClickPending[c] = true;
                return true;
            }
        }
        return false;
    }
    if (what) *what = best->text.empty() ? "icon button" : best->text;
    if (best->kind != Kind::CheckBox) return best->clickPending = true;
    best->checked = !best->checked;
    return best->changedPending = true;
}

bool SimulateSelect(const std::string& firstOption, int index) {
    // Windows on screen first: a hidden window of another plugin can have a dropdown with the same options.
    for (int pass = 0; pass < 2; ++pass)
        for (auto& win : gWindows)
            if (pass == 1 || win->shownVisible)
                for (auto& item : win->items)
                    if (!item->retired && item->enabled && item->kind == Kind::Dropdown && !item->options.empty() && item->options[0] == firstOption &&
                        index >= 0 && index < static_cast<int>(item->options.size())) {
                        item->selected = index;
                        item->changedPending = true;
                        return true;
                    }
    return false;
}

void SimulateSlider(float value) { gSimulatedSlider = value; }

bool SimulateSubmit(const std::string& command) {
    // "@<hint fragment>|<text>" picks the first text input whose hint contains the fragment; otherwise the first.
    std::string hint, text = command;
    if (command.rfind("@", 0) == 0 && command.find('|') != std::string::npos) {
        hint = command.substr(1, command.find('|') - 1);
        text = command.substr(command.find('|') + 1);
    }
    for (int pass = 0; pass < 2; ++pass)      // text inputs on screen first (a hidden search box comes before a console)
        for (auto& win : gWindows)
            if (pass == 1 || win->shownVisible)
                for (auto& item : win->items)
                    if (!item->retired && item->enabled && item->kind == Kind::TextInput && (pass == 1 || item->visible) && item->text.find(hint) != std::string::npos) {
                        item->submitted = text;
                        return item->submitPending = true;
                    }
    return false;
}

bool SimulateType(const std::string& command) {
    // As SimulateSubmit, but the text is put in the box as if typed (no Enter): for live searches.
    std::string hint, text = command;
    if (command.rfind("@", 0) == 0 && command.find('|') != std::string::npos) {
        hint = command.substr(1, command.find('|') - 1);
        text = command.substr(command.find('|') + 1);
    }
    for (int pass = 0; pass < 2; ++pass)      // text inputs on screen first (a hidden search box comes before a console)
        for (auto& win : gWindows)
            if (pass == 1 || win->shownVisible)
                for (auto& item : win->items)
                    if (!item->retired && item->enabled && item->kind == Kind::TextInput && (pass == 1 || item->visible) && item->text.find(hint) != std::string::npos) {
                        item->pendingValue = text;
                        return item->valuePending = true;
                    }
    return false;
}

std::string Status() {
    std::string s;
    for (auto& win : gWindows) {
        s += std::string(s.empty() ? "" : " ") + "window=" + (eng::Get(win->host) ? (win->shownVisible ? "shown" : "hidden") : "absent");
        for (auto& item : win->items)
            if (!item->retired && item->kind == Kind::Text && item->visible && item->shownVisible && !Folded(*win, *item)) {     // on screen only
                // A text in a view that isn't shown isn't on screen either (texts placed with AddTextAt and the
                // sidebar's show with every view).
                if (!item->placed && !item->inSidebar && item->row >= 0) {
                    const int view = win->rowView[static_cast<size_t>(item->row)];
                    if (view >= 0 && view != win->shownView) continue;
                }
                std::string text = item->text;
                for (char& c : text)
                    if (c == '\n') c = '/';        // one log line per status
                s += " text[" + text + "]";
            }
    }
    return s;
}

}  // namespace windows
}  // namespace ui
