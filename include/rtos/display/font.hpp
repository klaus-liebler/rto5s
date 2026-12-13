// SPDX-License-Identifier: EUPL-1.2
//
// Bitmap fonts for small displays. The fonts are generated before the build (FirmwareBuilder.DisplayFonts,
// display_fonts.json -> font_<name>.hpp): text from a TTF/OTF font, symbols from icon libraries
// (pixelarticons SVGs, icon fonts) in the Unicode Private Use Area, kerning pairs, and the bitmaps already
// in the display's memory layout and turned for its mounting - at run time a glyph is copied, not converted.
//
//   #include "rtos/display/fonts/font_sans_16.hpp"
//   #include "rtos/display/fonts/display_symbols.hpp"     // G_CHECK, G_WIFI, ... as UTF-8 literals
//   constexpr const Font& f = rtos::display::fonts::sans_16::font;
//   f.text_width("21.5 " "\xc2\xb0" "C")                   // pixels, with kerning
//
// Coordinates: x to the right, y down. A glyph's box is placed relative to the pen on the baseline (y
// negative above it); advances and kerning are in 1/16 pixel, the pen rounds to whole pixels per glyph.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

namespace rtos::display {

/// Memory layout of the glyph bitmaps (and of the displays' frame memory they suit).
enum class BitmapFormat : std::uint8_t {
    Column8,  ///< 1 bpp, bands of 8 rows, one byte per column, bit 0 on top (SSD1306/SH1106 pages)
    Row1,     ///< 1 bpp, rows of whole bytes, MSB = leftmost pixel
    Row4,     ///< 4 bpp coverage, rows of whole bytes, high nibble = left pixel
};

/// How the display is mounted: the frame memory shows the picture turned clockwise by this angle.
enum class Rotation : std::uint8_t { R0, R90, R180, R270 };

[[nodiscard]] constexpr bool swaps_axes(Rotation r) noexcept { return r == Rotation::R90 || r == Rotation::R270; }

struct Glyph {
    std::uint32_t bitmap;   ///< offset in Font::bitmap
    std::uint16_t advance;  ///< 1/16 pixel
    std::uint8_t width;     ///< box in text direction
    std::uint8_t height;
    std::int8_t x;  ///< box relative to the pen on the baseline
    std::int8_t y;

    /// The bitmap's size as stored: turned by the font's rotation.
    [[nodiscard]] constexpr std::uint8_t stored_width(Rotation r) const noexcept { return swaps_axes(r) ? height : width; }
    [[nodiscard]] constexpr std::uint8_t stored_height(Rotation r) const noexcept { return swaps_axes(r) ? width : height; }
};

struct CodepointRange {
    char32_t first;
    std::uint16_t glyph;
    std::uint16_t count;
};

struct KerningPair {
    std::uint16_t left;  ///< glyph indices, sorted by (left, right)
    std::uint16_t right;
    std::int16_t value;  ///< 1/16 pixel
};

/// Decodes one UTF-8 sequence at the front of `s` and removes it; malformed bytes give U+FFFD (one byte
/// each), so that a broken string still advances.
[[nodiscard]] constexpr char32_t next_codepoint(std::string_view& s) noexcept {
    const auto b0 = static_cast<unsigned char>(s.front());
    std::size_t n = b0 < 0x80 ? 1 : (b0 & 0xE0) == 0xC0 ? 2 : (b0 & 0xF0) == 0xE0 ? 3 : (b0 & 0xF8) == 0xF0 ? 4 : 0;
    if (n == 0 || n > s.size()) {
        s.remove_prefix(1);
        return U'�';
    }
    char32_t cp = n == 1 ? b0 : b0 & (0x7F >> n);
    for (std::size_t i = 1; i < n; ++i) {
        const auto b = static_cast<unsigned char>(s[i]);
        if ((b & 0xC0) != 0x80) {
            s.remove_prefix(1);
            return U'�';
        }
        cp = (cp << 6) | (b & 0x3F);
    }
    constexpr char32_t smallest[] = {0, 0, 0x80, 0x800, 0x10000};
    s.remove_prefix(n);
    if (cp < smallest[n] || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) {
        return U'�';  // overlong, beyond Unicode, surrogate
    }
    return cp;
}

/// Pixel column of a pen position in 1/16 pixel (round half up); the generator's preview does the same.
[[nodiscard]] constexpr int pen_to_pixel(int pen16) noexcept { return (pen16 + 8) >> 4; }

struct Font {
    std::span<const std::uint8_t> bitmap;
    std::span<const Glyph> glyphs;  ///< glyph 0: the replacement for missing code points
    std::span<const CodepointRange> ranges;
    std::span<const KerningPair> kerning;
    std::uint8_t line_height;
    std::uint8_t ascent;  ///< from the top of a line to the baseline
    BitmapFormat format;
    Rotation rotation;

    /// Index of the glyph for `cp`; 0 (the replacement) if the font lacks it.
    [[nodiscard]] constexpr std::uint16_t glyph_index(char32_t cp) const noexcept {
        for (const CodepointRange& r : ranges) {  // a handful of ranges: linear is fastest
            if (cp >= r.first && cp - r.first < r.count) {
                return static_cast<std::uint16_t>(r.glyph + (cp - r.first));
            }
        }
        return 0;
    }

    /// Kerning between two glyphs in 1/16 pixel (binary search).
    [[nodiscard]] constexpr int kerning16(std::uint16_t left, std::uint16_t right) const noexcept {
        const auto it = std::ranges::lower_bound(kerning, std::pair{left, right}, {},
                                                 [](const KerningPair& k) { return std::pair{k.left, k.right}; });
        return it != kerning.end() && it->left == left && it->right == right ? it->value : 0;
    }

    [[nodiscard]] constexpr std::span<const std::uint8_t> glyph_bitmap(const Glyph& g) const noexcept {
        const std::size_t w = g.stored_width(rotation), h = g.stored_height(rotation);
        const std::size_t size = format == BitmapFormat::Column8 ? (h + 7) / 8 * w
                                 : format == BitmapFormat::Row1  ? (w + 7) / 8 * h
                                                                 : (w + 1) / 2 * h;
        return bitmap.subspan(g.bitmap, size);
    }

    /// Advance of `text` in 1/16 pixel, kerning included.
    [[nodiscard]] constexpr int text_width16(std::string_view text) const noexcept {
        int pen = 0;
        int prev = -1;
        while (!text.empty()) {
            const std::uint16_t gi = glyph_index(next_codepoint(text));
            if (prev >= 0) {
                pen += kerning16(static_cast<std::uint16_t>(prev), gi);
            }
            pen += glyphs[gi].advance;
            prev = gi;
        }
        return pen;
    }

    [[nodiscard]] constexpr int text_width(std::string_view text) const noexcept { return pen_to_pixel(text_width16(text)); }
};

/// Walks the glyphs of a text as they are drawn: f(glyph, x of the box, y of the box relative to the
/// baseline). Returns the pen position after the text in 1/16 pixel.
template <class F>
constexpr int for_each_glyph(const Font& font, std::string_view text, F&& f) {
    int pen = 0;
    int prev = -1;
    while (!text.empty()) {
        const std::uint16_t gi = font.glyph_index(next_codepoint(text));
        if (prev >= 0) {
            pen += font.kerning16(static_cast<std::uint16_t>(prev), gi);
        }
        const Glyph& g = font.glyphs[gi];
        if (g.width != 0) {
            f(g, pen_to_pixel(pen) + g.x, static_cast<int>(g.y));
        }
        pen += g.advance;
        prev = gi;
    }
    return pen;
}

}  // namespace rtos::display
