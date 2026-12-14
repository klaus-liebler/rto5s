// SPDX-License-Identifier: MIT
//
// The PHY start of the ESP32-S3 in rto5s's own code (docs/esp32s3-wifi-open.md, phase 4; facts
// in docs/esp32s3-wifi-hw/phy.md, "PHY start"). It replaces libphy's functions of the same name
// (port/esp32s3/wifi/phy/replaced.txt); the parameter set-up, RF and baseband initialisation,
// calibration and the calibration data handling stay libphy's for now.
#include <array>
#include <cstdint>
#include <cstring>

#include "rtos/port/esp32s3/wifi/phy_param.hpp"
#include "rtos/port/esp32s3/wifi/phy_rom.hpp"

extern "C" {
std::uint32_t esp_phy_efuse_get_chip_ver_pkg() noexcept;
void phy_get_romfunc_addr();
void register_chipv7_phy_init_param(const std::uint8_t* init_data);
int phy_get_rf_cal_version();
int phy_rfcal_data_check(int compare, void* cal_data, const std::uint8_t* init_data, int version);
int phy_rfcal_data_check_value(void* cal_data, std::uint8_t* scratch, int store);
void rf_cal_data_recovery(void* cal_data);
void rf_cal_data_backup(void* cal_data);
void rf_init();
void bb_init();
void get_temp_init(unsigned first_time, unsigned no_track);
void chip_v7_set_chan_offset(unsigned arg);
void ram_phy_wakeup_init();
void ram_phy_close_rf();
void get_rf_freq_init();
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

/// Starts the PHY: power limits, ROM table, I2C master; on the first start the init parameters
/// and the calibration (`cal_mode`: full, partial, or none with the stored data); then RF and
/// baseband, temperature, BBPLL calibration, frequency sequencer on. Returns whether the stored
/// calibration data had to be replaced.
int register_chipv7_phy(const std::uint8_t* init_data, void* cal_data, unsigned cal_mode) noexcept {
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
        replaced = phy_rfcal_data_check(1, cal_data, init_data, phy_get_rf_cal_version());
        if (mode == cal_none && replaced != 0) {
            mode = cal_full;  // stored data invalid: calibrate
        }
        if (mode == cal_none) {
            rf_cal_data_recovery(cal_data);
            pp::put<std::uint32_t>(pp::flags, pp::get<std::uint32_t>(pp::flags) & 0xFFFE'FDDFu);
        } else {
            if (replaced == 0) {
                (void)phy_rfcal_data_check_value(cal_data, scratch, 0);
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
            replaced = phy_rfcal_data_check_value(cal_data, scratch, 1) != 0 ? 1 : 0;
        }
        rf_cal_data_backup(cal_data);
        (void)phy_rfcal_data_check(0, cal_data, init_data, phy_get_rf_cal_version());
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
