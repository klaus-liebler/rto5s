// SPDX-License-Identifier: MIT
//
// ESP32-S3 LCD_CAM as an Intel 8080 (i80) parallel LCD bus, 8 data lines: the controller of the
// usual small TFT panels (ST7789, ILI9341, ...) in parallel mode. A transaction is a command byte
// with DC low, then its parameters/pixels from memory through GDMA with DC high, one byte per WR
// strobe.
//
//   using Panel = LcdI80<{.pclk_hz = 10'000'000, .wr = {13}, .dc = {12},
//                         .data = {{14}, {15}, ...}, .dma = 2, .dma_max_bytes = 4096}>;
//   Panel::init();
//   Panel::write(0x2C, pixels);   // RAMWR and the pixel bytes; blocks until the last byte is out
//   Panel::command(0x29);         // DISPON, no parameters
//
// Clock: PLL_F160M / 2 (ESP-IDF's LCD_PERIPH_CLOCK_PRE_SCALE) = 80 MHz, divided by 1..64 for the
// WR (PCLK) rate: pclk_hz must divide 80 MHz into that range (checked at compile time). WR idles
// high and the bus writes on its rising edge (ESP-IDF's defaults: pclk_idle_low and
// pclk_active_neg false); DC idles low, low for the command, high for the data (dc_levels
// {0, 0, 0, 1}). Data lines may be left unconnected (pin 0xFF): a panel with fewer, or a test.
// Not here: 16-bit bus, RGB (dot clock) panels, CS handling (tie CS low
// or drive it as a GPIO), interrupt-driven queues, PSRAM buffers.
//
// Registers: ESP-IDF v6.0 components/soc/esp32s3/register/soc/lcd_cam_reg.h (LCD_CAM 0x60041000:
// LCD_CLOCK 0x00, LCD_USER 0x14, LCD_MISC 0x18, LCD_CMD_VAL 0x28, LC_DMA_INT_RAW 0x68 /
// INT_CLR 0x70 TRANS_DONE bit 1), system_reg.h (PERIP_CLK_EN1/RST_EN1 LCD_CAM bit 8, the reset
// set after power-on), gpio_sig_map.h (LCD_DATA_OUTn 133 + n, LCD_DC 153, LCD_PCLK 154);
// sequences: esp_hal_lcd/esp32s3/include/hal/lcd_ll.h, esp_lcd/i80/esp_lcd_panel_io_i80.c
// (esp_lcd_new_i80_bus, lcd_start_transaction, lcd_i80_switch_devices).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "rtos/port/esp32s3/gdma.hpp"
#include "rtos/port/esp32s3/gpio.hpp"

namespace rtos::port::esp32s3::lcd {

inline constexpr std::uint32_t group_hz = 80'000'000;  // PLL_F160M / 2

/// LCD_CLOCK for a WR rate: PLL_F160M (CLK_SEL 3), group divider 2, CLKCNT_N = prescale - 1 or
/// CLK_EQU_SYSCLK for prescale 1, WR idle high (CK_IDLE_EDGE), CLK_EN. 0: not reachable.
[[nodiscard]] constexpr std::uint32_t clock_reg(std::uint32_t pclk_hz) noexcept {
    if (pclk_hz == 0 || group_hz % pclk_hz != 0 || group_hz / pclk_hz > 64) {
        return 0;
    }
    const std::uint32_t prescale = group_hz / pclk_hz;
    const std::uint32_t n = prescale == 1 ? (1u << 6 | 1u) : prescale - 1;
    return 1u << 31 | 3u << 29 | 2u << 9 | 1u << 7 | n;
}

namespace detail {
inline constexpr std::uintptr_t base = 0x6004'1000;
inline constexpr std::uintptr_t lcd_clock = base + 0x00, lcd_rgb_yuv = base + 0x10, lcd_user = base + 0x14,
                                lcd_misc = base + 0x18, lcd_ctrl = base + 0x1C, lcd_cmd_val = base + 0x28,
                                int_ena = base + 0x64, int_raw = base + 0x68, int_clr = base + 0x70;
inline constexpr std::uintptr_t perip_clk_en1 = 0x600C'001C, perip_rst_en1 = 0x600C'0024;
inline constexpr std::uint32_t gate = 1u << 8;
// LCD_USER
inline constexpr std::uint32_t always_out_en = 1u << 13, update = 1u << 20, dout = 1u << 24, dummy = 1u << 25,
                               cmd = 1u << 26, start = 1u << 27, reset = 1u << 28;
// LCD_MISC: AFIFO_THRESHOLD_NUM 17 (reset value), BK_EN with VFK/VBK 0 (one blank cycle each),
// AFIFO_RESET, CD_DATA_SET (DC high in the data phase)
inline constexpr std::uint32_t misc_value = 17u << 1 | 1u << 26 | 1u << 28, afifo_reset = 1u << 27;
inline constexpr std::uint32_t trans_done = 1u << 1;
inline volatile std::uint32_t& at(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }
}  // namespace detail

/// The LCD_CAM clock gate on and out of reset; the block is reset only when it was off or held
/// in reset (after power-on), so that the LCD and the camera side keep each other's settings.
inline void enable() noexcept {
    using namespace detail;
    if ((at(perip_clk_en1) & gate) == 0 || (at(perip_rst_en1) & gate) != 0) {
        at(perip_clk_en1) = at(perip_clk_en1) | gate;
        at(perip_rst_en1) = at(perip_rst_en1) | gate;
        at(perip_rst_en1) = at(perip_rst_en1) & ~gate;
    }
}

}  // namespace rtos::port::esp32s3::lcd

namespace rtos::port::esp32s3 {

struct LcdI80Config {
    std::uint32_t pclk_hz;                    ///< WR strobes per second: 80 MHz / 1..64
    gpio::Pin wr, dc;
    std::array<gpio::Pin, 8> data;            ///< D0..D7; {0xFF}: not connected
    std::uint8_t dma = 2;                     ///< GDMA channel 0..4
    std::size_t dma_max_bytes = 4092;
};

template <LcdI80Config Config>
class LcdI80 {
    static constexpr std::uint32_t clock = lcd::clock_reg(Config.pclk_hz);
    static_assert(clock != 0, "LCD i80: pclk_hz must be 80 MHz / 1..64");
    static_assert(Config.dma < 5, "LCD i80: GDMA channel 0..4");
    static_assert(gpio::usable(Config.wr) && gpio::usable(Config.dc), "LCD i80 WR/DC: usable GPIOs");

    static constexpr std::size_t connected = [] {
        std::size_t n = 0;
        for (const auto p : Config.data) {
            n += p.number != 0xFF ? 1 : 0;
        }
        return n;
    }();
    static constexpr auto pins = [] {
        std::array<gpio::PinConfig, 2 + connected> p{};
        p[0] = gpio::peripheral_output(Config.wr, static_cast<gpio::OutSignal>(154));
        p[1] = gpio::peripheral_output(Config.dc, static_cast<gpio::OutSignal>(153));
        std::size_t i = 2;
        for (std::size_t d = 0; d < 8; ++d) {
            if (Config.data[d].number != 0xFF) {
                p[i++] = gpio::peripheral_output(Config.data[d], static_cast<gpio::OutSignal>(133 + d));
            }
        }
        return p;
    }();

    using Dma = gdma::Channel<Config.dma>;
    static inline gdma::Chain<Config.dma_max_bytes> chain_{};

    static void run(std::uint32_t phases, std::span<const std::byte> bytes) noexcept {
        using namespace lcd::detail;
        at(int_clr) = trans_done;
        at(lcd_user) = (at(lcd_user) & ~(dout | dummy | cmd | start)) | phases;  // DOUT_CYCLELEN 0
        at(lcd_misc) = misc_value | afifo_reset;
        if ((phases & dout) != 0) {
            Dma::start_tx(gdma::Peripheral::lcd_cam, chain_.link(bytes));
            // lcd_start_transaction: 1 us for the DMA to fill the FIFO before the start; a register
            // read crosses the 80 MHz APB, 80 of them take at least that
            for (int i = 0; i < 80; ++i) {
                [[maybe_unused]] const std::uint32_t v = at(lcd_clock);
            }
        }
        at(lcd_user) = at(lcd_user) | update | start;
        while ((at(int_raw) & trans_done) == 0) {
        }
        at(int_clr) = trans_done;
    }

public:
    /// Clock gate out of reset, the i80 mode (no RGB, no color conversion, 8-bit DMA reads, output
    /// until the DMA's end), WR rate, DC levels, GDMA clock, pins.
    static void init() noexcept {
        using namespace lcd::detail;
        lcd::enable();
        gdma::enable();
        at(lcd_clock) = clock;
        at(lcd_user) = reset;
        at(lcd_misc) = misc_value | afifo_reset;
        at(int_ena) = at(int_ena) & ~3u;
        at(int_clr) = ~0u;
        at(lcd_ctrl) = 0;           // RGB mode off
        at(lcd_rgb_yuv) = 0;        // no color conversion
        at(lcd_user) = always_out_en;
        gpio::configure<pins>();
    }

    /// A command byte, then `data` (internal RAM, 1..dma_max_bytes) with DC high; returns when the
    /// last byte has been written.
    static void write(std::uint8_t command_byte, std::span<const std::byte> data) noexcept {
        contract_assert(!data.empty() && data.size() <= Config.dma_max_bytes && gdma::reachable(data.data(), data.size()));
        lcd::detail::at(lcd::detail::lcd_cmd_val) = command_byte;
        run(lcd::detail::cmd | lcd::detail::dout, data);
    }

    /// A command byte without parameters.
    static void command(std::uint8_t command_byte) noexcept {
        lcd::detail::at(lcd::detail::lcd_cmd_val) = command_byte;
        run(lcd::detail::cmd, {});
    }

    /// The GDMA channel is free for another peripheral.
    static void release() noexcept { Dma::release(); }
};

}  // namespace rtos::port::esp32s3
