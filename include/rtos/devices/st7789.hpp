// SPDX-License-Identifier: EUPL-1.2
//
// Sitronix ST7789V TFT controller (240 x 320 frame memory, panels such as 240 x 240) on the 4-line
// serial interface: SCL, SDA, D/CX, optionally CSX and RESX (datasheet V1.6, 2017/09). The picture
// lives in a 1-bit MonoFramebuffer in the MCU, so the Canvas, fonts, menu and dashboard of the
// monochrome displays work unchanged; flush() sends the changed bands in two colours (RGB565).
//
//   struct Pins {                                   // the board's D/CX and RESX, and a delay
//       static void dc(bool data) noexcept;         // low: command, high: parameter / pixel data
//       static void reset(bool active) noexcept;    // optional: RESX low while active
//       static void delay_ms(std::uint32_t ms) noexcept;
//   };
//   using Spi = stm32h5::SpiMaster<SpiId::Spi1, {.kernel_hz = board::pll1_q_hz, .max_bus_hz = 15'000'000,
//                                                .mode = 3}>;
//   using Lcd = rtos::devices::St7789<Spi, Pins, {.width = 240, .height = 240}>;
//   Lcd::Framebuffer fb;
//   Lcd::init();
//   Lcd::flush(fb, {.foreground = rgb565(255, 255, 255), .background = rgb565(0, 0, 64)});
//
// SPI: the ST7789 samples SDA on the rising edge of SCL, MSB first, D/CX at the 8th rising edge of a
// byte (8.4.2); a falling edge of CSX restarts the interface. Modules without a CSX pin tie it low, so
// nothing ever restarts it: they work with SPI mode 3 (SCL idle high), as the ESP-IDF driver this one
// comes from found (espidf-components-lcd: mode 3 without CS, mode 0 with). SCL write cycle at least
// 66 ns (Table 6: tSCYCW), so at most 15 MHz.
#pragma once

#include <algorithm>
#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <span>

#include "rtos/display/canvas.hpp"
#include "rtos/display/color.hpp"

namespace rtos::devices {

/// 16-bit colour as the ST7789 takes it with COLMOD 55h: R5 G6 B5, sent high byte first (8.8.42).
using display::rgb565;

struct St7789Colors {
    std::uint16_t foreground = 0xFFFF;  ///< lit pixels of the frame buffer
    std::uint16_t background = 0x0000;
};

struct St7789Config {
    std::uint16_t width = 240;
    std::uint16_t height = 240;
    std::uint16_t x_offset = 0;  ///< the panel's first column / row in the 240 x 320 frame memory
    std::uint16_t y_offset = 0;
    std::uint8_t madctl = 0x00;  ///< MY MX MV ML RGB MH (36h): mounting and colour order
    bool invert = true;          ///< INVON (21h): IPS panels show the right colours only inverted
};

namespace st7789 {
inline constexpr std::uint8_t swreset = 0x01, slpout = 0x11, noron = 0x13, invoff = 0x20, invon = 0x21,
                              dispoff = 0x28, dispon = 0x29, caset = 0x2A, raset = 0x2B, ramwr = 0x2C,
                              vscrdef = 0x33, madctl = 0x36, vscsad = 0x37, colmod = 0x3A;
inline constexpr std::uint8_t colmod_16bit = 0x55;  ///< 65K RGB interface, 16 bit/pixel (9.1.32, note 2)
inline constexpr std::uint16_t frame_lines = 320;   ///< VSCRDEF: TFA + VSA + BFA = 320 (9.1.25)
// Waits (9.1.2, 9.1.12, 7.4.5): 5 ms after SWRESET, 120 ms after it before SLPOUT when in sleep (it
// always is after a reset), 5 ms after SLPOUT; RESX low at least 10 us, up to 120 ms after it.
inline constexpr std::uint32_t reset_low_ms = 1, after_reset_ms = 120, after_swreset_ms = 120, after_slpout_ms = 5;
}  // namespace st7789

template <class Spi>
concept SpiWriter = requires(std::span<const std::byte> tx) {
    { Spi::write(tx) } -> std::convertible_to<bool>;
};

/// A bus that can also send in the background (DMA): start_write() returns at once, wait_write()
/// blocks until the bytes are out (false: the transfer failed or timed out).
template <class Spi>
concept AsyncSpiWriter = SpiWriter<Spi> && requires(std::span<const std::byte> tx) {
    { Spi::start_write(tx) } -> std::convertible_to<bool>;
    { Spi::wait_write() } -> std::convertible_to<bool>;
};

template <class P>
concept St7789Pins = requires(bool b, std::uint32_t ms) {
    P::dc(b);
    P::delay_ms(ms);
};

template <SpiWriter Spi, St7789Pins Pins, St7789Config C = {}>
class St7789 {
    static_assert(C.width > 0 && C.height > 0 && C.height % 8 == 0, "the frame buffer is bands of 8 rows");
    static_assert(C.x_offset + C.width <= 320 && C.y_offset + C.height <= 320);
    static_assert(C.width <= 256 && C.height <= 256, "MonoFramebuffer: at most 256 x 256");

    static bool bytes(std::span<const std::uint8_t> b) noexcept { return idle() && Spi::write(std::as_bytes(b)); }

    /// A background transfer has ended (D/CX may change).
    static bool idle() noexcept {
        if constexpr (AsyncSpiWriter<Spi>) {
            if (pending_) {
                pending_ = false;
                return Spi::wait_write();
            }
        }
        return true;
    }

    static bool command(std::uint8_t cmd, std::span<const std::uint8_t> params = {}) noexcept {
        if (!idle()) {  // D/CX must not change while pixels are still going out
            return false;
        }
        Pins::dc(false);
        if (!bytes(std::span{&cmd, 1})) {
            return false;
        }
        Pins::dc(true);
        return params.empty() || bytes(params);
    }

    /// CASET/RASET for the panel rectangle x0..x1, y0..y1 (inclusive), then RAMWR.
    static bool window(int x0, int y0, int x1, int y1) noexcept {
        const auto be = [](int v, std::uint16_t off) {
            const auto u = static_cast<std::uint16_t>(v + off);
            return std::array<std::uint8_t, 2>{static_cast<std::uint8_t>(u >> 8), static_cast<std::uint8_t>(u)};
        };
        const auto xs = be(x0, C.x_offset), xe = be(x1, C.x_offset), ys = be(y0, C.y_offset), ye = be(y1, C.y_offset);
        return command(st7789::caset, std::array{xs[0], xs[1], xe[0], xe[1]}) &&
               command(st7789::raset, std::array{ys[0], ys[1], ye[0], ye[1]}) && command(st7789::ramwr);
    }

public:
    static constexpr int width = C.width;
    static constexpr int height = C.height;
    using Framebuffer = display::MonoFramebuffer<C.width, C.height>;

    /// Reset (RESX if Pins has it, then SWRESET), sleep out, 16 bit/pixel, mounting, inversion, the
    /// panel filled with `clear` (the frame memory holds random data after power-up), display on.
    static bool init(std::uint16_t clear = 0x0000) noexcept {
        if constexpr (requires { Pins::reset(true); }) {
            Pins::reset(true);
            Pins::delay_ms(st7789::reset_low_ms);
            Pins::reset(false);
            Pins::delay_ms(st7789::after_reset_ms);
        }
        if (!command(st7789::swreset)) {
            return false;
        }
        Pins::delay_ms(st7789::after_swreset_ms);
        if (!command(st7789::slpout)) {
            return false;
        }
        Pins::delay_ms(st7789::after_slpout_ms);
        return command(st7789::colmod, std::array{st7789::colmod_16bit}) &&
               command(st7789::madctl, std::array{C.madctl}) && command(C.invert ? st7789::invon : st7789::invoff) &&
               command(st7789::noron) && fill(clear) && command(st7789::dispon);
    }

    /// The whole panel in one colour.
    static bool fill(std::uint16_t color) noexcept {
        if (!window(0, 0, C.width - 1, C.height - 1)) {
            return false;
        }
        std::array<std::uint8_t, 2 * C.width> line;
        for (std::size_t i = 0; i < line.size(); i += 2) {
            line[i] = static_cast<std::uint8_t>(color >> 8);
            line[i + 1] = static_cast<std::uint8_t>(color);
        }
        for (int y = 0; y < C.height; ++y) {
            if (!bytes(line)) {
                return false;
            }
        }
        return true;
    }

    /// Sends the changed columns of every changed band of 8 rows in `colors`, then marks the buffer
    /// clean.
    static bool flush(Framebuffer& fb, St7789Colors colors = {}) noexcept {
        const std::array<std::uint8_t, 2> on{static_cast<std::uint8_t>(colors.foreground >> 8),
                                             static_cast<std::uint8_t>(colors.foreground)};
        const std::array<std::uint8_t, 2> off{static_cast<std::uint8_t>(colors.background >> 8),
                                              static_cast<std::uint8_t>(colors.background)};
        for (int p = 0; p < Framebuffer::pages; ++p) {
            const auto d = fb.dirty()[static_cast<std::size_t>(p)];
            if (!d.any()) {
                continue;
            }
            if (!window(d.first, 8 * p, d.last, 8 * p + 7)) {
                return false;
            }
            const auto page = fb.page(p);
            const std::size_t n = static_cast<std::size_t>(d.last - d.first + 1);
            for (int row = 0; row < 8; ++row) {  // RAMWR fills the window row by row
                for (std::size_t i = 0; i < n; ++i) {
                    const bool lit = (page[d.first + i] >> row) & 1u;
                    line_[2 * i] = lit ? on[0] : off[0];
                    line_[2 * i + 1] = lit ? on[1] : off[1];
                }
                if (!bytes(std::span{line_}.first(2 * n))) {
                    return false;
                }
            }
        }
        fb.mark_clean();
        return true;
    }

    /// A colour frame buffer (color.hpp): sends the rectangle of changed pixels, then marks it clean.
    /// With more rows than the panel (up to the frame memory's 320, for hardware scrolling) its memory
    /// rows go to the frame memory rows from y_offset on.
    template <int Rows>
    static bool flush(display::Rgb565Framebuffer<C.width, C.height, Rows>& fb) noexcept {
        static_assert(C.y_offset + Rows <= st7789::frame_lines);
        const display::Rect r = fb.dirty();
        if (r.empty()) {
            return true;
        }
        if (!window(r.x, r.y, r.x + r.w - 1, r.y + r.h - 1)) {
            return false;
        }
        if (!idle()) {
            return false;
        }
        if (r.w == C.width) {  // whole rows lie one after the other: writes of up to 8 KB (5 ms at
                               // 12.5 MHz, inside the SPI driver's default timeout of 10 ms)
            constexpr int rows_per_write = std::max(1, 8192 / (2 * C.width));
            for (int y = r.y; y < r.y + r.h; y += rows_per_write) {
                const int n = std::min(rows_per_write, r.y + r.h - y);
                const auto first = fb.row_bytes(y, 0, C.width - 1);
                if (!Spi::write(std::span{first.data(), static_cast<std::size_t>(2 * C.width * n)})) {
                    return false;
                }
            }
        } else {
            for (int y = r.y; y < r.y + r.h; ++y) {
                if (!Spi::write(fb.row_bytes(y, r.x, r.x + r.w - 1))) {
                    return false;
                }
            }
        }
        fb.mark_clean();
        return true;
    }

    /// Whole rows of the frame memory from `memory_row` on (relative to y_offset): `pixels` holds
    /// rows x width pixels, high byte first. On a bus with background transfers (AsyncSpiWriter) it
    /// returns while they go out: the buffer must stay until wait() or the next command.
    static bool write_rows(int memory_row, int rows, std::span<const std::byte> pixels) noexcept {
        contract_assert(memory_row >= 0 && rows > 0 && C.y_offset + memory_row + rows <= st7789::frame_lines);
        contract_assert(pixels.size() == static_cast<std::size_t>(2 * C.width * rows));
        if (!window(0, memory_row, C.width - 1, memory_row + rows - 1)) {
            return false;
        }
        if constexpr (AsyncSpiWriter<Spi>) {
            pending_ = Spi::start_write(pixels);
            return pending_;
        } else {
            return Spi::write(pixels);
        }
    }
    /// Waits until the last write_rows() is out.
    static bool wait() noexcept { return idle(); }

    static bool display(bool on) noexcept { return command(on ? st7789::dispon : st7789::dispoff); }

    /// Hardware scrolling (9.1.25, 9.1.29): rows `top` and `bottom` of the frame memory stay, the
    /// 320 - top - bottom rows between them scroll. MADCTL MV must be 0.
    static bool define_scroll(std::uint16_t top, std::uint16_t bottom) noexcept {
        contract_assert(top + bottom <= st7789::frame_lines);
        const auto vsa = static_cast<std::uint16_t>(st7789::frame_lines - top - bottom);
        return command(st7789::vscrdef,
                       std::array{static_cast<std::uint8_t>(top >> 8), static_cast<std::uint8_t>(top),
                                  static_cast<std::uint8_t>(vsa >> 8), static_cast<std::uint8_t>(vsa),
                                  static_cast<std::uint8_t>(bottom >> 8), static_cast<std::uint8_t>(bottom)});
    }
    /// The frame memory line shown right below the top fixed area; it must lie in the scrolling area.
    static bool scroll_to(std::uint16_t line) noexcept {
        return command(st7789::vscsad, std::array{static_cast<std::uint8_t>(line >> 8), static_cast<std::uint8_t>(line)});
    }

private:
    static inline std::array<std::uint8_t, 2 * C.width> line_{};
    static inline bool pending_ = false;  ///< a background transfer may still run
};

}  // namespace rtos::devices
