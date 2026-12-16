// SPDX-License-Identifier: MIT
//
// The PHY's gain tables in rto5s's own code (docs/esp32s3-wifi-open.md, phase 4; facts in
// docs/esp32s3-wifi-hw/phy.md, "Gain tables"): computed at compile time, copied into phy_param at
// run time. They replace libphy's functions of the same name (port/esp32s3/wifi/phy/replaced.txt).
#include <algorithm>
#include <array>
#include <cstdint>

#include "rtos/port/esp32s3/wifi/phy_format.hpp"
#include "rtos/port/esp32s3/wifi/phy_param.hpp"

namespace {
namespace pf = rtos::port::esp32s3::wifi::phy_format;
namespace pp = rtos::port::esp32s3::wifi::phy_param_field;

constexpr pf::TxGainSteps tx_steps_pkg1 = pf::tx_gain_steps(true);
constexpr pf::TxGainSteps tx_steps = pf::tx_gain_steps(false);
constexpr pf::RxGainTable rx_table_1 = pf::rx_gain_table(pf::rx_stages_1, 22);
constexpr pf::RxGainTable rx_table_0 = pf::rx_gain_table(pf::rx_stages_0, 25);

volatile std::uint32_t& reg(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }
void field(std::uintptr_t a, unsigned shift, unsigned width, std::uint32_t value) noexcept {
    const std::uint32_t mask = ((1u << width) - 1u) << shift;
    reg(a) = (reg(a) & ~mask) | ((value << shift) & mask);
}
inline constexpr std::uintptr_t agc = 0x6001'C000;
inline constexpr std::uintptr_t fe = 0x6000'6000;
}  // namespace

extern "C" {
void set_rf_freq_offset(std::uint8_t xtal_code, std::uint16_t mhz, std::int16_t offset_khz) noexcept;
void set_rx_gain_param(unsigned table, void* flags, std::uint8_t* codes, unsigned entries, std::uint32_t* words,
                       unsigned stages);
void wr_rx_gain_mem(unsigned table, unsigned count, const std::uint8_t* entries, void* mem, void* table_c,
                    void* table_a, unsigned last, const std::uint32_t* words);
}

extern "C" {

/// The TX gain steps of the chip's package into phy_param.
void tx_gain_set() noexcept {
    const pf::TxGainSteps& t = pp::get<std::uint8_t>(pp::chip_pkg) == 1 ? tx_steps_pkg1 : tx_steps;
    for (std::size_t i = 0; i < t.code.size(); ++i) {
        pp::put<std::uint8_t>(pp::tx_gain_code + i, t.code[i]);
        pp::put<std::uint16_t>(pp::tx_gain_word + 2 * i, t.word[i]);
        pp::put<std::int16_t>(pp::tx_gain_power + 2 * i, t.power[i]);
    }
    pp::put<std::uint8_t>(pp::tx_gain_reference, t.reference);
}

/// The RX gain tables: once (flags bit 9) the two tables (computed at compile time) calibrated at
/// `mhz` (set_rx_gain_param) and written into the gain memory; always the AGC limits from their
/// sizes. `stage` picks the stage code of table 0 stored at phy_param 0x0F1 (from the end).
void set_rx_gain_table(std::uint16_t mhz, std::uint8_t stage) noexcept {
    const unsigned from_end = 9u - stage;
    pp::put<std::uint8_t>(pp::rx_gain_entry, pf::rx_stages_0.code[from_end - 1]);
    if ((pp::get<std::uint32_t>(pp::flags) & (1u << 9)) == 0) {
        std::array<std::uint32_t, 50> words_1;
        std::array<std::uint32_t, 50> words_0;
        std::copy_n(rx_table_1.words.begin(), words_1.size(), words_1.begin());
        std::copy_n(rx_table_0.words.begin(), words_0.size(), words_0.begin());
        auto codes_1 = pf::rx_stages_1.code;
        auto codes_0 = pf::rx_stages_0.code;
        pp::put<std::uint8_t>(pp::rx_gain_last_1, std::min<std::uint8_t>(rx_table_1.entries, 76));
        pp::put<std::uint8_t>(pp::rx_gain_last, std::min<std::uint8_t>(rx_table_0.entries, 82));
        const auto xtal = pp::get<std::uint8_t>(pp::xtal_code);
        set_rf_freq_offset(xtal, mhz, 0);
        set_rx_gain_param(1, phy_param + pp::flags, codes_1.data(), pp::get<std::uint8_t>(pp::rx_gain_last_1) + 1u,
                          words_1.data(), 9);
        set_rf_freq_offset(xtal, mhz, 0);
        set_rx_gain_param(0, phy_param + pp::flags, codes_0.data(), pp::get<std::uint8_t>(pp::rx_gain_last) + 1u,
                          words_0.data(), from_end);
        wr_rx_gain_mem(1, 0, codes_1.data(), phy_param + pp::rx_gain_mem_1, phy_param + pp::rx_gain_table_c,
                       phy_param + pp::rx_gain_table_a,
                       static_cast<std::uint8_t>(pp::get<std::uint8_t>(pp::rx_gain_last_1) + 1), words_1.data());
        wr_rx_gain_mem(0, 0, codes_0.data(), phy_param + pp::rx_gain_table_b, phy_param + pp::rx_gain_table_c,
                       phy_param + pp::rx_gain_table_a,
                       static_cast<std::uint8_t>(pp::get<std::uint8_t>(pp::rx_gain_last) + 1), words_0.data());
        pp::put<std::uint32_t>(pp::flags, pp::get<std::uint32_t>(pp::flags) | (1u << 9));
    }
    const auto last_0 = pp::get<std::uint8_t>(pp::rx_gain_last);
    const auto last_1 = pp::get<std::uint8_t>(pp::rx_gain_last_1);
    field(agc + 0x02C, 8, 7, last_0);
    field(agc + 0x13C, 18, 7, std::min<unsigned>(last_0, 76));
    field(agc + 0x0D0, 17, 8, 0x53);
    field(0x6001'1848, 16, 8, 0x53);
    field(agc + 0x0A4, 15, 7, last_1);
    for (const std::uint32_t bit : {11u, 12u, 27u, 28u}) {
        reg(fe + 0x07C) = reg(fe + 0x07C) | (1u << bit);
    }
    if (pp::get<std::uint8_t>(pp::rx_gain_offsets) != 0) {
        auto replicate = [](std::uint8_t v) {
            const std::uint32_t b = static_cast<std::uint8_t>(v - 5);
            return b | b << 8 | b << 16 | b << 24;
        };
        pp::put<std::uint32_t>(pp::rx_gain_offset_0, replicate(last_0));
        pp::put<std::uint32_t>(pp::rx_gain_offset_1, replicate(last_1));
    }
}

}  // extern "C"
