// SPDX-License-Identifier: MIT
//
// ESP32-S3 SAR ADC1 and ADC2, one conversion at a time (ESP-IDF's "oneshot" mode on the RTC
// controller): 12-bit readings of GPIO1..10 (ADC1 channels 0..9) and GPIO11..20 (ADC2 channels
// 0..9; GPIO19/20 are USB D-/D+). ADC2 is shared with Wi-Fi through an arbiter with ESP-IDF's
// default priorities (Wi-Fi first): its read() returns an empty optional when the conversion was
// not ours (the result's flag bits [14:13]).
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
// soc/esp32s3 adc_channel.h (ADC1 channel n on GPIO n+1, ADC2 channel n on GPIO n+11). ADC2:
// SAR_READER2_CTRL 0x24, MEAS2_CTRL2 0x30, MEAS2_MUX 0x34, ATTEN2 0x38, analog bus INITIAL_CODE
// registers 4/3, DREF register 5, ENCAL_GND register 7 bit 7; the arbiter APB_SARADC
// APB_ADC_ARB_CTRL 0x60040038 (apb_saradc_reg.h, adc_hal_common.c adc_hal_arbiter_config,
// adc_types_private.h ADC_ARBITER_CONFIG_DEFAULT, adc_oneshot_hal.c).
#pragma once

#include <array>
#include <cstdint>
#include <optional>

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
inline constexpr std::uintptr_t slave_addr1 = sens + 0x40, power_xpd_sar = sens + 0x3C,
                                peri_clk_gate_conf = sens + 0x104;
/// Per unit: SAR_READERn_CTRL, SAR_MEASn_CTRL2, SAR_MEASn_MUX, SAR_ATTENn; the analog bus
/// registers of INITIAL_CODE high/low and DREF, ENCAL_GND's bit in register 7.
struct UnitRegs {
    std::uintptr_t reader_ctrl, ctrl2, mux, atten;
    std::uint32_t data_inv;
    std::uint8_t code_high, code_low, dref, encal_gnd_bit;
};
inline constexpr std::array<UnitRegs, 2> units{{
    {sens + 0x00, sens + 0x0C, sens + 0x10, sens + 0x14, 1u << 28, 1, 0, 2, 5},
    {sens + 0x24, sens + 0x30, sens + 0x34, sens + 0x38, 1u << 29, 4, 3, 5, 7},
}};
// MEASn_CTRL2 (the same layout for both units)
inline constexpr std::uint32_t data_mask = 0xFFFF, done = 1u << 16, start = 1u << 17, start_force = 1u << 18,
                               en_pad_force = 1u << 31;
inline constexpr unsigned en_pad_shift = 19;
inline constexpr std::uint32_t en_pad_mask = 0xFFFu << en_pad_shift;
inline constexpr std::uint32_t dig_force = 1u << 31;           // MEAS1_MUX
inline constexpr std::uint32_t meas_status_mask = 0xFFu << 22;  // SLAVE_ADDR1
/// ADC2's result: the arbiter's flag [14:13] (0 valid; the controller was not selected, or lost
/// the unit to a higher priority one)
inline constexpr std::uint32_t adc2_flag_mask = 3u << 13;
inline constexpr std::uint32_t force_xpd_sar_on = 3u << 29, saradc_clk_en = 1u << 30;
inline constexpr std::uintptr_t ana_config = 0x6000'E044, ana_config2 = 0x6000'E048, rtc_ana_conf = 0x6000'8034;
inline constexpr std::uint32_t i2c_sar = 1u << 18, ana_sar_cfg2 = 1u << 16, sar_i2c_pu = 1u << 22;
inline constexpr std::uint8_t block = 0x69, host = 1;
// APB_SARADC (0x60040000): APB_ADC_ARB_CTRL (0x38), its bus clock and reset (SYSTEM PERIP_CLK_EN0 /
// PERIP_RST_EN0 APB_SARADC [28])
inline constexpr std::uintptr_t arb_ctrl = 0x6004'0038, perip_clk_en0 = 0x600C'0018, perip_rst_en0 = 0x600C'0020;
inline constexpr std::uint32_t apb_saradc_gate = 1u << 28;
/// ADC_ARBITER_CONFIG_DEFAULT through adc_hal_arbiter_config: fixed priorities (FIX_PRIORITY [12]),
/// Wi-Fi 2 [11:10], RTC 1 [9:8], digital 0 [7:6]; adc_ll_set_arbiter_priority's force bits for
/// those (RTC 1 is not above Wi-Fi 2: WIFI_FORCE [4]).
inline constexpr std::uint32_t arb_default = 1u << 12 | 2u << 10 | 1u << 8 | 0u << 6 | 1u << 4;

inline volatile std::uint32_t& at(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }
inline void bus(std::uint8_t reg, std::uint8_t msb, std::uint8_t lsb, std::uint8_t value) noexcept {
    rom_i2c_writeReg_Mask(block, host, reg, msb, lsb, value);
}
inline void set_code(unsigned unit, std::uint32_t code) noexcept {
    bus(units[unit].code_high, 3, 0, static_cast<std::uint8_t>(code >> 8));
    bus(units[unit].code_low, 7, 0, static_cast<std::uint8_t>(code & 0xFF));
}
/// RTC controller (ADC2: through the arbiter), software start, one channel (`pads`: en_pad bitmap,
/// 0 = none) at an attenuation.
inline void select(unsigned unit, std::uint32_t pads, unsigned channel, Atten a) noexcept {
    const UnitRegs& u = units[unit];
    if (unit == 0) {
        at(u.mux) = at(u.mux) & ~dig_force;
    } else {
        at(arb_ctrl) = arb_default;
    }
    at(u.reader_ctrl) = (at(u.reader_ctrl) & ~(u.data_inv | 0xFFu)) | 1u;  // SARn_CLK_DIV 1, not inverted
    at(u.atten) = (at(u.atten) & ~(3u << (2 * channel))) | std::uint32_t(a) << (2 * channel);
    at(u.ctrl2) = (at(u.ctrl2) & ~en_pad_mask) | pads << en_pad_shift | start_force | en_pad_force;
}
/// One conversion: (ADC1) wait until the controller is idle, START 0 -> 1, wait for DONE; the
/// raw 16-bit result.
inline std::uint32_t convert(unsigned unit) noexcept {
    const UnitRegs& u = units[unit];
    if (unit == 0) {
        while ((at(slave_addr1) & meas_status_mask) != 0) {
        }
    }
    at(u.ctrl2) = at(u.ctrl2) & ~start;
    at(u.ctrl2) = at(u.ctrl2) | start;
    while ((at(u.ctrl2) & done) == 0) {
    }
    return at(u.ctrl2) & data_mask;
}
}  // namespace detail

/// Power, clocks and the analog bus for the SAR ADCs (s_sar_power_acquire, adc_ll_calibration_init:
/// DREF 4 for both units; APB_SARADC's clock for ADC2's arbiter). Once, before the channels' init.
inline void enable() noexcept {
    using namespace detail;
    at(ana_config) = at(ana_config) & ~i2c_sar;
    at(ana_config2) = at(ana_config2) | ana_sar_cfg2;
    at(rtc_ana_conf) = at(rtc_ana_conf) | sar_i2c_pu;
    at(peri_clk_gate_conf) = at(peri_clk_gate_conf) | saradc_clk_en;
    at(power_xpd_sar) = at(power_xpd_sar) | force_xpd_sar_on;
    if ((at(perip_clk_en0) & apb_saradc_gate) == 0) {
        at(perip_clk_en0) = at(perip_clk_en0) | apb_saradc_gate;
        at(perip_rst_en0) = at(perip_rst_en0) | apb_saradc_gate;
        at(perip_rst_en0) = at(perip_rst_en0) & ~apb_saradc_gate;
    }
    bus(units[0].dref, 6, 4, 4);  // ADC_SAR1_DREF
    bus(units[1].dref, 6, 4, 4);  // ADC_SAR2_DREF
}

/// The initial code of a unit (0: ADC1, 1: ADC2) for an attenuation by self-calibration
/// (adc_hal_self_calibration with the internal ground).
inline std::uint32_t self_calibrate(unsigned unit, Atten a) noexcept {
    using namespace detail;
    const std::uint8_t gnd = units[unit].encal_gnd_bit;
    select(unit, 0, 0, a);  // no pad: the hardware takes channel 0's attenuation
    bus(7, gnd, gnd, 1);    // ADC_SARn_ENCAL_GND
    std::array<std::uint32_t, 10> codes{};
    for (auto& c : codes) {
        c = search_code([unit](std::uint32_t code) {
            set_code(unit, code);
            return (convert(unit) & 0xFFF) == 0;
        });
    }
    bus(7, gnd, gnd, 0);
    return calibration_code(codes);
}

}  // namespace rtos::port::esp32s3::adc

namespace rtos::port::esp32s3 {

struct AdcConfig {
    std::uint8_t channel;                   ///< ADC1 channel 0..9 = GPIO1..10, ADC2 0..9 = GPIO11..20
    adc::Atten atten = adc::Atten::db12;
};

/// One channel of SAR ADC `Unit` (1 or 2).
template <unsigned Unit, AdcConfig Config>
class AdcChannel {
    static_assert(Unit == 1 || Unit == 2, "SAR ADC units: 1 and 2");
    static_assert(Config.channel < 10, "ADC channels: 0..9 (ADC1 GPIO1..10, ADC2 GPIO11..20)");
    static constexpr unsigned unit = Unit - 1;

public:
    static constexpr gpio::Pin pin{static_cast<std::uint8_t>(Config.channel + 1 + 10 * unit)};

    /// The attenuation's initial code by self-calibration (adc::enable() first).
    static void init() noexcept { code_ = adc::self_calibrate(unit, Config.atten); }

    /// One 12-bit conversion of the channel. ADC2: empty if its arbiter gave the conversion to
    /// another controller (Wi-Fi's power detector).
    [[nodiscard]] static auto read() noexcept {
        adc::detail::set_code(unit, code_);
        adc::detail::select(unit, 1u << Config.channel, Config.channel, Config.atten);
        const std::uint32_t raw = adc::detail::convert(unit);
        if constexpr (Unit == 1) {
            return static_cast<std::uint16_t>(raw & 0xFFF);
        } else {
            return (raw & adc::detail::adc2_flag_mask) == 0 ? std::optional<std::uint16_t>(raw & 0xFFF)
                                                            : std::optional<std::uint16_t>();
        }
    }

    [[nodiscard]] static std::uint32_t calibration() noexcept { return code_; }

private:
    static inline std::uint32_t code_ = 0;
};

template <AdcConfig Config>
using Adc1 = AdcChannel<1, Config>;
/// ADC2 shares its unit with Wi-Fi through an arbiter (Wi-Fi first): read() can come back empty
/// while Wi-Fi runs.
template <AdcConfig Config>
using Adc2 = AdcChannel<2, Config>;

}  // namespace rtos::port::esp32s3
