// SPDX-License-Identifier: MIT
//
// The PHY's TX calibrations in rto5s's own code (docs/esp32s3-wifi-open.md, phase 4; facts in
// docs/esp32s3-wifi-hw/phy.md, "TX DC calibration"). They replace libphy's functions of the same
// name (port/esp32s3/wifi/phy/replaced.txt).
#include <algorithm>
#include <cstdint>
#include <initializer_list>

#include "rtos/port/esp32s3/wifi/phy_param.hpp"
#include "rtos/port/esp32s3/wifi/phy_rom.hpp"

extern "C" {
void ets_delay_us(std::uint32_t us);
void start_tx_tone_step(unsigned mode, int level, unsigned attenuation, unsigned a, unsigned b, unsigned c) noexcept;
std::int16_t get_power_db(std::uint16_t offset) noexcept;
std::int16_t txtone_linear_pwr() noexcept;
std::uint8_t txiq_set_reg(std::int8_t value, std::uint8_t phase) noexcept;
void txcal_debuge_mode() noexcept;
void txcal_work_mode() noexcept;
void tx_pwctrl_init_cal(std::uint8_t mode, std::int8_t* offsets, std::uint8_t* base, std::int8_t* steps) noexcept;
std::uint8_t bt_chan_pwr_interp(const std::uint8_t* table, std::uint8_t channel) noexcept;
}

namespace {
namespace rom = rtos::port::esp32s3::wifi::phy_rom;
namespace pp = rtos::port::esp32s3::wifi::phy_param_field;
using rom::Fn;

volatile std::uint32_t& reg(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }
inline constexpr std::uintptr_t fe = 0x6000'6000;

void force_test(unsigned block, unsigned path, unsigned value) noexcept {
    rom::fn<void(unsigned, unsigned, unsigned)>(Fn::pbus_force_test)(block, path, value & 0xFFFF);
}

/// The TX DC comparator (analog configuration bus master, 0x6000E04C): bits 0..23 the
/// measurement's configuration, bit 1 starts it, bit 24 done, bits 31 and 30 the signs of the I
/// and Q offsets (set: the correction is too high).
volatile std::uint32_t& comparator() noexcept { return *reinterpret_cast<volatile std::uint32_t*>(0x6000'E04C); }
void comparator_config(std::uint32_t config) noexcept { comparator() = (comparator() & 0xFF00'0000) | config; }
}  // namespace

extern "C" {

/// TX DC calibration at the current TX gain, for both paths: a successive approximation of the
/// I and Q corrections (pbus test registers 2 and 3, 9 bits, start 0x100) with the comparator's
/// signs, step 124 halved (+1) down to 1, 12 steps; the mean of the last four is set and stored
/// in `out` (I, Q per path).
void txdc_cal_v70(std::int16_t* out) noexcept {
    force_test(2, 2, 0x100);
    force_test(3, 2, 0x100);
    for (unsigned path = 1; path < 3; ++path) {
        int i = 0x100;
        int q = 0x100;
        int i_sum = 0;
        int q_sum = 0;
        int step = 124;
        for (unsigned n = 0; n < 12; ++n) {
            force_test(3, path, static_cast<std::uint16_t>(q));
            force_test(2, path, static_cast<std::uint16_t>(i));
            ets_delay_us(2);
            comparator_config(0x113CF1);
            comparator_config(0x113CF3);
            while ((comparator() & 0x0100'0000) == 0) {
            }
            const std::uint32_t sign_i = comparator();
            const std::uint32_t sign_q = comparator() & 0x4000'0000;
            i = (sign_i & 0x8000'0000) != 0 ? std::max(static_cast<std::int16_t>(i - step), std::int16_t{0})
                                           : std::min(static_cast<std::int16_t>(i + step), std::int16_t{0x1FF});
            q = sign_q != 0 ? std::max(static_cast<std::int16_t>(q - step), std::int16_t{0})
                            : std::min(static_cast<std::int16_t>(q + step), std::int16_t{0x1FF});
            step = step == 2 ? 1 : (step >> 1) + 1;
            if (n >= 8) {
                i_sum = static_cast<std::int16_t>(i_sum + i);
                q_sum = static_cast<std::int16_t>(q_sum + q);
            }
        }
        const int q_mean = (q_sum + 2) >> 2;
        const int i_mean = (i_sum + 2) >> 2;
        force_test(3, path, static_cast<std::uint16_t>(q_mean));
        force_test(2, path, static_cast<std::uint16_t>(i_mean));
        out[0] = static_cast<std::int16_t>(i_mean);
        out[1] = static_cast<std::int16_t>(q_mean);
        out += 2;
    }
    comparator_config(0x113CF0);
}

/// TX DC calibration of the five TX baseband gains (ROM index_to_txbbgain 0..4) with the TX on at
/// `code`/`word` in pbus debug mode; `force` also sets bit 1 of pbus test register 1 path 1. The
/// results go to `out` (four values per gain).
void txdc_cal_init(std::int16_t* out, std::uint16_t code, std::uint16_t word, std::uint8_t force) noexcept {
    rom::fn<void()>(Fn::pbus_debugmode)();
    rom::fn<void(unsigned, unsigned)>(Fn::pbus_xpd_tx_on)(code, word);
    if (force != 0) {
        const auto v = rom::fn<unsigned(unsigned, unsigned)>(Fn::pbus_rd)(1, 1);
        force_test(1, 1, v | 2);
    }
    for (unsigned g = 0; g < 5; ++g) {
        force_test(1, 2, rom::fn<unsigned(unsigned)>(Fn::index_to_txbbgain)(g));
        txdc_cal_v70(out + 4 * g);
    }
    rom::fn<void(unsigned)>(Fn::pbus_xpd_rx_on)(0);
    rom::fn<void()>(Fn::pbus_workmode)();
}

/// The attenuation (0..120) at which the TX tone's power (get_power_db(offset) / 4) is within
/// +-3 of `target`: at most six steps from `start`, each by the difference (3/4 of it when the
/// power is too low); if attenuation and power both rose, the attenuation goes back 20 below the
/// previous. `debug` printed the steps in libphy; here it does nothing.
int get_power_atten(std::int16_t level, std::int8_t start, std::uint8_t target, std::uint16_t offset,
                    std::uint8_t /*debug*/) noexcept {
    int att = start;
    int previous_att = 0;
    int previous_db = 0;
    for (unsigned k = 0;; ++k) {
        start_tx_tone_step(1, level, static_cast<std::uint8_t>(att), 0, 0, 0);
        ets_delay_us(2);
        const auto db = static_cast<std::int16_t>(get_power_db(offset) >> 2);
        const auto diff = static_cast<std::int16_t>(db - target);
        if (k != 0 && previous_att < att && previous_db < db) {
            att = static_cast<std::int16_t>(previous_att - 20);
        }
        if (static_cast<std::uint16_t>(diff + 3) < 7) {
            return att;
        }
        const int step = diff < 1 ? (3 * diff) / 4 : diff;
        const auto next = static_cast<std::int16_t>(step + att);
        if (next < 0) {
            return 0;
        }
        if (next > 120) {
            return 120;
        }
        if (k == 5) {
            return next;
        }
        previous_att = att;
        previous_db = db;
        att = next;
    }
}

/// The TX tone's power with the IQ test signal (FE 0x040: `level` / 4, 0x2C0000, `path` << 26,
/// -`attenuation` << 10; FE 0x050 bits 0..1: `level` % 4), then with the test path switched
/// (FE 0x040 bits 24..27: `path` << 3 | !`path`).
void txiq_get_mis_pwr(std::uint8_t path, std::uint8_t attenuation, std::int16_t level, std::int16_t* first,
                      std::int16_t* second) noexcept {
    const std::uint32_t test = (static_cast<std::uint32_t>(level >> 2) | 0x2C'0000u | (static_cast<std::uint32_t>(path) << 26) |
                                (static_cast<std::uint32_t>(static_cast<std::uint8_t>(-attenuation)) << 10)) &
                               0x0FFF'FFFFu;
    reg(fe + 0x040) = (reg(fe + 0x040) & 0xF000'0000u) | test;
    reg(fe + 0x050) = (reg(fe + 0x050) & ~3u) | (static_cast<std::uint32_t>(level) & 3u);
    ets_delay_us(2);
    *first = txtone_linear_pwr();
    const std::uint32_t mode = (((path ^ 1u) & 1u) | (static_cast<std::uint32_t>(path) << 3)) & 0xFu;
    reg(fe + 0x040) = (reg(fe + 0x040) & 0xF0FF'FFFFu) | mode << 24;
    ets_delay_us(2);
    *second = txtone_linear_pwr();
}

/// TX IQ correction search: seven rounds of measuring the gain error (path 1, attenuation
/// `attenuation` - 12) and the phase error (path 0) and correcting by them; the first three
/// rounds correct directly, from the fourth the errors are summed and the round ends the search
/// when both are below 2; after the seventh the mean of the last four is applied. The result
/// (phase, gain) is set and stored in `out`.
void txiq_cover(std::uint8_t attenuation, std::int16_t level, std::int8_t* out) noexcept {
    const auto abs = rom::fn<int(int)>(Fn::abs_temp);
    const std::uint8_t gain_attenuation =
        static_cast<std::uint8_t>(std::max<int>(static_cast<std::int8_t>(attenuation - 12), 0));
    std::uint8_t phase = 0;
    std::uint8_t gain = 0;
    std::uint8_t phase_sum = 0;
    std::uint8_t gain_sum = 0;
    for (unsigned k = 0; k < 7; ++k) {
        phase = txiq_set_reg(static_cast<std::int8_t>(phase), 1);
        gain = txiq_set_reg(static_cast<std::int8_t>(gain), 0);
        std::int16_t first;
        std::int16_t second;
        txiq_get_mis_pwr(1, gain_attenuation, level, &first, &second);
        int smaller = std::min(second, first);
        if (smaller == 0) {
            smaller = 1;
        }
        out[0] = static_cast<std::int8_t>(((((second - first) << 11) / smaller) + 16) >> 5);
        txiq_get_mis_pwr(0, attenuation, level, &first, &second);
        int sum = static_cast<std::int16_t>(first + second);
        if (sum == 0) {
            sum = 1;
        }
        const int phase_error = ((((first - second) << 12) / sum) + 16) >> 5;
        out[1] = static_cast<std::int8_t>(phase_error);
        const auto gain_error = static_cast<std::uint8_t>(out[0]);
        if (k < 3) {
            phase = static_cast<std::uint8_t>(phase - gain_error);
            gain = static_cast<std::uint8_t>(gain - phase_error);
            continue;
        }
        gain_sum = static_cast<std::uint8_t>(phase_error + gain_sum);
        phase_sum = static_cast<std::uint8_t>(gain_error + phase_sum);
        if (abs(static_cast<std::int8_t>(gain_error)) < 2 && abs(out[1]) < 2) {
            break;
        }
        if (k == 6) {
            phase = static_cast<std::uint8_t>(phase - ((static_cast<std::int8_t>(phase_sum) + 2) >> 2));
            gain = static_cast<std::uint8_t>(gain - ((static_cast<std::int8_t>(gain_sum) + 2) >> 2));
        }
    }
    txiq_set_reg(static_cast<std::int8_t>(phase), 1);
    txiq_set_reg(static_cast<std::int8_t>(gain), 0);
    out[0] = static_cast<std::int8_t>(phase);
    out[1] = static_cast<std::int8_t>(gain);
}

/// One TX IQ calibration: TX on in pbus debug mode at baseband gain `bb_gain`; mode 1 sets bit 1 of
/// pbus test register 1 path 1 and test register 4 path 2 to 24, mode 2 calibrates the TX DC in
/// loopback into `dc`, otherwise `dc` is applied; then the attenuation for the target power and
/// txiq_cover; the result (phase limited to +-15, gain to +-31) goes to `result` as phase << 6 |
/// gain. FE 0x040 is restored; FE 0x07C bit 11 set, bit 12 cleared during it and set after.
void rfcal_txiq(std::uint16_t bb_gain, std::int16_t* dc, std::uint16_t* result, std::uint8_t level,
                std::int8_t attenuation, std::uint8_t mode) noexcept {
    reg(fe + 0x07C) = reg(fe + 0x07C) | 0x800u;
    reg(fe + 0x07C) = reg(fe + 0x07C) & ~0x1000u;
    txcal_debuge_mode();
    force_test(1, 2, bb_gain);
    if (mode == 1) {
        const auto v = rom::fn<unsigned(unsigned, unsigned)>(Fn::pbus_rd)(1, 1);
        force_test(1, 1, v | 2);
        force_test(4, 2, 24);
        rom::fn<void(std::int16_t*)>(Fn::pbus_set_dco)(dc);
    } else if (mode == 2) {
        rom::fn<void(unsigned)>(Fn::loopback_mode_en)(1);
        txdc_cal_v70(dc);
    } else {
        rom::fn<void(std::int16_t*)>(Fn::pbus_set_dco)(dc);
    }
    const std::uint32_t saved = reg(fe + 0x040);
    const auto att = get_power_atten(level, attenuation, 56, 224, 0);
    std::int8_t out[2];
    txiq_cover(static_cast<std::uint8_t>(att), level, out);
    txcal_work_mode();
    out[0] = std::clamp<std::int8_t>(out[0], -15, 15);
    out[1] = std::clamp<std::int8_t>(out[1], -31, 31);
    *result = static_cast<std::uint16_t>((static_cast<unsigned>(out[0]) & 0x1Fu) << 6 |
                                         (static_cast<unsigned>(out[1]) & 0x3Fu));
    reg(fe + 0x040) = saved;
    if (mode == 2) {
        rom::fn<void(unsigned)>(Fn::loopback_mode_en)(0);
    }
    reg(fe + 0x07C) = reg(fe + 0x07C) | 0x1000u;
}

/// The TX IQ calibrations of the start, once (flags bit 14): with the TX DC table at the
/// attenuation from phy_param 0x0D8 (at least 0), and in loopback 20 dB less (at least 0).
void txiq_cal_init() noexcept {
    const auto flags = pp::get<std::uint32_t>(pp::flags);
    if ((flags & 0x4000u) != 0) {
        return;
    }
    const auto att = static_cast<std::int16_t>(std::max<int>(pp::get<std::int8_t>(pp::txiq_attenuation), 0));
    rfcal_txiq(0, reinterpret_cast<std::int16_t*>(phy_param + pp::txdc_table),
               reinterpret_cast<std::uint16_t*>(phy_param + pp::txiq_result), 128, static_cast<std::int8_t>(att), 0);
    std::int16_t dc[4];
    rfcal_txiq(0, dc, reinterpret_cast<std::uint16_t*>(phy_param + pp::txiq_result_alt), 128,
               static_cast<std::int8_t>(std::max<int>(static_cast<std::int16_t>(att - 20), 0)), 2);
    pp::put<std::uint32_t>(pp::flags, pp::get<std::uint32_t>(pp::flags) | 0x4000u);
}

/// Bluetooth's TX DC calibration, once (phy_param flags bit 12): pbus debug mode, TX on (15, 32),
/// bit 1 of test register 1 path 1, test register 4 path 2 = 24, register 1 path 2 = the baseband
/// gain of Bluetooth index 0; txdc_cal_v70 into the Bluetooth TX DC table; RX off, work mode; the
/// table's second half (0x18A, eight values) = 0x100.
void bt_txdc_cal() noexcept {
    if ((pp::get<std::uint32_t>(pp::flags) & 0x1000u) != 0) {
        return;
    }
    rom::fn<void()>(Fn::pbus_debugmode)();
    rom::fn<void(unsigned, unsigned)>(Fn::pbus_xpd_tx_on)(15, 32);
    force_test(1, 1, rom::fn<unsigned(unsigned, unsigned)>(Fn::pbus_rd)(1, 1) | 2u);
    force_test(4, 2, 24);
    force_test(1, 2, rom::fn<unsigned(unsigned)>(Fn::bt_index_to_bb)(0));
    txdc_cal_v70(reinterpret_cast<std::int16_t*>(phy_param + pp::bt_txdc));
    rom::fn<void(unsigned)>(Fn::pbus_xpd_rx_on)(0);
    rom::fn<void()>(Fn::pbus_workmode)();
    for (unsigned i = 0; i < 8; ++i) {
        pp::put<std::uint16_t>(pp::bt_txdc + 8 + 2 * i, 0x100);
    }
    pp::put<std::uint32_t>(pp::flags, pp::get<std::uint32_t>(pp::flags) | 0x1000u);
}

/// Bluetooth's TX IQ calibration, once (flags bit 11): block 103 registers 28 and 29 = 0 during
/// rfcal_txiq at baseband gain 0 with the Bluetooth TX DC table, into phy_param 0x180, level 32,
/// the start attenuation 0x0D8, mode 1.
void bt_txiq_cal() noexcept {
    if ((pp::get<std::uint32_t>(pp::flags) & 0x800u) != 0) {
        return;
    }
    const unsigned r28 = rom::fn<unsigned(unsigned, unsigned, unsigned)>(Fn::i2c_readReg)(103, 0, 28);
    const unsigned r29 = rom::fn<unsigned(unsigned, unsigned, unsigned)>(Fn::i2c_readReg)(103, 0, 29);
    rom::i2c_write(103, 0, 28, 0);
    rom::i2c_write(103, 0, 29, 0);
    rfcal_txiq(0, reinterpret_cast<std::int16_t*>(phy_param + pp::bt_txdc),
               reinterpret_cast<std::uint16_t*>(phy_param + pp::bt_txiq), 32,
               static_cast<std::int8_t>(phy_param[pp::txiq_attenuation]), 1);
    pp::put<std::uint32_t>(pp::flags, pp::get<std::uint32_t>(pp::flags) | 0x800u);
    rom::i2c_write(103, 0, 28, r28);
    rom::i2c_write(103, 0, 29, r29);
}

/// Bluetooth's TX power control start, once (flags bit 15): block 103 registers 28..31 = 2 (28..30
/// saved), TX calibration mode, test register 5 path 1 = 31, register 1 path 2 = 0, the DCO of the
/// gain index of baseband gain 0 (its Bluetooth TX DC entry), register 4 path 2 = 24, bit 1 of
/// register 1 path 1; unless init_mode's high nibble is 1, tx_pwctrl_init_cal(1) on the Bluetooth
/// fields (0x179, 0x17C, 0x176); 0x17E = 0; registers 28..30 back, 31 = register 30's value; work
/// mode.
void bt_tx_pwctrl_init() noexcept {
    if ((pp::get<std::uint32_t>(pp::flags) & 0x8000u) != 0) {
        return;
    }
    const auto read = rom::fn<unsigned(unsigned, unsigned, unsigned)>(Fn::i2c_readReg);
    const unsigned r28 = read(103, 0, 28);
    const unsigned r29 = read(103, 0, 29);
    const unsigned r30 = read(103, 0, 30);
    for (const unsigned r : {28u, 29u, 30u, 31u}) {
        rom::i2c_write(103, 0, r, 2);
    }
    txcal_debuge_mode();
    force_test(5, 1, 31);
    force_test(1, 2, 0);
    const auto index = static_cast<std::uint8_t>(rom::fn<unsigned(unsigned)>(Fn::bt_bb_to_index)(0));
    rom::fn<void(std::uint8_t*)>(Fn::pbus_set_dco)(phy_param + pp::bt_txdc + 8 * index);
    force_test(4, 2, 24);
    force_test(1, 1, rom::fn<unsigned(unsigned, unsigned)>(Fn::pbus_rd)(1, 1) | 2u);
    if ((phy_param[pp::init_mode] & 0xF0) != 0x10) {
        tx_pwctrl_init_cal(1, reinterpret_cast<std::int8_t*>(phy_param + pp::bt_param), phy_param + 0x17C,
                           reinterpret_cast<std::int8_t*>(phy_param + 0x176));
    }
    pp::put<std::uint16_t>(0x17E, 0);
    rom::i2c_write(103, 0, 28, r28);
    rom::i2c_write(103, 0, 29, r29);
    rom::i2c_write(103, 0, 30, r30);
    rom::i2c_write(103, 0, 31, r30);
    txcal_work_mode();
    pp::put<std::uint32_t>(pp::flags, pp::get<std::uint32_t>(pp::flags) | 0x8000u);
}

/// Bluetooth's TX power per frequency: for the 85 entries (index i into the analog configuration
/// bus master 0x6000E0C4 bits 0..7 as 3 i), the power offset `param`[1] - bt_chan_pwr_interp(i)
/// into 0x6000E148 bits 16..23 (the rest from 0x6000E0C0), then a pulse on 0x6000E0C4 bit 9.
void bt_txpwr_freq(std::uint8_t* param) noexcept {
    for (unsigned i = 0; i < 85; ++i) {
        const std::uint8_t power = bt_chan_pwr_interp(param, static_cast<std::uint8_t>(i));
        reg(0x6000'E0C4) = (reg(0x6000'E0C4) & 0xFFFF'FF00u) | 3 * i;
        reg(0x6000'E148) = (reg(0x6000'E0C0) & 0xFF00'FFFFu) |
                           static_cast<std::uint32_t>(static_cast<std::uint8_t>(param[1] - power)) << 16;
        reg(0x6000'E0C4) = reg(0x6000'E0C4) | 0x200u;
        reg(0x6000'E0C4) = reg(0x6000'E0C4) & ~0x200u;
    }
}

}  // extern "C"
