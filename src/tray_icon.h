#pragma once

#include "win32.h"
#include "win32_raii.h"

#include <string_view>

namespace bt {

// Turns the battery text (L"87", L"FL") into a notification-area sized HICON.
// The fitted font, the measuring DC and the bitmaps are kept across renders
// because a render happens on every battery change and creating GDI objects
// there is pure waste.
class IconRenderer {
public:
    explicit IconRenderer(COLORREF text_color);

    // Caller owns the icon; empty on failure.
    [[nodiscard]] unique_icon render(std::wstring_view text, UINT dpi);

private:
    void ensure_resources(UINT dpi);

    COLORREF text_color_;
    BYTE coverage_curve_[256]; // see kCoverageGammaPercent
    unique_dc dc_;
    unique_font font_;
    UINT font_dpi_ = 0;
    // Sized off the DPI alone, so they are rebuilt only when it moves: the
    // glyphs are drawn into staging_, the box filter writes the icon into
    // color_, and mask_ stays zeroed for the whole life of the renderer.
    unique_bitmap staging_;
    void* staging_pixels_ = nullptr;
    unique_bitmap color_;
    void* color_pixels_ = nullptr;
    unique_bitmap mask_;
    int icon_width_ = 0; // what the tray gets
    int icon_height_ = 0;
    int width_ = 0; // what the glyphs are rasterized into, kSupersample times larger
    int height_ = 0;
    int baseline_ = 0;
};

} // namespace bt
