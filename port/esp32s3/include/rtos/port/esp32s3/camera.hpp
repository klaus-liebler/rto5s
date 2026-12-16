// SPDX-License-Identifier: MIT
//
// ESP32-S3 LCD_CAM camera side (DVP): an 8-bit parallel camera's bytes through GDMA into memory,
// one per rising PCLK edge while the frame is on (VSYNC high) and DE (H_ENABLE) is high:
//
//   using Cam = Camera<{.pclk = {13}, .data = {{14}, {15}, ...}, .vsync = {12}, .de = {11},
//                       .vsync_invert = true, .dma = 3}>;
//   Cam::init();
//   Cam::capture(buffer);   ... Cam::done() once buffer.size() bytes have come
//
// A capture ends after buffer.size() bytes (CAM_REC_DATA_BYTELEN = size - 1, GDMA IN_SUC_EOF), as
// esp32-camera configures it (CAM_VS_EOF_EN off). Measured on the board: the controller takes
// data only after it has seen VSYNC rise while PCLK runs (a VSYNC held at one level starts no
// frame), and the first two PCLK edges with VSYNC high bring no data. Sensors whose VSYNC is high
// between frames (OV2640, ...) need vsync_invert (ESP-IDF's DVP driver inverts it always).
// DE and HSYNC without a pad (0xFF) are held high.
// The controller's own clock: PLL_F160M / 2. The LCD_CAM block is shared with LcdI80: both enable it
// with lcd::enable(), which resets it only the first time.
// Not here: XCLK output for the sensor, 16-bit input, YUV/RGB conversion, VSYNC/line
// interrupts, frames larger than one GDMA chain, PSRAM buffers.
//
// Registers: ESP-IDF v6.0 components/soc/esp32s3/register/soc/lcd_cam_reg.h (CAM_CTRL 0x04
// [CLK_SEL 30:29, CLKM_DIV_A 28:23, CLKM_DIV_B 22:17, CLKM_DIV_NUM 16:9, VS_EOF_EN 8, UPDATE 4],
// CAM_CTRL1 0x08 [AFIFO_RESET 31, RESET 30, START 29, VH_DE_MODE_EN 28, ... REC_DATA_BYTELEN
// 15:0], CAM_RGB_YUV 0x0C), gpio_sig_map.h (CAM_DATA_IN0..7 133.., CAM_PCLK 149, CAM_H_ENABLE
// 150, CAM_H_SYNC 151, CAM_V_SYNC 152); sequence: esp_hal_cam/cam_hal.c, cam_ll.h.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "rtos/port/esp32s3/gdma.hpp"
#include "rtos/port/esp32s3/gpio.hpp"
#include "rtos/port/esp32s3/lcd_i80.hpp"

namespace rtos::port::esp32s3::cam {
namespace detail {
inline constexpr std::uintptr_t cam_ctrl = lcd::detail::base + 0x04, cam_ctrl1 = lcd::detail::base + 0x08,
                                cam_rgb_yuv = lcd::detail::base + 0x0C;
inline constexpr std::uint32_t update = 1u << 4;
inline constexpr std::uint32_t afifo_reset = 1u << 31, reset = 1u << 30, start = 1u << 29;
inline constexpr std::uint32_t in_inv_sel = 1u << 6;  // GPIO_FUNCn_IN_INV_SEL
}  // namespace detail

/// CAM_CTRL: PLL_F160M (CLK_SEL 3) / 2, no VSYNC EOF, no line interrupt, no stop signal.
inline constexpr std::uint32_t ctrl_value = 3u << 29 | 2u << 9;

/// CAM_CTRL1 for a capture of `bytes` (1..65536): REC_DATA_BYTELEN = bytes - 1; PCLK, DE, HSYNC,
/// VSYNC not inverted, 8 bits, DE mode.
[[nodiscard]] constexpr std::uint32_t ctrl1_value(std::size_t bytes) noexcept {
    return static_cast<std::uint32_t>(bytes - 1) & 0xFFFF;
}
}  // namespace rtos::port::esp32s3::cam

namespace rtos::port::esp32s3 {

struct CameraConfig {
    gpio::Pin pclk;
    std::array<gpio::Pin, 8> data;          ///< D0..D7
    gpio::Pin vsync;
    gpio::Pin hsync = {0xFF}, de = {0xFF};  ///< 0xFF: held high
    bool vsync_invert = false;              ///< the frame is on while the VSYNC pad is low
    std::uint8_t dma = 3;                   ///< GDMA channel 0..4
    std::size_t dma_max_bytes = 4092;
};

template <CameraConfig Config>
class Camera {
    static_assert(Config.dma < 5, "camera: GDMA channel 0..4");
    static_assert(Config.dma_max_bytes <= 65536, "camera: CAM_REC_DATA_BYTELEN has 16 bits");
    static_assert(gpio::usable(Config.pclk) && gpio::usable(Config.vsync), "camera PCLK, VSYNC: usable GPIOs");

    static constexpr bool has(gpio::Pin p) { return p.number != 0xFF; }
    static constexpr std::size_t routed = 10 + (has(Config.hsync) ? 1 : 0) + (has(Config.de) ? 1 : 0);
    static constexpr auto pins = [] {
        std::array<gpio::PinConfig, routed> p{};
        p[0] = gpio::peripheral_input(Config.pclk, static_cast<gpio::InSignal>(149));
        for (std::size_t d = 0; d < 8; ++d) {
            p[1 + d] = gpio::peripheral_input(Config.data[d], static_cast<gpio::InSignal>(133 + d));
        }
        p[9] = gpio::peripheral_input(Config.vsync, static_cast<gpio::InSignal>(152));
        std::size_t i = 10;
        if (has(Config.de)) {
            p[i++] = gpio::peripheral_input(Config.de, static_cast<gpio::InSignal>(150));
        }
        if (has(Config.hsync)) {
            p[i++] = gpio::peripheral_input(Config.hsync, static_cast<gpio::InSignal>(151));
        }
        return p;
    }();

    using Dma = gdma::Channel<Config.dma>;
    static inline gdma::Chain<Config.dma_max_bytes> chain_{};

public:
    /// LCD_CAM and GDMA clocks, the camera's clock and mode, its inputs (pads as inputs, or held).
    static void init() noexcept {
        using lcd::detail::at;
        using namespace cam::detail;
        lcd::enable();
        gdma::enable();
        at(cam_ctrl) = cam::ctrl_value;
        at(cam_ctrl1) = cam::ctrl1_value(1);
        at(cam_rgb_yuv) = 0;                     // no conversion
        at(cam_ctrl) = cam::ctrl_value | update;
        gpio::configure<pins>();
        if constexpr (!has(Config.de)) {
            gpio::constant_input(static_cast<gpio::InSignal>(150), true);
        }
        if constexpr (!has(Config.hsync)) {
            gpio::constant_input(static_cast<gpio::InSignal>(151), true);
        }
        if constexpr (Config.vsync_invert) {
            auto& sel = *reinterpret_cast<volatile std::uint32_t*>(gpio::reg::func_in_sel(152));
            sel = sel | cam::detail::in_inv_sel;
        }
    }

    /// Capture buffer.size() bytes (internal RAM, a multiple of 4, up to dma_max_bytes) from the
    /// next PCLK edges on; done() once they are in memory.
    static void capture(std::span<std::byte> buffer) noexcept {
        contract_assert(!buffer.empty() && buffer.size() <= Config.dma_max_bytes && buffer.size() % 4 == 0 &&
                        gdma::reachable(buffer.data(), buffer.size()));
        using lcd::detail::at;
        using namespace cam::detail;
        at(cam_ctrl1) = cam::ctrl1_value(buffer.size());
        Dma::start_rx(gdma::Peripheral::lcd_cam, chain_.link(buffer));
        at(cam_ctrl1) = cam::ctrl1_value(buffer.size()) | reset;
        at(cam_ctrl1) = cam::ctrl1_value(buffer.size()) | afifo_reset;
        at(cam_ctrl) = cam::ctrl_value | update;
        at(cam_ctrl1) = cam::ctrl1_value(buffer.size()) | start;
    }
    [[nodiscard]] static bool done() noexcept { return Dma::rx_done(); }
    [[nodiscard]] static std::size_t received() noexcept { return chain_.received(); }

    /// Stop capturing, the GDMA channel free.
    static void stop() noexcept {
        using lcd::detail::at;
        using namespace cam::detail;
        at(cam_ctrl1) = cam::ctrl1_value(1);
        at(cam_ctrl) = cam::ctrl_value | update;
        Dma::release();
    }
};

}  // namespace rtos::port::esp32s3
