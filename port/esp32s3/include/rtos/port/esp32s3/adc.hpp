// SPDX-License-Identifier: MIT
//
// ESP32-S3 SAR ADC1, one conversion at a time (ESP-IDF's "oneshot" mode on the RTC controller):
// 12-bit readings of GPIO1..10 (channels 0..9).
//
//   adc::enable();                                   // power, clocks, analog bus
//   using Pot = Adc1<{.channel = 3, .atten = adc::Atten::db12}>;   // GPIO4, 0..~3.1 V
//   Pot::init();                                     // self-calibration for the attenuation
//   std::uint16_t raw = Pot::read();                 // 0..4095
//
// Attenuation: 0, 2.5, 6 and 12 dB for roughly 0..0.95, 1.25, 1.75 and 3.1 V full scale. The ADC's
// offset ("initial code") is found per attenuation by the self-calibration ESP-IDF uses when the
// eFuse has no calibration (adc_hal_self_calibration): the input switched to internal ground,
// a binary search for the smallest code that still reads 0, ten times, the mean without the
// extremes. Each read() sets its attenuation's code, so channels with different attenuations can
// share the unit. Raw values only: a voltage needs the characteristic curve (eFuse or a
// measurement), not done here. The pad should not be driven digitally or pulled (gpio::input
// without pulls, or an analog source); the self-test drives it on purpose.
//
// Registers and sequence: ESP-IDF v6.0 esp_hal_ana_conv/esp32s3/include/hal/adc_ll.h
// (adc_oneshot_ll_*, adc_ll_set_controller RTC, adc_ll_calibration_*), adc_oneshot_hal.c,
// adc_hal_common.c (self-calibration), hal/esp32s3/include/hal/sar_ctrl_ll.h (power on:
// SARADC_CLK_EN, FORCE_XPD_SAR 3), regi2c_ctrl_ll.h (the analog bus to the SAR block),
// soc/regi2c_saradc.h (block I2C_SAR_ADC 0x69, host 1: INITIAL_CODE low/high registers 0/1, DREF
// register 2 bits 6..4, ENCAL_GND register 7 bit 5), soc/sens_reg.h (SENS base 0x60008800:
// SAR_READER1_CTRL 0x00, MEAS1_CTRL2 0x0C, MEAS1_MUX 0x10, ATTEN1 0x14, POWER_XPD_SAR 0x3C,
// SLAVE_ADDR1 0x40, PERI_CLK_GATE_CONF 0x104), rtc_cntl_reg.h (ANA_CONF SAR_I2C_PU bit 22),
// soc/esp32s3 adc_channel.h (ADC1 channel n on GPIO n+1).
#pragma once

#include <array>
#include <cstdint>

#include "rtos/port/esp32s3/gpio.hpp"
#include "rtos/port/esp32s3/registers.hpp"

extern "C" void rom_i2c_writeReg_Mask(std::uint8_t block, std::uint8_t host_id, std::uint8_t reg, std::uint8_t msb,
                                      std::uint8_t lsb, std::uint8_t data);

namespace rtos::port::esp32s3::adc {

enum class Atten : std::uint8_t { db0 = 0, db2_5 = 1, db6 = 2, db12 = 3 };

/// The self-calibration's result from its ten binary-search results: the mean without the
/// smallest and the largest, rounded as adc_hal_self_calibration does (up when the remainder of
/// the division by 8 is 4 or more).
[[nodiscard]] constexpr std::uint32_t calibration_code(const std::array<std::uint32_t, 10>& codes) noexcept {
    std::uint32_t sum = 0, lo = codes[0], hi = codes[0];
    for (const std::uint32_t c : codes) {
        sum += c;
        lo = c < lo ? c : lo;
        hi = c > hi ? c : hi;
    }
    const std::uint32_t rest = sum - lo - hi;
    return rest % 8 < 4 ? rest / 8 : rest / 8 + 1;
}

/// The binary search of one calibration run (adc_hal_self_calibration): `reads_zero(code)` is the
/// conversion of internal ground with that initial code; the result is the code where the
/// reading turns 0.
template <class ReadsZero>
[[nodiscard]] constexpr std::uint32_t search_code(ReadsZero reads_zero) noexcept {
    std::uint32_t hi = 4096, lo = 0, code = (hi + lo) / 2;
    bool zero = reads_zero(code);
    while (hi - lo > 1) {
        if (zero) {
            hi = code;
        } else {
            lo = code;
        }
        code = (hi + lo) / 2;
        zero = reads_zero(code);
        if (hi - lo == 1) {
            code += 1;
            zero = reads_zero(code);
        }
    }
    return code;
}

namespace detail {
inline constexpr std::uintptr_t sens = 0x6000'8800;
inline constexpr std::uintptr_t reader1_ctrl = sens + 0x00, meas1_ctrl2 = sens + 0x0C, meas1_mux = sens + 0x10,
                                atten1 = sens + 0x14, power_xpd_sar = sens + 0x3C, slave_addr1 = sens + 0x40,
                                peri_clk_gate_conf = sens + 0x104;
// MEAS1_CTRL2
inline constexpr std::uint32_t data_mask = 0xFFFF, done = 1u << 16, start = 1u << 17, start_force = 1u << 18,
                               en_pad_force = 1u << 31;
inline constexpr unsigned en_pad_shift = 19;
inline constexpr std::uint32_t en_pad_mask = 0xFFFu << en_pad_shift;
inline constexpr std::uint32_t dig_force = 1u << 31;           // MEAS1_MUX
inline constexpr std::uint32_t data_inv = 1u << 28;            // READER1_CTRL; SAR1_CLK_DIV [7:0]
inline constexpr std::uint32_t meas_status_mask = 0xFFu << 22;  // SLAVE_ADDR1
inline constexpr std::uint32_t force_xpd_sar_on = 3u << 29, saradc_clk_en = 1u << 30;
inline constexpr std::uintptr_t ana_config = 0x6000'E044, ana_config2 = 0x6000'E048, rtc_ana_conf = 0x6000'8034;
inline constexpr std::uint32_t i2c_sar = 1u << 18, ana_sar_cfg2 = 1u << 16, sar_i2c_pu = 1u << 22;
inline constexpr std::uint8_t block = 0x69, host = 1;

inline volatile std::uint32_t& at(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }
inline void bus(std::uint8_t reg, std::uint8_t msb, std::uint8_t lsb, std::uint8_t value) noexcept {
    rom_i2c_writeReg_Mask(block, host, reg, msb, lsb, value);
}
inline void set_code(std::uint32_t code) noexcept {
    bus(1, 3, 0, static_cast<std::uint8_t>(code >> 8));
    bus(0, 7, 0, static_cast<std::uint8_t>(code & 0xFF));
}
/// RTC controller, software start, one channel (0x...: en_pad bitmap, 0 = none) at an attenuation.
inline void select(std::uint32_t pads, unsigned channel, Atten a) noexcept {
    at(meas1_mux) = at(meas1_mux) & ~dig_force;
    at(reader1_ctrl) = (at(reader1_ctrl) & ~(data_inv | 0xFFu)) | 1u;  // SAR1_CLK_DIV 1, not inverted
    at(atten1) = (at(atten1) & ~(3u << (2 * channel))) | std::uint32_t(a) << (2 * channel);
    at(meas1_ctrl2) = (at(meas1_ctrl2) & ~en_pad_mask) | pads << en_pad_shift | start_force | en_pad_force;
}
/// One conversion: wait until the controller is idle, START 0 -> 1, wait for DONE.
inline std::uint32_t convert() noexcept {
    while ((at(slave_addr1) & meas_status_mask) != 0) {
    }
    at(meas1_ctrl2) = at(meas1_ctrl2) & ~start;
    at(meas1_ctrl2) = at(meas1_ctrl2) | start;
    while ((at(meas1_ctrl2) & done) == 0) {
    }
    return at(meas1_ctrl2) & data_mask;
}
}  // namespace detail

/// Power, clocks and the analog bus for the SAR ADCs (s_sar_power_acquire, adc_ll_calibration_init:
/// DREF 4). Once, before the channels' init.
inline void enable() noexcept {
    using namespace detail;
    at(ana_config) = at(ana_config) & ~i2c_sar;
    at(ana_config2) = at(ana_config2) | ana_sar_cfg2;
    at(rtc_ana_conf) = at(rtc_ana_conf) | sar_i2c_pu;
    at(peri_clk_gate_conf) = at(peri_clk_gate_conf) | saradc_clk_en;
    at(power_xpd_sar) = at(power_xpd_sar) | force_xpd_sar_on;
    bus(2, 6, 4, 4);  // ADC_SAR1_DREF
}

/// The initial code for an attenuation by self-calibration (adc_hal_self_calibration with the
/// internal ground).
inline std::uint32_t self_calibrate(Atten a) noexcept {
    using namespace detail;
    select(0, 0, a);  // no pad: the hardware takes channel 0's attenuation
    bus(7, 5, 5, 1);  // ENCAL_GND
    std::array<std::uint32_t, 10> codes{};
    for (auto& c : codes) {
        c = search_code([](std::uint32_t code) {
            set_code(code);
            return convert() == 0;
        });
    }
    bus(7, 5, 5, 0);
    return calibration_code(codes);
}

}  // namespace rtos::port::esp32s3::adc

namespace rtos::port::esp32s3 {

struct AdcConfig {
    std::uint8_t channel;                   ///< ADC1 channel 0..9 = GPIO1..10
    adc::Atten atten = adc::Atten::db12;
};

template <AdcConfig Config>
class Adc1 {
    static_assert(Config.channel < 10, "ADC1 channels: 0..9 (GPIO1..10)");

public:
    static constexpr gpio::Pin pin{static_cast<std::uint8_t>(Config.channel + 1)};

    /// The attenuation's initial code by self-calibration (adc::enable() first).
    static void init() noexcept { code_ = adc::self_calibrate(Config.atten); }

    /// One 12-bit conversion of the channel.
    [[nodiscard]] static std::uint16_t read() noexcept {
        adc::detail::set_code(code_);
        adc::detail::select(1u << Config.channel, Config.channel, Config.atten);
        return static_cast<std::uint16_t>(adc::detail::convert() & 0xFFF);
    }

    [[nodiscard]] static std::uint32_t calibration() noexcept { return code_; }

private:
    static inline std::uint32_t code_ = 0;
};

}  // namespace rtos::port::esp32s3
