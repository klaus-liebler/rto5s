// SPDX-License-Identifier: MIT
//
// The PHY's state and its persistent calibration data in rto5s's own code
// (docs/esp32s3-wifi-open.md, phase 4; facts in docs/esp32s3-wifi-hw/phy.md, "PHY state and
// calibration data"): `phy_param` with libphy's start values, the ROM function table's pointer
// and libphy's entries in it, the init parameters, the calibration data's checksum, backup,
// recovery and comparison, the MAC address for it.
// These replace libphy's symbols of the same name (port/esp32s3/wifi/phy/replaced.txt).
#include <array>
#include <cstdint>
#include <cstring>

#include "rtos/port/esp32s3/wifi/phy_param.hpp"
#include "rtos/port/esp32s3/wifi/phy_rom.hpp"

namespace {
namespace rom = rtos::port::esp32s3::wifi::phy_rom;
namespace pp = rtos::port::esp32s3::wifi::phy_param_field;
using rom::Fn;

using Image = std::array<std::uint8_t, sizeof phy_param>;

constexpr void put16(Image& m, std::size_t at, std::int16_t v) {
    m[at] = static_cast<std::uint8_t>(v);
    m[at + 1] = static_cast<std::uint8_t>(static_cast<std::uint16_t>(v) >> 8);
}

/// libphy's start values of phy_param (its .data; everything else 0).
consteval Image start_values() {
    Image m{};
    // Bluetooth TX gain steps and their power (0.25 dB)
    constexpr std::uint8_t bt_codes[14] = {0x7F, 0x6F, 0x5F, 0x4F, 0x3F, 0x2F, 0x1F, 0x0F, 0x0B, 0x07, 0x03, 0x02, 0x01, 0};
    constexpr std::int16_t bt_power[14] = {43, 40, 35, 29, 22, 13, 0, -23, -34, -48, -72, -80, -92, -116};
    for (std::size_t i = 0; i < 14; ++i) {
        m[pp::bt_gain_code + i] = bt_codes[i];
        put16(m, pp::bt_gain_power + 2 * i, bt_power[i]);
    }
    m[pp::tx_power_limit] = 100;
    m[0x09C] = 1;  // PLL capacitor tracking
    m[0x09D] = 1;  // Bluetooth TX power tracking
    m[pp::tsens_range] = 2;
    put16(m, 0x0AE, -40);  // Wi-Fi TX power tracking: temperatures -40..95
    put16(m, 0x0B0, 95);
    put16(m, 0x0B2, -40);  // Bluetooth: -40..85
    put16(m, 0x0B4, 85);
    for (std::size_t i = 0; i < 3; ++i) {
        m[0x0B6 + i] = 0xED;
        m[0x0B9 + i] = 0x25;
    }
    m[pp::bbpll_9] = 0x9E;
    m[pp::bbpll_10] = 0x01;
    m[pp::rx_gain_offset_0] = 0x3B;
    m[pp::rx_gain_offset_0 + 1] = 0x2E;
    m[pp::rx_gain_offset_0 + 2] = 0x1C;
    m[pp::txiq_attenuation] = 0x50;
    m[0x0E4] = 48;  // channel 14's power limit
    m[pp::rx_gain_entry] = 0xFE;
    m[pp::rx_gain_offset_1] = 0x30;
    m[pp::rx_gain_offset_1 + 1] = 0x24;
    m[pp::rx_gain_offset_1 + 2] = 0x17;
    m[pp::rx_gain_offset_1 + 3] = 0x06;
    return m;
}

/// The calibration data's layout behind esp_phy's header (version 4 bytes, MAC 6 bytes): phy_param
/// as 32-bit words from byte 12, the checksum (inverted sum of the 188 words before it) at 0x2F0.
constexpr std::size_t cal_param = 12;
constexpr std::size_t cal_checksum = 0x2F0;
static_assert(cal_param + sizeof phy_param <= cal_checksum);

/// The checksum of the calibration data: the inverted sum of its first 0x2F0 bytes as words.
constexpr std::uint32_t checksum(const std::uint8_t* data) {
    std::uint32_t sum = 0;
    for (std::size_t i = 0; i < cal_checksum; i += 4) {
        sum += static_cast<std::uint32_t>(data[i]) | static_cast<std::uint32_t>(data[i + 1]) << 8 |
               static_cast<std::uint32_t>(data[i + 2]) << 16 | static_cast<std::uint32_t>(data[i + 3]) << 24;
    }
    return ~sum;
}
consteval bool checksum_test() {
    std::array<std::uint8_t, cal_checksum> d{};
    d[0] = 1;
    d[4] = 2;
    d[cal_checksum - 1] = 0x10;
    return checksum(d.data()) == ~(3u + 0x1000'0000u);
}
static_assert(checksum_test());

std::uint32_t word(const std::uint8_t* p) noexcept { return rom::fn<std::uint32_t(const std::uint8_t*)>(Fn::phy_byte_to_word)(p); }
int abs_rom(int v) noexcept { return rom::fn<int(int)>(Fn::abs_temp)(v); }
std::uint16_t u16(const std::uint8_t* p) noexcept {
    std::uint16_t v;
    std::memcpy(&v, p, sizeof v);
    return v;
}
void put_u16(std::uint8_t* p, std::uint16_t v) noexcept { std::memcpy(p, &v, sizeof v); }
}  // namespace

extern "C" {
// libphy or own (not this file)
void pwr_limit_force(std::uint8_t* limits) noexcept;
void phy_set_mac_data(std::uint8_t* out, std::uint32_t value) noexcept;
void get_iq_value(std::int8_t* out, std::uint16_t iq, std::uint8_t wide) noexcept;
void* phy_get_romfuncs() noexcept;              // ROM
void rom_phy_param_addr(std::uint8_t* param) noexcept;  // ROM
// libphy's and own functions put into the ROM's table
void ram_temp_to_power();
void ram_pll_vol_cal();
void ram_wifi_set_tx_gain();
void ram_wifi_get_tx_gain();
void ram_bt_get_tx_gain();
void ram_get_i2c_hostid();
void ram_txpwr_cal_track();
void ram_wifi_tx_dig_gain();
void ram_disable_wifi_agc();
void ram_enable_wifi_agc();
void ram_read_sar2_code();
void ram_fe_i2c_reg_renew();
void ram_write_pll_cap();
void ram_bt_track_tx_power();
void ram_wifi_track_tx_power();
void ram_tsens_code_read();
void ram_tsens_temp_read();
void ram_set_pbus_reg();
void ram_phy_dis_hw_set_freq();
void ram_phy_en_hw_set_freq();
void ram_set_noise_floor();
void ram_bt_set_tx_gain();
void ram_chip_i2c_writeReg();
void ram_chip_i2c_readReg();
void ram_phy_i2c_init1();
void ram_i2c_master_reset();
void ram_set_chan_cal_interp();
void spur_coef_cfg_new();
void ram_set_txcap_reg();
void ram_iq_est_enable();

/// The PHY's state (the ROM reaches it through rom_phy_param_addr), with libphy's start values.
alignas(4) constinit Image rto5s_phy_param = start_values();
[[gnu::alias("rto5s_phy_param")]] extern std::uint8_t phy_param[0x2E4];

/// The ROM's PHY function table (phy_get_romfuncs), once phy_get_romfunc_addr ran.
void* g_phyFuns = nullptr;

/// The init parameters' three rate-group power tables (14 bytes each; register_chipv7_phy_init_param).
std::uint8_t chip7_phy_init_ctrl[42] = {};

/// The ROM's function table with libphy's functions in their slots (rto5s's where they are
/// replaced), and phy_param's address for the ROM.
void phy_get_romfunc_addr() noexcept {
    auto* const table = static_cast<void**>(phy_get_romfuncs());
    g_phyFuns = table;
    const auto set = [table](unsigned offset, void (*f)()) { table[offset / 4] = reinterpret_cast<void*>(f); };
    set(0x144, ram_temp_to_power);
    set(0x208, ram_pll_vol_cal);
    set(0x264, ram_wifi_set_tx_gain);
    set(0x228, ram_wifi_get_tx_gain);
    set(0x218, ram_bt_get_tx_gain);
    set(0x15C, ram_get_i2c_hostid);
    set(0x268, ram_txpwr_cal_track);
    set(0x224, ram_wifi_tx_dig_gain);
    set(0x008, ram_disable_wifi_agc);
    set(0x00C, ram_enable_wifi_agc);
    set(0x128, ram_read_sar2_code);
    set(0x22C, ram_fe_i2c_reg_renew);
    set(0x20C, ram_write_pll_cap);
    set(0x288, ram_bt_track_tx_power);
    set(0x28C, ram_wifi_track_tx_power);
    set(0x1E4, ram_tsens_code_read);
    set(0x258, ram_tsens_temp_read);
    set(0x0C8, ram_set_pbus_reg);
    set(0x204, ram_phy_dis_hw_set_freq);
    set(0x200, ram_phy_en_hw_set_freq);
    set(0x080, ram_set_noise_floor);
    set(0x270, ram_bt_set_tx_gain);
    set(0x18C, ram_chip_i2c_writeReg);
    set(0x16C, ram_chip_i2c_readReg);
    set(0x254, ram_phy_i2c_init1);
    set(0x234, ram_i2c_master_reset);
    set(0x0FC, ram_set_chan_cal_interp);
    set(0x054, spur_coef_cfg_new);
    set(0x100, ram_set_txcap_reg);
    set(0x0F0, ram_iq_est_enable);
    rom_phy_param_addr(phy_param);
}

/// The init parameters (esp_phy's phy_init_data) into phy_param: bytes 0 and 1 (0x0F2, the crystal
/// code), the 14 rates' target power limited by the chip's rate limits (pwr_limit_force), the
/// regulatory switch (18), three rate-group power tables (19..60, chip7_phy_init_ctrl), the
/// regulatory limits (61..69), two big-endian 16-bit values (70/71, 73 without bit 7/74), byte
/// 72 and the channel offset with its switch (75, 76).
void register_chipv7_phy_init_param(const std::uint8_t* init) noexcept {
    std::array<std::uint8_t, 20> limits{};  // pwr_limit_force fills bytes 2..15
    phy_param[0x0F2] = init[0];
    phy_param[pp::xtal_code] = init[1];
    pwr_limit_force(limits.data());
    for (std::size_t i = 0; i < 14; ++i) {
        const auto target = static_cast<std::int8_t>(init[2 + i]);
        phy_param[pp::rate_power + i] = static_cast<int>(limits[2 + i]) < target ? limits[2 + i] : init[2 + i];
    }
    phy_param[pp::fcc_enable] = init[18];
    std::memcpy(chip7_phy_init_ctrl, init + 19, 42);
    std::memcpy(phy_param + pp::fcc_limit, init + 61, 9);
    pp::put<std::uint16_t>(0x118, static_cast<std::uint16_t>(init[70] << 8 | init[71]));
    phy_param[0x11A] = init[72];
    pp::put<std::uint16_t>(0x11C, static_cast<std::uint16_t>((init[73] & 0x7F) << 8 | init[74]));
    phy_param[pp::chan_offset] = init[75];
    phy_param[pp::chan_offset_value] = init[76];
}

/// The calibration data's version (bytes 0..3) and checksum (0x2F0): `compare` returns whether the
/// stored checksum differs (1), else the checksum is written.
int phy_rfcal_data_check(int compare, std::uint8_t* data, const std::uint8_t* /*init*/, int version) noexcept {
    phy_set_mac_data(data, static_cast<std::uint32_t>(version));
    std::uint32_t sum = 0;
    for (std::size_t i = 0; i < cal_checksum; i += 4) {
        sum += word(data + i);
    }
    const std::uint32_t computed = ~sum;
    const std::uint32_t stored = word(data + cal_checksum);
    if ((compare & 0xFF) != 0) {
        return computed != stored ? 1 : 0;
    }
    for (unsigned b = 0; b < 4; ++b) {
        data[cal_checksum + b] = static_cast<std::uint8_t>(computed >> (8 * b));
    }
    return 0;
}

/// phy_param to (`to_data`) or from the calibration data (from byte 12, words, byte 0 lowest).
void phy_rfcal_data_sub(std::uint8_t* data, std::uint8_t to_data) noexcept {
    for (std::size_t i = 0; i < sizeof phy_param; i += 4) {
        std::uint8_t* const at = data + cal_param + i;
        if (to_data != 0) {
            const std::uint32_t v = pp::get<std::uint32_t>(i);
            for (unsigned b = 0; b < 4; ++b) {
                at[b] = static_cast<std::uint8_t>(v >> (8 * b));
            }
        } else {
            pp::put<std::uint32_t>(i, word(at));
        }
    }
}

int rf_cal_data_backup(std::uint8_t* data) noexcept {
    phy_rfcal_data_sub(data, 1);
    return 0;
}

/// The calibration results from the stored data: phy_param 0x120..0x20B and the power detector's
/// zero and reference (0x0DA, 0x0DC).
void rf_cal_data_recovery(const std::uint8_t* data) noexcept {
    std::memcpy(phy_param + pp::flags, data + cal_param + pp::flags, 236);
    pp::put<std::uint16_t>(pp::sar_zero, u16(data + cal_param + pp::sar_zero));
    pp::put<std::uint16_t>(pp::sar_reference, u16(data + cal_param + pp::sar_reference));
}

/// Without `compare`: the stored calibration results (rf_cal_data_recovery) and a snapshot of them
/// in `scratch` (93 bytes); returns 0. With `compare`: how many of the snapshot's values differ by
/// 5 or more from the ones now in phy_param (TX DC, Bluetooth TX DC, TX/RX IQ as gain and phase,
/// power control steps, TX capacitors).
int phy_rfcal_data_check_value(const std::uint8_t* data, std::uint8_t* scratch, std::uint8_t compare) noexcept {
    if (compare == 0) {
        rf_cal_data_recovery(data);
        std::memcpy(scratch, phy_param + pp::txdc_table, 40);
        std::memcpy(scratch + 40, phy_param + pp::bt_txdc, 24);
        for (unsigned i = 0; i < 6; ++i) {
            put_u16(scratch + 64 + 2 * i, pp::get<std::uint16_t>(pp::txiq_result + 2 * i));
        }
        put_u16(scratch + 76, pp::get<std::uint16_t>(pp::bt_txiq));
        std::memcpy(scratch + 78, phy_param + pp::pwctrl_step, 3);
        std::memcpy(scratch + 81, phy_param + 0x176, 3);
        std::memcpy(scratch + 84, phy_param + pp::txcap, 9);
        return 0;
    }
    unsigned differ = 0;
    const auto count = [&differ](int a, int b) { differ += abs_rom(a - b) >= 5 ? 1 : 0; };
    for (std::size_t g = 0; g < 40; g += 8) {  // TX DC: the first two of each four
        count(u16(scratch + g), pp::get<std::uint16_t>(pp::txdc_table + g));
        count(u16(scratch + g + 2), pp::get<std::uint16_t>(pp::txdc_table + g + 2));
    }
    for (std::size_t g = 0; g < 24; g += 8) {  // Bluetooth TX DC: likewise
        count(u16(scratch + 40 + g), pp::get<std::uint16_t>(pp::bt_txdc + g));
        count(u16(scratch + 40 + g + 2), pp::get<std::uint16_t>(pp::bt_txdc + g + 2));
    }
    const auto iq = [&count](std::uint16_t was, std::uint16_t now, std::uint8_t wide) {
        std::int8_t a[2];
        std::int8_t b[2];
        get_iq_value(a, was, wide);
        get_iq_value(b, now, wide);
        count(a[0], b[0]);
        count(a[1], b[1]);
    };
    for (unsigned i = 0; i < 2; ++i) {
        iq(u16(scratch + 64 + 2 * i), pp::get<std::uint16_t>(pp::txiq_result + 2 * i), 0);
    }
    for (unsigned i = 0; i < 4; ++i) {
        iq(u16(scratch + 68 + 2 * i), pp::get<std::uint16_t>(pp::rxiq_result + 2 * i), 1);
    }
    iq(u16(scratch + 76), pp::get<std::uint16_t>(pp::bt_txiq), 0);
    for (unsigned i = 0; i < 3; ++i) {
        count(static_cast<std::int8_t>(scratch[78 + i]), static_cast<std::int8_t>(phy_param[pp::pwctrl_step + i]));
    }
    for (unsigned i = 0; i < 3; ++i) {
        count(static_cast<std::int8_t>(scratch[81 + i]), static_cast<std::int8_t>(phy_param[0x176 + i]));
    }
    for (unsigned i = 0; i < 9; ++i) {
        count(scratch[84 + i], phy_param[pp::txcap + i]);
    }
    return static_cast<std::uint16_t>(differ);
}

/// The chip's MAC address from eFuse (BLK1 words 0x044, 0x048: 8 bytes written).
void esp_phy_efuse_get_mac(std::uint32_t* out) noexcept {
    out[0] = *reinterpret_cast<volatile std::uint32_t*>(0x6000'7044);
    out[1] = *reinterpret_cast<volatile std::uint32_t*>(0x6000'7048);
}

/// The MAC address in transmission order (the eFuse's bytes reversed).
void phy_get_mac_addr(std::uint8_t* mac) noexcept {
    std::uint32_t words[2] = {};
    esp_phy_efuse_get_mac(words);
    std::uint8_t bytes[8];
    std::memcpy(bytes, words, sizeof bytes);
    for (unsigned i = 0; i < 6; ++i) {
        mac[i] = bytes[5 - i];
    }
}

/// libphy's is empty.
void get_txcap_data() noexcept {}

}  // extern "C"
