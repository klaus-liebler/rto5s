// SPDX-License-Identifier: EUPL-1.2
//
// A colour TFT without a frame buffer: the screen is a list of elements (rectangles, text, polygons,
// lines), rendered band by band into two small strips while the DMA sends the other one.
//
//   DrawList<240, 240> list;                        // the Canvas interface: menu, dashboard, render3d
//   list.target().paper = rgb565(0x0A1628);
//   menu.draw(list, font);                          // clear() starts a new list
//   RTOS_DMA_BUFFER static BandRenderer<240, 240, 10>::Strip a, b;   // 2 x 4.8 KB
//   static BandRenderer<240, 240, 10> bands{a, b};
//   bands.present<Lcd>(list);                       // renders and sends the bands that changed
//
// Which bands changed is decided without rendering: every band has a hash of the elements that touch
// it (their coordinates relative to the band, clipped to it). Only a band whose hash differs from the
// one last sent to the same frame memory rows is rendered and sent. With hardware scrolling (`Scroll`,
// as VSCRDEF/VSCSAD on the ST7789) the rows below a fixed top area lie in a ring of memory rows: a
// list moved by one line finds its other lines already in the frame memory, and only the new line is
// sent.
//
// The panel (`Panel`, e.g. devices::St7789) takes `write_rows(memory_row, rows, bytes)`, which may
// return while the bytes are still going out (DMA), and `wait()`.
#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <contracts>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "rtos/display/canvas.hpp"
#include "rtos/display/color.hpp"
#include "rtos/display/font.hpp"
#include "rtos/display/render3d.hpp"

namespace rtos::display {

/// Rows `top()` .. `top() + Rows - 1` of a Width x Height RGB565 canvas, stored big-endian as they
/// are sent. Drawing outside these rows is dropped. A target of the Canvas (color.hpp's pen/paper).
template <int Width, int Height, int Rows>
class Rgb565Strip {
    static_assert(Width > 0 && Rows > 0 && Rows <= Height);

public:
    static constexpr int width = Width;
    static constexpr int height = Height;  ///< of the canvas
    static constexpr int rows = Rows;

    std::uint16_t pen = 0;
    std::uint16_t paper = 0;

    constexpr void place(int top) noexcept { top_ = top; }
    [[nodiscard]] constexpr int top() const noexcept { return top_; }
    [[nodiscard]] constexpr Rect area() const noexcept { return {0, top_, Width, Rows}; }

    constexpr void set(int x, int y, Ink ink) noexcept {
        if (!inside(x, y)) {
            return;
        }
        std::uint16_t& p = at(x, y);
        p = ink == Ink::On ? wire(pen) : ink == Ink::Off ? wire(paper) : static_cast<std::uint16_t>(~p);
    }
    /// One pixel in a colour (RGB565), no pens.
    constexpr void put(int x, int y, std::uint16_t color) noexcept {
        if (inside(x, y)) {
            at(x, y) = wire(color);
        }
    }
    /// The pen (Ink::On) or the paper (Ink::Off) over the pixel with coverage `a` (0 .. 15).
    constexpr void blend(int x, int y, int a, Ink ink = Ink::On) noexcept {
        if (a <= 0 || !inside(x, y)) {
            return;
        }
        const std::uint16_t color = ink == Ink::Off ? paper : pen;
        std::uint16_t& p = at(x, y);
        if (a >= 15) {
            p = wire(color);
            return;
        }
        const std::uint16_t under = wire(p);
        const auto mix = [&](int shift, int mask) {
            const int f = (color >> shift) & mask, b = (under >> shift) & mask;
            return ((b * (15 - a) + f * a + 7) / 15) << shift;
        };
        p = wire(static_cast<std::uint16_t>(mix(11, 31) | mix(5, 63) | mix(0, 31)));
    }
    constexpr void fill(Rect r, Ink ink) noexcept {
        r = r.intersect(area());
        if (r.empty()) {
            return;
        }
        if (ink == Ink::Invert) {
            for (int y = r.y; y < r.y + r.h; ++y) {
                for (int x = r.x; x < r.x + r.w; ++x) {
                    set(x, y, ink);
                }
            }
            return;
        }
        const std::uint16_t v = wire(ink == Ink::On ? pen : paper);
        for (int y = r.y; y < r.y + r.h; ++y) {
            std::fill_n(&at(r.x, y), r.w, v);
        }
    }
    [[nodiscard]] constexpr bool get(int x, int y) const noexcept {
        return inside(x, y) && data_[index(x, y)] == wire(pen);
    }
    /// The pixel's colour (RGB565), 0 outside the strip.
    [[nodiscard]] constexpr std::uint16_t color(int x, int y) const noexcept {
        return inside(x, y) ? wire(data_[index(x, y)]) : 0;
    }
    /// The strip as it goes over the wire: Rows rows of Width pixels, high byte first.
    [[nodiscard]] std::span<const std::byte> bytes() const noexcept { return std::as_bytes(std::span{data_}); }

private:
    [[nodiscard]] static constexpr std::uint16_t wire(std::uint16_t v) noexcept {
        return static_cast<std::uint16_t>((v >> 8) | (v << 8));
    }
    [[nodiscard]] constexpr bool inside(int x, int y) const noexcept {
        return x >= 0 && x < Width && y >= top_ && y < top_ + Rows;
    }
    [[nodiscard]] constexpr std::size_t index(int x, int y) const noexcept {
        return static_cast<std::size_t>((y - top_) * Width + x);
    }
    constexpr std::uint16_t& at(int x, int y) noexcept { return data_[index(x, y)]; }

    std::array<std::uint16_t, static_cast<std::size_t>(Width * Rows)> data_{};
    int top_ = 0;
};

/// The screen as a list of elements, with the drawing interface of Canvas (R0): the UI and render3d
/// draw on it unchanged. clear() starts a new list. Pens: `target().pen` / `target().paper`, as on a
/// colour frame buffer. Elements that do not fit (Capacity, TextBytes) are dropped: `overflowed()`.
template <int Width, int Height, std::size_t Capacity = 512, std::size_t TextBytes = 1024>
class DrawList {
    static_assert(Width > 0 && Width < 0x8000 && Height > 0 && Height < 0x8000);

public:
    enum class Align : std::uint8_t { Left, Center, Right };

    /// What render3d and ui::pen() see as the target: the pens. (It has the target interface for the
    /// concepts only: everything is drawn through the list.)
    struct Pens {
        static constexpr int width = Width;
        static constexpr int height = Height;
        std::uint16_t pen = 0;    ///< colour of Ink::On (set it: black on black at first)
        std::uint16_t paper = 0;  ///< colour of Ink::Off
        constexpr void set(int, int, Ink) noexcept { contract_assert(false); }
        constexpr void fill(Rect, Ink) noexcept { contract_assert(false); }
        [[nodiscard]] constexpr bool get(int, int) const noexcept { return false; }
    };

    // All members start at zero: a static list lies in .bss.
    constexpr DrawList() noexcept = default;
    DrawList(const DrawList&) = delete;
    DrawList& operator=(const DrawList&) = delete;

    [[nodiscard]] static constexpr int width() noexcept { return Width; }
    [[nodiscard]] static constexpr int height() noexcept { return Height; }
    [[nodiscard]] static constexpr Rect bounds() noexcept { return {0, 0, Width, Height}; }

    [[nodiscard]] constexpr Pens& target() noexcept { return pens_; }

    constexpr void clip(Rect r) noexcept { clip_ = r.intersect(bounds()), clipped_ = true; }
    constexpr void unclip() noexcept { clipped_ = false; }
    [[nodiscard]] constexpr Rect clip_rect() const noexcept { return clipped_ ? clip_ : bounds(); }

    /// Starts a new list: the whole screen in the paper (Ink::Off) or the pen colour.
    constexpr void clear(Ink ink = Ink::Off) noexcept {
        count_ = 0;
        text_used_ = 0;
        overflowed_ = false;
        clipped_ = false;
        background_ = ink == Ink::On ? pens_.pen : pens_.paper;
    }

    constexpr void fill_rect(int x, int y, int w, int h, Ink ink = Ink::On) noexcept {
        (void)add(Op::Fill, ink, Rect{x, y, w, h}.intersect(clip_rect()));
    }
    constexpr void pixel(int x, int y, Ink ink = Ink::On) noexcept { fill_rect(x, y, 1, 1, ink); }
    constexpr void frame_rect(int x, int y, int w, int h, Ink ink = Ink::On, int t = 1) noexcept {
        fill_rect(x, y, w, t, ink);
        fill_rect(x, y + h - t, w, t, ink);
        fill_rect(x, y + t, t, h - 2 * t, ink);
        fill_rect(x + w - t, y + t, t, h - 2 * t, ink);
    }

    /// Text with the top of its line at `top`; returns the advance in pixels.
    constexpr int text(const Font& font, int x, int top, std::string_view s, Ink ink = Ink::On) noexcept {
        record_text(font, x, top, s, ink, clip_rect());
        return font.text_width(s);
    }
    /// Text in a box: aligned horizontally, the line centred vertically, clipped to the box.
    constexpr void text_in(const Font& font, Rect box, std::string_view s, Align align = Align::Left,
                           Ink ink = Ink::On) noexcept {
        const int w = font.text_width(s);
        const int x = align == Align::Left ? box.x : align == Align::Center ? box.x + (box.w - w) / 2 : box.x + box.w - w;
        record_text(font, x, box.y + (box.h - font.line_height) / 2, s, ink, box.intersect(clip_rect()));
    }

    /// A convex polygon (render3d's fill_convex): up to 4 corners, dithered brightness `level`.
    template <std::size_t N>
    constexpr void convex(const std::array<float, N>& xs, const std::array<float, N>& ys, std::size_t n,
                          int level) noexcept {
        contract_assert(n >= 3 && n <= N && n <= 4);
        float l = xs[0], r = xs[0], t = ys[0], b = ys[0];
        for (std::size_t i = 1; i < n; ++i) {
            l = std::min(l, xs[i]), r = std::max(r, xs[i]), t = std::min(t, ys[i]), b = std::max(b, ys[i]);
        }
        const int x0 = static_cast<int>(l) - 1, y0 = static_cast<int>(t) - 1;
        Element* e = add(Op::Convex, Ink::On,
                         Rect{x0, y0, static_cast<int>(r) + 2 - x0, static_cast<int>(b) + 2 - y0}.intersect(clip_rect()));
        if (e != nullptr) {
            e->n = static_cast<std::uint8_t>(n);
            e->level = static_cast<std::uint8_t>(level);
            for (std::size_t i = 0; i < 4; ++i) {
                e->u.poly.x[i] = xs[std::min(i, n - 1)];
                e->u.poly.y[i] = ys[std::min(i, n - 1)];
            }
        }
    }
    /// A one pixel wide line (render3d's line).
    constexpr void line(int x0, int y0, int x1, int y1, Ink ink = Ink::On) noexcept {
        const Rect box{std::min(x0, x1), std::min(y0, y1), std::max(x0, x1) - std::min(x0, x1) + 1,
                       std::max(y0, y1) - std::min(y0, y1) + 1};
        if (Element* e = add(Op::Line, ink, box.intersect(clip_rect()))) {
            e->u.line = {static_cast<std::int16_t>(x0), static_cast<std::int16_t>(y0), static_cast<std::int16_t>(x1),
                         static_cast<std::int16_t>(y1)};
        }
    }

    [[nodiscard]] constexpr std::size_t size() const noexcept { return count_; }
    [[nodiscard]] constexpr bool overflowed() const noexcept { return overflowed_; }
    [[nodiscard]] constexpr std::uint16_t background() const noexcept { return background_; }

    /// A hash of what the elements draw in rows `top` .. `top + rows - 1`, independent of where the
    /// band lies: the same picture in a band at another place has the same hash.
    [[nodiscard]] constexpr std::uint32_t band_hash(int top, int rows) const noexcept {
        const Rect band{0, top, Width, rows};
        Hash h;
        h.add(background_);
        for (std::size_t i = 0; i < count_; ++i) {
            const Element& e = elements_[i];
            const Rect box = e.box.rect().intersect(band);
            if (box.empty()) {
                continue;
            }
            h.add(static_cast<std::uint32_t>(e.op) | static_cast<std::uint32_t>(e.ink) << 8 |
                  static_cast<std::uint32_t>(e.n) << 16 | static_cast<std::uint32_t>(e.level) << 24);
            h.add(static_cast<std::uint32_t>(e.pen) << 16 | e.paper);
            switch (e.op) {
            case Op::Fill: h.add_rect(box, top); break;
            case Op::Text: {
                const auto& t = e.u.text;
                h.add(static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(t.font)));
                h.add(static_cast<std::uint32_t>(t.x) << 16 | static_cast<std::uint16_t>(t.top - top));
                h.add_rect(t.clip.rect().intersect(band), top);
                for (const char c : text_of(e)) {
                    h.add(static_cast<std::uint8_t>(c));
                }
                break;
            }
            case Op::Convex:
                h.add(static_cast<std::uint32_t>(top & 3));  // the dither pattern
                for (std::size_t k = 0; k < 4; ++k) {
                    h.add(std::bit_cast<std::uint32_t>(e.u.poly.x[k]));
                    h.add(std::bit_cast<std::uint32_t>(e.u.poly.y[k] - static_cast<float>(top)));
                }
                break;
            case Op::Line:
                h.add(static_cast<std::uint32_t>(e.u.line.x0) << 16 | static_cast<std::uint16_t>(e.u.line.y0 - top));
                h.add(static_cast<std::uint32_t>(e.u.line.x1) << 16 | static_cast<std::uint16_t>(e.u.line.y1 - top));
                break;
            }
        }
        return h.value;
    }

    /// Renders the elements into the strip at the rows it was placed at.
    template <int Rows>
    constexpr void play(Rgb565Strip<Width, Height, Rows>& s) const noexcept {
        const Rect band = s.area();
        s.paper = background_;
        s.fill(band, Ink::Off);
        Canvas<Rgb565Strip<Width, Height, Rows>> c{s};
        for (std::size_t i = 0; i < count_; ++i) {
            const Element& e = elements_[i];
            const Rect box = e.box.rect().intersect(band);
            if (box.empty()) {
                continue;
            }
            s.pen = e.pen;
            s.paper = e.paper;
            switch (e.op) {
            case Op::Fill: s.fill(box, e.ink); break;
            case Op::Text:
                c.clip(e.u.text.clip.rect().intersect(band));
                c.text(*e.u.text.font, e.u.text.x, e.u.text.top, text_of(e), e.ink);
                break;
            case Op::Convex: {
                c.clip(band);
                fill_convex(c, e.u.poly.x, e.u.poly.y, e.n, e.level, band.y, band.y + band.h - 1);
                break;
            }
            case Op::Line:
                c.clip(band);
                display::line(c, e.u.line.x0, e.u.line.y0, e.u.line.x1, e.u.line.y1, e.ink);
                break;
            }
        }
    }

private:
    enum class Op : std::uint8_t { Fill, Text, Convex, Line };

    struct Rect16 {
        std::int16_t x, y, w, h;
        Rect16() noexcept = default;
        constexpr Rect16(Rect r) noexcept
            : x(static_cast<std::int16_t>(r.x)), y(static_cast<std::int16_t>(r.y)), w(static_cast<std::int16_t>(r.w)),
              h(static_cast<std::int16_t>(r.h)) {}
        [[nodiscard]] constexpr Rect rect() const noexcept { return {x, y, w, h}; }
    };
    struct TextElement {
        const Font* font;
        std::int16_t x, top;
        std::uint16_t offset, length;
        Rect16 clip;
    };
    struct PolyElement {
        std::array<float, 4> x, y;
    };
    struct LineElement {
        std::int16_t x0, y0, x1, y1;
    };
    struct Element {
        Op op;
        Ink ink;
        std::uint8_t n;
        std::uint8_t level;
        std::uint16_t pen, paper;
        Rect16 box;  ///< the pixels it may change, clipped to the screen
        union U {
            TextElement text;
            PolyElement poly;
            LineElement line;
        } u;
    };

    struct Hash {  // FNV-1a over 32-bit words
        std::uint32_t value = 2166136261u;
        constexpr void add(std::uint32_t v) noexcept {
            for (int i = 0; i < 4; ++i) {
                value = (value ^ ((v >> (8 * i)) & 0xFF)) * 16777619u;
            }
        }
        constexpr void add_rect(Rect r, int top) noexcept {
            add(static_cast<std::uint32_t>(r.x) << 16 | static_cast<std::uint16_t>(r.y - top));
            add(static_cast<std::uint32_t>(r.w) << 16 | static_cast<std::uint16_t>(r.h));
        }
    };

    constexpr Element* add(Op op, Ink ink, Rect box) noexcept {
        box = box.intersect(bounds());
        if (box.empty()) {
            return nullptr;
        }
        if (count_ == Capacity) {
            overflowed_ = true;
            return nullptr;
        }
        Element& e = elements_[count_++];
        e.op = op;
        e.ink = ink;
        e.n = e.level = 0;
        e.pen = pens_.pen;
        e.paper = pens_.paper;
        e.box = box;
        return &e;
    }

    constexpr void record_text(const Font& font, int x, int top, std::string_view s, Ink ink, Rect clip) noexcept {
        // the box of the glyphs as drawn
        const int baseline = top + font.ascent;
        Rect box{};
        for_each_glyph(font, s, [&](const Glyph& g, int gx, int gy) {
            const Rect r{x + gx, baseline + gy, g.width, g.height};
            box = box.empty() ? r : Rect{std::min(box.x, r.x), std::min(box.y, r.y),
                                         std::max(box.x + box.w, r.x + r.w) - std::min(box.x, r.x),
                                         std::max(box.y + box.h, r.y + r.h) - std::min(box.y, r.y)};
        });
        box = box.intersect(clip);
        if (box.intersect(bounds()).empty()) {
            return;
        }
        if (s.size() > TextBytes - text_used_) {
            overflowed_ = true;
            return;
        }
        Element* e = add(Op::Text, ink, box);
        if (e == nullptr) {
            return;
        }
        std::copy(s.begin(), s.end(), text_.begin() + static_cast<std::ptrdiff_t>(text_used_));
        e->u.text = {&font, static_cast<std::int16_t>(x), static_cast<std::int16_t>(top),
                     static_cast<std::uint16_t>(text_used_), static_cast<std::uint16_t>(s.size()), clip};
        text_used_ += s.size();
    }

    [[nodiscard]] constexpr std::string_view text_of(const Element& e) const noexcept {
        return {text_.data() + e.u.text.offset, e.u.text.length};
    }

    std::array<Element, Capacity> elements_{};
    std::array<char, TextBytes> text_{};
    std::size_t count_ = 0;
    std::size_t text_used_ = 0;
    Rect clip_{};
    bool clipped_ = false;
    Pens pens_{};
    std::uint16_t background_ = 0;
    bool overflowed_ = false;
};

/// Hardware scrolling: canvas rows from `fixed` on lie in a ring of `ring` frame memory rows, shifted
/// by `offset` (as VSCRDEF with TFA = fixed and VSCSAD = fixed + offset show them). ring 0: none.
struct Scroll {
    int fixed = 0;
    int ring = 0;
    int offset = 0;
    [[nodiscard]] constexpr int memory_row(int y) const noexcept {
        return ring == 0 || y < fixed ? y : fixed + (y - fixed + offset) % ring;
    }
};

/// Renders a DrawList in bands of `Band` rows into two strips and sends the bands that changed: while
/// the panel sends one strip (DMA), the next one is rendered.
template <int Width, int Height, int Band, int MemoryRows = Height>
class BandRenderer {
    static_assert(Height % Band == 0 && MemoryRows % Band == 0 && MemoryRows >= Height);

public:
    using Strip = Rgb565Strip<Width, Height, Band>;

    constexpr BandRenderer(Strip& a, Strip& b) noexcept : strips_{&a, &b} {}

    /// The frame memory's content is unknown (after init, after an error): every band is sent next.
    constexpr void invalidate() noexcept { known_.fill(false); }

    /// Renders and sends the bands of `list` whose elements changed since they were last sent to
    /// the same memory rows. False if the panel failed (all bands are sent again next time).
    template <class Panel, class List>
    bool present(const List& list, Scroll s = {}) noexcept {
        contract_assert(s.fixed % Band == 0 && s.ring % Band == 0 && s.offset % Band == 0);
        contract_assert(s.ring == 0 || (s.fixed + s.ring <= MemoryRows && s.offset >= 0 && s.offset < s.ring));
        sent_ = 0;
        for (int y = 0; y < Height; y += Band) {
            const int m = s.memory_row(y);
            const auto i = static_cast<std::size_t>(m / Band);
            const std::uint32_t h = list.band_hash(y, Band);
            if (known_[i] && hash_[i] == h) {
                continue;
            }
            Strip& strip = *strips_[next_];  // the other one may still be going out
            strip.place(y);
            list.play(strip);
            if (!Panel::write_rows(m, Band, strip.bytes())) {
                (void)Panel::wait();
                invalidate();
                return false;
            }
            hash_[i] = h;
            known_[i] = true;
            next_ ^= 1u;
            ++sent_;
        }
        if (!Panel::wait()) {
            invalidate();
            return false;
        }
        return true;
    }

    /// Bands sent by the last present().
    [[nodiscard]] constexpr int sent() const noexcept { return sent_; }

private:
    static constexpr std::size_t bands = static_cast<std::size_t>(MemoryRows / Band);
    std::array<Strip*, 2> strips_;
    std::array<std::uint32_t, bands> hash_{};
    std::array<bool, bands> known_{};
    unsigned next_ = 0;
    int sent_ = 0;
};

}  // namespace rtos::display
