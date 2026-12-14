// SPDX-License-Identifier: MIT
//
// ESP32-S3 sigma-delta modulation (GPIO_SD): eight channels, each a first-order modulator whose
// one-bit output (GPIO_SDn_OUT_IDX = 93 + n in the matrix) is high for a fraction
// (density + 128) / 256 of its samples; behind an RC low-pass filter a cheap DAC.
//
//   using Dac = SigmaDelta<{.channel = 0, .pin = {10}, .sample_hz = 1'000'000}>;
//   Dac::start(0);            // 50 %
//   Dac::set_density(-64);    // 25 %
//
// The sample clock is APB (80 MHz) / prescale, prescale 1..256 checked at compile time.
// Registers: ESP-IDF v6.0 components/soc/esp32s3/register/soc/gpio_sd_reg.h (GPIO_SD 0x60004F00:
// SIGMADELTAn 0x00 + 4n [PRESCALE 15:8, IN 7:0], CG 0x20 [SD_CLK_EN 31], MISC 0x24
// [FUNCTION_CLK_EN 30]); hal/sdm_ll.h, esp_driver_sdm/src/sdm.c (APB clock, prescale - 1).
#pragma once

#include <array>
#include <cstdint>

#include "rtos/port/esp32s3/gpio.hpp"

namespace rtos::port::esp32s3::sdm {
namespace detail {
inline constexpr std::uintptr_t base = 0x6000'4F00;
inline constexpr std::uintptr_t cg = base + 0x20, misc = base + 0x24;
inline constexpr std::uint32_t sd_clk_en = 1u << 31, function_clk_en = 1u << 30;
inline constexpr std::uint32_t apb_hz = 80'000'000;
inline volatile std::uint32_t& at(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }
}  // namespace detail

/// The prescaler for a sample rate: APB / sample_hz, 0 if that is not an integer in 1..256.
[[nodiscard]] constexpr std::uint32_t prescale(std::uint32_t sample_hz) noexcept {
    if (sample_hz == 0 || detail::apb_hz % sample_hz != 0) {
        return 0;
    }
    const std::uint32_t p = detail::apb_hz / sample_hz;
    return p >= 1 && p <= 256 ? p : 0;
}

/// SIGMADELTAn for a prescaler and a density (-128..127: high for (density + 128) / 256).
[[nodiscard]] constexpr std::uint32_t channel_reg(std::uint32_t prescale, std::int8_t density) noexcept {
    return (prescale - 1) << 8 | static_cast<std::uint8_t>(density);
}
}  // namespace rtos::port::esp32s3::sdm

namespace rtos::port::esp32s3 {

struct SdmConfig {
    std::uint8_t channel = 0;  ///< 0..7
    gpio::Pin pin{};
    std::uint32_t sample_hz = 1'000'000;
};

template <SdmConfig Config>
class SigmaDelta {
    static_assert(Config.channel < 8, "GPIO_SD: channels 0..7");
    static_assert(gpio::usable(Config.pin), "SDM: a usable GPIO");
    static constexpr std::uint32_t pre = sdm::prescale(Config.sample_hz);
    static_assert(pre != 0, "SDM: 80 MHz / sample_hz must be an integer in 1..256");
    static constexpr std::uintptr_t reg = sdm::detail::base + 4u * Config.channel;
    static constexpr std::array<gpio::PinConfig, 1> on{
        gpio::peripheral_output(Config.pin, static_cast<gpio::OutSignal>(93 + Config.channel))};
    static constexpr std::array<gpio::PinConfig, 1> off{gpio::output(Config.pin)};

public:
    /// The modulator's clock on (shared by all channels), the density set, the pad driven by it.
    static void start(std::int8_t density) noexcept {
        using namespace sdm::detail;
        at(misc) = at(misc) | function_clk_en;
        at(reg) = sdm::channel_reg(pre, density);
        gpio::configure<on>();
    }
    static void set_density(std::int8_t density) noexcept { sdm::detail::at(reg) = sdm::channel_reg(pre, density); }
    /// The pad back to a plain GPIO output, low; the modulator clock stays on for other channels.
    static void stop() noexcept { gpio::configure<off>(); }
};

}  // namespace rtos::port::esp32s3
