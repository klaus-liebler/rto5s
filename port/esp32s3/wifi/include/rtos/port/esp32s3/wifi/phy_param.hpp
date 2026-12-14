// SPDX-License-Identifier: MIT
//
// libphy's state structure `phy_param` (740 bytes, phy_init.o): the fields the own PHY functions
// use, by offset (docs/esp32s3-wifi-hw/phy.md, "phy_param"). The ROM reaches the same structure
// (`rom_phy_param_addr`), so its layout is fixed; until rto5s owns the storage, the own code
// works on libphy's instance.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

extern "C" std::uint8_t phy_param[0x2E4];

namespace rtos::port::esp32s3::wifi::phy_param_field {

inline constexpr std::size_t tsens_range = 0x0AA;      // u8: temperature sensor range (tsens_read_init_new)
inline constexpr std::size_t freq_offset_khz = 0x0E0;  // int16: RF frequency correction
inline constexpr std::size_t started = 0x0E5;          // u8: register_chipv7_phy ran once (no new calibration)
inline constexpr std::size_t chan14_mic = 0x0E6;       // u8: channel-14 spectral mask (Japan)
inline constexpr std::size_t p11_enable = 0x0EF;       // u8: 802.11p mode on, 0x0F0 its variant
inline constexpr std::size_t p11_mode = 0x0F0;
inline constexpr std::size_t rx_gain_entry = 0x0F1;    // u8: first argument byte of the RX gain memory
inline constexpr std::size_t xtal_code = 0x0F3;        // u8: crystal (1 = 26, 2 = 32, else 40 MHz)
inline constexpr std::size_t chan_offset = 0x11E;      // u8: apply the channel offset at the start
inline constexpr std::size_t flags = 0x120;            // u32: bit 5 = frequency memory filled,
                                                       // bit 16 = pbus memory set, bit 19 = TX DC calibrated
inline constexpr std::size_t txdc_table = 0x124;       // TX DC calibration results (txdc_cal_init)
inline constexpr std::size_t power_ref_a = 0x164;      // int16: -384 after bb_init (power reference)
inline constexpr std::size_t channel = 0x1F2;          // int8: current channel
inline constexpr std::size_t ht40 = 0x1F3;             // u8: secondary channel set
inline constexpr std::size_t secondary = 0x1F4;        // int8: secondary channel (0, +1, -1)
inline constexpr std::size_t rx_gain_last = 0x1F6;     // u8: last index of the RX gain tables
inline constexpr std::size_t power_ref_b = 0x1F8;      // int16: -384 after bb_init
inline constexpr std::size_t chip_pkg = 0x20D;         // u8: eFuse package version
inline constexpr std::size_t rx_gain_table_a = 0x210;  // RX gain tables written with the channel
inline constexpr std::size_t rx_gain_table_b = 0x26C;
inline constexpr std::size_t rx_gain_table_c = 0x290;
inline constexpr std::size_t wifi_disable = 0x2A7;     // u8: phy_wifi_enable_set(0) after bb_init
inline constexpr std::size_t channel_set = 0x2A8;      // u8: set to 1 by every channel change
inline constexpr std::size_t tx_seed_alt = 0x2D9;      // u8: TX scrambler seed 76 instead of 37

template <typename T>
T get(std::size_t offset) noexcept {
    T v;
    std::memcpy(&v, phy_param + offset, sizeof v);
    return v;
}
template <typename T>
void put(std::size_t offset, T v) noexcept {
    std::memcpy(phy_param + offset, &v, sizeof v);
}

}  // namespace rtos::port::esp32s3::wifi::phy_param_field
