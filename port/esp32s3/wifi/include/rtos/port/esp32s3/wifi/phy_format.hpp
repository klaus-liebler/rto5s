// SPDX-License-Identifier: MIT
//
// Encodings of the ESP32-S3's RF PHY (docs/esp32s3-wifi-hw/phy.md), shared by the own PHY
// functions (port/esp32s3/wifi/src/phy_*.cpp) and their host tests.
#pragma once

#include <array>
#include <cstdint>

namespace rtos::port::esp32s3::wifi::phy_format {

/// The RF PLL's divider for a channel frequency: integer part and two fraction bytes of
/// 4 * f / (3 * f_xtal) - 32, with f = mhz * 1000 + offset_khz in kHz (the reference is three
/// quarters of the crystal). Each step truncates towards zero, as the hardware's sigma-delta
/// modulator words expect. xtal_code: 1 = 26 MHz, 2 = 32 MHz, otherwise 40 MHz.
constexpr std::array<std::uint8_t, 3> rfpll_divider(std::uint32_t mhz, std::uint8_t xtal_code,
                                                    std::int16_t offset_khz) noexcept {
    const std::int32_t xtal_mhz = xtal_code == 1 ? 26 : (xtal_code == 2 ? 32 : 40);
    const std::int32_t ref = xtal_mhz * 3000;
    const std::int32_t f4 = static_cast<std::int32_t>(mhz * 1000u * 4u) + offset_khz * 4;
    std::int32_t rest = f4 - ref * 32;
    std::array<std::uint8_t, 3> out{};
    for (std::size_t i = 0; i < out.size(); ++i) {
        out[i] = static_cast<std::uint8_t>(rest / ref);
        rest = (rest - out[i] * ref) * 256;
    }
    return out;
}

/// The TX gain steps libphy puts into phy_param at the start (tx_gain_set): per step a gain
/// code byte (phy_param 0x0E + i), a 16-bit gain word (0x20 + 2 i) and the step's power in
/// 0.25 dB relative to the reference step (0x44 + 2 i; reference index at 0x20C). Two sets:
/// chip package version 1, and all others. Values from libphy's rodata (phy_tx_gain.o).
struct TxGainSteps {
    std::array<std::uint8_t, 18> code;
    std::array<std::uint16_t, 18> word;
    std::array<std::int16_t, 18> power;  // relative to power[reference]
    std::uint8_t reference;
};

consteval TxGainSteps tx_gain_steps(bool package1) {
    constexpr std::array<std::uint8_t, 18> code_pkg1 = {127, 127, 127, 127, 111, 95, 79, 75, 71,
                                                       55,  54,  67,  51,  50,  19, 6,  3,  2};
    constexpr std::array<std::uint8_t, 18> code = {127, 127, 127, 127, 127, 111, 95, 107, 119,
                                                  87,  115, 82,  81,  49,  48,  32, 16,  0};
    constexpr std::array<std::uint16_t, 18> word_pkg1 = {32, 256, 128};
    constexpr std::array<std::uint16_t, 18> word = {160, 32, 256, 128};
    constexpr std::array<std::int16_t, 18> power_pkg1 = {40, 32,  24,  16,  12,  6,   0,    -10,  -24,
                                                         -31, -40, -47, -55, -64, -79, -88, -103, -112};
    constexpr std::array<std::int16_t, 18> power = {48,  40,  32,  24,  16,  12,   6,    0,    -7,
                                                    -16, -30, -53, -63, -78, -99, -110, -124, -148};
    TxGainSteps t{package1 ? code_pkg1 : code, package1 ? word_pkg1 : word, package1 ? power_pkg1 : power,
                  static_cast<std::uint8_t>(package1 ? 6 : 8)};
    const std::int16_t ref = t.power[t.reference];
    for (auto& p : t.power) {
        p = static_cast<std::int16_t>(p - ref);
    }
    return t;
}

/// An RX gain table (libphy's gen_rx_gain_table): 16-bit entries, two per word (even entry in the
/// low half), for the gains `first`..`max` in 1 dB steps. Each entry: the LNA/mixer code of the
/// current stage in bits 8..15, the VGA's coarse step (gain / 6, a code from `vga`) times 8 plus
/// the fine step (gain % 6) below. The gain restarts at the next stage's start when it reaches the
/// current stage's end (stage start + stage span), skipping stages with span 0. `entries` is the
/// index of the last entry written (85 if the table would exceed 127 entries).
struct RxGainTable {
    std::array<std::uint32_t, 64> words;
    std::uint8_t entries;
};

struct RxGainStages {
    std::array<std::uint8_t, 9> code;   // LNA/mixer code per stage
    std::array<std::int8_t, 15> span;   // gain span per stage (0: skip)
    std::array<std::uint8_t, 15> start;  // first gain per stage
};

consteval RxGainTable rx_gain_table(const RxGainStages& s, unsigned max) {
    constexpr std::array<std::uint16_t, 5> vga = {0, 1, 5, 13, 29};
    constexpr unsigned stages = 9;
    RxGainTable t{};
    unsigned g = s.start[0];
    unsigned j = 0;
    for (unsigned k = 0;; ++k, ++g) {
        if (static_cast<int>(g) == s.span[j] + static_cast<std::int8_t>(s.start[j]) && j < stages - 1) {
            do {
                ++j;
            } while (s.span[j] == 0 && j < stages - 1);
            g = s.start[j];
        }
        const unsigned q = g / 6;
        const auto entry = static_cast<std::uint16_t>((s.code[j] << 8) + ((vga[q] * 8) & 0xFFFF) + g - 6 * q);
        t.words[k / 2] |= k % 2 == 0 ? entry : static_cast<std::uint32_t>(entry) << 16;
        if (g > max) {
            t.entries = static_cast<std::uint8_t>(k);
            return t;
        }
        if (k + 1 == 127) {
            t.entries = 85;
            return t;
        }
    }
}

/// The two RX gain tables of the start (libphy's set_rx_gain_table, values from libphy's rodata,
/// phy_rx_gain.o): table 1 up to gain 22, table 0 up to gain 25.
inline constexpr RxGainStages rx_stages_1 = {{0xA0, 0x84, 0x86, 0xE2, 0xE8, 0xD0, 0xF4, 0xF8, 0xFE},
                                             {7, 9, 8, 5, 8, 12, 11, 7},
                                             {0, 0, 0, 0, 0, 0, 4, 8, 10}};
inline constexpr RxGainStages rx_stages_0 = {{0xA0, 0x84, 0x8E, 0xE8, 0xEE, 0xD2, 0xF2, 0xF8, 0xFE},
                                             {7, 13, 10, 5, 12, 8, 5, 9},
                                             {0, 0, 0, 0, 0, 0, 4, 4, 8}};

/// One of the temperature sensor's five ranges (docs/esp32s3-wifi-hw/phy.md, "Temperature
/// sensor"): the offset for ROM `code_to_temp`, the DAC (I2C_SAR_ADC register 6 bits 0..3) and
/// the temperatures it covers - libphy's `phy_tsens_attribute`, ESP-IDF's
/// `temperature_sensor_attributes`.
struct TsensRange {
    std::int8_t offset;
    std::uint8_t dac;
    std::int16_t min;
    std::int16_t max;
};
inline constexpr std::array<TsensRange, 5> tsens_ranges = {{
    {-2, 5, 50, 125},
    {-1, 7, 20, 100},
    {0, 15, -10, 80},
    {1, 11, -30, 50},
    {2, 10, -40, 20},
}};

/// The range index of DAC value `dac`; 5 for a value that is none of the five.
constexpr std::uint8_t tsens_index(std::uint8_t dac) {
    for (std::uint8_t i = 0; i < tsens_ranges.size(); ++i) {
        if (tsens_ranges[i].dac == dac) {
            return i;
        }
    }
    return 5;
}

/// The range of `index`. libphy reads past its table for index 5; here that is the reset range
/// (DAC 15, the board's value before any software writes it).
constexpr const TsensRange& tsens_range(unsigned index) { return tsens_ranges[index < 5 ? index : 2]; }

/// The DAC for `temperature` measured in range `index`: that range's if it covers the
/// temperature (`keep`), else 5 above 99, 7 above 79, 15 from -9, 11 from -29, 10 below.
struct TsensDac {
    std::uint8_t dac;
    bool keep;
};
constexpr TsensDac tsens_dac(std::int16_t temperature, unsigned index) {
    const TsensRange& r = tsens_range(index);
    if (temperature >= r.min && temperature <= r.max) {
        return {r.dac, true};
    }
    if (temperature > 99) {
        return {5, false};
    }
    if (temperature > 79) {
        return {7, false};
    }
    if (temperature >= -9) {
        return {15, false};
    }
    if (temperature >= -29) {
        return {11, false};
    }
    return {10, false};
}

/// The TX power correction (0.25 dB) for the temperature `now` against `reference`: above, the
/// difference / 5, else / 4 (both towards zero), one less below -12.
constexpr std::int8_t temp_to_power(std::int16_t now, std::int16_t reference) {
    const int d = static_cast<std::int16_t>(now - reference);
    if (d >= 1) {
        return static_cast<std::int8_t>(d / 5);
    }
    const int q = d / 4;
    return static_cast<std::int8_t>(static_cast<std::int8_t>(q) < -12 ? q - 1 : q);
}

}  // namespace rtos::port::esp32s3::wifi::phy_format
