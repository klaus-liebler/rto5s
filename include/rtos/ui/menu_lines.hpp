// SPDX-License-Identifier: EUPL-1.2
//
// The menu's line backend for a colour TFT with hardware scrolling (ST7789): the menu says which line
// changed (Menu::render, MenuLineWriter), the backend renders just that line and sends it into its
// place in the frame memory. The title line is the fixed top area (VSCRDEF TFA); the list lines lie
// in a ring of whole lines below it, list line i in ring slot i mod ring_lines. A line that comes into
// view is written into its slot outside the picture first, then the picture glides (VSCSAD) in six
// steps.
//
//   using Lines = TftMenuLines<Lcd, 240, 240, 10>;      // Lcd: write_rows, wait, define_scroll, scroll_to
//   Lines lines{strip_a, strip_b, font, sleep_ms};      // the two strips of the BandRenderer
//   lines.init();                                       // VSCRDEF, VSCSAD
//   menu.render(lines);
//
// A line is rendered row band by row band (Band rows, a strip each) straight from the glyph bitmaps,
// with 16 colours computed per line from the text and background colour for the 4 bpp coverage (as
// the ESP-IDF original did): no frame buffer, no blending per pixel. While the DMA sends one strip the
// next one is rendered.
#pragma once

#include <algorithm>
#include <array>
#include <contracts>
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "rtos/display/canvas.hpp"
#include "rtos/display/color.hpp"
#include "rtos/display/draw_list.hpp"
#include "rtos/display/font.hpp"
#include "rtos/ui/menu.hpp"

namespace rtos::ui {

/// `color` over `under` in 16 steps of coverage (as Rgb565Framebuffer::blend mixes).
[[nodiscard]] constexpr std::array<std::uint16_t, 16> coverage_colors(std::uint16_t under, std::uint16_t color) noexcept {
    std::array<std::uint16_t, 16> t{};
    for (int a = 0; a < 16; ++a) {
        const auto mix = [&](int shift, int mask) {
            const int f = (color >> shift) & mask, b = (under >> shift) & mask;
            return ((b * (15 - a) + f * a + 7) / 15) << shift;
        };
        t[static_cast<std::size_t>(a)] =
            a == 15 ? color : static_cast<std::uint16_t>(mix(11, 31) | mix(5, 63) | mix(0, 31));
    }
    return t;
}

template <class Panel, int Width, int Height, int Band, int MemoryRows = 320>
class TftMenuLines {
public:
    using Strip = display::Rgb565Strip<Width, Height, Band>;

    TftMenuLines(Strip& a, Strip& b, const display::Font& font, void (*sleep_ms)(std::uint32_t)) noexcept
        : strips_{&a, &b}, font_(font), sleep_ms_(sleep_ms) {
        contract_assert(font.line_height % Band == 0 && font.line_height <= Height);
    }

    [[nodiscard]] int line_height() const noexcept { return font_.line_height; }
    /// Lines on the screen, the title included.
    [[nodiscard]] int rows() const noexcept { return Height / line_height(); }
    /// Slots of the ring: whole lines of the frame memory below the title.
    [[nodiscard]] int ring_lines() const noexcept { return (MemoryRows - line_height()) / line_height(); }
    /// The scrolling area in rows (VSA), the rest of the memory below it stays (BFA).
    [[nodiscard]] int ring_rows() const noexcept { return ring_lines() * line_height(); }

    /// VSCRDEF: the title fixed, the ring of whole lines, the rest of the memory fixed at the bottom
    /// (not shown); VSCSAD at the first slot.
    bool init() noexcept {
        shown_ = 0;
        return Panel::define_scroll(static_cast<std::uint16_t>(line_height()),
                                    static_cast<std::uint16_t>(MemoryRows - line_height() - ring_rows())) &&
               Panel::scroll_to(static_cast<std::uint16_t>(line_height()));
    }

    bool title(const MenuLineText& t) noexcept { return write(0, t); }
    bool line(std::size_t i, const MenuLineText& t) noexcept {
        return write(line_height() + static_cast<int>(i % static_cast<std::size_t>(ring_lines())) * line_height(), t);
    }
    /// List line `top` first: a step of one line glides, anything else jumps.
    bool show(std::size_t top, bool glide) noexcept {
        const int lh = line_height(), ring = ring_rows();
        const int target = static_cast<int>(top % static_cast<std::size_t>(ring_lines())) * lh;
        int d = target - shown_;
        d = d > ring / 2 ? d - ring : d < -ring / 2 ? d + ring : d;  // the short way round
        const int steps = glide && (d == lh || d == -lh) ? 6 : 1;
        bool ok = true;
        for (int k = 1; k <= steps && d != 0; ++k) {
            const int at = ((shown_ + d * k / steps) % ring + ring) % ring;
            ok = Panel::scroll_to(static_cast<std::uint16_t>(lh + at)) && ok;
            if (k < steps && sleep_ms_ != nullptr) {
                sleep_ms_(12);
            }
        }
        shown_ = target;
        return ok;
    }
    /// The picture as other screens draw it (Scroll{lh, ring_rows(), 0} of a BandRenderer).
    bool home() noexcept { return show(0, false); }

private:
    /// Renders the line and sends it to memory rows `row` .. `row + line_height - 1`.
    bool write(int row, const MenuLineText& t) noexcept {
        using display::rgb565;
        const std::uint16_t bg = rgb565(t.background);
        const auto text = coverage_colors(bg, rgb565(t.text));
        const auto value = coverage_colors(bg, rgb565(t.value));
        constexpr int pad = 2;
        const int vw = font_.text_width(t.right);
        const int lw = font_.text_width(t.left);
        // as Menu::draw places them (Canvas::text_in boxes)
        const int left_x = t.center ? (Width - lw) / 2 : pad;
        const int left_x0 = t.center ? 0 : pad;
        const int left_end = t.center ? Width : t.right.empty() ? Width - pad : Width - 2 * pad - vw;
        for (int y = 0; y < line_height(); y += Band) {
            Strip& s = *strips_[next_];  // the other one may still be going out
            s.place(y);
            s.paper = bg;
            s.fill(s.area(), display::Ink::Off);
            glyphs(s, t.left, left_x, left_x0, left_end, text);
            if (!t.center && !t.right.empty()) {
                glyphs(s, t.right, Width - pad - vw, Width - pad - vw, Width - pad, value);
            }
            if (!Panel::write_rows(row + y, Band, s.bytes())) {
                (void)Panel::wait();
                return false;
            }
            next_ ^= 1u;
        }
        return true;
    }

    /// The glyphs of `s` from x on, columns x0 .. x1 - 1 only, in the strip's rows of the line.
    void glyphs(Strip& strip, std::string_view s, int x, int x0, int x1, const std::array<std::uint16_t, 16>& colors) noexcept {
        if (font_.format != display::BitmapFormat::Row4) {  // 1 bpp fonts: through the canvas
            display::Canvas<Strip> c{strip};
            c.clip({x0, strip.top(), x1 - x0, Band});
            strip.pen = colors[15];
            c.text(font_, x, (line_height() - font_.line_height) / 2, s);
            return;
        }
        const int baseline = font_.ascent;
        const int top = strip.top(), bottom = top + Band;
        display::for_each_glyph(font_, s, [&](const display::Glyph& g, int gx, int gy) {
            const int bx = x + gx, by = baseline + gy;
            const int y0 = std::max(by, top), y1 = std::min(by + static_cast<int>(g.height), bottom);
            if (y0 >= y1 || bx >= x1 || bx + static_cast<int>(g.width) <= x0) {
                return;
            }
            const auto bits = font_.glyph_bitmap(g);
            const int stride = (g.width + 1) / 2;
            const int c0 = std::max(0, x0 - bx), c1 = std::min(static_cast<int>(g.width), x1 - bx);
            for (int y = y0; y < y1; ++y) {
                const std::uint8_t* row = bits.data() + (y - by) * stride;
                for (int c = c0; c < c1; ++c) {
                    const int a = (row[c / 2] >> (c % 2 == 0 ? 4 : 0)) & 0xF;
                    if (a != 0) {
                        strip.put(bx + c, y, colors[static_cast<std::size_t>(a)]);
                    }
                }
            }
        });
    }

    std::array<Strip*, 2> strips_;
    const display::Font& font_;
    void (*sleep_ms_)(std::uint32_t);
    unsigned next_ = 0;
    int shown_ = 0;  ///< the ring offset the panel shows (rows)
};

}  // namespace rtos::ui
