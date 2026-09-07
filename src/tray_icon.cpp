#include "tray_icon.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <cwchar>
#include <vector>

namespace bt {
namespace {

// Widest content the tray ever shows; the font is fitted to these so the icon
// never changes size while the percentage counts down.
constexpr std::wstring_view kWidestSamples[] = {L"88", L"FL"};

constexpr int kFallbackIconSize = 16;
constexpr int kMinimumEmSize = 6;

// Fitting the widest content edge to edge makes the digits look oversized next
// to the shell's own tray glyphs, which all keep a margin inside their box.
// Leaving a margin lands between that and the noticeably small result of
// rendering large text and letting the shell scale the bitmap down. Do not trade
// it for a heavier weight either: a smaller em with more stroke fills in the
// counters of 8 and 0 at tray sizes and reads worse than both. The constants
// here were settled by comparing builds side by side in the tray, and they
// interact -- changing one means re-checking the others.
//
// Only the fitted em is visible in the end, and it moves in steps of
// kSupersample, so a range of percentages maps to the same result -- which cuts
// both ways: a couple of points either side can change nothing at all, or drop
// the fit a whole step. Which one it does depends on the DPI and the face's
// metrics, so look at the tray after touching this.
constexpr int kFillPercent = 90;

// Rasterize this many times larger and average back down. Hinting can snap
// stems to the pixel grid but never a diagonal, so 7 came out as a stack of
// hard steps when drawn straight at icon size; averaging a larger raster gives
// that stroke a real gradient. Past 2 the extra coverage levels stop being
// visible at this size, and each step costs a larger intermediate bitmap.
constexpr int kSupersample = 2;

// Rasterized coverage is linear, and using it as alpha directly leaves the
// glyphs looking thinner than the text the shell draws: ClearType biases
// partial coverage upward to compensate for how light strokes on a dark
// background read. Supersampling makes that worse -- the box filter spreads a
// stem that hinting used to land on one solid pixel across two partial ones,
// so the peak the eye reads as "solid" drops -- which is why this sits well
// above the 1.8 or so ClearType itself uses. Calibrated against white text on a
// dark taskbar; the light theme's black text needs the opposite bias, so the
// same curve thickens it slightly, which measured out as acceptable.
constexpr int kCoverageGammaPercent = 220;

// The icon and the supersampled buffer the glyphs land in are the same kind of
// surface, differing only in size: top-down so a row index is a row index, and
// 32bpp because the alpha channel is what the tray composites through.
unique_bitmap create_dib(HDC dc, int width, int height, void*& pixels) {
    BITMAPINFO info{};
    info.bmiHeader.biSize = sizeof(info.bmiHeader);
    info.bmiHeader.biWidth = width;
    info.bmiHeader.biHeight = -height;
    info.bmiHeader.biPlanes = 1;
    info.bmiHeader.biBitCount = 32;
    info.bmiHeader.biCompression = BI_RGB;
    pixels = nullptr;
    return unique_bitmap(CreateDIBSection(dc, &info, DIB_RGB_COLORS, &pixels, nullptr, 0));
}

} // namespace

IconRenderer::IconRenderer(COLORREF text_color)
    : text_color_(text_color), dc_(CreateCompatibleDC(nullptr)) {
    // Baked into a table so the per-pixel loop stays a lookup.
    constexpr double exponent = 100.0 / kCoverageGammaPercent;
    for (int i = 0; i < 256; ++i) {
        const double corrected = std::pow(i / 255.0, exponent) * 255.0 + 0.5;
        coverage_curve_[i] = static_cast<BYTE>(std::min(corrected, 255.0));
    }
}

void IconRenderer::ensure_resources(UINT dpi) {
    // The bitmaps count towards "already built" as much as the font does. They
    // are all made below in one go, so keying the cache on the font alone would
    // let one failed CreateDIBSection latch: the fit that succeeded beside it
    // stamps the DPI as done, and render() then bails on the missing bitmap for
    // the life of the process instead of losing the single frame it used to.
    // The pixel pointers stand in for their bitmaps rather than the handles:
    // CreateDIBSection either hands back both or neither, and the pointers are
    // what the render below actually writes through.
    if (font_ && staging_pixels_ && color_pixels_ && mask_ && dpi == font_dpi_) {
        return;
    }

    // Dropped before the sizes move, because the fit below can come up empty:
    // render() draws nothing without a font, and an old one left in place would
    // be drawn at the previous DPI's em, with its baseline, into a bitmap of the
    // new size. A failed fit is retried on the next render, which is the only
    // work left on that path anyway.
    font_.reset();
    baseline_ = 0;

    // The tray scales its icons with DPI, so the em size has to follow instead
    // of being a constant tuned at 100%.
    icon_width_ = GetSystemMetricsForDpi(SM_CXSMICON, dpi);
    icon_height_ = GetSystemMetricsForDpi(SM_CYSMICON, dpi);
    if (icon_width_ <= 0 || icon_height_ <= 0) {
        icon_width_ = icon_height_ = kFallbackIconSize;
    }
    // Everything below fits and draws at the supersampled size; render() box
    // filters that back down to the icon size.
    width_ = icon_width_ * kSupersample;
    height_ = icon_height_ * kSupersample;

    if (!dc_) {
        return;
    }

    // Nothing about these three depends on the text, so they are built here with
    // the font rather than per render: CreateIconIndirect copies what it is
    // handed, which is what lets the same bitmaps outlive every icon they make.
    staging_ = create_dib(dc_.get(), width_, height_, staging_pixels_);
    color_ = create_dib(dc_.get(), icon_width_, icon_height_, color_pixels_);
    // A zeroed AND mask leaves visibility entirely to the alpha channel.
    // CreateBitmap copies the bits, so the buffer is only needed right here.
    const size_t mask_stride = ((static_cast<size_t>(icon_width_) + 15) / 16) * 2;
    const std::vector<BYTE> mask_bits(mask_stride * static_cast<size_t>(icon_height_), 0);
    mask_.reset(CreateBitmap(icon_width_, icon_height_, 1, 1, mask_bits.data()));

    // Segoe UI by name rather than the shell's lfMessageFont: on Chinese Windows
    // that resolves to Microsoft YaHei UI, which ships embedded bitmap strikes
    // covering exactly the small ppem sizes a tray icon lands on. GDI prefers a
    // matching strike over the outlines and offers no way to opt out, so the
    // glyphs come back hard-edged whatever lfQuality says -- which is why the
    // aliasing appeared only below a certain em size, where the strikes end.
    // Segoe UI carries no strikes, covers the digits and "FL", and is the face
    // the shell renders its own tray text with.
    LOGFONTW base{};
    base.lfWeight = FW_NORMAL;
    base.lfCharSet = DEFAULT_CHARSET;
    wcscpy_s(base.lfFaceName, L"Segoe UI");
    // Grayscale AA rather than ClearType: the icon is composited over an
    // arbitrary taskbar through its alpha channel, and subpixel coverage would
    // show up as colored fringes on the glyph edges.
    base.lfQuality = ANTIALIASED_QUALITY;

    const int width_budget = std::max(width_ * kFillPercent / 100, 1);
    const int height_budget = std::max(height_ * kFillPercent / 100, 1);

    // Step by the supersample factor so the em stays a multiple of it, which
    // height_ already is. An em that is not lines the glyph features up against
    // the middle of a box filter cell instead of its edge, and a stem that would
    // have landed on one solid pixel gets averaged across two -- the same peak
    // loss the gamma curve exists to fight, reintroduced by misalignment. Doing
    // it here rather than by picking a kFillPercent that happens to land on a
    // multiple keeps it true at every DPI.
    for (int em = height_; em >= kMinimumEmSize; em -= kSupersample) {
        base.lfHeight = -em;
        unique_font candidate(CreateFontIndirectW(&base));
        if (!candidate) {
            continue;
        }

        const HGDIOBJ previous = SelectObject(dc_.get(), candidate.get());
        TEXTMETRICW text_metrics{};
        int widest = 0;
        if (GetTextMetricsW(dc_.get(), &text_metrics)) {
            for (const std::wstring_view sample : kWidestSamples) {
                SIZE size{};
                if (GetTextExtentPoint32W(dc_.get(), sample.data(), static_cast<int>(sample.size()), &size)) {
                    widest = std::max(widest, static_cast<int>(size.cx));
                }
            }
        }
        SelectObject(dc_.get(), previous);

        // Digits and "FL" never rise above the cap line, so the internal
        // leading (room reserved for accents) must not count against the fit.
        const int cap_height = text_metrics.tmAscent - text_metrics.tmInternalLeading;
        if (widest > 0 && widest <= width_budget && cap_height > 0 && cap_height <= height_budget) {
            font_ = std::move(candidate);
            font_dpi_ = dpi;
            baseline_ = (height_ + cap_height) / 2;
            return;
        }
    }
}

unique_icon IconRenderer::render(std::wstring_view text, UINT dpi) {
    ensure_resources(dpi);
    if (!dc_ || !font_ || !staging_pixels_ || !color_pixels_ || !mask_ || text.empty()) {
        return {};
    }

    // The staging bitmap now outlives the render that drew into it, and its
    // pixels are read back as coverage, so the previous glyphs have to go before
    // this text is drawn over them.
    std::memset(staging_pixels_, 0, static_cast<size_t>(width_) * height_ * 4);

    const HGDIOBJ previous_bitmap = SelectObject(dc_.get(), staging_.get());
    const HGDIOBJ previous_font = SelectObject(dc_.get(), font_.get());
    SetBkMode(dc_.get(), TRANSPARENT);
    // GDI leaves the alpha channel untouched, so the glyphs are drawn white on
    // the zero-filled (black) DIB and that coverage becomes the alpha below.
    SetTextColor(dc_.get(), RGB(255, 255, 255));
    SetTextAlign(dc_.get(), TA_LEFT | TA_BASELINE);

    SIZE size{};
    const int length = static_cast<int>(text.size());
    const int text_x = GetTextExtentPoint32W(dc_.get(), text.data(), length, &size)
                           ? (width_ - static_cast<int>(size.cx)) / 2
                           : 0;
    TextOutW(dc_.get(), text_x, baseline_, text.data(), length);
    GdiFlush(); // DIB bits are only guaranteed to be written back after this

    SelectObject(dc_.get(), previous_font);
    SelectObject(dc_.get(), previous_bitmap);

    const int red = GetRValue(text_color_);
    const int green = GetGValue(text_color_);
    const int blue = GetBValue(text_color_);
    const int taps = kSupersample * kSupersample;
    const BYTE* const source = static_cast<const BYTE*>(staging_pixels_);
    BYTE* pixel = static_cast<BYTE*>(color_pixels_);
    for (int y = 0; y < icon_height_; ++y) {
        for (int x = 0; x < icon_width_; ++x, pixel += 4) {
            // Box filter the supersampled coverage. Hinting can align stems to
            // the pixel grid but never a diagonal, so 7 comes out as a stack of
            // hard steps when rasterized straight at icon size; averaging a
            // larger raster gives that stroke a real gradient instead.
            int sum = 0;
            for (int sy = 0; sy < kSupersample; ++sy) {
                const BYTE* row =
                    source + (static_cast<size_t>(y * kSupersample + sy) * width_ + x * kSupersample) * 4;
                for (int sx = 0; sx < kSupersample; ++sx) {
                    sum += row[sx * 4]; // grayscale AA: all three channels agree
                }
            }
            const int coverage = coverage_curve_[(sum + taps / 2) / taps];
            // Premultiplied BGRA: icons built from a 32bpp DIB are composited the
            // AlphaBlend way, and straight alpha would light up the glyph edges.
            pixel[0] = static_cast<BYTE>((blue * coverage + 127) / 255);
            pixel[1] = static_cast<BYTE>((green * coverage + 127) / 255);
            pixel[2] = static_cast<BYTE>((red * coverage + 127) / 255);
            pixel[3] = static_cast<BYTE>(coverage);
        }
    }

    ICONINFO icon_info{};
    icon_info.fIcon = TRUE;
    icon_info.hbmMask = mask_.get();
    icon_info.hbmColor = color_.get();
    return unique_icon(CreateIconIndirect(&icon_info)); // copies both bitmaps
}

} // namespace bt
