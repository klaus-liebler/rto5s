// SPDX-License-Identifier: MIT
//
// The PHY's interface towards ESP-IDF's esp_phy and the small helpers behind it in rto5s's own
// code (docs/esp32s3-wifi-open.md, phase 4; facts in docs/esp32s3-wifi-hw/phy.md, "Wake-up and
// interface"): the RF's wake-up and close, the I2C master's reset, the channel-14 spectral mask, the
// interpolation over channels 1/6/11, the supply and bias measurements, flags set by esp_phy.
// These replace libphy's functions of the same name (port/esp32s3/wifi/phy/replaced.txt).
#include <cstdint>
#include <initializer_list>

#include "rtos/port/esp32s3/wifi/phy_param.hpp"
#include "rtos/port/esp32s3/wifi/phy_rom.hpp"

extern "C" {
// libphy or own (not this file)
void bias_reg_set(std::uint8_t on) noexcept;
void phy_set_tsens_power(std::uint8_t on) noexcept;
void rx_11b_opt(unsigned on) noexcept;
void wait_freq_set_busy() noexcept;
void phy_i2c_bbtop_wakeup() noexcept;
void phy_wifi_enable_set(unsigned on) noexcept;
void phy_i2c_enter_critical() noexcept;
void phy_i2c_exit_critical() noexcept;
void ram_wifi_set_tx_gain(std::uint8_t channel, std::uint8_t debug) noexcept;
int set_chanfreq(std::uint16_t mhz, std::int8_t second) noexcept;
// in the ROM
void rom_phy_freq_mem_backup(std::uint8_t backup, std::uint32_t* mem) noexcept;
std::uint8_t rom_phy_dig_reg_backup(std::uint8_t backup, std::uint32_t* mem) noexcept;
// this file's functions that call each other
void phy_set_most_tpw(std::int8_t power) noexcept;
void chan14_mic_cfg(std::uint8_t on) noexcept;
std::uint16_t get_bias_ref_code() noexcept;
}

namespace {
namespace rom = rtos::port::esp32s3::wifi::phy_rom;
namespace pp = rtos::port::esp32s3::wifi::phy_param_field;
using rom::Fn;

volatile std::uint32_t& reg(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }
void modify(std::uintptr_t a, std::uint32_t clear, std::uint32_t set) noexcept { reg(a) = (reg(a) & ~clear) | set; }
void call(Fn slot) noexcept { rom::fn<void()>(slot)(); }
unsigned sar2_volts(unsigned channel) noexcept { return rom::fn<unsigned(unsigned)>(Fn::get_sar2_vol)(channel); }

/// libphy's flags behind the RF's power state: 0x2A2 temperature sensor off (phy_xpd_tsens),
/// 0x2A3 RF closed (ram_phy_close_rf); both stop the tracking.
constexpr std::size_t tsens_off = 0x2A2;
constexpr std::size_t rf_closed = 0x2A3;
/// libphy's RF calibration data version (phy_get_rf_cal_version): stored calibration data of
/// another version is not used.
constexpr unsigned rf_cal_version = 711;
/// The power limit of channel 14 with its spectral mask (chan14_mic_enable: at most 48 = 12 dBm).
constexpr std::size_t chan14_power = 0x0E4;
constexpr int chan14_power_max = 48;

/// A value of channel `channel` (1..14) from those of channels 1, 6 and 11 (`at`): linear between
/// them (C division by 5), channels 12..14 channel 11's + 2.
constexpr std::uint8_t interpolate(const std::int8_t* at, std::uint8_t channel) {
    const auto i = static_cast<std::uint8_t>(channel - 1);
    if (i < 6) {
        return static_cast<std::uint8_t>((at[1] - at[0]) * i / 5 + static_cast<std::uint8_t>(at[0]));
    }
    if (i > 10) {
        return static_cast<std::uint8_t>(static_cast<std::uint8_t>(at[2]) + 2);
    }
    return static_cast<std::uint8_t>((at[2] - at[1]) * (i - 5) / 5 + static_cast<std::uint8_t>(at[1]));
}
constexpr std::int8_t interp_test[3] = {10, -10, 20};
static_assert(interpolate(interp_test, 1) == 10 && interpolate(interp_test, 3) == 2 &&
              interpolate(interp_test, 6) == 0xF6 && interpolate(interp_test, 9) == 8 &&
              interpolate(interp_test, 11) == 20 && interpolate(interp_test, 12) == 22 &&
              interpolate(interp_test, 14) == 22);

/// A two's complement field of `bits` bits.
constexpr std::int8_t signed_field(unsigned v, unsigned bits) {
    const unsigned half = 1u << (bits - 1);
    return static_cast<std::int8_t>(v >= half ? static_cast<int>(v) - static_cast<int>(2 * half) : static_cast<int>(v));
}
static_assert(signed_field(31, 6) == 31 && signed_field(32, 6) == -32 && signed_field(16, 5) == -16);

/// The supply in mV from the SAR reading `v` of it and of the bias reference `ref`: v x 15 x 256 /
/// ref (C division), 16 bits; `v` itself without a reference.
constexpr unsigned vdd33(int v, int ref) {
    return ref == 0 ? static_cast<unsigned>(v) : static_cast<std::uint16_t>(v * 15 * 256 / ref);
}
static_assert(vdd33(1000, 1164) == 3298 && vdd33(17, 0) == 17);

char version[] = "rto5s,711";
}  // namespace

extern "C" {

/// The temperature sensor off, once (phy_param 0x2A2).
void phy_xpd_tsens() noexcept {
    if (phy_param[tsens_off] == 0) {
        phy_set_tsens_power(0);
    }
    phy_param[tsens_off] = 1;
}

/// The RF off: unless the temperature sensor is off already, a last reading; the RF power-down
/// (ROM rom_phy_xpd_rf), the bias block off, block 103 register 2 = 6, BBPLL calibration on, the
/// hardware frequency sequencer off; phy_param 0x2A3 = 1.
void ram_phy_close_rf() noexcept {
    if (phy_param[tsens_off] == 0) {
        call(Fn::tsens_temp_read);
    }
    call(Fn::phy_xpd_rf);
    bias_reg_set(0);
    rom::i2c_write(103, 0, 2, 6);
    rom::fn<void(unsigned)>(Fn::phy_bbpll_cal)(1);
    call(Fn::phy_dis_hw_set_freq);
    phy_param[rf_closed] = 1;
}

/// The RF on again after ram_phy_close_rf, in the PHY's critical section: bias on, analog master
/// 0x130 bit 17 off and on, temperature sensor on, FE2 0x110 bits 8..9 = 2 during the set-up; the
/// BBPLL's registers 9 and 10 (phy_param 0x0D1, 0x0D2), the pbus, front-end, I2C, TX rate power,
/// digital gain, power control and channel registers again, the 11b options; block 103 after a
/// power-down; the AGC, the sequencer, the BBPLL calibration off; phy_param 0x2A2, 0x2A3 = 0;
/// Wi-Fi's baseband part off if phy_param 0x2A7.
void ram_phy_wakeup_init() noexcept {
    const auto state = rom::fn<unsigned()>(Fn::enter_critical_phy)();
    bias_reg_set(1);
    modify(0x6000'E130, 0x0002'0000u, 0);
    modify(0x6000'E130, 0, 0x0002'0000u);
    call(Fn::phy_dis_hw_set_freq);
    phy_set_tsens_power(1);
    modify(0x6000'6110, 0x300, 0x200);
    rom::i2c_write(102, 0, 9, phy_param[pp::bbpll_9]);
    rom::i2c_write(102, 0, 10, phy_param[pp::bbpll_10]);
    call(Fn::set_pbus_reg);
    call(Fn::fe_reg_init);
    call(Fn::fe_i2c_reg_renew);
    call(Fn::write_txrate_power_offset);
    rom::fn<void(const std::uint8_t*)>(Fn::wifi_tx_dig_gain)(phy_param + pp::tx_dig);
    rom::fn<void(const std::uint8_t*)>(Fn::bt_tx_dig_gain)(phy_param + pp::bt_dig);
    call(Fn::fe_txrx_reset);
    call(Fn::tx_pwctrl_bg_init);
    call(Fn::open_i2c_xpd);
    call(Fn::phy_i2c_init1);
    rom::fn<void(unsigned)>(Fn::write_chan_freq)(phy_param[pp::channel]);
    call(Fn::phy_reg_init);
    rx_11b_opt(1);
    rom::fn<void(unsigned)>(Fn::set_chan_reg)(0);
    wait_freq_set_busy();
    phy_i2c_bbtop_wakeup();
    modify(0x6000'6110, 0x200, 0);
    call(Fn::enable_agc);
    call(Fn::phy_en_hw_set_freq);
    rom::fn<void(unsigned)>(Fn::phy_bbpll_cal)(0);
    phy_param[rf_closed] = 0;
    phy_param[tsens_off] = 0;
    if (phy_param[pp::wifi_disable] != 0) {
        phy_wifi_enable_set(0);
    }
    rom::fn<void(unsigned)>(Fn::exit_critical_phy)(state);
}

/// Keep the BBPLL's register 5 bit 7 (USB-Serial-JTAG on the BBPLL): phy_param 0x2A6.
void phy_bbpll_en_usb(std::uint8_t keep) noexcept { phy_param[pp::bbpll_keep_5] = keep; }

/// esp_phy's combo-module flag (bit 0): phy_param 0x2A7, Wi-Fi's baseband part off after the start.
void phy_init_param_set(std::uint8_t param) noexcept { phy_param[pp::wifi_disable] = param & 1; }

/// The channel at `mhz` with the secondary channel `second` (set_chanfreq); always 0.
int phy_change_channel(int mhz, int /*enable*/, int /*force*/, int second) noexcept {
    (void)set_chanfreq(static_cast<std::uint16_t>(mhz), static_cast<std::int8_t>(second));
    return 0;
}

unsigned phy_get_rf_cal_version() noexcept { return rf_cal_version; }

/// esp_phy's log line: rto5s's PHY and the calibration data version.
char* get_phy_version_str() noexcept { return version; }

/// libphy's is empty.
void noise_check_loop() noexcept {}

/// The analog I2C master's two hosts (0x6000E000, 0x6000E004) out of a hung transfer: while bit
/// 25 (busy) is set, bit 26 (reset) written and waited for.
void ram_i2c_master_reset() noexcept {
    phy_i2c_enter_critical();
    for (const std::uintptr_t host : {0x6000'E000u, 0x6000'E004u}) {
        if ((reg(host) & 0x0200'0000u) != 0) {
            reg(host) = 0x0400'0000u;
            while ((reg(host) & 0x0200'0000u) != 0) {
            }
        }
    }
    phy_i2c_exit_critical();
}

/// The value of `channel` from those of channels 1, 6, 11 (see interpolate).
std::uint8_t ram_set_chan_cal_interp(const std::int8_t* at, std::uint8_t channel) noexcept {
    return interpolate(at, channel);
}

/// The channel-14 spectral mask (Japan) on or off: BB 0x400 bits 13..14 = 1 (on) or 3, and the
/// power limit of channel 14 (phy_param 0x0E4) or the normal one (0x098).
void chan14_mic_cfg(std::uint8_t on) noexcept {
    const std::uint32_t v = reg(0x6001'C400);
    if (on == 1) {
        reg(0x6001'C400) = (v & 0xFFFF'9FFFu) | 0x2000;
        phy_set_most_tpw(static_cast<std::int8_t>(phy_param[chan14_power]));
    } else {
        reg(0x6001'C400) = v | 0x6000;
        phy_set_most_tpw(static_cast<std::int8_t>(phy_param[pp::tx_power_limit]));
    }
}

/// The channel-14 mask's use (phy_param 0x0E6) and power limit (at most 48); off: the mask off.
void chan14_mic_enable(std::uint8_t on, std::int8_t power) noexcept {
    phy_param[pp::chan14_mic] = on;
    if (on == 0) {
        chan14_mic_cfg(0);
        return;
    }
    phy_param[chan14_power] = static_cast<std::uint8_t>(power < chan14_power_max ? power : chan14_power_max);
}

/// The highest target power (phy_param 0x098) and the gains again for the current channel.
void phy_set_most_tpw(std::int8_t power) noexcept {
    phy_param[pp::tx_power_limit] = static_cast<std::uint8_t>(power);
    ram_wifi_set_tx_gain(phy_param[pp::channel], 0);
}

/// The 11b low rates' detection: BB 0x860 bits 10 and 11, 0x87C bit 11.
void phy_enable_low_rate() noexcept {
    modify(0x6001'C860, 0, 0x400);
    modify(0x6001'C860, 0, 0x800);
    modify(0x6001'C87C, 0, 0x800);
}

void phy_freq_mem_backup(std::uint8_t backup, std::uint32_t* mem) noexcept { rom_phy_freq_mem_backup(backup, mem); }
std::uint8_t phy_dig_reg_backup(std::uint8_t backup, std::uint32_t* mem) noexcept {
    return rom_phy_dig_reg_backup(backup, mem);
}

/// An IQ correction word (phase << 6 | gain) as two signed bytes: gain (6 bits, or 5 without
/// `wide`), phase (6 bits).
void get_iq_value(std::int8_t* out, std::uint16_t iq, std::uint8_t wide) noexcept {
    out[0] = wide != 0 ? signed_field((iq >> 6) & 0x3F, 6) : signed_field((iq >> 6) & 0x1F, 5);
    out[1] = signed_field(iq & 0x3F, 6);
}

/// The bias block's reference through SAR2 (channel 3): block 106 register 2 bit 1 and register 7
/// bits 2..3 = 1 during the reading.
std::uint16_t get_bias_ref_code() noexcept {
    rom::i2c_write_mask(106, 0, 2, 1, 1, 1);
    rom::i2c_write_mask(106, 0, 7, 3, 2, 1);
    const auto code = static_cast<std::uint16_t>(sar2_volts(3));
    rom::i2c_write_mask(106, 0, 2, 1, 1, 0);
    rom::i2c_write_mask(106, 0, 7, 3, 2, 0);
    return code;
}

/// The supply in mV: SAR2 channel 3 with block 107 register 9 bit 7 on and the pbus in test mode
/// 4, scaled by the bias reference (vdd33).
std::uint32_t phy_get_vdd33() noexcept {
    const int ref = get_bias_ref_code();
    call(Fn::pbus_debugmode);
    rom::fn<void(unsigned, unsigned, unsigned)>(Fn::pbus_force_test)(4, 1, 2);
    rom::i2c_write_mask(107, 0, 9, 7, 7, 1);
    const unsigned mv = vdd33(static_cast<int>(sar2_volts(3)), ref);
    rom::i2c_write_mask(107, 0, 9, 7, 7, 0);
    rom::fn<void(unsigned, unsigned, unsigned)>(Fn::pbus_force_test)(4, 1, 0);
    call(Fn::pbus_workmode);
    return mv;
}

}  // extern "C"
