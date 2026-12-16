// SPDX-License-Identifier: MIT
//
// ESP32-S3 on-chip temperature sensor: the die temperature in tenths of a degree Celsius.
//
//   using Die = TemperatureSensor<{.min_c = -10, .max_c = 80}>;
//   Die::enable();                      // power, clocks, the measuring range; 300 us to settle
//   auto t = Die::tenths_c();           // e.g. 431 = 43.1 C (nothing if the sensor did not answer)
//
// The sensor measures through a DAC offset that sets its range; each range has its own accuracy
// (temperature_sensor_periph.c: -10..80 C within 1 C, wider ones within 2 or 3 C). The range is
// chosen at compile time as ESP-IDF's temperature_sensor_choose_best_range does it: the most
// accurate one that holds [min_c, max_c]. Reading: TSENS_DUMP_OUT, wait for TSENS_READY, the 8-bit
// raw value; celsius = 0.4386 raw - 27.88 offset - 20.52 (temperature_sensor_ll.h), minus the
// chip's calibration from eFuse (TEMP_CALIB, tenths, sign bit 8; only with block version 1 or
// more).
//
// Registers and sequence: ESP-IDF v6.0 esp_hal_ana_conv/esp32s3/include/hal/temperature_sensor_ll.h,
// esp_hw_support/sar_tsens_ctrl.c (temperature_sensor_power_acquire), adc_share_hw_ctrl.c
// (adc_apb_periph_claim: APB_SARADC clock, SYSTEM_PERIP_CLK_EN0/RST_EN0 bit 28),
// hal/esp32s3/include/hal/regi2c_ctrl_ll.h (regi2c_ctrl_ll_i2c_sar_periph_enable: ANA_CONFIG bit
// 18 cleared, ANA_CONFIG2 bit 16 set), soc/regi2c_saradc.h (block I2C_SAR_ADC 0x69, host 1, TSENS_DAC
// register 6 bits 3..0), soc/sens_reg.h (SENS base 0x60008800: SAR_TSENS_CTRL 0x50, CTRL2 0x54,
// SAR_PERI_CLK_GATE_CONF 0x104 / SAR_PERI_RESET_CONF 0x108 bit 29), efuse_reg.h (TEMP_CALIB in
// RD_SYS_PART1_DATA4 [12:4]).
#pragma once

#include <array>
#include <cstdint>
#include <optional>

#include "rtos/port/esp32s3/clock.hpp"
#include "rtos/port/esp32s3/registers.hpp"

extern "C" void rom_i2c_writeReg_Mask(std::uint8_t block, std::uint8_t host_id, std::uint8_t reg, std::uint8_t msb,
                                      std::uint8_t lsb, std::uint8_t data);

namespace rtos::port::esp32s3::tsens {

/// A measuring range (temperature_sensor_periph.c): DAC offset, its register value, limits, error.
struct Range {
    std::int8_t offset;
    std::uint8_t dac;
    std::int16_t min_c, max_c;
    std::uint8_t error_c;
};
inline constexpr std::array<Range, 5> ranges{{
    {-2, 5, 50, 125, 3},
    {-1, 7, 20, 100, 2},
    {0, 15, -10, 80, 1},
    {1, 11, -30, 50, 2},
    {2, 10, -40, 20, 3},
}};

/// The most accurate range holding [min_c, max_c] (temperature_sensor_choose_best_range: sorted by
/// error, the first that fits); index into `ranges`, -1 if none does.
[[nodiscard]] constexpr int best_range(int min_c, int max_c) noexcept {
    int best = -1;
    for (int i = 0; i < static_cast<int>(ranges.size()); ++i) {
        const Range& r = ranges[static_cast<std::size_t>(i)];
        if (min_c >= r.min_c && max_c <= r.max_c && (best < 0 || r.error_c < ranges[static_cast<std::size_t>(best)].error_c)) {
            best = i;
        }
    }
    return best;
}

/// The eFuse calibration in tenths of a degree (temperature_sensor_ll_load_calib_param): 0 with
/// block version 0.
[[nodiscard]] constexpr std::int32_t calibration_tenths(std::uint32_t part1_data4) noexcept {
    if ((part1_data4 & 3u) == 0) {
        return 0;
    }
    const std::uint32_t cal = (part1_data4 >> 4) & 0x1FFu;
    const auto magnitude = static_cast<std::int32_t>(cal & 0xFFu);
    return (cal & 0x100u) != 0 ? -magnitude : magnitude;
}

/// Tenths of a degree from a raw reading: (0.4386 raw - 27.88 offset - 20.52) * 10 - calibration,
/// rounded to the nearest tenth.
[[nodiscard]] constexpr std::int32_t tenths_c(std::uint32_t raw, int offset, std::int32_t calibration) noexcept {
    const std::int32_t x = 4386 * static_cast<std::int32_t>(raw) - 278'800 * offset - 205'200;  // 1/10000 C
    return (x >= 0 ? x + 500 : x - 500) / 1000 - calibration;
}

namespace detail {
inline constexpr std::uintptr_t sens = 0x6000'8800;
inline constexpr std::uintptr_t tsens_ctrl = sens + 0x50, tsens_ctrl2 = sens + 0x54, peri_clk_gate_conf = sens + 0x104,
                                peri_reset_conf = sens + 0x108;
inline constexpr std::uint32_t dump_out = 1u << 24, power_up_force = 1u << 23, power_up = 1u << 22, ready = 1u << 8;
inline constexpr std::uint32_t xpd_force_mask = 3u << 12, xpd_force_on = 1u << 12;
inline constexpr std::uint32_t tsens_clk_en = 1u << 29, tsens_reset = 1u << 29;
inline constexpr std::uintptr_t ana_config = 0x6000'E044, ana_config2 = 0x6000'E048;
inline constexpr std::uint32_t i2c_sar = 1u << 18, ana_sar_cfg2 = 1u << 16;
inline constexpr std::uintptr_t perip_clk_en0 = 0x600C'0018, perip_rst_en0 = 0x600C'0020;
inline constexpr std::uint32_t apb_saradc = 1u << 28;
inline constexpr std::uint8_t i2c_sar_adc = 0x69, host_id = 1, tsens_dac_reg = 6;
inline volatile std::uint32_t& at(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }
}  // namespace detail

}  // namespace rtos::port::esp32s3::tsens

namespace rtos::port::esp32s3 {

struct TemperatureConfig {
    std::int16_t min_c = -10;  ///< the range the readings must cover
    std::int16_t max_c = 80;
};

template <TemperatureConfig Config>
class TemperatureSensor {
    static constexpr int index = tsens::best_range(Config.min_c, Config.max_c);
    static_assert(Config.min_c < Config.max_c && index >= 0, "temperature range: within -40..125 C, one of the sensor's ranges");

public:
    static constexpr tsens::Range range = tsens::ranges[static_cast<std::size_t>(index)];

    /// Power, clocks, the analog bus to the SAR block, the range's DAC; waits the 300 us the
    /// sensor needs (temperature_sensor_enable).
    static void enable() noexcept {
        using namespace tsens::detail;
        at(ana_config) = at(ana_config) & ~i2c_sar;
        at(ana_config2) = at(ana_config2) | ana_sar_cfg2;
        at(perip_clk_en0) = at(perip_clk_en0) | apb_saradc;
        at(perip_rst_en0) = at(perip_rst_en0) | apb_saradc;
        at(perip_rst_en0) = at(perip_rst_en0) & ~apb_saradc;
        at(peri_clk_gate_conf) = at(peri_clk_gate_conf) | tsens_clk_en;
        at(peri_reset_conf) = at(peri_reset_conf) | tsens_reset;
        at(peri_reset_conf) = at(peri_reset_conf) & ~tsens_reset;
        at(tsens_ctrl) = at(tsens_ctrl) | power_up_force | power_up;
        at(tsens_ctrl2) = (at(tsens_ctrl2) & ~xpd_force_mask) | xpd_force_on;
        rom_i2c_writeReg_Mask(i2c_sar_adc, host_id, tsens_dac_reg, 3, 0, range.dac);
        const std::uint32_t t0 = systimer::now32();
        while (systimer::now32() - t0 < 300 * (systimer::hz / 1'000'000)) {
        }
    }

    /// One raw reading (TSENS_OUT, 8 bits); nothing if the sensor is not ready within 1 ms (not
    /// enabled).
    [[nodiscard]] static std::optional<std::uint32_t> raw() noexcept {
        using namespace tsens::detail;
        at(tsens_ctrl) = at(tsens_ctrl) | dump_out;
        const std::uint32_t t0 = systimer::now32();
        bool done = false;
        while (!(done = (at(tsens_ctrl) & ready) != 0) && systimer::now32() - t0 < systimer::hz / 1000) {
        }
        const std::uint32_t value = at(tsens_ctrl) & 0xFFu;
        at(tsens_ctrl) = at(tsens_ctrl) & ~dump_out;
        if (!done) {
            return std::nullopt;
        }
        return value;
    }

    /// The die temperature in tenths of a degree Celsius.
    [[nodiscard]] static std::optional<std::int32_t> tenths_c() noexcept {
        const auto r = raw();
        if (!r) {
            return std::nullopt;
        }
        return tsens::tenths_c(*r, range.offset,
                               tsens::calibration_tenths(tsens::detail::at(clock::efuse_reg::rd_sys_part1_data4)));
    }
};

}  // namespace rtos::port::esp32s3
