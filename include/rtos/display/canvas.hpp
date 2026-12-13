// SPDX-License-Identifier: EUPL-1.2
//
// Drawing on a monochrome display: a frame buffer in the controller's page layout (SSD1306/SH1106:
// bands of 8 rows, one byte per column, bit 0 on top) and a Canvas that draws in the reader's
// coordinates whatever way the display is mounted.
//
//   MonoFramebuffer<128, 64> fb;                    // physical size, as the controller sees it
//   Canvas<MonoFramebuffer<128, 64>, Rotation::R90> c{fb};   // mounted turned: 64 x 128 for the reader
//   c.clear();
//   c.text(fonts::sans_16::font, 0, 0, "21.5 " G_THERMOMETER);
//   c.fill_rect(0, 16, c.width(), 16, Ink::Invert);           // highlight a line
//   driver.flush(fb);                               // sends the changed pages only
//
// The fonts' bitmaps are stored turned like the display (FirmwareBuilder.DisplayFonts, "rotation"), so a
// glyph is copied as a rectangle in physical coordinates; the Canvas checks that font and mounting agree.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "rtos/display/font.hpp"

namespace rtos::display {

enum class Ink : std::uint8_t { Off, On, Invert };

struct Rect {
    int x = 0;
    int y = 0;
    int w = 0;
    int h = 0;

    [[nodiscard]] constexpr bool empty() const noexcept { return w <= 0 || h <= 0; }
    [[nodiscard]] constexpr Rect intersect(const Rect& o) const noexcept {
        const int x0 = std::max(x, o.x), y0 = std::max(y, o.y);
        const int x1 = std::min(x + w, o.x + o.w), y1 = std::min(y + h, o.y + o.h);
        return {x0, y0, std::max(0, x1 - x0), std::max(0, y1 - y0)};
    }
    constexpr bool operator==(const Rect&) const = default;
};

/// 1 bpp frame buffer in page layout, with the changed columns of every page for partial updates.
template <int Width, int Height>
class MonoFramebuffer {
    static_assert(Width > 0 && Width <= 256 && Height > 0 && Height % 8 == 0 && Height <= 256);

public:
    static constexpr int width = Width;
    static constexpr int height = Height;
    static constexpr int pages = Height / 8;

    struct Dirty {
        std::uint8_t first = 0xFF;  ///< first changed column, 0xFF: page unchanged
        std::uint8_t last = 0;
        [[nodiscard]] constexpr bool any() const noexcept { return first != 0xFF; }
    };

    constexpr void set(int x, int y, Ink ink) noexcept {
        std::uint8_t& b = data_[static_cast<std::size_t>(y / 8 * Width + x)];
        const auto bit = static_cast<std::uint8_t>(1u << (y % 8));
        const std::uint8_t old = b;
        b = ink == Ink::On ? b | bit : ink == Ink::Off ? b & ~bit : b ^ bit;
        if (b != old) {
            touch(y / 8, x, x);
        }
    }

    [[nodiscard]] constexpr bool get(int x, int y) const noexcept {
        return (data_[static_cast<std::size_t>(y / 8 * Width + x)] >> (y % 8)) & 1;
    }

    /// Fills a physical rectangle (already clipped); whole bytes where the rows allow.
    constexpr void fill(Rect r, Ink ink) noexcept {
        for (int y = r.y; y < r.y + r.h;) {
            const int page = y / 8, y0 = y % 8, y1 = std::min(8, y0 + (r.y + r.h - y));
            const auto mask = static_cast<std::uint8_t>(((1u << y1) - 1) & ~((1u << y0) - 1));
            std::uint8_t* row = &data_[static_cast<std::size_t>(page * Width)];
            int first = -1, last = -1;
            for (int x = r.x; x < r.x + r.w; ++x) {
                const std::uint8_t old = row[x];
                row[x] = ink == Ink::On ? old | mask : ink == Ink::Off ? old & ~mask : old ^ mask;
                if (row[x] != old) {
                    first = first < 0 ? x : first;
                    last = x;
                }
            }
            if (first >= 0) {
                touch(page, first, last);  // only what changed: redrawing the same picture sends nothing
            }
            y += y1 - y0;
        }
    }

    [[nodiscard]] constexpr std::span<const std::uint8_t, Width> page(int p) const noexcept {
        return std::span<const std::uint8_t, Width>{&data_[static_cast<std::size_t>(p * Width)], Width};
    }
    [[nodiscard]] constexpr const std::array<Dirty, pages>& dirty() const noexcept { return dirty_; }
    constexpr void mark_clean() noexcept { dirty_.fill({}); }
    constexpr void mark_all_dirty() noexcept { dirty_.fill({0, static_cast<std::uint8_t>(Width - 1)}); }

private:
    constexpr void touch(int page, int x0, int x1) noexcept {
        Dirty& d = dirty_[static_cast<std::size_t>(page)];
        d.first = static_cast<std::uint8_t>(std::min<int>(d.first, x0));
        d.last = static_cast<std::uint8_t>(std::max<int>(d.last, x1));
    }

    std::array<std::uint8_t, static_cast<std::size_t>(Width * Height / 8)> data_{};
    std::array<Dirty, pages> dirty_{};
};

template <class F>
concept MonoTarget = requires(F& f, const F& cf, int x, int y, Ink ink, Rect r) {
    { F::width } -> std::convertible_to<int>;
    { F::height } -> std::convertible_to<int>;
    f.set(x, y, ink);
    f.fill(r, ink);
    { cf.get(x, y) } -> std::convertible_to<bool>;
};

/// Logical rectangle (reader's view) -> physical one (frame memory), mounting turned clockwise by R.
template <Rotation R, int LogicalWidth, int LogicalHeight>
[[nodiscard]] constexpr Rect to_physical(Rect r) noexcept {
    switch (R) {
    case Rotation::R0: return r;
    case Rotation::R90: return {LogicalHeight - (r.y + r.h), r.x, r.h, r.w};
    case Rotation::R180: return {LogicalWidth - (r.x + r.w), LogicalHeight - (r.y + r.h), r.w, r.h};
    case Rotation::R270: return {r.y, LogicalWidth - (r.x + r.w), r.h, r.w};
    }
    return r;
}

template <MonoTarget Target, Rotation R = Rotation::R0>
class Canvas {
public:
    static constexpr int logical_width = swaps_axes(R) ? Target::height : Target::width;
    static constexpr int logical_height = swaps_axes(R) ? Target::width : Target::height;

    constexpr explicit Canvas(Target& target) noexcept : target_(target) {}

    [[nodiscard]] static constexpr int width() noexcept { return logical_width; }
    [[nodiscard]] static constexpr int height() noexcept { return logical_height; }
    [[nodiscard]] static constexpr Rect bounds() noexcept { return {0, 0, logical_width, logical_height}; }

    /// Drawing outside this rectangle (logical) is dropped; default: the whole display.
    /// The frame buffer drawn on (a colour one has a pen: color.hpp).
    [[nodiscard]] constexpr Target& target() noexcept { return target_; }

    constexpr void clip(Rect r) noexcept { clip_ = r.intersect(bounds()); }
    constexpr void unclip() noexcept { clip_ = bounds(); }
    [[nodiscard]] constexpr Rect clip_rect() const noexcept { return clip_; }

    constexpr void clear(Ink ink = Ink::Off) noexcept { target_.fill(to_physical<R, logical_width, logical_height>(bounds()), ink); }

    constexpr void fill_rect(int x, int y, int w, int h, Ink ink = Ink::On) noexcept {
        const Rect r = Rect{x, y, w, h}.intersect(clip_);
        if (!r.empty()) {
            target_.fill(to_physical<R, logical_width, logical_height>(r), ink);
        }
    }

    constexpr void pixel(int x, int y, Ink ink = Ink::On) noexcept { fill_rect(x, y, 1, 1, ink); }

    /// Outline of a rectangle, `t` pixels wide.
    constexpr void frame_rect(int x, int y, int w, int h, Ink ink = Ink::On, int t = 1) noexcept {
        fill_rect(x, y, w, t, ink);
        fill_rect(x, y + h - t, w, t, ink);
        fill_rect(x, y + t, t, h - 2 * t, ink);
        fill_rect(x + w - t, y + t, t, h - 2 * t, ink);
    }

    /// Draws `text` with the top of its line at `top`; returns the advance in pixels. Only the glyphs'
    /// set pixels are drawn (Ink::Off: dark text on a lit background, Ink::Invert: XOR).
    constexpr int text(const Font& font, int x, int top, std::string_view s, Ink ink = Ink::On) noexcept {
        contract_assert(font.rotation == R);  // the bitmaps must be turned like the display
        const int baseline = top + font.ascent;
        const int pen16 = for_each_glyph(font, s, [&](const Glyph& g, int gx, int gy) {
            glyph(font, g, Rect{x + gx, baseline + gy, g.width, g.height}, ink);
        });
        return pen_to_pixel(pen16);
    }

    enum class Align : std::uint8_t { Left, Center, Right };

    /// Text in a box: aligned horizontally, the line centred vertically, clipped to the box.
    constexpr void text_in(const Font& font, Rect box, std::string_view s, Align align = Align::Left, Ink ink = Ink::On) noexcept {
        const Rect saved = clip_;
        clip_ = box.intersect(saved);
        const int w = font.text_width(s);
        const int x = align == Align::Left ? box.x : align == Align::Center ? box.x + (box.w - w) / 2 : box.x + box.w - w;
        text(font, x, box.y + (box.h - font.line_height) / 2, s, ink);
        clip_ = saved;
    }

private:
    constexpr void glyph(const Font& font, const Glyph& g, Rect box, Ink ink) noexcept {
        const Rect visible = box.intersect(clip_);
        if (visible.empty()) {
            return;
        }
        const Rect pbox = to_physical<R, logical_width, logical_height>(box);
        const Rect pclip = to_physical<R, logical_width, logical_height>(visible);
        const std::span<const std::uint8_t> bits = font.glyph_bitmap(g);
        const int sw = pbox.w;
        // 4 bpp coverage on a target that mixes colours (color.hpp): smooth edges
        if constexpr (requires(Target& t) { t.blend(0, 0, 0, Ink::On); }) {
            if (font.format == BitmapFormat::Row4 && ink != Ink::Invert) {
                for (int sy = pclip.y - pbox.y; sy < pclip.y - pbox.y + pclip.h; ++sy) {
                    for (int sx = pclip.x - pbox.x; sx < pclip.x - pbox.x + pclip.w; ++sx) {
                        const int a = (bits[static_cast<std::size_t>(sy * ((sw + 1) / 2) + sx / 2)] >> (sx % 2 == 0 ? 4 : 0)) & 0xF;
                        target_.blend(pbox.x + sx, pbox.y + sy, a, ink);
                    }
                }
                return;
            }
        }
        for (int sy = pclip.y - pbox.y; sy < pclip.y - pbox.y + pclip.h; ++sy) {
            for (int sx = pclip.x - pbox.x; sx < pclip.x - pbox.x + pclip.w; ++sx) {
                if (stored_pixel(font.format, bits, sw, sx, sy)) {
                    target_.set(pbox.x + sx, pbox.y + sy, ink);
                }
            }
        }
    }

    [[nodiscard]] static constexpr bool stored_pixel(BitmapFormat f, std::span<const std::uint8_t> bits, int w, int x, int y) noexcept {
        switch (f) {
        case BitmapFormat::Column8: return (bits[static_cast<std::size_t>(y / 8 * w + x)] >> (y % 8)) & 1;
        case BitmapFormat::Row1: return bits[static_cast<std::size_t>(y * ((w + 7) / 8) + x / 8)] & (0x80 >> (x % 8));
        case BitmapFormat::Row4: return ((bits[static_cast<std::size_t>(y * ((w + 1) / 2) + x / 2)] >> (x % 2 == 0 ? 4 : 0)) & 0xF) >= 8;
        }
        return false;
    }

    Target& target_;
    Rect clip_ = bounds();
};

}  // namespace rtos::display
