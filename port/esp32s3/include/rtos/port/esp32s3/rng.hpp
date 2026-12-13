// SPDX-License-Identifier: MIT
//
// ESP32-S3 random number generator (TRM chapter "Random Number Generator"): WDEV_RND_REG, a PRNG
// that takes 2 bits of entropy from a hardware source every APB cycle. The source: thermal noise
// of the RC_FAST (8 MHz) clock, which enable() switches on (ESP-IDF's bootloader_random_enable says
// it "is actually enough to produce strong random results"), and the radio while Wi-Fi or BT runs.
// ESP-IDF adds the SAR ADC's noise as "insurance"; that needs the ADC driver and stays out here.
//
//   rtos::port::esp32s3::Rng<clocks>::enable();
//   const std::uint32_t r = rtos::port::esp32s3::Rng<clocks>::next();
//
// next() is esp_random(): between two words at least 16 APB cycles, so the entropy is not drained
// faster than it comes in, the register XORed over the waiting time.
//
// Registers: ESP-IDF v6.0 components/soc/esp32s3/include/soc/wdev_reg.h (WDEV_RND_REG),
// register/soc/syscon_reg.h (SYSTEM_WIFI_CLK_EN_REG = SYSCON + 0x14, SYSTEM_WIFI_CLK_RNG_EN bit
// 15), register/soc/rtc_cntl_reg.h (RTC_CNTL_CLK_CONF_REG = RTC_CNTL + 0x74, DIG_CLK8M_EN bit 10);
// sequence: bootloader_support/src/bootloader_random_esp32s3.c, esp_hw_support/hw_random.c.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

#include "rtos/port/esp32s3/clock.hpp"
#include "rtos/port/xtensa/core.hpp"

namespace rtos::port::esp32s3 {

namespace rng {
inline constexpr std::uintptr_t data = 0x6003'507C;            // WDEV_RND_REG
inline constexpr std::uintptr_t wifi_clk_en = 0x6002'6014;     // SYSTEM_WIFI_CLK_EN_REG
inline constexpr std::uint32_t wifi_clk_rng_en = 1u << 15;
inline constexpr std::uintptr_t rtc_clk_conf = 0x6000'8074;    // RTC_CNTL_CLK_CONF_REG
inline constexpr std::uint32_t dig_clk8m_en = 1u << 10;
inline constexpr std::uint32_t apb_cycles_per_word = 16;       // hw_random.c APB_CYCLE_WAIT_NUM
}  // namespace rng

template <clock::ClockTree Clocks>
class Rng {
    static_assert(Clocks.cpu_hz() % Clocks.apb_hz() == 0, "CPU clock a multiple of the APB clock");
    static constexpr std::uint32_t wait_cycles = Clocks.cpu_hz() / Clocks.apb_hz() * rng::apb_cycles_per_word;

public:
    static void enable() noexcept {
        r(rng::wifi_clk_en) = r(rng::wifi_clk_en) | rng::wifi_clk_rng_en;
        r(rng::rtc_clk_conf) = r(rng::rtc_clk_conf) | rng::dig_clk8m_en;
    }

    /// 32 random bits (esp_random). One thread or interrupt at a time: the spacing is kept in a
    /// static.
    [[nodiscard]] static std::uint32_t next() noexcept {
        std::uint32_t result = 0, now;
        do {
            now = xtensa::read_ccount();
            result ^= r(rng::data);
        } while (now - last_ < wait_cycles);
        last_ = now;
        return result ^ r(rng::data);
    }

    static void fill(std::span<std::byte> out) noexcept {
        while (!out.empty()) {
            const std::uint32_t w = next();
            const std::size_t n = out.size() < 4 ? out.size() : 4;
            std::memcpy(out.data(), &w, n);
            out = out.subspan(n);
        }
    }

private:
    static volatile std::uint32_t& r(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }
    static inline std::uint32_t last_ = 0;
};

}  // namespace rtos::port::esp32s3
