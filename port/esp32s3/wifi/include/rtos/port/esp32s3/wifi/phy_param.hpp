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

inline constexpr std::size_t tx_dig_offset = 0x000;    // int8[14]: digital gain offset per Wi-Fi rate
inline constexpr std::size_t tx_gain_code = 0x00E;     // u8[18]: TX gain steps (tx_gain_set)
inline constexpr std::size_t tx_gain_word = 0x020;     // u16[18]
inline constexpr std::size_t tx_gain_power = 0x044;    // int16[18]: 0.25 dB, relative to the reference
inline constexpr std::size_t bt_gain_code = 0x068;     // u8[14]: Bluetooth TX gain steps (with tx_gain_word)
inline constexpr std::size_t bt_gain_power = 0x076;    // int16[14]: their power (0.25 dB)
inline constexpr std::size_t temperature = 0x092;      // int16: last temperature reading (ram_tsens_temp_read)
inline constexpr std::size_t temperature_track = 0x094;  // int16: the reading at the start (get_temp_init)
inline constexpr std::size_t temperature_reference_track = 0x096;  // int16: the reference temperature
inline constexpr std::size_t tx_power_limit = 0x098;   // int8: highest target power of a rate
inline constexpr std::size_t tx_gain_fixed = 0x099;    // u8: not 0 = ram_wifi_set_tx_gain leaves the gains
inline constexpr std::size_t tx_power_backoff = 0x09A; // int8: TX power backoff (target_power_backoff)
inline constexpr std::size_t tsens_range = 0x0AA;      // u8: temperature sensor range (tsens_read_init_new)
inline constexpr std::size_t i2c_init = 0x0BD;       // u8[20]: analog blocks' init values (phy_get_i2c_data, ram_phy_i2c_init1)
inline constexpr std::size_t bbpll_9 = 0x0D1;        // u8: BBPLL register 9 after i2c_bbpll_set
inline constexpr std::size_t bbpll_10 = 0x0D2;       // u8: BBPLL register 10
inline constexpr std::size_t txiq_attenuation = 0x0D8; // i8: start attenuation of the TX IQ calibration
inline constexpr std::size_t sar_zero = 0x0DA;         // u16: power detector reading without signal
inline constexpr std::size_t sar_reference = 0x0DC;    // u16: power detector reference reading
inline constexpr std::size_t bias_ref_code = 0x0DE;    // int16: get_bias_ref_code at the sequencer set-up
inline constexpr std::size_t freq_offset_khz = 0x0E0;  // int16: RF frequency correction
inline constexpr std::size_t rfpll_offset_last = 0x0E2;  // int16: offset last written into the frequency memory
inline constexpr std::size_t started = 0x0E5;          // u8: register_chipv7_phy ran once (no new calibration)
inline constexpr std::size_t chan14_mic = 0x0E6;       // u8: channel-14 spectral mask (Japan)
inline constexpr std::size_t p11_enable = 0x0EF;       // u8: 802.11p mode on, 0x0F0 its variant
inline constexpr std::size_t p11_mode = 0x0F0;
inline constexpr std::size_t rx_gain_entry = 0x0F1;    // u8: first argument byte of the RX gain memory
inline constexpr std::size_t xtal_code = 0x0F3;        // u8: crystal (1 = 26, 2 = 32, else 40 MHz)
inline constexpr std::size_t rate_power = 0x0F4;       // u8[14]: target power per Wi-Fi rate (0.25 dB)
inline constexpr std::size_t fcc_enable = 0x104;       // u8: 1 = regulatory limits per rate group
inline constexpr std::size_t fcc_limit = 0x105;        // u8[9]: their per-band part (channels 3..11)
inline constexpr std::size_t chan_offset = 0x11E;      // u8: apply the channel offset at the start
inline constexpr std::size_t chan_offset_value = 0x11F;  // int8: that offset, in 8 kHz
inline constexpr std::size_t flags = 0x120;            // u32: bit 5 = frequency memory filled,
                                                       // bit 16 = pbus memory set, bit 18 = TX capacitors,
                                                       // bit 19 = TX DC, bit 20 = TX power control,
                                                       // bit 24 = power detector reference calibrated
inline constexpr std::size_t txdc_table = 0x124;       // TX DC calibration results (txdc_cal_init)
inline constexpr std::size_t txiq_result = 0x14C;    // u16: TX IQ correction (phase << 6 | gain)
inline constexpr std::size_t rxiq_result = 0x150;    // u16[2]: RX IQ correction per loopback gain (phase << 6 | gain)
inline constexpr std::size_t txcap = 0x158;          // u8[9]: TX capacitors of the 3 stages at channels 1, 6, 11
inline constexpr std::size_t txiq_result_alt = 0x162; // u16: the same with the loopback (mode 2)
inline constexpr std::size_t power_ref_a = 0x164;      // int16: -384 after bb_init (power reference)
inline constexpr std::size_t bbtop_init = 0x167;     // u8[8]: block 103's init values (phy_i2c_init2)
inline constexpr std::size_t pwctrl_offset = 0x16F;    // int8[3]: TX power control offsets at channels 1, 6, 11
inline constexpr std::size_t pwctrl_step = 0x172;      // int8[3]: the raw results of rfcal_pwrctrl
inline constexpr std::size_t pwctrl_base = 0x175;      // u8: TX power control base (56 + the offsets' shift)
inline constexpr std::size_t bt_param = 0x179;         // Bluetooth TX power parameters (bt_txpwr_freq)
inline constexpr std::size_t bt_cal = 0x17A;           // int8: Bluetooth power calibration
inline constexpr std::size_t bt_base = 0x17C;          // int8: Bluetooth power base
inline constexpr std::size_t bt_bb = 0x17E;            // u16: Bluetooth baseband gain word
inline constexpr std::size_t bt_txiq = 0x180;          // u16: Bluetooth TX IQ correction
inline constexpr std::size_t bt_txdc = 0x182;          // u16[]: Bluetooth TX DC corrections (4 per index)
inline constexpr std::size_t bt_gain = 0x19A;          // u8[16]: Bluetooth TX gain per power level
inline constexpr std::size_t bt_dig = 0x1AA;           // int8[16]: Bluetooth digital gain per power level
inline constexpr std::size_t tx_dig = 0x1BA;           // int8[14]: Wi-Fi digital gain per rate
inline constexpr std::size_t tx_bb = 0x1C8;            // u16[14]: Wi-Fi baseband gain word per rate
inline constexpr std::size_t tx_gain = 0x1E4;          // u8[14]: Wi-Fi TX gain per rate
inline constexpr std::size_t channel = 0x1F2;          // int8: current channel
inline constexpr std::size_t ht40 = 0x1F3;             // u8: secondary channel set
inline constexpr std::size_t secondary = 0x1F4;        // int8: secondary channel (0, +1, -1)
inline constexpr std::size_t tx_power_max = 0x1FB;     // int8: highest Wi-Fi TX power
inline constexpr std::size_t bt_power_max = 0x1FC;     // int8: highest Bluetooth TX power
inline constexpr std::size_t rx_gain_offset_0 = 0x0D4;  // u32: (rx_gain_last - 5) in each byte
inline constexpr std::size_t rx_gain_last_1 = 0x1F5;   // u8: last entry of RX gain table 1 (at most 76)
inline constexpr std::size_t rx_gain_last = 0x1F6;     // u8: last entry of RX gain table 0 (at most 82)
inline constexpr std::size_t power_ref_b = 0x1F8;      // int16: -384 after bb_init
inline constexpr std::size_t init_mode = 0x204;        // u8: bits 0..3 = 1 skips the TX power control
                                                       // calibration; 17 = fixed reference temperature
inline constexpr std::size_t temperature_init = 0x206; // int16: fixed reference temperature (init_mode 17)
inline constexpr std::size_t temperature_reference = 0x20A;  // int16: reference temperature of the TX power
inline constexpr std::size_t tx_gain_reference = 0x20C;  // u8: reference step of tx_gain_power
inline constexpr std::size_t chip_pkg = 0x20D;         // u8: eFuse package version
inline constexpr std::size_t rx_gain_table_a = 0x210;
inline constexpr std::size_t rx_gain_mem_1 = 0x248;    // gain memory image of RX table 1  // RX gain tables written with the channel
inline constexpr std::size_t rx_gain_table_b = 0x26C;
inline constexpr std::size_t rx_gain_table_c = 0x290;
inline constexpr std::size_t wifi_disable = 0x2A7;     // u8: phy_wifi_enable_set(0) after bb_init
inline constexpr std::size_t bbpll_5 = 0x2A1;        // u8: BBPLL register 5 after i2c_bbpll_set
inline constexpr std::size_t bbpll_keep_5 = 0x2A6;   // u8: not 0 = i2c_bbpll_set leaves register 5 bit 7
inline constexpr std::size_t channel_set = 0x2A8;      // u8: set to 1 by every channel change
inline constexpr std::size_t pll_cap = 0x2AA;          // u16: RF PLL capacitor after the last channel change
inline constexpr std::size_t pbus_saved = 0x2AC;       // u32[6]: FE 0x0E0..0x0F4 (save_pbus_reg)
inline constexpr std::size_t temperature_reference_copy = 0x2C4;  // int16: copies of the reference and the
inline constexpr std::size_t temperature_copy = 0x2C6;             // int16: reading at the start
inline constexpr std::size_t pwctrl_alt = 0x2C8;       // u8: 1 = the alternative power control offsets
inline constexpr std::size_t pwctrl_alt_base = 0x2C9;  // int8: their base
inline constexpr std::size_t pwctrl_alt_offset = 0x2CA;  // int8[3]: their offsets at channels 1, 6, 11
inline constexpr std::size_t txcap_alt_on = 0x2CD;   // u8: 1 = the TX capacitors of txcap_alt
inline constexpr std::size_t txcap_alt = 0x2CE;      // u8[9]: [stage * 3 + channel 1/6/11]
inline constexpr std::size_t tx_seed_alt = 0x2D9;      // u8: TX scrambler seed 76 instead of 37
inline constexpr std::size_t rx_gain_offsets = 0x2DA;  // u8: store rx_gain_offset_0/_1
inline constexpr std::size_t rx_sat_count = 0x2E0;    // u16: AGC gain reads at most 69 during the last estimation
inline constexpr std::size_t rx_gain_offset_1 = 0x2DC; // u32: (rx_gain_last_1 - 5) in each byte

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
