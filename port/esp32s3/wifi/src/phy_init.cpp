// SPDX-License-Identifier: MIT
//
// The PHY start of the ESP32-S3 in rto5s's own code (docs/esp32s3-wifi-open.md, phase 4; facts
// in docs/esp32s3-wifi-hw/phy.md, "PHY start"). It replaces libphy's functions of the same name
// (port/esp32s3/wifi/phy/replaced.txt); the parameters and the calibration data are in
// phy_storage.cpp.
#include <array>
#include <cstdint>
#include <cstring>

#include "rtos/port/esp32s3/wifi/phy_param.hpp"
#include "rtos/port/esp32s3/wifi/phy_rom.hpp"

extern "C" {
std::uint32_t esp_phy_efuse_get_chip_ver_pkg() noexcept;
void phy_get_romfunc_addr() noexcept;
void register_chipv7_phy_init_param(const std::uint8_t* init_data) noexcept;
int phy_get_rf_cal_version();
int phy_rfcal_data_check(int compare, std::uint8_t* cal_data, const std::uint8_t* init_data, int version) noexcept;
int phy_rfcal_data_check_value(const std::uint8_t* cal_data, std::uint8_t* scratch, std::uint8_t compare) noexcept;
void rf_cal_data_recovery(const std::uint8_t* cal_data) noexcept;
int rf_cal_data_backup(std::uint8_t* cal_data) noexcept;
void get_temp_init(unsigned first_time, unsigned no_track);
void chip_v7_set_chan_offset(unsigned arg);
void ram_phy_wakeup_init();
void ram_phy_close_rf();
void get_rf_freq_init();
// rf_init / bb_init
void bias_reg_set(unsigned on);
void i2c_bbpll_set();
void tsens_read_init_new(unsigned on, unsigned range);
void phy_get_i2c_data();
void rc_cal() noexcept;
void phy_i2c_init2();
void set_chan_freq_hw_init(unsigned a, unsigned b);
void phy_set_pwdet_power(unsigned on) noexcept;
void set_pbus_mem() noexcept;
void tx_gain_set();
void txdc_cal_init(void* table, unsigned a, unsigned b, unsigned c);
void pwdet_code_cal();
void tx_cap_init();
void freq_i2c_data_write();
void txpwr_offset() noexcept;
void tx_pwctrl_init(unsigned a);
void txiq_cal_init();
void bt_tx_gain_init();
void phy_rx_table_init();
void rfrx_sat_rst(std::uint8_t on) noexcept;
void phy_check_rx_sat();
void set_rx_gain_table(unsigned a, unsigned b);
void rx_11b_opt(unsigned on);
void phy_set_tx_seed(std::uint8_t seed) noexcept;
void phy_2448m_spur_pwr(std::uint8_t print) noexcept;
void chip_v7_set_chan(std::int8_t channel, std::int8_t secondary) noexcept;
void phy_wifi_enable_set(unsigned on);
}

namespace {
namespace rom = rtos::port::esp32s3::wifi::phy_rom;
namespace pp = rtos::port::esp32s3::wifi::phy_param_field;
using rom::Fn;

/// The TX power limits of the 14 channels in 0.25 dBm (82 = 20.5 dBm), for the package version 1
/// and for all others (libphy's pwr_limit_force).
inline constexpr std::array<std::uint8_t, 14> power_limit_pkg1 = {80, 80, 76, 74, 74, 70, 74,
                                                                  70, 70, 68, 72, 68, 68, 66};
inline constexpr std::array<std::uint8_t, 14> power_limit = {82, 82, 80, 76, 76, 72, 76,
                                                             72, 72, 70, 74, 70, 70, 68};

/// Calibration modes of register_chipv7_phy (ESP-IDF esp_phy_calibration_mode_t).
inline constexpr unsigned cal_partial = 0;
inline constexpr unsigned cal_none = 1;
inline constexpr unsigned cal_full = 2;
}  // namespace

extern "C" {

/// Stores the eFuse package version into phy_param.
void get_chip_version() noexcept {
    pp::put<std::uint8_t>(pp::chip_pkg, static_cast<std::uint8_t>(esp_phy_efuse_get_chip_ver_pkg()));
}

/// The per-channel TX power limits into bytes 2..15 of the PHY init data.
void pwr_limit_force(std::uint8_t* init_data) noexcept {
    for (std::size_t i = 0; i < power_limit.size(); ++i) {
        init_data[2 + i] = pp::get<std::uint8_t>(pp::chip_pkg) == 1 ? power_limit_pkg1[i] : power_limit[i];
    }
}

/// RF start: bias, analog I2C, BBPLL, the I2C master (regi2c 0x130 bit 17 cleared and set), the ROM's
/// I2C master and front-end defaults, temperature sensor, TX power control, front-end I2C
/// registers, FE 0x110 bits 8 and 9 off, pbus debug mode with DCO {256, 256, 256, 256}, TX and RX power
/// off, pbus work mode, analog I2C data, RC calibration, frequency sequencer.
void rf_init() noexcept {
    get_chip_version();
    bias_reg_set(1);
    rom::fn<void()>(Fn::open_i2c_xpd)();
    i2c_bbpll_set();
    auto& mst_130 = *reinterpret_cast<volatile std::uint32_t*>(0x6000'E130);
    mst_130 = mst_130 & ~(1u << 17);
    mst_130 = mst_130 | (1u << 17);
    rom::fn<void()>(Fn::i2cmst_reg_init)();
    rom::fn<void()>(Fn::fe_reg_init)();
    tsens_read_init_new(1, pp::get<std::uint8_t>(pp::tsens_range));
    rom::fn<void()>(Fn::tx_pwctrl_bg_init)();
    rom::fn<void()>(Fn::fe_i2c_reg_renew)();
    auto& fe_110 = *reinterpret_cast<volatile std::uint32_t*>(0x6000'6110);
    fe_110 = fe_110 & ~0x300u;
    rom::fn<void()>(Fn::pbus_debugmode)();
    std::uint16_t dco[4] = {256, 256, 256, 256};
    rom::fn<void(std::uint16_t*)>(Fn::pbus_set_dco)(dco);
    rom::fn<void()>(Fn::pbus_xpd_tx_off)();
    rom::fn<void()>(Fn::pbus_xpd_rx_off)();
    rom::fn<void()>(Fn::pbus_workmode)();
    phy_get_i2c_data();
    rom::fn<void()>(Fn::phy_i2c_init1)();
    rc_cal();
    phy_i2c_init2();
    set_chan_freq_hw_init(2, 4);
}

/// Baseband start: pbus memory and TX DC calibration once (flags bits 16 and 19), TX gain, power
/// detector, TX capacitor, frequency data, TX power, TX IQ, RX gain table with the RX saturation
/// detector, the ROM's register defaults, 11b RX, scrambler seed, AGC on, the 2448 MHz spur,
/// power references -384, channel 11.
void bb_init() noexcept {
    phy_set_pwdet_power(1);
    if ((pp::get<std::uint32_t>(pp::flags) & (1u << 16)) == 0) {
        set_pbus_mem();
        pp::put<std::uint32_t>(pp::flags, pp::get<std::uint32_t>(pp::flags) | (1u << 16));
    }
    tx_gain_set();
    if ((pp::get<std::uint32_t>(pp::flags) & (1u << 19)) == 0) {
        txdc_cal_init(phy_param + pp::txdc_table, 15, 32, 0);
        pp::put<std::uint32_t>(pp::flags, pp::get<std::uint32_t>(pp::flags) | (1u << 19));
    }
    pwdet_code_cal();
    tx_cap_init();
    freq_i2c_data_write();
    txpwr_offset();
    tx_pwctrl_init(0);
    txiq_cal_init();
    rom::fn<void()>(Fn::write_txrate_power_offset)();
    bt_tx_gain_init();
    rom::fn<void()>(Fn::tsens_temp_read)();
    phy_rx_table_init();
    rfrx_sat_rst(0);
    phy_check_rx_sat();
    set_rx_gain_table(0x985, 0);
    rfrx_sat_rst(1);
    rom::fn<void()>(Fn::phy_reg_init)();
    rx_11b_opt(1);
    phy_set_tx_seed(pp::get<std::uint8_t>(pp::tx_seed_alt) != 0 ? 76 : 37);
    rom::fn<void()>(Fn::enable_agc)();
    phy_2448m_spur_pwr(0);
    pp::put<std::int16_t>(pp::power_ref_a, -384);
    pp::put<std::int16_t>(pp::power_ref_b, -384);
    chip_v7_set_chan(11, 0);
    phy_set_pwdet_power(0);
    if (pp::get<std::uint8_t>(pp::wifi_disable) != 0) {
        phy_wifi_enable_set(0);
    }
}

/// Starts the PHY: power limits, ROM table, I2C master; on the first start the init parameters
/// and the calibration (`cal_mode`: full, partial, or none with the stored data); then RF and
/// baseband, temperature, BBPLL calibration, frequency sequencer on. Returns whether the stored
/// calibration data had to be replaced.
int register_chipv7_phy(const std::uint8_t* init_data, void* cal_data, unsigned cal_mode) noexcept {
    auto* const cal = static_cast<std::uint8_t*>(cal_data);
    std::uint8_t defaults[128] = {};
    std::uint8_t scratch[96];
    get_chip_version();
    pwr_limit_force(defaults);
    phy_get_romfunc_addr();
    unsigned mode = cal_mode & 0xFF;
    rom::fn<void()>(Fn::phy_dis_hw_set_freq)();
    rom::fn<void()>(Fn::i2c_master_reset)();
    if (pp::get<std::uint8_t>(pp::started) == 0) {
        register_chipv7_phy_init_param(init_data != nullptr ? init_data : defaults);
    }
    int replaced = 0;
    const bool first = pp::get<std::uint8_t>(pp::started) == 0;
    if (first) {
        replaced = phy_rfcal_data_check(1, cal, init_data, phy_get_rf_cal_version());
        if (mode == cal_none && replaced != 0) {
            mode = cal_full;  // stored data invalid: calibrate
        }
        if (mode == cal_none) {
            rf_cal_data_recovery(cal);
            pp::put<std::uint32_t>(pp::flags, pp::get<std::uint32_t>(pp::flags) & 0xFFFE'FDDFu);
        } else {
            if (replaced == 0) {
                (void)phy_rfcal_data_check_value(cal, scratch, 0);
            }
            pp::put<std::uint32_t>(pp::flags, 0);
        }
    }
    const std::uint32_t flags = pp::get<std::uint32_t>(pp::flags);
    rf_init();
    bb_init();
    get_temp_init(((flags >> 5) & 1u) ^ 1u, ((flags >> 20) & 1u) ^ 1u);
    if (pp::get<std::uint8_t>(pp::started) == 0 && mode != cal_none) {
        if (replaced == 0) {
            replaced = phy_rfcal_data_check_value(cal, scratch, 1) != 0 ? 1 : 0;
        }
        (void)rf_cal_data_backup(cal);
        (void)phy_rfcal_data_check(0, cal, init_data, phy_get_rf_cal_version());
    }
    if (pp::get<std::uint8_t>(pp::started) == 0 && pp::get<std::uint8_t>(pp::chan_offset) != 0) {
        chip_v7_set_chan_offset(0);
    }
    rom::fn<void(unsigned)>(Fn::phy_bbpll_cal)(0);
    *reinterpret_cast<volatile std::uint32_t*>(0x6001'CD0C) = 23;
    (void)rom::fn<unsigned(unsigned, unsigned, unsigned)>(Fn::i2c_readReg)(0x63, 1, 0);
    pp::put<std::uint8_t>(pp::started, 1);
    rom::fn<void()>(Fn::phy_en_hw_set_freq)();
    return replaced;
}

/// The PHY's wake-up: the ROM's wake-up settings (libphy's newer version), the first time also
/// the frequency memory and the current channel's frequency.
void phy_wakeup_init() noexcept {
    ram_phy_wakeup_init();
    if ((pp::get<std::uint32_t>(pp::flags) & (1u << 5)) == 0) {
        get_rf_freq_init();
        rom::fn<void(unsigned)>(Fn::write_chan_freq)(pp::get<std::uint8_t>(pp::channel));
        pp::put<std::uint32_t>(pp::flags, pp::get<std::uint32_t>(pp::flags) | (1u << 5));
    }
}

void phy_close_rf() noexcept { ram_phy_close_rf(); }

}  // extern "C"
