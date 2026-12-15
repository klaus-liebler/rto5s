// SPDX-License-Identifier: MIT
//
// The PHY's TX power control calibrations and the TX capacitor calibration in rto5s's own code
// (docs/esp32s3-wifi-open.md, phase 4; facts in docs/esp32s3-wifi-hw/phy.md, "TX power control").
// They replace libphy's functions of the same name (port/esp32s3/wifi/phy/replaced.txt).
#include <algorithm>
#include <array>
#include <cstdint>

#include "rtos/port/esp32s3/wifi/phy_param.hpp"
#include "rtos/port/esp32s3/wifi/phy_rom.hpp"

extern "C" {
void start_tx_tone_step(unsigned mode, int level, unsigned attenuation, unsigned a, unsigned b, unsigned c) noexcept;
void stop_tx_tone(int path) noexcept;
std::int16_t get_power_db(std::uint16_t offset) noexcept;
std::uint16_t get_tone_sar_dout(std::uint8_t n) noexcept;
void txcal_debuge_mode() noexcept;
void txcal_work_mode() noexcept;
int set_channel_rfpll_freq(std::int8_t channel, std::uint8_t xtal_code, std::int16_t offset_khz) noexcept;
int get_power_atten(std::int16_t level, std::int8_t start, std::uint8_t target, std::uint16_t offset,
                    std::uint8_t debug) noexcept;
// this file's functions, in the order they call each other
void pwdet_ref_code(std::uint8_t level) noexcept;
void rfcal_txcap(std::uint8_t level, std::uint8_t attenuation, std::uint8_t debug, std::uint8_t* out) noexcept;
void rfcal_pwrctrl(std::uint8_t level, const std::uint8_t* target_db, std::uint8_t count, std::uint8_t reference,
                   std::int8_t* out, std::uint16_t offset, std::uint8_t attenuation, std::uint8_t debug) noexcept;
void tx_pwctrl_init_cal(std::uint8_t mode, std::int8_t* offsets, std::uint8_t* base, std::int8_t* steps) noexcept;
}

namespace {
namespace rom = rtos::port::esp32s3::wifi::phy_rom;
namespace pp = rtos::port::esp32s3::wifi::phy_param_field;
using rom::Fn;

volatile std::uint32_t& reg(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }

/// The calibrations' three channels (libphy's rodata).
inline constexpr std::array<std::int8_t, 3> cal_channel = {1, 6, 11};

/// The power detector's reference register (analog configuration bus master, 0x6000E05C bits 0..15).
volatile std::uint32_t& pwdet_reference() noexcept { return reg(0x6000'E05C); }

/// TX capacitor `stage` (0, 1: I2C block 107 register 1 / 2 bits 0..3; 2: register 2 bits 4..7).
void write_txcap(unsigned stage, unsigned value) noexcept {
    if (stage == 1) {
        rom::i2c_write_mask(107, 0, 2, 3, 0, value);
    } else if (stage == 2) {
        rom::i2c_write_mask(107, 0, 2, 7, 4, value);
    } else {
        rom::i2c_write_mask(107, 0, 1, 3, 0, value);
    }
}

void set_txcap_reg(std::uint8_t* caps, unsigned channel) noexcept {
    rom::fn<void(std::uint8_t*, unsigned)>(Fn::set_txcap_reg)(caps, channel);
}

std::uint32_t flags() noexcept { return pp::get<std::uint32_t>(pp::flags); }
void set_flag(std::uint32_t bit) noexcept { pp::put<std::uint32_t>(pp::flags, flags() | bit); }
}  // namespace

extern "C" {

/// The power detector's zero and reference (docs: "TX power control"): the TX tone at `level`,
/// the SAR reading with the reference register at 0 into phy_param 0x0DA, at 0x5555 into 0x0DC;
/// the register is left at 0xAAAA.
void pwdet_ref_code(std::uint8_t level) noexcept {
    start_tx_tone_step(1, 128, level, 0, 0, 0);
    pwdet_reference() = pwdet_reference() & 0xFFFF'0000u;
    pp::put<std::uint16_t>(pp::sar_zero, get_tone_sar_dout(4));
    pwdet_reference() = (pwdet_reference() & 0xFFFF'0000u) | 0x5555u;
    pp::put<std::uint16_t>(pp::sar_reference, get_tone_sar_dout(4));
    pwdet_reference() = (pwdet_reference() & 0xFFFF'0000u) | 0xAAAAu;
}

/// `pwdet_ref_code(80)` once (flags bit 24), in pbus debug mode.
void pwdet_code_cal() noexcept {
    if ((flags() & (1u << 24)) != 0) {
        return;
    }
    txcal_debuge_mode();
    pwdet_ref_code(80);
    txcal_work_mode();
    set_flag(1u << 24);
}

/// The TX capacitors of the three stages (docs: "TX power control"): with the TX tone at `level`
/// and `attenuation`, each stage's value from 15 (stage 2: 7) down: the one with the highest SAR
/// reading wins; the search stops when a lower value reads more than 20 below the best. The
/// results go to `out` and the I2C registers.
void rfcal_txcap(std::uint8_t level, std::uint8_t attenuation, std::uint8_t /*debug*/, std::uint8_t* out) noexcept {
    start_tx_tone_step(1, level, attenuation, 0, 0, 0);
    for (unsigned stage = 0; stage < 3; ++stage) {
        auto cap = static_cast<std::uint8_t>(stage == 2 ? 7 : 15);
        out[stage] = cap;
        int best = 0;
        for (; static_cast<std::int8_t>(cap) >= 0; cap = static_cast<std::uint8_t>(cap - 1)) {
            write_txcap(stage, static_cast<unsigned>(static_cast<std::int8_t>(cap)));
            const int power = static_cast<std::int16_t>(get_tone_sar_dout(1));
            if (best < power) {
                out[stage] = cap;
                best = power;
            }
            if (best - power > 20 && static_cast<std::int8_t>(cap) < static_cast<int>(out[stage])) {
                break;
            }
        }
        write_txcap(stage, out[stage]);
    }
    stop_tx_tone(1);
}

/// The TX capacitors once (flags bit 18), at the channels 1, 6 and 11 into phy_param 0x158
/// (three per channel), the TX tone at the attenuation that gives 40 at channel 1.
void tx_cap_init() noexcept {
    if ((flags() & (1u << 18)) != 0) {
        return;
    }
    txcal_debuge_mode();
    std::uint8_t attenuation = 80;
    for (unsigned i = 0; i < 3; ++i) {
        set_channel_rfpll_freq(cal_channel[i], pp::get<std::uint8_t>(pp::xtal_code), 0);
        rom::i2c_write_mask(107, 0, 1, 3, 0, 10);
        rom::i2c_write_mask(107, 0, 2, 3, 0, 13);
        rom::i2c_write_mask(107, 0, 2, 7, 4, 4);
        if (i == 0) {
            attenuation = static_cast<std::uint8_t>(
                get_power_atten(128, static_cast<std::int8_t>(attenuation), 40, 224, 0));
        }
        rfcal_txcap(128, attenuation, 0, phy_param + pp::txcap + 3 * i);
    }
    txcal_work_mode();
    set_flag(1u << 18);
}

/// The TX power control (docs: "TX power control"): for the `count` entries of `target_db`, from
/// the last, the attenuation (0..100) at which the TX tone at `level` gives the entry's power
/// (the mean of two get_power_db(offset), (a + b + 4) / 8, at least 0): at most ten steps from
/// `attenuation` + the accumulated differences of the targets, each by the error (3/4 of it beyond
/// +-2, the error limited to +-24); done when the error is 0 after the first step, changes from
/// +1 to -1, or was 0 before, or the attenuation hits 0 (power too low) or 100 (too high).
/// `out` = attenuation - `reference` (at least -24).
void rfcal_pwrctrl(std::uint8_t level, const std::uint8_t* target_db, std::uint8_t count, std::uint8_t reference,
                   std::int8_t* out, std::uint16_t offset, std::uint8_t attenuation, std::uint8_t /*debug*/) noexcept {
    const int last = static_cast<int>(count) - 1;
    int correction = 0;
    for (auto index = static_cast<std::uint8_t>(last); static_cast<std::int8_t>(index) >= 0;
         index = static_cast<std::uint8_t>(index - 1)) {
        const int at = static_cast<std::int8_t>(index);
        const int target = target_db[at];
        if (at < last) {
            correction = static_cast<std::int16_t>(correction + target_db[at + 1] - target);
        }
        int att = 0;
        int previous = 2;
        for (int step = 0;;) {
            att = static_cast<std::int8_t>(attenuation) - static_cast<std::int8_t>(-correction);
            att = std::min(std::max(att, 0), 100);
            start_tx_tone_step(1, level, static_cast<unsigned>(att), 0, 0, 0);
            reg(0x6000'6040) = reg(0x6000'6040) & 0xFFFB'FFFFu;
            const int a = get_power_db(offset);
            const int b = get_power_db(offset);
            const int mean = (static_cast<std::int16_t>(a + b) + 4) >> 3;
            const int power = mean < 0 ? 0 : static_cast<std::int16_t>(mean);
            const int error = std::clamp<int>(static_cast<std::int16_t>(power - target), -24, 24);
            if (error == 0 && step != 0) {
                break;
            }
            if ((error == -1 && previous == 1) || previous == 0) {
                break;
            }
            if ((att == 0 && error < 0) || (att == 100 && error > 0)) {
                break;
            }
            correction += error;
            if (error < -2 || error > 2) {
                correction -= error >> 2;
            }
            correction = static_cast<std::int16_t>(correction);
            ++step;
            if (step == 10) {
                break;
            }
            previous = error;
        }
        out[at] = static_cast<std::int8_t>(std::max(static_cast<int>(static_cast<std::int8_t>(att - reference)), -24));
    }
    stop_tx_tone(1);
}

/// The TX power control's offsets at the channels 1, 6 and 11 (docs: "TX power control"): mode 0
/// (Wi-Fi) the TX tone at 128 to 40 dB with each channel's TX capacitors, else (Bluetooth) at 32
/// to 6 dB with channel 6's; each channel's `rfcal_pwrctrl` from the previous result (phy_param
/// 0x0D8, which ends at the reference + the last result) into `steps` and `offsets`. If the first
/// offset is outside 8..28 (mode 0; else 12..40), all three move by its distance from 15 (19),
/// limited to +-40, and `base` = 56 + that; else `base` = 56.
void tx_pwctrl_init_cal(std::uint8_t mode, std::int8_t* offsets, std::uint8_t* base, std::int8_t* steps) noexcept {
    std::uint8_t level = 128;
    int center = 15;
    int upper = 28;
    int lower = 8;
    std::uint8_t reference = 40;
    if (mode != 0) {
        set_txcap_reg(phy_param + pp::txcap, 6);
        level = 32;
        center = 19;
        upper = 40;
        lower = 12;
        reference = 6;
    }
    const std::uint8_t target = 56;
    for (unsigned i = 0; i < 3; ++i) {
        const auto channel = cal_channel[i];
        set_channel_rfpll_freq(channel, pp::get<std::uint8_t>(pp::xtal_code), 0);
        if (mode == 0) {
            set_txcap_reg(phy_param + pp::txcap, static_cast<std::uint8_t>(channel));
        }
        rfcal_pwrctrl(level, &target, 1, reference, steps + i, 224, pp::get<std::uint8_t>(pp::txiq_attenuation), 0);
        const std::int8_t step = steps[i];
        offsets[i] = step;
        pp::put<std::uint8_t>(pp::txiq_attenuation, static_cast<std::uint8_t>(reference + step));
    }
    const int first = offsets[0];
    if (first < lower || first > upper) {
        const auto shift = static_cast<std::uint8_t>(rom::fn<int(int, int, int)>(Fn::get_data_sat)(
            static_cast<std::int8_t>(offsets[0] - center), 40, -40));
        *base = static_cast<std::uint8_t>(shift + target);
        for (unsigned i = 0; i < 3; ++i) {
            offsets[i] = static_cast<std::int8_t>(offsets[i] - shift);
        }
    } else {
        *base = target;
    }
}

/// The TX power control once (flags bit 20), in pbus debug mode at channel 1: the TX capacitors
/// of channel 1, `pwdet_ref_code(80)`, start attenuation 80, then (unless phy_param 0x204 bits
/// 0..3 are 1) `tx_pwctrl_init_cal(0)` into phy_param 0x16F, 0x175 and 0x172; the channel is 11
/// afterwards.
void tx_pwctrl_init(unsigned /*unused*/) noexcept {
    if ((flags() & (1u << 20)) != 0) {
        return;
    }
    txcal_debuge_mode();
    set_channel_rfpll_freq(1, pp::get<std::uint8_t>(pp::xtal_code), 0);
    set_txcap_reg(phy_param + pp::txcap, 1);
    pwdet_ref_code(80);
    pp::put<std::uint8_t>(pp::txiq_attenuation, 80);
    if ((pp::get<std::uint8_t>(pp::init_mode) & 0xF) != 1) {
        tx_pwctrl_init_cal(0, reinterpret_cast<std::int8_t*>(phy_param + pp::pwctrl_offset), phy_param + pp::pwctrl_base,
                           reinterpret_cast<std::int8_t*>(phy_param + pp::pwctrl_step));
    }
    txcal_work_mode();
    set_flag(1u << 20);
    pp::put<std::int8_t>(pp::channel, 11);
}

}  // extern "C"
