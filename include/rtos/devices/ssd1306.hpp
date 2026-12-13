// SPDX-License-Identifier: EUPL-1.2
//
// Solomon Systech SSD1306 OLED controller (128 x 64 / 128 x 32) on I2C (datasheet Rev 1.1 with the
// application note Rev 0.4). The picture lives in a MonoFramebuffer in the MCU; flush() sends only the
// pages whose columns changed, in page addressing mode.
//
//   using Oled = rtos::devices::Ssd1306<I2c4, {.height = 64}>;
//   Oled::Framebuffer fb;
//   rtos::display::Canvas canvas{fb};
//   Oled::init();
//   canvas.text(font, 0, 0, "Hallo");
//   Oled::flush(fb);
//
// The I2C control byte (datasheet 8.1.5.2): Co (bit 7) = 0, D/C# (bit 6) = 0 for a stream of commands,
// 1 for a stream of GDDRAM data.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "rtos/devices/i2c.hpp"
#include "rtos/display/canvas.hpp"

namespace rtos::devices {

struct Ssd1306Config {
    std::uint8_t width = 128;
    std::uint8_t height = 64;          ///< 64 or 32 rows
    std::uint8_t address = 0x3C;       ///< SA0 low; 0x3D with SA0 high
    bool rotate180 = false;            ///< segment re-map and COM scan the other way round (A0h/C0h)
    bool external_vcc = false;         ///< VCC from outside: no charge pump
    std::uint8_t contrast = 0x7F;      ///< 81h, reset value
};

namespace ssd1306 {
inline constexpr std::uint8_t control_commands = 0x00, control_data = 0x40;
inline constexpr std::uint8_t memory_mode = 0x20, page_addressing = 0x02, start_line = 0x40, set_contrast = 0x81,
                              charge_pump = 0x8D, charge_pump_on = 0x14, charge_pump_off = 0x10, segment_remap = 0xA0,
                              resume_ram = 0xA4, normal = 0xA6, inverse = 0xA7, multiplex = 0xA8, display_off = 0xAE,
                              display_on = 0xAF, page_start = 0xB0, com_scan_inc = 0xC0, com_scan_dec = 0xC8,
                              display_offset = 0xD3, clock_div = 0xD5, com_pins = 0xDA, deactivate_scroll = 0x2E, nop = 0xE3;

/// The initialisation of the application note's flow chart (Figure 2), with the multiplex ratio and the
/// COM pin configuration for the panel's height (DAh: 12h alternative for 64 rows, 02h sequential for
/// 32), page addressing set explicitly, scrolling off, the charge pump (8Dh 14h). Display on (AFh) follows
/// in init() once the GDDRAM is cleared.
template <Ssd1306Config C>
inline constexpr std::array<std::uint8_t, 22> init_sequence{
    control_commands,
    display_off,
    multiplex, static_cast<std::uint8_t>(C.height - 1),
    display_offset, 0x00,
    start_line,
    static_cast<std::uint8_t>(segment_remap | (C.rotate180 ? 0 : 1)),
    C.rotate180 ? com_scan_inc : com_scan_dec,
    com_pins, static_cast<std::uint8_t>(C.height == 64 ? 0x12 : 0x02),
    set_contrast, C.contrast,
    resume_ram,
    normal,
    clock_div, 0x80,
    memory_mode, page_addressing,
    deactivate_scroll,
    charge_pump, C.external_vcc ? charge_pump_off : charge_pump_on,
};
}  // namespace ssd1306

template <I2cBus Bus, Ssd1306Config C = {}>
class Ssd1306 {
    static_assert(C.width == 128 && (C.height == 64 || C.height == 32), "SSD1306 panels: 128 x 64 or 128 x 32");
    static_assert(C.address == 0x3C || C.address == 0x3D);

    template <class R>
    static bool ok(R r) noexcept { return r == R::Ok; }

    static bool commands(std::span<const std::uint8_t> cmds) noexcept {
        std::array<std::byte, 8> tx{};
        contract_assert(cmds.size() < tx.size());
        tx[0] = std::byte{ssd1306::control_commands};
        for (std::size_t i = 0; i < cmds.size(); ++i) {
            tx[i + 1] = std::byte{cmds[i]};
        }
        return ok(Bus::write_read(C.address, std::span<const std::byte>(tx.data(), cmds.size() + 1), {}));
    }

public:
    using bus = Bus;
    static constexpr std::uint8_t address = C.address;
    using Framebuffer = display::MonoFramebuffer<C.width, C.height>;

    /// Something answers at the address (a NOP command is acknowledged).
    [[nodiscard]] static bool probe() noexcept { return commands(std::array{ssd1306::nop}); }

    /// Configures the controller, clears the GDDRAM (it holds random data after power-up, and a fresh
    /// frame buffer is all dark and clean: flush() would never send the dark parts) and switches the
    /// display on.
    static bool init() noexcept {
        const auto& seq = ssd1306::init_sequence<C>;
        return ok(Bus::write_read(C.address, std::as_bytes(std::span{seq}), {})) && clear() &&
               commands(std::array{ssd1306::display_on});
    }

    /// Writes zeros to the whole GDDRAM (the frame buffer is not touched).
    static bool clear() noexcept {
        std::array<std::byte, C.width + 1> tx{};
        tx[0] = std::byte{ssd1306::control_data};
        for (int p = 0; p < Framebuffer::pages; ++p) {
            if (!commands(std::array{static_cast<std::uint8_t>(ssd1306::page_start | p), std::uint8_t{0x00},
                                     std::uint8_t{0x10}}) ||
                !ok(Bus::write_read(C.address, tx, {}))) {
                return false;
            }
        }
        return true;
    }

    /// Sends the changed columns of every changed page, then marks the buffer clean.
    static bool flush(Framebuffer& fb) noexcept {
        [[indeterminate]] std::array<std::byte, C.width + 1> tx;
        for (int p = 0; p < Framebuffer::pages; ++p) {
            const auto d = fb.dirty()[static_cast<std::size_t>(p)];
            if (!d.any()) {
                continue;
            }
            const std::array<std::uint8_t, 3> addr{static_cast<std::uint8_t>(ssd1306::page_start | p),
                                                   static_cast<std::uint8_t>(d.first & 0x0F),
                                                   static_cast<std::uint8_t>(0x10 | (d.first >> 4))};
            if (!commands(addr)) {
                return false;
            }
            const std::size_t n = static_cast<std::size_t>(d.last - d.first + 1);
            tx[0] = std::byte{ssd1306::control_data};
            const auto page = fb.page(p);
            for (std::size_t i = 0; i < n; ++i) {
                tx[i + 1] = std::byte{page[d.first + i]};
            }
            if (!ok(Bus::write_read(C.address, std::span<const std::byte>(tx.data(), n + 1), {}))) {
                return false;
            }
        }
        fb.mark_clean();
        return true;
    }

    static bool power(bool on) noexcept { return commands(std::array{on ? ssd1306::display_on : ssd1306::display_off}); }
    static bool contrast(std::uint8_t value) noexcept { return commands(std::array{ssd1306::set_contrast, value}); }
    static bool invert(bool on) noexcept { return commands(std::array{on ? ssd1306::inverse : ssd1306::normal}); }

    /// Hardware scrolling: the GDDRAM row shown in the top line (40h-7Fh). The 64 rows of GDDRAM are the
    /// 64 rows of the panel, so the picture wraps around.
    static bool scroll_to(std::uint8_t row) noexcept {
        return commands(std::array{static_cast<std::uint8_t>(ssd1306::start_line | (row & 0x3F))});
    }
};

}  // namespace rtos::devices
