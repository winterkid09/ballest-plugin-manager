#include "run_time.hpp"
#include "intro.hpp"

#include "capture_check.hpp"

#include <windows.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <ctime>
#include <cwchar>

namespace recording::intro {
using Microsoft::WRL::ComPtr;

namespace {
struct Colour3 { uint8_t r, g, b; };
constexpr Colour3 kWhite{255, 255, 255}, kBlack{0, 0, 0};

// The card's design, measured on a 3840x2160 drawing: everything below is a share of the card's height.
constexpr double Drawn(double pixels) { return pixels / 2160; }
constexpr double kPictureBlur = Drawn(8);                                       // the Gaussian's standard deviation
struct Style {
    double cap;                         // the height of a capital
    double space;                       // between words, and
    double leading;                     // from one line to the next, both in capitals
    double drop;                        // how far the shadow falls, right and down
};
constexpr Style kName{Drawn(142), 0.62, 1.55, Drawn(18)}, kRanBy{Drawn(41), 0.55, 1.55, Drawn(8)},
    kPlayer{Drawn(91), 0.55, 1.55, Drawn(9)}, kMapBy{Drawn(70), 0.55, 1.55, Drawn(9)}, kDate = kMapBy;
constexpr double kLeft = Drawn(55), kRight = Drawn(66);                         // the card's margins
constexpr double kNameBaseline = Drawn(225), kPlayerBaseline = Drawn(2081), kMapByBaseline = Drawn(2088);
constexpr double kDateBaseline = kNameBaseline - kName.cap + kDate.cap;         // the date's top in line with the map's name
constexpr double kRanByAbove = Drawn(131);                                      // "Ran By" over the player's first line
constexpr double kAvatarLeft = Drawn(63), kAvatarSize = Drawn(184), kAvatarAbove = Drawn(44);   // its top over "Ran By"'s baseline
constexpr double kBesideAvatar = Drawn(270);                                    // where the player's name starts
constexpr double kBesideNameIcon = Drawn(295);                                  // where the map's name starts after an icon
// The run's block is laid out like the player's, from its icon on: beside it, or above it where the maker is in the way.
constexpr double kBesidePlayer = Drawn(61), kBesideIcon = Drawn(207);           // the icon from the player, its text from it
constexpr double kTimeBaseline = Drawn(2077), kAchievementAbove = Drawn(125), kOverPlayer = Drawn(45);
constexpr double kIconDisc = 240.0 / 256;                                       // how much of the icon's picture its disc takes
constexpr double kApart = Drawn(130);           // the least between the player and the maker, and the map's name and the date
constexpr double kShadowSoft = Drawn(4), kShadowDark = 0.65;

struct ComApartment {
    HRESULT result = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    ~ComApartment() { if (SUCCEEDED(result)) CoUninitialize(); }
};
ComPtr<IWICImagingFactory> Factory() {
    ComPtr<IWICImagingFactory> factory;
    CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory));
    return factory;
}

// Which source samples make up each sample of a resized row, and how much of each: a cubic (Catmull-Rom), widened when
// the row shrinks so nothing is skipped.
struct Taps { int first; std::vector<float> weight; };
std::vector<Taps> TapsFor(double from, double length, unsigned size, unsigned target) {
    const double step = length / target, reach = std::max(1.0, step);
    const auto cubic = [](double x) {
        x = std::abs(x);
        return x < 1 ? 1.5 * x * x * x - 2.5 * x * x + 1 : x < 2 ? -0.5 * x * x * x + 2.5 * x * x - 4 * x + 2 : 0.0;
    };
    std::vector<Taps> taps(target);
    for (unsigned i = 0; i < target; ++i) {
        const double centre = from + (i + 0.5) * step - 0.5;
        const int first = static_cast<int>(std::ceil(centre - 2 * reach)), last = static_cast<int>(std::floor(centre + 2 * reach));
        const int low = std::clamp(first, 0, static_cast<int>(size) - 1), high = std::clamp(last, 0, static_cast<int>(size) - 1);
        taps[i].first = low;
        taps[i].weight.assign(static_cast<size_t>(high - low + 1), 0.0f);
        double sum = 0;
        for (int s = first; s <= last; ++s) sum += cubic((s - centre) / reach);
        for (int s = first; s <= last; ++s)
            taps[i].weight[static_cast<size_t>(std::clamp(s, low, high) - low)] += static_cast<float>(cubic((s - centre) / reach) / sum);
    }
    return taps;
}
// The same samples after a Gaussian blur of the resized row, `sigma` of its samples wide.
std::vector<Taps> Blurred(const std::vector<Taps>& sharp, double sigma) {
    if (!(sigma > 0.05)) return sharp;
    const int reach = static_cast<int>(std::ceil(3 * sigma)), last = static_cast<int>(sharp.size()) - 1;
    std::vector<double> gauss;
    double sum = 0;
    for (int d = -reach; d <= reach; ++d) sum += gauss.emplace_back(std::exp(-0.5 * d * d / (sigma * sigma)));
    std::vector<Taps> taps(sharp.size());
    for (int i = 0; i <= last; ++i) {
        const Taps &low = sharp[static_cast<size_t>(std::max(i - reach, 0))], &high = sharp[static_cast<size_t>(std::min(i + reach, last))];
        Taps& to = taps[static_cast<size_t>(i)];
        to.first = low.first;
        to.weight.assign(static_cast<size_t>(high.first - low.first) + high.weight.size(), 0.0f);
        for (int d = -reach; d <= reach; ++d) {
            const Taps& from = sharp[static_cast<size_t>(std::clamp(i + d, 0, last))];
            const auto amount = static_cast<float>(gauss[static_cast<size_t>(d + reach)] / sum);
            for (size_t k = 0; k < from.weight.size(); ++k) to.weight[static_cast<size_t>(from.first - to.first) + k] += amount * from.weight[k];
        }
    }
    return taps;
}
// The part (x, y, w, h) of a picture of `channels` bytes a pixel, resized to width x height and blurred by `sigma` of the
// new pixels.
Bytes Resize(const Bytes& in, unsigned inWidth, unsigned inHeight, unsigned channels, double x, double y, double w, double h,
             unsigned width, unsigned height, double sigma = 0) {
    const auto across = Blurred(TapsFor(x, w, inWidth, width), sigma), down = Blurred(TapsFor(y, h, inHeight, height), sigma);
    std::vector<float> middle(static_cast<size_t>(width) * inHeight * channels);
    for (unsigned row = 0; row < inHeight; ++row)
        for (unsigned i = 0; i < width; ++i)
            for (unsigned c = 0; c < channels; ++c) {
                float sum = 0;
                const uint8_t* from = &in[(static_cast<size_t>(row) * inWidth + static_cast<size_t>(across[i].first)) * channels + c];
                for (size_t k = 0; k < across[i].weight.size(); ++k) sum += across[i].weight[k] * from[k * channels];
                middle[(static_cast<size_t>(row) * width + i) * channels + c] = sum;
            }
    Bytes out(static_cast<size_t>(width) * height * channels);
    std::vector<float> line(static_cast<size_t>(width) * channels);
    for (unsigned j = 0; j < height; ++j) {
        std::fill(line.begin(), line.end(), 0.0f);
        for (size_t k = 0; k < down[j].weight.size(); ++k) {
            const float weight = down[j].weight[k];
            const float* from = &middle[(static_cast<size_t>(down[j].first) + k) * width * channels];
            for (size_t i = 0; i < line.size(); ++i) line[i] += weight * from[i];
        }
        uint8_t* to = &out[static_cast<size_t>(j) * line.size()];
        for (size_t i = 0; i < line.size(); ++i) to[i] = static_cast<uint8_t>(std::clamp(line[i] + 0.5f, 0.0f, 255.0f));
    }
    return out;
}

void Blend(uint8_t* pixel, Colour3 colour, double amount) {
    const uint8_t to[3] = {colour.b, colour.g, colour.r};
    for (int c = 0; c < 3; ++c) pixel[c] = static_cast<uint8_t>(std::lround(pixel[c] + (to[c] - pixel[c]) * amount));
}

Image Filled(const Image& image, unsigned width, unsigned height, double sigma) {
    const double scale = std::max(static_cast<double>(width) / image.width, static_cast<double>(height) / image.height);
    const double w = width / scale, h = height / scale;
    return {width, height, Resize(image.bgra, image.width, image.height, 4, (image.width - w) / 2, (image.height - h) / 2, w, h,
                                  width, height, sigma)};
}

// The picture over the whole card, blurred, or a dark fade without one.
Image Backdrop(const Image& picture, unsigned width, unsigned height) {
    if (!picture.Empty()) return Filled(picture, width, height, height * kPictureBlur);
    Image card{width, height, Bytes(static_cast<size_t>(width) * height * 4, 255)};
    for (unsigned y = 0; y < height; ++y) {
        const double t = static_cast<double>(y) / height;
        for (unsigned x = 0; x < width; ++x) {
            uint8_t* p = &card.bgra[(static_cast<size_t>(y) * width + x) * 4];
            p[0] = static_cast<uint8_t>(52 - 30 * t);
            p[1] = static_cast<uint8_t>(26 - 14 * t);
            p[2] = static_cast<uint8_t>(34 - 18 * t);
        }
    }
    return card;
}

// Coverage w x h painted in one colour with its corner at (left, top); what falls outside the card is left out.
void Paint(Image& card, const Bytes& cover, unsigned w, unsigned h, int left, int top, Colour3 colour, double strength) {
    for (unsigned y = 0; y < h; ++y)
        for (unsigned x = 0; x < w; ++x) {
            const int px = left + static_cast<int>(x), py = top + static_cast<int>(y);
            const uint8_t c = cover[static_cast<size_t>(y) * w + x];
            if (!c || px < 0 || py < 0 || px >= static_cast<int>(card.width) || py >= static_cast<int>(card.height)) continue;
            Blend(&card.bgra[(static_cast<size_t>(py) * card.width + static_cast<size_t>(px)) * 4], colour, c / 255.0 * strength);
        }
}
// The soft shadow of coverage that will be painted at (left, top), `drop` to the right of it and below.
void PaintShadow(Image& card, const Bytes& cover, unsigned w, unsigned h, int left, int top, double drop) {
    const double sigma = card.height * kShadowSoft;
    const unsigned pad = static_cast<unsigned>(std::ceil(3 * sigma)) + 1, sw = w + 2 * pad, sh = h + 2 * pad;
    Bytes shadow(static_cast<size_t>(sw) * sh, 0);
    for (unsigned y = 0; y < h; ++y)
        std::memcpy(&shadow[static_cast<size_t>(y + pad) * sw + pad], &cover[static_cast<size_t>(y) * w], w);
    shadow = Resize(shadow, sw, sh, 1, 0, 0, sw, sh, sw, sh, sigma);
    const int by = std::max(1, static_cast<int>(std::lround(card.height * drop))) - static_cast<int>(pad);
    Paint(card, shadow, sw, sh, left + by, top + by, kBlack, kShadowDark);
}

// --- text broken into lines ---
struct Piece {
    Line line;
    double scale = 1, x = 0;            // from the row's left edge
};
struct Row {
    std::vector<Piece> pieces;
    double width = 0;
};
// Columns [from, to) of a word, without the empty ones at its ends.
Line Columns(const Line& word, unsigned from, unsigned to) {
    Bytes part(static_cast<size_t>(to - from) * word.height);
    for (unsigned y = 0; y < word.height; ++y)
        std::memcpy(&part[static_cast<size_t>(y) * (to - from)], &word.cover[static_cast<size_t>(y) * word.width + from], to - from);
    return CutLine(part, to - from, 0, word.height, word.baseline, word.cap);
}
// Where to break a word so that at most `most` columns come first: between two letters if any gap shows.
unsigned BreakAt(const Line& word, unsigned most) {
    for (unsigned x = most; x > 0; --x) {
        bool ink = false;
        for (unsigned y = 0; y < word.height && !ink; ++y) ink = word.cover[static_cast<size_t>(y) * word.width + x] > 8;
        if (!ink) return x;
    }
    return most;
}
// The text in rows at most `room` wide (in the card's pixels), broken between words, and inside a word only when it is
// wider than a whole row. The first row may have less room than the others.
std::vector<Row> Wrap(const Text& text, const Style& style, double height, double room, double firstRoom = 1e9) {
    std::vector<Row> rows;
    const double space = height * style.cap * style.space;
    const auto roomOf = [&](size_t row) { return row ? room : std::min(room, firstRoom); };
    const auto add = [&](Line line, double scale) {
        const double width = line.width * scale;
        if (rows.empty() || (!rows.back().pieces.empty() && rows.back().width + space + width > roomOf(rows.size() - 1))) rows.emplace_back();
        Row& row = rows.back();
        const double x = row.pieces.empty() ? 0 : row.width + space;
        row.pieces.push_back({std::move(line), scale, x});
        row.width = x + width;
    };
    for (const Line& word : text) {
        if (word.Empty()) continue;
        const double scale = height * style.cap / word.cap;
        // The very first word can't move on to a row with more room without leaving the first one empty.
        const auto most = [&] { return static_cast<unsigned>(std::max(1.0, roomOf(rows.empty() ? 0 : 1) / scale)); };
        Line rest = word;
        while (rest.width > most()) {
            const unsigned at = BreakAt(rest, most());
            add(Columns(rest, 0, at), scale);
            rest = Columns(rest, at, rest.width);
        }
        if (!rest.Empty()) add(std::move(rest), scale);
    }
    return rows;
}
double WidthOf(const Text& text, const Style& style, double height) {
    const auto rows = Wrap(text, style, height, 1e9);
    return rows.empty() ? 0 : rows.front().width;
}
// Rows with the first one's letters standing on `baseline`, from `edge` to the right, or up to it from the left.
void DrawRows(Image& card, const std::vector<Row>& rows, const Style& style, double edge, double baseline, bool toLeft = false) {
    struct Ink { Bytes cover; unsigned w, h; int left, top; };
    std::vector<Ink> inks;
    for (size_t i = 0; i < rows.size(); ++i)
        for (const Piece& piece : rows[i].pieces) {
            const Line& line = piece.line;
            const unsigned w = std::max(1u, static_cast<unsigned>(std::lround(line.width * piece.scale)));
            const unsigned h = std::max(1u, static_cast<unsigned>(std::lround(line.height * piece.scale)));
            const double x = edge - (toLeft ? rows[i].width : 0) + piece.x;
            const double y = baseline + static_cast<double>(i) * card.height * style.cap * style.leading - line.baseline * piece.scale;
            inks.push_back({Resize(line.cover, line.width, line.height, 1, 0, 0, line.width, line.height, w, h), w, h,
                            static_cast<int>(std::lround(x)), static_cast<int>(std::lround(y))});
        }
    // All the shadows first, so that none falls on a letter.
    for (const Ink& ink : inks) PaintShadow(card, ink.cover, ink.w, ink.h, ink.left, ink.top, style.drop);
    for (const Ink& ink : inks) Paint(card, ink.cover, ink.w, ink.h, ink.left, ink.top, kWhite, 1);
}

// A picture with its alpha, in a square of `size` (a share of the card's height), over its own shadow.
void DrawPicture(Image& card, const Image& picture, double left, double top, double size) {
    const unsigned side = std::max(1u, static_cast<unsigned>(std::lround(card.height * size)));
    Image shown = picture;
    for (size_t i = 0; i < shown.bgra.size(); i += 4)       // (so that what is see-through adds no colour to the edges)
        for (size_t c = 0; c < 3; ++c) shown.bgra[i + c] = static_cast<uint8_t>((shown.bgra[i + c] * shown.bgra[i + 3] + 127) / 255);
    shown = Filled(shown, side, side, 0);
    const int x0 = static_cast<int>(std::lround(left)), y0 = static_cast<int>(std::lround(top));
    Bytes cover(static_cast<size_t>(side) * side);
    for (size_t i = 0; i < cover.size(); ++i) cover[i] = shown.bgra[i * 4 + 3];
    PaintShadow(card, cover, side, side, x0, y0, kPlayer.drop);
    for (unsigned y = 0; y < side; ++y)
        for (unsigned x = 0; x < side; ++x) {
            const int px = x0 + static_cast<int>(x), py = y0 + static_cast<int>(y);
            if (px < 0 || py < 0 || px >= static_cast<int>(card.width) || py >= static_cast<int>(card.height)) continue;
            const uint8_t* from = &shown.bgra[(static_cast<size_t>(y) * side + x) * 4];
            uint8_t* to = &card.bgra[(static_cast<size_t>(py) * card.width + static_cast<size_t>(px)) * 4];
            for (int c = 0; c < 3; ++c) to[c] = static_cast<uint8_t>(std::min(255, from[c] + (to[c] * (255 - from[3]) + 127) / 255));
        }
}

double Smooth(int64_t at, int64_t length) {
    const double t = std::clamp(static_cast<double>(at) / static_cast<double>(length), 0.0, 1.0);
    return t * t * (3 - 2 * t);
}
}

std::vector<std::wstring> Words(const std::wstring& text) {
    std::vector<std::wstring> words;
    bool within = false;
    for (const wchar_t c : text) {
        const bool space = c == L' ' || (c >= L'\t' && c <= L'\r') || c == 0x3000;
        if (!space && !within) words.emplace_back();
        if (!space) words.back() += c;
        within = !space;
    }
    return words;
}

std::wstring TimeText(double seconds) {
    const std::string text = ShownTime(seconds);
    return {text.begin(), text.end()};
}

std::wstring DateText(int64_t at) {
    const auto when = static_cast<std::time_t>(at);
    std::tm day{};
    wchar_t text[32];
    if (localtime_s(&day, &when) || !std::wcsftime(text, std::size(text), L"%Y-%m-%d", &day)) return {};
    return text;
}

Line CutLine(const Bytes& cover, unsigned stride, unsigned top, unsigned height, double baseline, double cap) {
    unsigned first = stride, last = 0;
    for (unsigned y = top; y < top + height; ++y)
        for (unsigned x = 0; x < stride; ++x)
            if (cover[static_cast<size_t>(y) * stride + x] > 8) {
                first = std::min(first, x);
                last = std::max(last, x);
            }
    Line line;
    if (first > last || !(cap > 0)) return line;
    line.width = last - first + 1;
    line.indent = first;
    line.height = height;
    line.baseline = baseline;
    line.cap = cap;
    line.cover.resize(static_cast<size_t>(line.width) * height);
    for (unsigned y = 0; y < height; ++y)
        std::memcpy(&line.cover[static_cast<size_t>(y) * line.width], &cover[static_cast<size_t>(top + y) * stride + first], line.width);
    return line;
}

Line WindowsLine(const std::wstring& text, bool bold) {
    if (text.empty()) return {};
    Line line;
    const HDC dc = CreateCompatibleDC(nullptr);
    if (!dc) return line;
    const HFONT font = CreateFontW(-96, 0, 0, 0, bold ? FW_BOLD : 350 /* semilight */, FALSE, FALSE, FALSE, DEFAULT_CHARSET, OUT_DEFAULT_PRECIS,
                                   CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_SWISS, L"Segoe UI");
    const HGDIOBJ oldFont = SelectObject(dc, font);
    SIZE size{};
    TEXTMETRICW metrics{};
    if (font && GetTextMetricsW(dc, &metrics) && GetTextExtentPoint32W(dc, text.c_str(), static_cast<int>(text.size()), &size) &&
        size.cx > 0 && size.cy > 0 && size.cx < 30000) {
        BITMAPINFO info{};
        info.bmiHeader.biSize = sizeof info.bmiHeader;
        info.bmiHeader.biWidth = size.cx + 32;
        info.bmiHeader.biHeight = -size.cy;
        info.bmiHeader.biPlanes = 1;
        info.bmiHeader.biBitCount = 32;
        void* bits = nullptr;
        const HBITMAP bitmap = CreateDIBSection(dc, &info, DIB_RGB_COLORS, &bits, nullptr, 0);
        if (bitmap && bits) {
            const HGDIOBJ oldBitmap = SelectObject(dc, bitmap);
            SetTextColor(dc, RGB(255, 255, 255));
            SetBkMode(dc, TRANSPARENT);
            TextOutW(dc, 16, 0, text.c_str(), static_cast<int>(text.size()));
            GdiFlush();
            const unsigned stride = static_cast<unsigned>(size.cx) + 32, rows = static_cast<unsigned>(size.cy);
            Bytes cover(static_cast<size_t>(stride) * rows);
            for (size_t i = 0; i < cover.size(); ++i) cover[i] = static_cast<const uint8_t*>(bits)[i * 4 + 1];
            line = CutLine(cover, stride, 0, rows, metrics.tmAscent, 96 * 0.7);     // (Segoe UI's capitals: 0.7 of its size)
            line.indent -= 16;
            SelectObject(dc, oldBitmap);
        }
        if (bitmap) DeleteObject(bitmap);
    }
    SelectObject(dc, oldFont);
    if (font) DeleteObject(font);
    DeleteDC(dc);
    return line;
}

namespace {
// `open(factory, decoder)` starts reading a picture.
template <class Open> bool Decode(Image& out, Open open) {
    const ComApartment com;
    const auto factory = Factory();
    ComPtr<IWICBitmapDecoder> decoder;
    ComPtr<IWICBitmapFrameDecode> frame;
    ComPtr<IWICFormatConverter> converter;
    UINT w = 0, h = 0;
    if (!factory || FAILED(open(factory.Get(), &decoder)) || FAILED(decoder->GetFrame(0, &frame)) || FAILED(frame->GetSize(&w, &h)) ||
        !w || !h || w > 8192 || h > 8192 || FAILED(factory->CreateFormatConverter(&converter)) ||
        FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppBGRA, WICBitmapDitherTypeNone, nullptr, 0,
                                     WICBitmapPaletteTypeCustom)))
        return false;
    Image image{w, h, Bytes(static_cast<size_t>(w) * h * 4)};
    if (FAILED(converter->CopyPixels(nullptr, w * 4, static_cast<UINT>(image.bgra.size()), image.bgra.data()))) return false;
    out = std::move(image);
    return true;
}
}

bool Load(const std::wstring& path, Image& out) {
    return !path.empty() && Decode(out, [&](IWICImagingFactory* factory, IWICBitmapDecoder** decoder) {
        return factory->CreateDecoderFromFilename(path.c_str(), nullptr, GENERIC_READ, WICDecodeMetadataCacheOnDemand, decoder);
    });
}

bool Load(const uint8_t* data, size_t size, Image& out) {
    ComPtr<IWICStream> stream;
    return data && size && Decode(out, [&](IWICImagingFactory* factory, IWICBitmapDecoder** decoder) {
        HRESULT result = factory->CreateStream(&stream);
        if (SUCCEEDED(result)) result = stream->InitializeFromMemory(const_cast<BYTE*>(data), static_cast<DWORD>(size));
        if (SUCCEEDED(result)) result = factory->CreateDecoderFromStream(stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, decoder);
        if (FAILED(result)) stream.Reset();
        return result;
    });
}

bool Save(const Image& image, const std::wstring& path) {
    const ComApartment com;
    const auto factory = Factory();
    ComPtr<IWICStream> stream;
    ComPtr<IWICBitmapEncoder> encoder;
    ComPtr<IWICBitmapFrameEncode> frame;
    if (image.Empty() || !factory || FAILED(factory->CreateStream(&stream))) return false;
    Bytes bgr(static_cast<size_t>(image.width) * image.height * 3);
    for (size_t i = 0; i < bgr.size() / 3; ++i) std::memcpy(&bgr[i * 3], &image.bgra[i * 4], 3);
    WICPixelFormatGUID format = GUID_WICPixelFormat24bppBGR;
    const std::wstring part = path + L".part";
    bool ok = SUCCEEDED(stream->InitializeFromFilename(part.c_str(), GENERIC_WRITE)) &&
              SUCCEEDED(factory->CreateEncoder(GUID_ContainerFormatPng, nullptr, &encoder)) &&
              SUCCEEDED(encoder->Initialize(stream.Get(), WICBitmapEncoderNoCache)) &&
              SUCCEEDED(encoder->CreateNewFrame(&frame, nullptr)) && SUCCEEDED(frame->Initialize(nullptr)) &&
              SUCCEEDED(frame->SetSize(image.width, image.height)) && SUCCEEDED(frame->SetPixelFormat(&format)) &&
              IsEqualGUID(format, GUID_WICPixelFormat24bppBGR) &&
              SUCCEEDED(frame->WritePixels(image.height, image.width * 3, static_cast<UINT>(bgr.size()), bgr.data())) &&
              SUCCEEDED(frame->Commit()) && SUCCEEDED(encoder->Commit());
    frame.Reset();
    encoder.Reset();
    stream.Reset();
    ok = ok && MoveFileExW(part.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING);
    if (!ok) DeleteFileW(part.c_str());
    return ok;
}

Image Fill(const Image& image, unsigned width, unsigned height) {
    if (image.width == width && image.height == height) return image;
    return Filled(image, width, height, 0);
}

Image Compose(const Parts& parts, unsigned width, unsigned height, bool beaten) {
    Image loaded;
    if (parts.picture.Empty() && !parts.file.empty()) Load(parts.file, loaded);
    Image card = Backdrop(parts.picture.Empty() ? loaded : parts.picture, width, height);
    const double h = height, right = width - h * kRight;
    // Names too long for their room go on in further lines at the same size: the map's downwards, over whatever is there,
    // the player's and the maker's upwards. The map's first line leaves the date its corner.
    double nameFrom = h * kLeft;
    if (Image icon; Load(parts.nameIcon, parts.nameIconSize, icon)) {
        const double size = kAvatarSize / kIconDisc, rim = h * (size - kAvatarSize) / 2;
        DrawPicture(card, icon, h * kAvatarLeft - rim, h * (kNameBaseline - (kName.cap + kAvatarSize) / 2) - rim, size);
        nameFrom = h * kBesideNameIcon;
    }
    const auto date = Wrap(parts.date, kDate, h, 1e9);
    const double nameRoom = right - nameFrom;
    DrawRows(card, Wrap(parts.name, kName, h, nameRoom, date.empty() ? nameRoom : nameRoom - date.front().width - h * kApart), kName,
             nameFrom, h * kNameBaseline);
    DrawRows(card, date, kDate, right, h * kDateBaseline, true);
    // The player and the maker share the width: each gets what the other leaves, and half when both want more.
    const double left = h * (parts.avatar.Empty() ? kLeft : kBesideAvatar), both = std::max(2.0, right - left - h * kApart);
    const double player = std::max(WidthOf(parts.player, kPlayer, h), WidthOf(parts.ranBy, kRanBy, h));
    const double maker = WidthOf(parts.mapBy, kMapBy, h);
    const double playerRoom = std::max(both / 2, both - maker), makerRoom = std::max(both / 2, both - std::min(player, playerRoom));
    const auto above = [&](const std::vector<Row>& rows, const Style& style) {
        return rows.empty() ? 0 : static_cast<double>(rows.size() - 1) * h * style.cap * style.leading;
    };
    const auto names = Wrap(parts.player, kPlayer, h, playerRoom), makers = Wrap(parts.mapBy, kMapBy, h, makerRoom);
    const double first = h * kPlayerBaseline - above(names, kPlayer), ranBy = first - h * kRanByAbove;
    const double top = ranBy - h * kAvatarAbove;
    if (!parts.avatar.Empty()) {
        Image avatar = parts.avatar;
        for (size_t i = 3; i < avatar.bgra.size(); i += 4) avatar.bgra[i] = 255;
        DrawPicture(card, avatar, h * kAvatarLeft, top, kAvatarSize);
    }
    DrawRows(card, Wrap(parts.ranBy, kRanBy, h, playerRoom), kRanBy, left, ranBy);
    DrawRows(card, names, kPlayer, left, first);
    DrawRows(card, makers, kMapBy, right, h * kMapByBaseline - above(makers, kMapBy), true);

    // What the run achieved: right of the player, or above when it would meet the maker there.
    const Text& achieved = beaten && !parts.former.empty() ? parts.former : parts.achievement;
    if (parts.time.empty() && achieved.empty()) return card;
    const auto widest = [](const std::vector<Row>& rows) {
        double width = 0;
        for (const Row& row : rows) width = std::max(width, row.width);
        return width;
    };
    Image icon;
    Load(parts.icon, parts.iconSize, icon);
    const auto achievement = Wrap(achieved, kRanBy, h, 1e9), time = Wrap(parts.time, kPlayer, h, 1e9);
    const double textFrom = icon.Empty() ? 0 : h * kBesideIcon;
    double x = left + std::max(widest(names), widest(Wrap(parts.ranBy, kRanBy, h, playerRoom))) + h * kBesidePlayer;
    double baseline = h * kTimeBaseline;
    if (x + textFrom + std::max(widest(achievement), widest(time)) + h * kApart > right - widest(makers)) {
        x = h * kAvatarLeft;
        baseline = top - h * kOverPlayer - (h * (kPlayerBaseline - kRanByAbove - kAvatarAbove + kAvatarSize) - baseline);
    }
    const double label = baseline - h * kAchievementAbove;
    if (!icon.Empty()) {
        const double size = kAvatarSize / kIconDisc, rim = h * (size - kAvatarSize) / 2;
        DrawPicture(card, icon, x - rim, label - h * kAvatarAbove - rim, size);
    }
    DrawRows(card, achievement, kRanBy, x + textFrom, label);
    DrawRows(card, time, kPlayer, x + textFrom, baseline);
    return card;
}

Overlay::Overlay(const Image& card, unsigned width, unsigned height, bool fullRange)
    : width_(width), height_(height), fullRange_(fullRange), card_(Fill(card, width, height)) {}

const Bytes& Overlay::Card(size_t bytes) {
    const size_t samples = static_cast<size_t>(width_) * height_ * 3 / 2;
    Require(bytes == samples || bytes == samples * 2, "the recording's frames have an unexpected size");
    const bool ten = bytes != samples;
    Bytes& out = ten ? p010_ : nv12_;
    if (!out.empty()) return out;
    out.resize(bytes);
    const double most = ten ? 1023 : 255, unit = ten ? 4 : 1;       // limited range: 16 to 235 (240 for colour), times `unit`
    const double lumaBase = fullRange_ ? 0 : 16 * unit, lumaSpan = fullRange_ ? most : 219 * unit;
    const double chromaBase = 128 * unit, chromaSpan = fullRange_ ? most : 224 * unit;
    const auto put = [&](size_t sample, double value) {
        const auto v = static_cast<unsigned>(std::lround(std::clamp(value, 0.0, most)));
        if (!ten) out[sample] = static_cast<uint8_t>(v);
        else {
            const uint16_t wide = static_cast<uint16_t>(v << 6);
            std::memcpy(&out[sample * 2], &wide, 2);
        }
    };
    constexpr double kr = 0.2126, kb = 0.0722, kg = 1 - kr - kb;
    for (unsigned y = 0; y < height_; ++y)
        for (unsigned x = 0; x < width_; ++x) {
            const uint8_t* p = &card_.bgra[(static_cast<size_t>(y) * width_ + x) * 4];
            put(static_cast<size_t>(y) * width_ + x, lumaBase + lumaSpan * (kr * p[2] + kg * p[1] + kb * p[0]) / 255);
        }
    for (unsigned y = 0; y < height_ / 2; ++y)
        for (unsigned x = 0; x < width_ / 2; ++x) {
            double r = 0, g = 0, b = 0;
            for (unsigned k = 0; k < 4; ++k) {
                const uint8_t* p = &card_.bgra[(static_cast<size_t>(y * 2 + k / 2) * width_ + x * 2 + k % 2) * 4];
                b += p[0];
                g += p[1];
                r += p[2];
            }
            const double luma = (kr * r + kg * g + kb * b) / 1020;
            const size_t at = static_cast<size_t>(height_ + y) * width_ + x * 2;
            put(at, chromaBase + chromaSpan * (b / 1020 - luma) / (2 * (1 - kb)));
            put(at + 1, chromaBase + chromaSpan * (r / 1020 - luma) / (2 * (1 - kr)));
        }
    return out;
}

Timing TimingFor(int64_t countdown) {
    constexpr int64_t kMillisecond = 10000;     // (whole ones: as many samples of silence as the lead is long)
    if (countdown < 0) return {};
    const int64_t clock = countdown / kMillisecond * kMillisecond, fade = std::max(clock, kShortestFade);
    return {fade - clock, fade};
}

void Overlay::Fade(Bytes& frame, int64_t at, int64_t length) {
    if (at >= length) return;
    const Bytes& card = Card(frame.size());
    const auto shown = static_cast<unsigned>(std::lround(Smooth(at, length) * 256)), left = 256 - shown;
    if (&card == &nv12_) {
        for (size_t i = 0; i < frame.size(); ++i) frame[i] = static_cast<uint8_t>((frame[i] * shown + card[i] * left + 128) >> 8);
        return;
    }
    for (size_t i = 0; i + 1 < frame.size(); i += 2) {
        uint16_t a, b;
        std::memcpy(&a, &frame[i], 2);
        std::memcpy(&b, &card[i], 2);
        a = static_cast<uint16_t>(((a * shown + b * left + 128) >> 8) & 0xffc0);
        std::memcpy(&frame[i], &a, 2);
    }
}

void Overlay::FadeSound(Bytes& pcm, int64_t at, int64_t length) {
    if (at >= length) return;
    for (size_t i = 0; i + 3 < pcm.size(); i += 4) {
        const double gain = Smooth(at + static_cast<int64_t>(i / 4) * 10000000 / 48000, length);
        for (size_t c = 0; c < 4; c += 2) {
            int16_t sample;
            std::memcpy(&sample, &pcm[i + c], 2);
            sample = static_cast<int16_t>(std::lround(sample * gain));
            std::memcpy(&pcm[i + c], &sample, 2);
        }
    }
}

}
