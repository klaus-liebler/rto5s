// SPDX-License-Identifier: MIT
//
// The PHY's periodic tracking in rto5s's own code (docs/esp32s3-wifi-open.md, phase 4; facts in
// docs/esp32s3-wifi-hw/phy.md, "Tracking"): the RF PLL capacitor and the ULP code follow the
// temperature, the TX power follows the temperature, the supply offset of the TX power.
// These replace libphy's functions of the same name (port/esp32s3/wifi/phy/replaced.txt).
#include <cstdint>

#include "rtos/port/esp32s3/wifi/phy_param.hpp"
#include "rtos/port/esp32s3/wifi/phy_rom.hpp"

extern "C" {
// libphy or own (not this file)
int phy_printf(const char* format, ...);
std::uint32_t phy_get_vdd33() noexcept;
std::int16_t ram_tsens_temp_read() noexcept;
std::int8_t ram_temp_to_power(std::int16_t now, std::int16_t reference) noexcept;
void ram_wifi_set_tx_gain(std::uint8_t channel, std::uint8_t debug) noexcept;
void ram_bt_set_tx_gain(std::uint8_t debug) noexcept;
void ram_phy_dis_hw_set_freq() noexcept;
void ram_phy_en_hw_set_freq() noexcept;
void wait_hw_freq_busy() noexcept;
std::int16_t rfpll_cap_correct(std::uint8_t debug, std::uint8_t stored) noexcept;
// this file's functions, in the order they call each other
void ulp_ext_code_set(std::uint8_t init, std::uint8_t code) noexcept;
void ulp_code_track(std::uint8_t debug) noexcept;
void rfpll_cap_track(std::uint8_t debug) noexcept;
void ram_txpwr_cal_track(std::uint8_t bt, std::uint8_t apply, std::uint8_t debug) noexcept;
void ram_wifi_track_tx_power(std::uint8_t apply, std::uint8_t debug) noexcept;
void ram_bt_track_tx_power(std::uint8_t apply, std::uint8_t debug) noexcept;
}

namespace {
namespace rom = rtos::port::esp32s3::wifi::phy_rom;
namespace pp = rtos::port::esp32s3::wifi::phy_param_field;
using rom::Fn;

/// The ULP's analog block (regi2c I2C_ULP 0x61).
constexpr unsigned ulp = 97;

int abs_rom(int v) noexcept { return rom::fn<int(int)>(Fn::abs_temp)(v); }
int saturate(int v, int max, int min) noexcept { return rom::fn<int(int, int, int)>(Fn::get_data_sat)(v, max, min); }
void bbpll_cal(unsigned on) noexcept { rom::fn<void(unsigned)>(Fn::phy_bbpll_cal)(on); }
std::int16_t s16(std::size_t offset) noexcept { return pp::get<std::int16_t>(offset); }
std::int8_t s8(std::size_t offset) noexcept { return static_cast<std::int8_t>(phy_param[offset]); }

/// The temperature distance after which the PLL capacitor is calibrated again: more than 9.
constexpr int rfpll_track_distance = 9;
/// The temperature distance after which the TX power is set again: 2, or 4 when the temperature is
/// at least 8 away from the power's reference.
constexpr int power_track_distance(int from_reference) { return from_reference < 8 ? 2 : 4; }
static_assert(power_track_distance(7) == 2 && power_track_distance(8) == 4);

/// The ULP code's correction for a temperature change `delta` (from the start): one step per 8
/// degrees up, one per 6 down (C division, towards 0), at most 15 either way.
constexpr int ulp_code_delta(int delta) { return delta >= 0 ? delta >> 3 : delta / 6; }
static_assert(ulp_code_delta(16) == 2 && ulp_code_delta(7) == 0 && ulp_code_delta(-11) == -1 &&
              ulp_code_delta(-12) == -2);

/// The supply's TX power offset in 0.25 dB from the supply voltage in mV and the dB values (ROM
/// linear_to_db, 1/4 dB... in its own scale) of it and of 3300 mV: (2 x difference + 2) / 4, the
/// difference taken as int8.
constexpr std::uint8_t supply_offset(int db_now, int db_nominal) {
    const int doubled = static_cast<std::int8_t>(static_cast<std::uint32_t>(db_now - db_nominal) << 1);
    return static_cast<std::uint8_t>(static_cast<std::uint32_t>(doubled + 2) >> 2);
}
static_assert(supply_offset(10, 10) == 0 && supply_offset(8, 10) == 0xFF && supply_offset(5, 10) == 0xFE);
/// Only a supply below 3.3 V lowers the TX power.
constexpr bool supply_low(std::uint32_t mv) { return mv < 3300; }
static_assert(supply_low(3299) && !supply_low(3300));

/// libphy's track bits: phy_param 0x09B debug output, 0x09C PLL tracking on, 0x09D Bluetooth TX
/// power tracking on, 0x09F/0x0A0 the ULP code at the start and now, 0x2A2/0x2A3 the temperature
/// sensor off (phy_xpd_tsens) and the RF closed (ram_phy_close_rf): no tracking then.
constexpr std::size_t track_debug = 0x09B;
constexpr std::size_t track_rfpll = 0x09C;
constexpr std::size_t track_bt_power = 0x09D;
constexpr std::size_t ulp_code_init = 0x09F;
constexpr std::size_t ulp_code_now = 0x0A0;
constexpr std::size_t rf_off = 0x2A2;
constexpr std::size_t rfpll_tracking = 0x2A4;
}  // namespace

extern "C" {

/// `init`: reads the ULP block's register 4 as the code at the start (phy_param 0x09F, 0x0A0),
/// writes it into register 6 and sets register 5 bit 6 (use register 6). Otherwise writes `code`.
void ulp_ext_code_set(std::uint8_t init, std::uint8_t code) noexcept {
    if (init != 0) {
        const auto start = static_cast<std::uint8_t>(
            rom::fn<unsigned(unsigned, unsigned, unsigned)>(Fn::i2c_readReg)(ulp, 0, 4));
        phy_param[ulp_code_init] = start;
        phy_param[ulp_code_now] = start;
        rom::i2c_write(ulp, 0, 6, start);
        rom::i2c_write_mask(ulp, 0, 5, 6, 6, 1);
        return;
    }
    rom::i2c_write(ulp, 0, 6, code);
}

/// The ULP code at the start, corrected by the temperature change since then (phy_param 0x094
/// against 0x2C6), written when it changes.
void ulp_code_track(std::uint8_t debug) noexcept {
    const auto delta = static_cast<std::int16_t>(pp::get<std::uint16_t>(pp::temperature_track) -
                                                 pp::get<std::uint16_t>(pp::temperature_copy));
    const int step = saturate(static_cast<std::int16_t>(ulp_code_delta(delta)), 15, -15);
    const auto code = static_cast<std::uint16_t>(phy_param[ulp_code_init] + step);
    if (static_cast<std::int16_t>(code) != phy_param[ulp_code_now]) {
        phy_param[ulp_code_now] = static_cast<std::uint8_t>(code);
        ulp_ext_code_set(0, static_cast<std::uint8_t>(code));
    }
    if (debug != 0) {
        phy_printf("ulp:set=%d,init=%d\n", phy_param[ulp_code_now], phy_param[ulp_code_init]);
    }
}

/// When the temperature moved more than 9 from the last calibration (phy_param 0x092 against
/// 0x094): the PLL capacitor calibrated again (rfpll_cap_correct from the stored value) with the
/// hardware frequency sequencer stopped, then the ULP code (if 0x09F is set).
void rfpll_cap_track(std::uint8_t debug) noexcept {
    if (abs_rom(s16(pp::temperature) - s16(pp::temperature_track)) <= rfpll_track_distance ||
        phy_param[rfpll_tracking] != 0) {
        return;
    }
    phy_param[rfpll_tracking] = 1;
    phy_param[pp::channel_set] = 0;
    ram_phy_dis_hw_set_freq();
    wait_hw_freq_busy();
    const std::int16_t change = rfpll_cap_correct(phy_param[track_debug], 1);
    if (debug != 0) {
        const std::int16_t last = s16(pp::temperature_track);
        const std::int16_t now = s16(pp::temperature);
        phy_printf("temp=%d,%d,delta=%d,stg1=%d\n", now, last, change, rom::i2c_read_mask(107, 0, 4, 7, 4));
    }
    pp::put<std::uint16_t>(pp::temperature_track, pp::get<std::uint16_t>(pp::temperature));
    if (phy_param[ulp_code_init] != 0) {
        ulp_code_track(debug);
    }
    ram_phy_en_hw_set_freq();
    phy_param[rfpll_tracking] = 0;
}

/// The TX power of Wi-Fi (`bt` 0) or Bluetooth after the temperature: the temperature (clamped to
/// phy_param 0x0AE..0x0B0, Bluetooth 0x0B2..0x0B4) against the reference (0x2C4, or the fixed one
/// of init_mode 1 / 16) gives the power (ram_temp_to_power) once it moved 2 (4) from the last
/// setting (0x096). With `apply`, a changed power goes into the gains (0x1FB / 0x1FC).
void ram_txpwr_cal_track(std::uint8_t bt, std::uint8_t apply, std::uint8_t debug) noexcept {
    std::int16_t reference = s16(pp::temperature_reference_copy);
    if (bt == 0 && phy_param[pp::init_mode] == 1) {
        reference = s16(pp::temperature_init);
    } else if (bt == 1 && phy_param[pp::init_mode] == 16) {
        reference = s16(pp::temperature_init + 2);
    }
    const int distance = power_track_distance(abs_rom(s16(pp::temperature) - reference));
    const auto now = static_cast<std::int16_t>(
        bt == 0 ? saturate(s16(pp::temperature), s16(0x0B0), s16(0x0AE))
                : saturate(s16(pp::temperature), s16(0x0B4), s16(0x0B2)));
    std::int8_t power = s8(0x1FA);
    if (abs_rom(now - s16(pp::temperature_reference_track)) >= distance) {
        power = ram_temp_to_power(now, reference);
    }
    if (apply == 0) {
        return;
    }
    if (s8(bt == 0 ? pp::tx_power_max : pp::bt_power_max) == power) {
        return;
    }
    bbpll_cal(1);
    phy_param[0x1FA] = static_cast<std::uint8_t>(power);
    pp::put<std::uint16_t>(pp::temperature_reference_track, pp::get<std::uint16_t>(pp::temperature));
    if (bt == 0) {
        phy_param[pp::tx_power_max] = static_cast<std::uint8_t>(power);
        ram_wifi_set_tx_gain(phy_param[pp::channel], 0);
    } else {
        phy_param[pp::bt_power_max] = static_cast<std::uint8_t>(power);
        ram_bt_set_tx_gain(0);
    }
    if (debug != 0) {
        phy_printf("correct_power=%d,%d,temp=%d %d\n", s8(pp::bt_power_max), s8(pp::tx_power_max),
                   s16(pp::temperature), reference);
    }
    bbpll_cal(0);
}

void ram_wifi_track_tx_power(std::uint8_t apply, std::uint8_t debug) noexcept { ram_txpwr_cal_track(0, apply, debug); }
void ram_bt_track_tx_power(std::uint8_t apply, std::uint8_t debug) noexcept { ram_txpwr_cal_track(1, apply, debug); }

/// The periodic tracking (ESP-IDF calls it once a second): unless the RF is off (phy_param 0x2A2,
/// 0x2A3), the PLL
/// capacitor (0x09C), Bluetooth's (`bt`, 0x09D) and Wi-Fi's (`wifi`) TX power, then a new
/// temperature reading, in the PHY's critical section.
void phy_param_track_tot(bool wifi, bool bt) noexcept {
    const auto state = rom::fn<unsigned()>(Fn::enter_critical_phy)();
    if (pp::get<std::uint16_t>(rf_off) == 0) {
        const std::uint8_t debug = phy_param[track_debug];
        if (phy_param[track_rfpll] != 0) {
            rfpll_cap_track(debug);
        }
        if (bt && phy_param[track_bt_power] != 0) {
            ram_bt_track_tx_power(1, debug);
        }
        if (wifi) {
            ram_wifi_track_tx_power(1, debug);
        }
        ram_tsens_temp_read();
    }
    rom::fn<void(unsigned)>(Fn::exit_critical_phy)(state);
}

/// The TX power offset of the supply (phy_param 0x201) and the supply voltage in mV (0x202), once
/// (flags bit 22): 0 above 3.3 V.
void txpwr_offset() noexcept {
    constexpr std::uint32_t done = 1u << 22;
    if ((pp::get<std::uint32_t>(pp::flags) & done) != 0) {
        return;
    }
    const std::uint32_t mv = phy_get_vdd33();
    std::uint8_t offset = 0;
    if (supply_low(mv)) {
        const auto db = rom::fn<int(int, int)>(Fn::linear_to_db);
        const int now = db(static_cast<int>(mv), 3);
        offset = supply_offset(now, db(3300, 3));
    }
    pp::put<std::uint32_t>(0x200, mv << 16 | static_cast<std::uint32_t>(offset) << 8);
    pp::put<std::uint32_t>(pp::flags, pp::get<std::uint32_t>(pp::flags) | done);
}

}  // extern "C"
