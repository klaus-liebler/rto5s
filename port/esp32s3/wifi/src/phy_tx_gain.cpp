// SPDX-License-Identifier: MIT
//
// The PHY's TX gain selection in rto5s's own code (docs/esp32s3-wifi-open.md, phase 4; facts in
// docs/esp32s3-wifi-hw/phy.md, "TX gain"). These replace libphy's functions of the same name
// (port/esp32s3/wifi/phy/replaced.txt); the ROM's function table points at them. The baseband
// gain word conversions and the gain memory writer are the ROM's (rom_txbbgain_to_index,
// rom_index_to_txbbgain, rom_set_tx_gain_mem: the ROM linker script defines them, so libphy's
// copies of them are never linked either).
#include <algorithm>
#include <array>
#include <cstdint>

#include "rtos/port/esp32s3/wifi/phy_param.hpp"
#include "rtos/port/esp32s3/wifi/phy_rom.hpp"

extern "C" {
// libphy (not replaced yet)
extern std::uint8_t chip7_phy_init_ctrl[];
int phy_printf(const char* format, ...);
void ram_wifi_tx_dig_gain_reg(const std::int8_t* gains) noexcept;
void bt_txdc_cal() noexcept;
void bt_txiq_cal() noexcept;
void bt_tx_pwctrl_init() noexcept;
void bt_txpwr_freq(std::uint8_t* param) noexcept;
// this file's functions, in the order they call each other
void dig_gain_check(std::uint16_t* bb, std::int16_t* dig) noexcept;
std::uint8_t get_tx_gain_value(std::uint8_t index, std::int16_t cal, std::int16_t target, std::uint8_t* gain,
                               std::uint16_t* bb, std::int16_t* rest, const std::uint8_t* gain_table,
                               const std::uint16_t* bb_table, const std::int16_t* power_table, std::uint8_t count,
                               std::int8_t limit) noexcept;
void ram_get_rate_fcc_index(std::uint8_t channel, std::uint8_t* limits, const std::uint8_t* per_channel,
                            const std::uint8_t* per_band) noexcept;
void ram_get_chan_target_power(std::uint8_t channel, std::int8_t limit, std::int8_t* out, const std::uint8_t* rate_power,
                               std::uint8_t fcc, const std::uint8_t* per_channel, const std::uint8_t* per_band) noexcept;
void ram_wifi_get_tx_gain(std::uint8_t channel, std::uint8_t* cal, const std::int8_t* target, std::int8_t base,
                          std::int8_t backoff, const std::uint8_t* gain_table, const std::uint16_t* bb_table,
                          const std::int16_t* power_table, std::int8_t* dig_out, std::uint16_t* bb_out,
                          std::uint8_t* gain_out, std::uint8_t* unused, std::uint8_t debug) noexcept;
void ram_bt_get_tx_gain(const std::uint8_t* param, std::int8_t cal, std::int8_t backoff, const std::uint8_t* gain_table,
                        const std::uint16_t* bb_table, const std::int16_t* power_table, std::int8_t* dig_out,
                        std::uint8_t* gain_out, std::uint8_t start, std::int8_t step, std::uint8_t debug) noexcept;
void ram_wifi_tx_dig_gain(const std::int8_t* gains) noexcept;
void ram_wifi_set_tx_gain(std::uint8_t channel, std::uint8_t debug) noexcept;
void ram_bt_set_tx_gain(std::uint8_t debug) noexcept;
}

namespace {
namespace rom = rtos::port::esp32s3::wifi::phy_rom;
namespace pp = rtos::port::esp32s3::wifi::phy_param_field;
using rom::Fn;

template <typename T>
T* field(std::size_t offset) noexcept {
    return reinterpret_cast<T*>(phy_param + offset);
}

}  // namespace

extern "C" {

/// A positive digital gain `dig` moves into the baseband gain: up to four index steps (to at most
/// index 4), each 8 off the digital gain, while it is above 0.
void dig_gain_check(std::uint16_t* bb, std::int16_t* dig) noexcept {
    auto index = static_cast<std::uint8_t>(rom::fn<unsigned(unsigned)>(Fn::txbbgain_to_index)(*bb));
    auto d = static_cast<std::uint8_t>(*dig);
    const auto end = static_cast<std::uint8_t>(index + 4);
    while (index < 4 && static_cast<std::int8_t>(d) > 0) {
        index = static_cast<std::uint8_t>(index + 1);
        d = static_cast<std::uint8_t>(d - 8);
        if (index == end) {
            break;
        }
    }
    *bb = static_cast<std::uint16_t>(rom::fn<unsigned(unsigned)>(Fn::index_to_txbbgain)(index));
    *dig = static_cast<std::int8_t>(d);
}

/// The TX gain step for `target` (0.25 dB): from `index`, at most `count` moves along the falling
/// `power_table` to the step whose power is at most the target with the one before above it.
/// `rest` = target - that step's power; with `cal` added above `limit`, one step lower (more
/// power). The step's gain, baseband word and the rest go out; returns the step.
std::uint8_t get_tx_gain_value(std::uint8_t index, std::int16_t cal, std::int16_t target, std::uint8_t* gain,
                               std::uint16_t* bb, std::int16_t* rest, const std::uint8_t* gain_table,
                               const std::uint16_t* bb_table, const std::int16_t* power_table, std::uint8_t count,
                               std::int8_t limit) noexcept {
    for (std::uint8_t moves = 0; moves != count; moves = static_cast<std::uint8_t>(moves + 1)) {
        if (target < power_table[index]) {
            if (index == count - 1) {
                break;
            }
            index = static_cast<std::uint8_t>(index + 1);
            if (target >= power_table[index]) {
                break;
            }
        } else {
            if (index == 0 || target < power_table[index - 1]) {
                break;
            }
            index = static_cast<std::uint8_t>(index - 1);
        }
    }
    const auto first = static_cast<std::int16_t>(target - power_table[index]);
    if (limit < first + cal && index != 0) {
        index = static_cast<std::uint8_t>(index - 1);
    }
    *rest = static_cast<std::int16_t>(target - power_table[index]);
    *gain = gain_table[index];
    *bb = bb_table[index];
    return index;
}

/// The regulatory limits (at most 100) of `channel`'s four rate groups: three rows of 14 channels
/// in `per_channel`, and `per_band` for the channels 3..11 (its first entry below, its last above).
void ram_get_rate_fcc_index(std::uint8_t channel, std::uint8_t* limits, const std::uint8_t* per_channel,
                            const std::uint8_t* per_band) noexcept {
    const std::uint8_t* row = per_channel + channel;
    const auto band = static_cast<std::uint8_t>(channel - 3);
    std::uint8_t last = band <= 8 ? per_band[channel - 3] : channel >= 3 ? per_band[8] : per_band[0];
    limits[0] = std::min<std::uint8_t>(row[-1], 100);
    limits[1] = std::min<std::uint8_t>(row[13], 100);
    limits[2] = std::min<std::uint8_t>(row[27], 100);
    limits[3] = std::min<std::uint8_t>(last, 100);
}

/// The target power of the 14 rates at `channel`: `rate_power`, with `fcc` 1 limited by the rate
/// groups' regulatory limits (rates 0..1, 2..5, 6..9, 10..13), each at most `limit`.
void ram_get_chan_target_power(std::uint8_t channel, std::int8_t limit, std::int8_t* out, const std::uint8_t* rate_power,
                               std::uint8_t fcc, const std::uint8_t* per_channel, const std::uint8_t* per_band) noexcept {
    std::array<std::uint8_t, 4> limits = {100, 100, 100, 100};
    if (fcc == 1) {
        ram_get_rate_fcc_index(channel, limits.data(), per_channel, per_band);
    }
    for (unsigned i = 0; i < 14; ++i) {
        const auto v = static_cast<std::int8_t>(rate_power[i]);
        out[i] = v;
        const int group = limits[i < 2 ? 0 : i < 6 ? 1 : i <= 9 ? 2 : 3];
        if (group < v) {
            out[i] = static_cast<std::int8_t>(group);
        }
        out[i] = static_cast<std::int8_t>(std::min<int>(out[i], limit));
    }
}

/// The Bluetooth power at `channel` (0..78) between the three entries of `table` (channels 12
/// and 37), rounded.
std::uint8_t bt_chan_pwr_interp(const std::uint8_t* table, std::uint8_t channel) noexcept {
    const auto t0 = static_cast<std::int8_t>(table[0]);
    const auto t1 = static_cast<std::int8_t>(table[1]);
    const auto t2 = static_cast<std::int8_t>(table[2]);
    if (channel <= 37) {
        const int round = channel <= 12 ? -12 : 12;
        return static_cast<std::uint8_t>(((t1 - t0) * (channel - 12) + round) / 25 + table[0]);
    }
    return static_cast<std::uint8_t>(((t2 - t1) * (channel - 37) + 12) / 25 + table[1]);
}

/// The TX power control offsets (phy_param 0x16F) out, the other two outputs 0.
void phy_get_txpwr_param(unsigned /*unused*/, std::uint8_t* zero, unsigned /*unused*/, std::uint8_t* offsets) noexcept {
    offsets[0] = phy_param[pp::pwctrl_offset];
    offsets[1] = phy_param[pp::pwctrl_offset + 1];
    offsets[2] = phy_param[pp::pwctrl_offset + 2];
    zero[0] = 0;
    zero[1] = 0;
}

/// The Wi-Fi TX gains of the 14 rates at `channel` (docs: "TX gain"): each rate's target (less
/// `base`, plus `backoff`) through `get_tx_gain_value` against the gain table, from the previous
/// rate's step, with the channel's interpolated power control offset; a positive digital gain
/// moves into the baseband gain.
void ram_wifi_get_tx_gain(std::uint8_t channel, std::uint8_t* cal, const std::int8_t* target, std::int8_t base,
                          std::int8_t backoff, const std::uint8_t* gain_table, const std::uint16_t* bb_table,
                          const std::int16_t* power_table, std::int8_t* dig_out, std::uint16_t* bb_out,
                          std::uint8_t* gain_out, std::uint8_t* /*unused*/, std::uint8_t debug) noexcept {
    const auto offset = static_cast<std::int8_t>(rom::fn<int(std::uint8_t*, unsigned)>(Fn::set_chan_cal_interp)(cal, channel));
    const auto offset16 = static_cast<std::uint16_t>(offset);
    const auto cal16 = static_cast<std::int16_t>(-offset16);
    std::uint8_t index = 0;
    for (unsigned i = 0; i < 14; ++i) {
        const int power = backoff + (target[i] - base);
        std::uint8_t gain = 0;
        std::uint16_t bb = 0;
        std::int16_t rest = 0;
        index = get_tx_gain_value(index, cal16, static_cast<std::int16_t>(power), &gain, &bb, &rest, gain_table,
                                  bb_table, power_table, 18, 0);
        auto dig = static_cast<std::int16_t>(static_cast<std::uint16_t>(rest) - offset16);
        if (dig >= 1) {
            dig_gain_check(&bb, &dig);
        }
        dig_out[i] = static_cast<std::int8_t>(dig);
        bb_out[i] = bb;
        gain_out[i] = gain;
        if (debug != 0) {
            phy_printf("%d,0x%x,0x%x,%d, %d, power=%d, %d\n", i, gain, bb_out[i], dig_out[i], rest, target[i], power);
        }
    }
}

/// The Bluetooth TX gains of the 16 power levels (from `start` - 256 in `step` * 4, limited to
/// -96..80): each against the Bluetooth gain table (14 steps, limit -8); the digital gain is the
/// rest less phy_param 0x17A, at least -64.
void ram_bt_get_tx_gain(const std::uint8_t* param, std::int8_t cal, std::int8_t backoff, const std::uint8_t* gain_table,
                        const std::uint16_t* bb_table, const std::int16_t* power_table, std::int8_t* dig_out,
                        std::uint8_t* gain_out, std::uint8_t start, std::int8_t step, std::uint8_t debug) noexcept {
    const auto step4 = static_cast<std::uint16_t>(step << 2);
    const int base = backoff - cal;
    std::uint16_t level = 0;
    std::uint8_t index = 0;
    for (unsigned i = 0; i < 16; ++i) {
        const int sat = rom::fn<int(int, int, int)>(Fn::get_data_sat)(
            static_cast<std::int16_t>(level + static_cast<std::int8_t>(start)), 80, -96);
        const auto bt_cal = static_cast<std::uint16_t>(static_cast<std::int8_t>(param[1]));
        const auto power = static_cast<std::int16_t>(base + sat);
        std::uint8_t gain = 0;
        std::uint16_t bb = 0;
        std::int16_t rest = 0;
        index = get_tx_gain_value(index, static_cast<std::int16_t>(-bt_cal), power, &gain, &bb, &rest, gain_table,
                                  bb_table, power_table, 14, -8);
        const auto dig = static_cast<std::int8_t>(
            std::max<int>(static_cast<std::int16_t>(static_cast<std::uint16_t>(rest) - bt_cal), -64));
        gain_out[i] = gain;
        dig_out[i] = dig;
        if (debug != 0) {
            phy_printf("%d,0x%x,%d, %d, power=%d, %d\n", i, gain_out[i], dig, rest, static_cast<std::int16_t>(sat), power);
        }
        level = static_cast<std::uint16_t>(level + step4);
    }
}

/// The Wi-Fi digital gains of the 14 rates plus phy_param 0x000..0x00D, 3 more for the rates 0, 1
/// and 10..13, into the registers.
void ram_wifi_tx_dig_gain(const std::int8_t* gains) noexcept {
    std::array<std::int8_t, 14> sum;
    for (unsigned i = 0; i < 14; ++i) {
        sum[i] = static_cast<std::int8_t>(gains[i] + phy_param[pp::tx_dig_offset + i]);
    }
    for (unsigned i : {0u, 1u, 10u, 11u, 12u, 13u}) {
        sum[i] = static_cast<std::int8_t>(sum[i] + 3);
    }
    ram_wifi_tx_dig_gain_reg(sum.data());
}

/// The Wi-Fi TX gains at `channel` (unless phy_param 0x099 holds them): the rates' target powers
/// (with the regulatory limits if phy_param 0x104 is 1), `ram_wifi_get_tx_gain` with the power
/// control offsets (phy_param 0x2CA/0x2C9 if 0x2C8 is 1, else 0x16F/0x175), the gain memory, the
/// digital gains.
void ram_wifi_set_tx_gain(std::uint8_t channel, std::uint8_t debug) noexcept {
    if (phy_param[pp::tx_gain_fixed] != 0) {
        return;
    }
    const auto backoff = static_cast<std::int8_t>(phy_param[pp::tx_power_max] - phy_param[pp::tx_power_backoff]);
    std::array<std::int8_t, 14> target;
    ram_get_chan_target_power(channel, static_cast<std::int8_t>(phy_param[pp::tx_power_limit]), target.data(),
                              phy_param + pp::rate_power, phy_param[pp::fcc_enable], chip7_phy_init_ctrl,
                              phy_param + pp::fcc_limit);
    const bool alt = phy_param[pp::pwctrl_alt] == 1;
    rom::fn<void(std::uint8_t, std::uint8_t*, const std::int8_t*, int, int, const std::uint8_t*, const std::uint16_t*,
                 const std::int16_t*, std::int8_t*, std::uint16_t*, std::uint8_t*, std::uint8_t*, unsigned)>(
        Fn::wifi_get_tx_gain)(channel, phy_param + (alt ? pp::pwctrl_alt_offset : pp::pwctrl_offset), target.data(),
                              static_cast<std::int8_t>(phy_param[alt ? pp::pwctrl_alt_base : pp::pwctrl_base]), backoff,
                              phy_param + pp::tx_gain_code, field<std::uint16_t>(pp::tx_gain_word),
                              field<std::int16_t>(pp::tx_gain_power), field<std::int8_t>(pp::tx_dig),
                              field<std::uint16_t>(pp::tx_bb), phy_param + pp::tx_gain, phy_param, debug);
    rom::fn<void(unsigned, unsigned, const std::uint8_t*, const std::uint16_t*, const std::uint16_t*,
                 const std::uint16_t*)>(Fn::set_tx_gain_mem)(0, 14, phy_param + pp::tx_gain,
                                                             field<std::uint16_t>(pp::tx_bb),
                                                             field<std::uint16_t>(pp::txdc_table),
                                                             field<std::uint16_t>(pp::txiq_result));
    rom::fn<void(const std::int8_t*)>(Fn::wifi_tx_dig_gain)(field<std::int8_t>(pp::tx_dig));
}

/// The Bluetooth TX gains (16 levels from -96 in 3 dB) with phy_param 0x179's calibration, the
/// gain memory 16 above Wi-Fi's, the ROM's Bluetooth digital gains.
void ram_bt_set_tx_gain(std::uint8_t debug) noexcept {
    rom::fn<void(const std::uint8_t*, int, int, const std::uint8_t*, const std::uint16_t*, const std::int16_t*,
                 std::int8_t*, std::uint8_t*, unsigned, int, unsigned)>(Fn::bt_get_tx_gain)(
        phy_param + pp::bt_param, static_cast<std::int8_t>(phy_param[pp::bt_base]),
        static_cast<std::int8_t>(phy_param[pp::bt_power_max] - phy_param[pp::tx_power_backoff]),
        phy_param + pp::bt_gain_code, field<std::uint16_t>(pp::tx_gain_word), field<std::int16_t>(pp::bt_gain_power),
        field<std::int8_t>(pp::bt_dig), phy_param + pp::bt_gain, 0xA0, 3, debug);
    rom::fn<void(unsigned, unsigned, const std::uint8_t*, const std::uint16_t*, const std::uint16_t*,
                 const std::uint16_t*)>(Fn::set_tx_gain_mem)(1, 16, phy_param + pp::bt_gain,
                                                             field<std::uint16_t>(pp::bt_bb),
                                                             field<std::uint16_t>(pp::bt_txdc),
                                                             field<std::uint16_t>(pp::bt_txiq));
    rom::fn<void(const std::int8_t*)>(Fn::bt_tx_dig_gain)(field<std::int8_t>(pp::bt_dig));
}

/// The TX power backoff `backoff` into phy_param 0x09A, then the Wi-Fi TX gains at the current
/// channel and the Bluetooth ones.
void target_power_backoff(std::int8_t backoff) noexcept {
    phy_param[pp::tx_power_backoff] = static_cast<std::uint8_t>(backoff);
    rom::fn<void(unsigned, unsigned)>(Fn::wifi_set_tx_gain)(phy_param[pp::channel], 0);
    rom::fn<void(unsigned)>(Fn::bt_set_tx_gain)(0);
}

/// Bluetooth's TX calibrations (DC, IQ, power control), its TX gains, its power per frequency.
void bt_tx_gain_init() noexcept {
    bt_txdc_cal();
    bt_txiq_cal();
    bt_tx_pwctrl_init();
    rom::fn<void(unsigned)>(Fn::bt_set_tx_gain)(0);
    bt_txpwr_freq(phy_param + pp::bt_param);
}

}  // extern "C"
