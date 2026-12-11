// SPDX-License-Identifier: MIT
//
// Colour on a TFT: a 16-bit frame buffer (RGB565, as the ST7789 takes it) that the monochrome Canvas
// draws on with a pen colour, so text, rectangles and the 3D scenes of render3d.hpp work unchanged and
// in colour:
//
//   Rgb565Framebuffer<240, 240> fb;                 // 115 KB, all dirty at first
//   Canvas c{fb};
//   fb.paper = rgb565(0x10'20'40);                  // Ink::Off
//   c.clear();
//   fb.pen = rgb565(0xFF'C0'40);                    // Ink::On
//   c.text(font, 10, 10, "Factory");
//   Lcd::flush(fb);                                 // sends the rectangle of changed pixels
//
// Pixels are stored big-endian, as they go over the wire, and only a pixel that changes its value
// widens the dirty rectangle: an animation that clears and redraws every frame sends only what moved.
#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>

#include "rtos/display/canvas.hpp"

namespace rtos::display {

/// 16-bit colour R5 G6 B5.
[[nodiscard]] constexpr std::uint16_t rgb565(std::uint8_t r, std::uint8_t g, std::uint8_t b) noexcept {
    return static_cast<std::uint16_t>(((r & 0xF8u) << 8) | ((g & 0xFCu) << 3) | (b >> 3));
}
/// From 0xRRGGBB, scaled by `k` (0..1).
[[nodiscard]] constexpr std::uint16_t rgb565(std::uint32_t rgb, float k = 1.f) noexcept {
    const float s = std::clamp(k, 0.f, 1.f);
    const auto c = [&](int shift) { return static_cast<std::uint8_t>(static_cast<float>((rgb >> shift) & 0xFF) * s + 0.5f); };
    return rgb565(c(16), c(8), c(0));
}

template <int Width, int Height>
class Rgb565Framebuffer {
    static_assert(Width > 0 && Height > 0);

public:
    static constexpr int width = Width;
    static constexpr int height = Height;

    // All members start at zero, so a static buffer lies in .bss, not 115 KB of .data in the flash.
    std::uint16_t pen = 0;    ///< colour of Ink::On (set it: black on black at first)
    std::uint16_t paper = 0;  ///< colour of Ink::Off

    constexpr void set(int x, int y, Ink ink) noexcept {
        if (x < 0 || y < 0 || x >= Width || y >= Height) {
            return;
        }
        std::uint16_t& p = data_[index(x, y)];
        const std::uint16_t v = ink == Ink::On    ? wire(pen)
                                : ink == Ink::Off ? wire(paper)
                                                  : static_cast<std::uint16_t>(~p);
        if (p != v) {
            p = v;
            touch(x, y);
        }
    }
    constexpr void fill(Rect r, Ink ink) noexcept {
        const Rect c = r.intersect({0, 0, Width, Height});
        for (int y = c.y; y < c.y + c.h; ++y) {
            for (int x = c.x; x < c.x + c.w; ++x) {
                set(x, y, ink);
            }
        }
    }
    /// True where the pixel is not the paper colour.
    [[nodiscard]] constexpr bool get(int x, int y) const noexcept { return data_[index(x, y)] != wire(paper); }
    /// Native RGB565 of a pixel.
    [[nodiscard]] constexpr std::uint16_t color(int x, int y) const noexcept { return wire(data_[index(x, y)]); }

    /// Row `y`, pixels big-endian (the bytes to send).
    [[nodiscard]] std::span<const std::byte> row_bytes(int y, int x0, int x1) const noexcept {
        return std::as_bytes(std::span{&data_[index(x0, y)], static_cast<std::size_t>(x1 - x0 + 1)});
    }
    /// The changed pixels' bounding rectangle (empty: nothing to send).
    [[nodiscard]] constexpr Rect dirty() const noexcept {
        if (!tracking_) {
            return {0, 0, Width, Height};  // the panel holds random data
        }
        return x1_ < x0_ ? Rect{} : Rect{x0_, y0_, x1_ - x0_ + 1, y1_ - y0_ + 1};
    }
    constexpr void mark_clean() noexcept { x0_ = y0_ = 0x7FFF, x1_ = y1_ = -1, tracking_ = true; }
    constexpr void mark_all_dirty() noexcept { tracking_ = false; }

private:
    [[nodiscard]] static constexpr std::size_t index(int x, int y) noexcept {
        return static_cast<std::size_t>(y) * Width + static_cast<std::size_t>(x);
    }
    /// Native <-> stored (big-endian on this little-endian MCU and the host).
    [[nodiscard]] static constexpr std::uint16_t wire(std::uint16_t v) noexcept { return std::byteswap(v); }
    constexpr void touch(int x, int y) noexcept {
        x0_ = std::min(x0_, x), x1_ = std::max(x1_, x);
        y0_ = std::min(y0_, y), y1_ = std::max(y1_, y);
    }

    std::array<std::uint16_t, static_cast<std::size_t>(Width) * Height> data_{};
    int x0_ = 0, y0_ = 0, x1_ = 0, y1_ = 0;
    bool tracking_ = false;  ///< false: all dirty
};

/// A target that draws in colour: render3d.hpp shades its polygons with the pen.
template <class T>
concept ColorTarget = MonoTarget<T> && requires(T& t) { t.pen = std::uint16_t{}; };

}  // namespace rtos::display
