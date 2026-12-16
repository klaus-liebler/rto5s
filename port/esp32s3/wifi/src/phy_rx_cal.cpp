// SPDX-License-Identifier: MIT
//
// The PHY's RX calibrations and the RX gain memory in rto5s's own code (docs/esp32s3-wifi-open.md,
// phase 4; facts in docs/esp32s3-wifi-hw/phy.md, "RX calibrations"). They replace libphy's functions
// of the same name (port/esp32s3/wifi/phy/replaced.txt).
#include <algorithm>
#include <array>
#include <cstdint>

#include "rtos/port/esp32s3/wifi/phy_param.hpp"
#include "rtos/port/esp32s3/wifi/phy_rom.hpp"

extern "C" {
void ets_delay_us(std::uint32_t us);
void start_tx_tone_step(unsigned mode, int level, unsigned attenuation, unsigned a, unsigned b, unsigned c) noexcept;
void stop_tx_tone(int path) noexcept;
void phy_force_rx_gain_trig() noexcept;
std::uint8_t rxiq_set_reg(std::int8_t value, std::uint8_t phase) noexcept;
std::uint8_t txiq_set_reg(std::int8_t value, std::uint8_t phase) noexcept;
void chip_v7_set_chan_ana(unsigned channel) noexcept;
void chip_v7_set_chan(std::int8_t channel, std::int8_t secondary) noexcept;
void phy_set_freq(std::uint16_t mhz, std::int16_t offset_khz) noexcept;
int phy_printf(const char* format, ...);
// this file's functions, in the order they call each other
void rxdc_est_min(std::uint16_t gain, unsigned, std::int32_t* out) noexcept;
void rx_chan_dc_sort(std::uint32_t* table, const std::uint8_t* flags) noexcept;
void ram_iq_est_enable(unsigned, unsigned count) noexcept;
void rxiq_get_mis(std::uint8_t shift, std::int8_t* out, std::uint8_t debug) noexcept;
void rxiq_cover_mg_mp(std::uint8_t shift, std::int8_t* phase_out, std::int8_t* gain_out, std::uint8_t debug) noexcept;
void rfcal_rxiq(std::uint8_t shift, std::int16_t level, std::uint8_t attenuation, std::int8_t* out, std::uint8_t debug) noexcept;
std::uint16_t get_rfcal_rxiq_data(std::int16_t level, std::uint8_t attenuation, std::uint8_t debug) noexcept;
void pbus_rx_dco_cal_1step(std::uint8_t coarse, std::uint8_t mode, std::uint16_t gain, std::int16_t* dco, std::int32_t* est, std::uint8_t* done) noexcept;
void pbus_rx_dco_cal(std::uint16_t gain, std::int16_t* dco, std::uint16_t delay, std::uint8_t, std::uint8_t) noexcept;
void set_rx_gain_cal_dc(std::uint8_t cal, std::uint8_t first, std::uint8_t end, const std::uint8_t* codes, std::uint32_t* dc_a, std::uint32_t* dc_b, std::uint32_t* dc_c, std::uint8_t stages, std::uint8_t vga_steps, std::uint8_t) noexcept;
void set_rx_gain_cal_iq(std::uint8_t cal, std::int16_t level, std::uint16_t* out, std::uint8_t debug) noexcept;
}

namespace {
namespace rom = rtos::port::esp32s3::wifi::phy_rom;
namespace pp = rtos::port::esp32s3::wifi::phy_param_field;
using rom::Fn;

volatile std::uint32_t& reg(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }
inline constexpr std::uintptr_t fe = 0x6000'6000;
inline constexpr std::uintptr_t agc = 0x6001'C000;
inline constexpr std::uintptr_t nrx = 0x6001'D000;
inline constexpr std::size_t spur_2448_power = 0x2D7;  // u8[2]: phy_2448m_spur_pwr's two values

void force_test(unsigned block, unsigned path, unsigned value) noexcept {
    rom::fn<void(unsigned, unsigned, unsigned)>(Fn::pbus_force_test)(block, path, value & 0xFFFF);
}
unsigned pbus_rd(unsigned block, unsigned path) noexcept {
    return rom::fn<unsigned(unsigned, unsigned)>(Fn::pbus_rd)(block, path);
}
int abs_rom(int v) noexcept { return rom::fn<int(int)>(Fn::abs_temp)(v); }
void dc_iq_est(unsigned mode, unsigned gain, std::int32_t* est) noexcept {
    rom::fn<void(unsigned, unsigned, std::int32_t*)>(Fn::dc_iq_est)(mode, gain, est);
}
void iq_est_enable(unsigned mode, unsigned count) noexcept {
    rom::fn<void(unsigned, unsigned)>(Fn::iq_est_enable)(mode, count);
}
void iq_est_disable() noexcept { rom::fn<void()>(Fn::iq_est_disable)(); }
void set_rxclk(unsigned on) noexcept { rom::fn<void(unsigned)>(Fn::set_rxclk_en)(on); }
void set_txclk(unsigned on) noexcept { rom::fn<void(unsigned)>(Fn::set_txclk_en)(on); }
void loopback(unsigned on) noexcept { rom::fn<void(unsigned)>(Fn::loopback_mode_en)(on); }

/// The number of set bits among `bits` bits of `v` from bit `first`.
unsigned bit_count(unsigned v, unsigned first, unsigned bits) noexcept {
    unsigned n = 0;
    for (unsigned i = 0; i < bits; ++i) {
        n += (v >> (first + i)) & 1u;
    }
    return n & 0xFF;
}

/// The VGA codes of the RX gain steps (libphy's rodata, the same as in phy_format.hpp).
inline constexpr std::array<std::uint16_t, 5> vga_code = {0, 1, 5, 13, 29};

/// The I2C register of the RX DC calibration's analog switch (block 103, register 0, bits 2..3).
unsigned rx_switch_read() noexcept { return rom::i2c_read_mask(103, 0, 3, 2, 2); }
void rx_switch_write(unsigned v) noexcept { rom::i2c_write_mask(103, 0, 3, 2, 2, v); }
}  // namespace

extern "C" {

/// The DC estimate with the least power among up to eight (ROM dc_iq_est at `gain`): kept while
/// phy_param 0x2E0 is 0 (no saturation) or phy_param 0x2DA is 1; done after two at <= 47 or one
/// at <= 35; none below 100 after eight: power 56, DC 0.
void rxdc_est_min(std::uint16_t gain, unsigned /*unused*/, std::int32_t* out) noexcept {
    int best = 100;
    for (unsigned k = 0;;) {
        std::int32_t est[3];
        dc_iq_est(1, gain, est);
        if (est[2] < best) {
            if (pp::get<std::uint16_t>(pp::rx_sat_count) == 0 || pp::get<std::uint8_t>(pp::rx_gain_offsets) == 1) {
                out[2] = est[2];
                out[0] = est[0];
                out[1] = est[1];
                best = est[2];
            }
        }
        if (best <= 47 && k >= 2) {
            return;
        }
        if (best <= 35) {
            return;
        }
        k = (k + 1) & 0xFF;
        if (k == 8) {
            out[2] = 56;
            out[0] = 0;
            out[1] = 0;
            return;
        }
    }
}

/// The RX DC table's 14 channel entries without a good calibration (`flags` != 1) take the DC
/// (bits 0..8, and bits 16..31) of the nearest calibrated one (flags 1; flags 2 if none is).
void rx_chan_dc_sort(std::uint32_t* table, const std::uint8_t* flags) noexcept {
    unsigned good = 0;
    for (unsigned i = 0; i < 14; ++i) {
        good += flags[i] == 1 ? 1 : 0;
    }
    const unsigned want = good != 0 ? 1 : 2;
    for (unsigned i = 0; i < 14; ++i) {
        if (flags[i] == 1) {
            continue;
        }
        std::uint8_t nearest = static_cast<std::uint8_t>(i);
        std::uint8_t distance = 20;
        for (unsigned j = 0; j < 14; ++j) {
            if (flags[j] != want) {
                continue;
            }
            const auto d = static_cast<std::uint8_t>(abs_rom(static_cast<int>(i) - static_cast<int>(j)));
            if (static_cast<std::int8_t>(d) < static_cast<std::int8_t>(distance)) {
                nearest = static_cast<std::uint8_t>(j);
                distance = d;
            }
        }
        const std::uint32_t source = table[static_cast<std::int8_t>(nearest)];
        table[i] = (source & 0xFFFF'0000u) | (source & 0x1FFu);
    }
}

/// Starts the IQ/DC estimation over `count` samples (FE 0x140/0x144) after an RX gain trigger and
/// counts in phy_param 0x2E0 how often the AGC's gain (AGC 0x08C bits 12..18) was at most 69
/// (saturation) until the estimation is done (FE 0x174 bit 16).
void ram_iq_est_enable(unsigned /*mode*/, unsigned count) noexcept {
    pp::put<std::uint16_t>(pp::rx_sat_count, 0);
    reg(fe + 0x140) = (reg(fe + 0x140) & 0xF3FF'FFFFu) | 0x0400'0000u;
    reg(fe + 0x144) = (reg(fe + 0x144) & 0xFFE7'FFFFu) | 0x0010'0000u;
    reg(fe + 0x144) = (reg(fe + 0x144) & 0xFFFE'0003u) | ((count & 0x7FFFu) << 2);
    reg(fe + 0x144) = reg(fe + 0x144) | 1u;
    ets_delay_us(1);
    reg(fe + 0x144) = reg(fe + 0x144) | 2u;
    phy_force_rx_gain_trig();
    auto saturated = pp::get<std::uint16_t>(pp::rx_sat_count);
    bool counted = false;
    while ((reg(fe + 0x174) & 0x1'0000u) == 0) {
        if (((reg(agc + 0x08C) >> 12) & 0x7Fu) <= 69) {
            saturated = static_cast<std::uint16_t>(saturated + 1);
            counted = true;
        }
    }
    if (counted) {
        pp::put<std::uint16_t>(pp::rx_sat_count, saturated);
    }
}

/// The RX IQ mismatch from the estimation (FE 0x148..0x154, each shifted right by `shift` - 2):
/// a = r148 + r154, b = r14C - r150, c = r148 - r154, d = r150 + r14C; phase = (a c - b d) * 512 /
/// (a² + b²), gain = (b c + a d) * 512 / (a² + b²), each as a byte, then (x + 1) / 2.
void rxiq_get_mis(std::uint8_t shift, std::int8_t* out, std::uint8_t debug) noexcept {
    const unsigned s = shift - 2u;
    const std::int32_t r148 = static_cast<std::int32_t>(reg(fe + 0x148));
    const std::int32_t r154 = static_cast<std::int32_t>(reg(fe + 0x154));
    const std::int32_t r150 = static_cast<std::int32_t>(reg(fe + 0x150));
    const std::int32_t r14c = static_cast<std::int32_t>(reg(fe + 0x14C));
    const std::int32_t i0 = r148 >> s;
    const std::int32_t i1 = r154 >> s;
    const std::int32_t q0 = r150 >> s;
    const std::int32_t q1 = r14c >> s;
    const std::int32_t c = i0 - i1;
    const std::int32_t b = q1 - q0;
    const std::int32_t a = i0 + i1;
    const std::int32_t d = q0 + q1;
    std::int64_t den = std::int64_t{a} * a + std::int64_t{b} * b;
    const std::int64_t phase = std::int64_t{a} * c - std::int64_t{b} * d;
    const std::int64_t gain = std::int64_t{b} * c + std::int64_t{a} * d;
    if (den == 0) {
        den = 1;
    }
    const auto shift9 = [](std::int64_t v) { return static_cast<std::int64_t>(static_cast<std::uint64_t>(v) << 9); };
    const int p = static_cast<std::int8_t>(shift9(phase) / den) + 1;
    const int g = static_cast<std::int8_t>(shift9(gain) / den) + 1;
    out[0] = static_cast<std::int8_t>(p >> 1);
    out[1] = static_cast<std::int8_t>(g >> 1);
    if (debug != 0) {
        // libphy printed FE 0x164 >> (shift - 3) here
        [[maybe_unused]] const std::uint32_t read_0x164 = reg(fe + 0x164);
    }
}

/// RX IQ correction search: two rounds of setting phase and gain (the phase lowered by gain² / 256),
/// estimating over 2^`shift` samples and correcting by the mismatch; the results (limited to +-31)
/// are set and stored in `phase_out` and `gain_out`.
void rxiq_cover_mg_mp(std::uint8_t shift, std::int8_t* phase_out, std::int8_t* gain_out, std::uint8_t debug) noexcept {
    const auto count = static_cast<std::uint16_t>(1u << shift);
    std::uint8_t phase = 0;
    std::uint8_t gain = 0;
    for (int round = 0; round < 2; ++round) {
        const std::int8_t g = static_cast<std::int8_t>(gain);
        const auto square = static_cast<std::uint8_t>(((g * g) + 128) >> 8);
        phase = rxiq_set_reg(static_cast<std::int8_t>(phase - square), 1);
        gain = rxiq_set_reg(g, 0);
        iq_est_enable(1, count);
        std::int8_t mis[2];
        rxiq_get_mis(shift, mis, debug);
        phase = static_cast<std::uint8_t>(square + static_cast<std::uint8_t>(mis[0]) + phase);
        gain = static_cast<std::uint8_t>(gain - static_cast<std::uint8_t>(mis[1]));
        iq_est_disable();
    }
    const auto p = static_cast<std::uint8_t>(std::clamp<int>(static_cast<std::int8_t>(phase), -31, 31));
    const auto g = static_cast<std::uint8_t>(std::clamp<int>(static_cast<std::int8_t>(gain), -31, 31));
    rxiq_set_reg(static_cast<std::int8_t>(p), 1);
    rxiq_set_reg(static_cast<std::int8_t>(g), 0);
    *phase_out = static_cast<std::int8_t>(p);
    *gain_out = static_cast<std::int8_t>(g);
}

/// One RX IQ calibration with the TX tone in loopback (FE 0x07C bit 27 set, bit 28 cleared): the
/// result is `out[0]` phase, `out[1]` gain.
void rfcal_rxiq(std::uint8_t shift, std::int16_t level, std::uint8_t attenuation, std::int8_t* out,
                std::uint8_t debug) noexcept {
    reg(fe + 0x07C) = reg(fe + 0x07C) | 0x0800'0000u;
    reg(fe + 0x07C) = reg(fe + 0x07C) & 0xEFFF'FFFFu;
    start_tx_tone_step(1, level, attenuation, 0, 0, 0);
    std::int8_t result[2];
    rxiq_cover_mg_mp(shift, &result[1], &result[0], debug);
    stop_tx_tone(1);
    out[0] = result[1];
    out[1] = result[0];
}

/// The RX IQ correction: up to four calibrations; two in a row that differ by less than 2 in both
/// values give their mean, else the mean of the four. Returns phase << 6 | gain (6 bits each,
/// limited to +-31).
std::uint16_t get_rfcal_rxiq_data(std::int16_t level, std::uint8_t attenuation, std::uint8_t debug) noexcept {
    std::int16_t sum_phase = 0;
    std::int16_t sum_gain = 0;
    std::uint8_t previous_phase = 0;
    std::uint8_t previous_gain = 0;
    std::uint8_t phase;
    std::uint8_t gain;
    std::int8_t result[2];
    for (unsigned k = 0;;) {
        rfcal_rxiq(14, level, attenuation, result, debug);
        if (k != 0 && abs_rom(static_cast<std::int8_t>(previous_phase) - result[0]) < 2 &&
            abs_rom(static_cast<std::int8_t>(previous_gain) - result[1]) < 2) {
            phase = static_cast<std::uint8_t>((result[0] + static_cast<std::int8_t>(previous_phase) + 1) >> 1);
            gain = static_cast<std::uint8_t>((result[1] + static_cast<std::int8_t>(previous_gain) + 1) >> 1);
            break;
        }
        previous_phase = static_cast<std::uint8_t>(result[0]);
        previous_gain = static_cast<std::uint8_t>(result[1]);
        ++k;
        sum_phase = static_cast<std::int16_t>(result[0] + sum_phase);
        sum_gain = static_cast<std::int16_t>(result[1] + sum_gain);
        if (k == 4) {
            phase = static_cast<std::uint8_t>((sum_phase + 2) >> 2);
            gain = static_cast<std::uint8_t>((sum_gain + 2) >> 2);
            break;
        }
    }
    const int p = std::clamp<int>(static_cast<std::int8_t>(phase), -31, 31);
    const int g = std::clamp<int>(static_cast<std::int8_t>(gain), -31, 31);
    return static_cast<std::uint16_t>((static_cast<unsigned>(p) & 0x3Fu) << 6 | (static_cast<unsigned>(g) & 0x3Fu));
}

/// One RX DC calibration (docs: "RX calibrations"): at most 8 (mode 1) or 16 steps of setting the
/// DC corrections (`dco`: I, Q, 9 bits, pbus test registers 2/3 of path `mode == 1 ? 2 : 1`),
/// estimating and correcting by the estimate shifted right; `*done` = 1 when both are within the
/// threshold.
void pbus_rx_dco_cal_1step(std::uint8_t coarse, std::uint8_t mode, std::uint16_t gain, std::int16_t* dco,
                           std::int32_t* est, std::uint8_t* done) noexcept {
    const unsigned path = (mode == 1 ? 1u : 0u) + 1u;
    const unsigned steps = mode != 1 ? 16 : 8;
    std::int16_t i_value = dco[0];
    std::int16_t q_value = dco[1];
    std::int32_t low[3] = {0, 0, 0};
    std::int32_t high[3] = {0, 0, 0};
    const auto bits = static_cast<std::uint8_t>(pbus_rd(1, 2));
    const unsigned workmode = pbus_rd(0, 1);
    const unsigned ones = bit_count(bits, 0, 6);
    std::uint8_t threshold;
    if (mode == 1) {
        threshold = ones < 3 ? std::uint8_t{1} : static_cast<std::uint8_t>(ones - 1);
    } else {
        threshold = coarse != 0 ? 10 : 1;
    }
    *done = 0;
    const bool not_mode_1 = mode != 1;
    for (std::uint8_t step = 0; static_cast<std::int8_t>(step) < static_cast<int>(steps);) {
        dco[0] = i_value;
        dco[1] = q_value;
        const auto i_set = static_cast<std::uint16_t>(i_value);
        force_test(2, path, i_set);
        force_test(3, path, static_cast<std::uint16_t>(dco[1]));
        unsigned shift;
        int power;
        if (mode == 1) {
            ets_delay_us(10);
            rxdc_est_min(gain, mode, est);
            power = est[2];
            shift = ones < 2 ? 0 : (ones - 1) & 0xFF;
        } else {
            force_test(1, 2, 0);
            ets_delay_us(10);
            rxdc_est_min(gain, 1, high);
            force_test(1, 2, 32);
            ets_delay_us(10);
            rxdc_est_min(gain, 1, low);
            est[0] = low[0] - high[0];
            est[1] = low[1] - high[1];
            power = std::max(low[2], high[2]);
            shift = 3;
            if (coarse == 0) {
                shift = abs_rom(est[0]) < 5 ? 1 : 0;
            }
        }
        const int limit = static_cast<std::int8_t>(threshold);
        int d_i = abs_rom(est[0]) >= limit ? static_cast<std::int16_t>(est[0] >> shift) : 0;
        int d_q = abs_rom(est[1]) >= limit ? static_cast<std::int16_t>(est[1] >> shift) : 0;
        if (d_i == 0) {
            if (abs_rom(high[0]) > 49) {
                d_i = static_cast<std::int16_t>(high[0] >> shift);
            } else {
                d_i = est[0] >= 1 ? 1 : (est[0] != 0 ? -1 : 0);
            }
        }
        if (d_q == 0) {
            if (abs_rom(high[1]) > 49) {
                d_q = static_cast<std::int16_t>(high[1] >> shift);
            } else {
                d_q = est[1] >= 1 ? 1 : (est[1] != 0 ? -1 : 0);
            }
        }
        if (power > 44 && not_mode_1) {
            d_i = 0;
            d_q = 0;
        }
        if (workmode > 0x1B4 && not_mode_1) {
            const auto sat = rom::fn<int(int, int, int)>(Fn::get_data_sat);
            d_i = static_cast<std::int16_t>(sat(d_i, 5, -5));
            d_q = static_cast<std::int16_t>(sat(d_q, 5, -5));
        }
        if (abs_rom(est[0]) <= limit && abs_rom(est[1]) <= limit && power <= 45) {
            *done = 1;
            break;
        }
        if (abs_rom(est[0]) > limit) {
            i_value = static_cast<std::int16_t>(i_set - d_i);
        }
        if (abs_rom(est[1]) > limit) {
            q_value = static_cast<std::int16_t>(q_value - d_q);
        }
        i_value = static_cast<std::int16_t>(std::clamp<int>(i_value, 0, 0x1FF));
        q_value = static_cast<std::int16_t>(std::clamp<int>(q_value, 0, 0x1FF));
        step = static_cast<std::uint8_t>(step + 1);
    }
    if (dco[0] < 0) {
        dco[0] = 0;
    } else if (dco[0] > 0x1FF) {
        dco[0] = 0x1FF;
    }
    if (dco[1] < 0) {
        dco[1] = 0;
    } else if (dco[1] > 0x1FF) {
        dco[1] = 0x1FF;
    }
    force_test(2, path, static_cast<std::uint16_t>(dco[0]));
    force_test(3, path, static_cast<std::uint16_t>(dco[1]));
}

/// The RX DC calibration of both paths at `gain` (docs: "RX calibrations"): path 1 from twice the
/// values in `dco` (10 bits), at most 12 steps with the coarse gain from pbus test register 1;
/// path 2 from 0x200, at most 4 steps; each step sets (x + 1) / 2, waits `delay` µs, estimates
/// (ROM dc_iq_est) and corrects the values outside the threshold. The results (9 bits) go to
/// `dco` (I, Q per path).
void pbus_rx_dco_cal(std::uint16_t gain, std::int16_t* dco, std::uint16_t delay, std::uint8_t /*debug*/,
                     std::uint8_t /*debug2*/) noexcept {
    static constexpr std::array<std::uint8_t, 6> coarse_gain = {80, 71, 63, 56, 50, 44};
    const unsigned v = pbus_rd(1, 2);
    const unsigned high_bits = bit_count(v & 0xFF, 4, 2);
    const unsigned low_bits = bit_count(v & 0xFF, 0, 4);
    // pbus test register 1 has 8 bits: bits 6..7 index the table (libphy reads past it otherwise)
    const unsigned coarse = std::min((v >> 6) & 0xFFu, 5u);
    force_test(2, 2, 0x100);
    force_test(3, 2, 0x100);
    const unsigned ones = (high_bits + low_bits) & 0xFF;
    int threshold = ones >= 3 ? 15 : 5;
    const unsigned fine_shift = (low_bits != 0 ? ((low_bits + 5) & 0xFF) : 4u) + 2;
    const int second_threshold = ones >= 4 ? 5 : 2;
    const unsigned first_shift = (ones + 6) & 0xFF;
    std::int16_t* out = dco;
    for (unsigned idx = 0; idx < 2; ++idx) {
        if (idx != 0) {
            threshold = second_threshold;
        }
        unsigned max_steps = 4;
        int i_value = 0x200;
        int q_value = 0x200;
        if (idx == 0) {
            i_value = static_cast<std::int16_t>(dco[0] * 2);
            q_value = static_cast<std::int16_t>(dco[1] * 2);
            max_steps = 12;
        }
        const unsigned path = idx + 1;
        std::int32_t previous_i = 0;
        std::int32_t previous_q = 0;
        for (std::uint8_t step = 0;;) {
            const int i_set = (i_value + 1) >> 1;
            out[0] = static_cast<std::int16_t>(i_set);
            force_test(2, path, static_cast<std::uint16_t>(i_set));
            const int q_set = (q_value + 1) >> 1;
            out[1] = static_cast<std::int16_t>(q_set);
            force_test(3, path, static_cast<std::uint16_t>(q_set));
            ets_delay_us(delay);
            std::int32_t est[3];
            dc_iq_est(1, gain, est);
            if (abs_rom(est[0]) <= threshold && abs_rom(est[1]) <= threshold) {
                break;
            }
            if (step == 0) {
                previous_i = est[0];
                previous_q = est[1];
            }
            if (idx == 0) {
                unsigned shift = first_shift;
                if (abs_rom(est[0]) > threshold) {
                    const int change = abs_rom(est[0] - previous_i);
                    if (abs_rom((3 * est[0]) / 2) < change) {
                        shift = (ones + 7) & 0xFF;
                    }
                    i_value = static_cast<std::int16_t>(i_value - ((coarse_gain[coarse] * est[0] * 6) >> (shift + 2)));
                }
                if (abs_rom(est[1]) > threshold) {
                    const int change = abs_rom(est[1] - previous_q);
                    if (abs_rom((3 * est[1]) / 2) < change) {
                        shift = (shift + 1) & 0xFF;
                    }
                    q_value = static_cast<std::int16_t>(q_value - ((coarse_gain[coarse] * est[1] * 6) >> (shift + 2)));
                }
            } else {
                if (abs_rom(est[0]) > threshold) {
                    i_value = static_cast<std::int16_t>(i_value - ((est[0] * 280) >> fine_shift));
                }
                if (abs_rom(est[1]) > threshold) {
                    q_value = static_cast<std::int16_t>(q_value - ((est[1] * 280) >> fine_shift));
                }
            }
            i_value = std::clamp(i_value, 0, 0x3FE);
            q_value = std::clamp(q_value, 0, 0x3FE);
            previous_i = est[0];
            previous_q = est[1];
            step = static_cast<std::uint8_t>(step + 1);
            if (step == max_steps) {
                break;
            }
        }
        out += 2;
    }
}

/// The RX DC calibration over the RX gains (docs: "RX calibrations"). Modes `first`..`end` - 1:
/// 0 the LNA stages (`codes`, into `dc_a` from entry 9, or 0 when `cal`), 1 the VGA steps of stage
/// 2 (into `dc_b`), 2 the channels 2, 4, ..., 14 at the last stage (into `dc_c`, two entries per
/// channel). Without `cal` the uncalibrated channels take the nearest calibrated one's values.
void set_rx_gain_cal_dc(std::uint8_t cal, std::uint8_t first, std::uint8_t end, const std::uint8_t* codes,
                        std::uint32_t* dc_a, std::uint32_t* dc_b, std::uint32_t* dc_c, std::uint8_t stages,
                        std::uint8_t vga_steps, std::uint8_t /*channels*/) noexcept {
    set_rxclk(1);
    set_txclk(1);
    chip_v7_set_chan_ana(14);
    unsigned saved_switch = 0;
    if (cal != 0) {
        saved_switch = rx_switch_read();
        rx_switch_write(0);
    }
    const unsigned first_a = cal == 0 ? 9 : 0;
    const std::uint8_t last_code = codes[stages - 1];
    std::array<std::uint8_t, 16> flags{};
    for (std::uint8_t mode = first; mode < end; mode = static_cast<std::uint8_t>(mode + 1)) {
        std::int16_t dco[2];
        unsigned outer_count;
        unsigned inner_count;
        if (mode == 1) {
            inner_count = vga_steps;
        } else if (mode == 0) {
            inner_count = stages;
        }
        if (mode == 0 || mode == 1) {
            dco[0] = 0x100;
            dco[1] = 0x100;
            outer_count = 1;
        } else {
            outer_count = mode != 2 ? 1 : 7;
            inner_count = 1;
        }
        unsigned a_index = first_a;
        unsigned b_index = 0;
        unsigned channel = 0;
        for (unsigned outer = 0; outer < outer_count; outer = (outer + 1) & 0xFF) {
            if (mode == 2) {
                chip_v7_set_chan_ana((outer + 1) * 2);
                if (cal != 0) {
                    rom::i2c_write_mask(103, 0, 3, 2, 2, 0);
                }
            }
            for (unsigned i = 0; (i & 0xFF) < inner_count; ++i) {
                unsigned gain_word;
                if (mode == 0) {
                    gain_word = static_cast<unsigned>(codes[i]) << 8;
                } else if (mode == 1) {
                    gain_word = ((vga_code[i] << 3) | (static_cast<unsigned>(codes[2]) << 8)) & 0xFFFF;
                } else {
                    gain_word = static_cast<unsigned>(last_code) << 8;
                }
                rom::fn<void(unsigned)>(Fn::pbus_set_rxgain)(gain_word);
                if (mode == 1) {
                    force_test(2, 1, reinterpret_cast<const std::uint16_t*>(dc_a)[23]);
                    force_test(3, 1, reinterpret_cast<const std::uint16_t*>(dc_a)[22]);
                } else if (mode == 2) {
                    force_test(2, 2, reinterpret_cast<const std::uint16_t*>(dc_b)[3]);
                    force_test(3, 2, reinterpret_cast<const std::uint16_t*>(dc_b)[2]);
                    dco[0] = static_cast<std::int16_t>(dc_a[11] >> 16);
                    dco[1] = static_cast<std::int16_t>(dc_a[11]);
                } else {
                    force_test(2, 2, 0x100);
                    force_test(3, 2, 0x100);
                }
                std::int32_t est[3];
                const unsigned index = channel & 0xFFFF;
                pbus_rx_dco_cal_1step(cal, mode, 0x800, dco, est, &flags[2 * index]);
                const std::uint32_t value = static_cast<std::uint32_t>(static_cast<std::uint16_t>(dco[0])) << 16 |
                                            static_cast<std::uint32_t>(static_cast<std::int32_t>(dco[1]));
                if (mode == 1) {
                    dc_b[b_index] = value;
                    b_index = (b_index + 1) & 0xFF;
                } else if (mode == 0) {
                    dc_a[a_index] = value;
                    a_index = (a_index + 1) & 0xFF;
                } else {
                    dc_c[2 * index] = value;
                    dc_c[2 * index + 1] = value;
                    flags[2 * index + 1] = flags[2 * index];
                    channel = (channel + 1) & 0xFF;
                }
            }
        }
    }
    if (cal == 0) {
        rx_chan_dc_sort(dc_c, flags.data());
    } else {
        rx_switch_write(saved_switch);
    }
    set_rxclk(0);
    set_txclk(0);
}

/// The RX IQ calibration in loopback (docs: "RX calibrations"): with the TX IQ correction of
/// phy_param 0x14C, for both RX paths the loopback gain is adjusted (up to four steps, the RX DC
/// calibrated at each) until the estimated power (FE 0x164 >> 7) is between 0x4000 and 0x20000,
/// then `get_rfcal_rxiq_data` gives the correction into `out` (two entries).
void set_rx_gain_cal_iq(std::uint8_t cal, std::int16_t level, std::uint16_t* out, std::uint8_t debug) noexcept {
    static constexpr std::array<std::uint8_t, 7> loopback_attenuation = {0x3F, 0x1F, 0x0F, 0x07, 0x03, 0x01, 0x00};
    static constexpr std::array<std::uint8_t, 2> loopback_gain = {0x00, 0x20};
    unsigned saved_switch = 0;
    if (cal != 0) {
        saved_switch = rx_switch_read();
        rx_switch_write(0);
    }
    loopback(1);
    set_rxclk(1);
    set_txclk(1);
    reg(fe + 0x07C) = reg(fe + 0x07C) | 0x0800'0000u;
    reg(fe + 0x07C) = reg(fe + 0x07C) & 0xEFFF'FFFFu;
    reg(fe + 0x07C) = reg(fe + 0x07C) & 0xFFFF'EFFFu;
    const auto txiq = pp::get<std::uint16_t>(pp::txiq_result);
    unsigned phase = (txiq >> 6) & 0x1F;
    if (phase > 15) {
        phase = (phase - 32) & 0xFF;
    }
    unsigned gain = txiq & 0x3F;
    if (gain > 31) {
        gain = (gain - 64) & 0xFF;
    }
    txiq_set_reg(static_cast<std::int8_t>(phase), 1);
    txiq_set_reg(static_cast<std::int8_t>(gain), 0);
    std::int16_t dco[4] = {0x100, 0x100, 0, 0};
    for (unsigned p = 0; p < 2; ++p) {
        const unsigned rx_gain = loopback_gain[p] + 128u;
        std::uint8_t index = static_cast<std::uint8_t>(p + 2);
        int attenuation = 24;
        for (unsigned steps = 4; steps != 0; --steps) {
            rom::fn<void(unsigned, unsigned, unsigned)>(Fn::set_loopback_gain)(
                loopback_attenuation[static_cast<std::int8_t>(index)], 0x104, rx_gain);
            pbus_rx_dco_cal(4000, dco, 10, 0, 0);
            force_test(1, 1, 0x1F1);
            force_test(1, 1, 0x1F9);
            start_tx_tone_step(1, level, static_cast<std::uint8_t>(attenuation), 0, 0, 0);
            iq_est_enable(1, 0x3FF);
            const std::int32_t power = static_cast<std::int32_t>(reg(fe + 0x164)) >> 7;
            if (debug != 0) {
                // libphy printed these
                pbus_rd(5, 1);
                pbus_rd(1, 2);
                [[maybe_unused]] const std::uint32_t read_0x15C = reg(fe + 0x15C);
                [[maybe_unused]] const std::uint32_t read_0x160 = reg(fe + 0x160);
            }
            iq_est_disable();
            stop_tx_tone(1);
            if (power > 0x20000) {
                if (static_cast<std::int8_t>(index) < 6) {
                    index = static_cast<std::uint8_t>(index + 1);
                } else {
                    attenuation = static_cast<std::int16_t>(attenuation + 20);
                }
            } else if (power > 0x3FFF) {
                break;
            } else if (static_cast<std::int8_t>(index) >= 1) {
                index = static_cast<std::uint8_t>(index - 1);
            } else {
                attenuation = static_cast<std::int16_t>(attenuation - 20);
            }
            attenuation = std::clamp(attenuation, 0, 120);
        }
        out[p] = get_rfcal_rxiq_data(level, static_cast<std::uint8_t>(attenuation), debug);
    }
    if (cal != 0) {
        rx_switch_write(saved_switch);
    }
    loopback(0);
    reg(fe + 0x07C) = reg(fe + 0x07C) | 0x1000'0000u;
    reg(fe + 0x07C) = reg(fe + 0x07C) | 0x1000u;
}

/// Saturation check: with the DC corrections at 0x100 and an RX gain trigger, phy_param 0x2DA = 1
/// if the AGC's gain (AGC 0x08C bits 12..18) was at most 69 in any of 100 reads.
void phy_check_rx_sat() noexcept {
    std::array<std::uint16_t, 4> dco = {0x100, 0x100, 0x100, 0x100};
    rom::fn<void()>(Fn::pbus_debugmode)();
    rom::fn<void(unsigned)>(Fn::pbus_xpd_rx_on)(0);
    rom::fn<void(std::uint16_t*)>(Fn::pbus_set_dco)(dco.data());
    phy_force_rx_gain_trig();
    ets_delay_us(5);
    unsigned low = 0;
    for (int i = 0; i < 100; ++i) {
        if (((reg(agc + 0x08C) >> 12) & 0x7Fu) <= 69) {
            low = (low + 1) & 0xFFFF;
        }
    }
    if (low != 0) {
        pp::put<std::uint8_t>(pp::rx_gain_offsets, 1);
    }
    rom::fn<void()>(Fn::pbus_workmode)();
}

/// The RX calibrations of an RX gain table (docs: "RX calibrations"): table 0 the IQ calibration
/// (once, flags bit 10, into phy_param 0x150) and the DC calibration of modes 0..2; table 1 the DC
/// calibration of mode 1 with the coarse calibration.
void set_rx_gain_param(unsigned table, void* /*flags*/, std::uint8_t* codes, unsigned /*entries*/,
                       std::uint32_t* /*words*/, unsigned stages) noexcept {
    const std::uint8_t vga_steps = table == 0 ? 4 : 0;
    const std::uint8_t channels = table == 0 ? 14 : 0;
    reg(fe + 0x110) = reg(fe + 0x110) | 0x4000u;
    reg(fe + 0x110) = reg(fe + 0x110) | 0x8000u;
    rom::fn<void()>(Fn::pbus_debugmode)();
    rom::fn<void(unsigned)>(Fn::pbus_xpd_rx_on)(0);
    if (table != 0) {
        force_test(1, 1, pbus_rd(1, 1) | 2);
    } else if ((pp::get<std::uint32_t>(pp::flags) & 0x400u) == 0) {
        set_rx_gain_cal_iq(0, 128, reinterpret_cast<std::uint16_t*>(phy_param + pp::rxiq_result), 0);
        pp::put<std::uint32_t>(pp::flags, pp::get<std::uint32_t>(pp::flags) | 0x400u);
    }
    reg(fe + 0x07C) = reg(fe + 0x07C) & 0xF7FF'FFFFu;
    rom::fn<void(unsigned)>(Fn::pbus_xpd_rx_on)(0);
    auto* dc_a = reinterpret_cast<std::uint32_t*>(phy_param + pp::rx_gain_mem_1);
    auto* dc_b = reinterpret_cast<std::uint32_t*>(phy_param + pp::rx_gain_table_c);
    auto* dc_c = reinterpret_cast<std::uint32_t*>(phy_param + pp::rx_gain_table_a);
    const auto stage_count = static_cast<std::uint8_t>(stages);
    if (table == 0) {
        set_rx_gain_cal_dc(0, 0, 3, codes, dc_a, dc_b, dc_c, stage_count, vga_steps, channels);
    } else {
        force_test(1, 1, pbus_rd(1, 1) | 2);
        force_test(4, 2, 0);
        set_rx_gain_cal_dc(1, 0, 1, codes, dc_a, dc_b, dc_c, stage_count, vga_steps, channels);
    }
    reg(fe + 0x110) = reg(fe + 0x110) & 0xFFFF'7FFFu;
    if (table != 0) {
        force_test(4, 2, 0);
    }
    rom::fn<void(unsigned)>(Fn::pbus_xpd_rx_on)(0);
    rom::fn<void()>(Fn::pbus_workmode)();
}

/// Writes RX gain table `table` (entries `first`..`count` - 1 of `words`, or with `vga` the VGA
/// steps of stage 0) into the gain memory (ROM write_gain_mem, address `table ? 83 : 0` + entry)
/// with each entry's DC correction (`dc`: of its LNA stage; table 0 from entry 69 the channel's from
/// `dc_channel`), table 0 also with the VGA DC (`dc_vga`, by the number of VGA steps up to 3) and
/// the RX IQ correction (phy_param 0x150/0x152 by whether any VGA step is set).
void wr_rx_gain_mem(unsigned table, unsigned vga, const std::uint8_t* codes, void* dc, void* dc_vga,
                    void* dc_channel, unsigned count, const std::uint32_t* words) noexcept {
    static constexpr std::array<std::uint8_t, 8> stage_span = {7, 13, 10, 5, 12, 8, 5, 9};
    const auto* dc_stage = static_cast<const std::uint32_t*>(dc);
    const auto* dc_vga_step = static_cast<const std::uint32_t*>(dc_vga);
    const auto* dc_chan = static_cast<const std::uint32_t*>(dc_channel);
    table &= 0xFF;  // byte arguments: libphy's callers leave the upper bits undefined
    vga &= 0xFF;
    const unsigned base = table != 0 ? 83 : 0;
    unsigned channel_start = 0;
    for (const auto span : stage_span) {
        channel_start = (channel_start + span) & 0xFF;
    }
    const auto last = static_cast<std::uint8_t>(count);
    unsigned k = vga != 0 ? channel_start : 0;
    unsigned stage = 0;
    unsigned vga_gain = 8;
    for (; (k & 0xFF) < last; k = (k + 1) & 0xFF) {
        unsigned entry;
        if (vga != 0) {
            const unsigned q = vga_gain / 6;
            entry = ((vga_code[q] & 0xFF) * 8 + (vga_gain - 6 * q)) & 0xFF;
            entry |= static_cast<unsigned>(codes[0]) << 8;
        } else {
            const std::uint32_t w = words[k / 2];
            entry = (k & 1) != 0 ? w >> 16 : w & 0xFFFF;
            vga_gain = ((bit_count(entry, 3, 6) * 6) + (entry & 7)) & 0xFF;
        }
        unsigned dc_i;
        unsigned dc_q;
        unsigned vga_i = 0x100;
        unsigned vga_q = 0x100;
        bool vga_dc = table == 0;
        if (table == 0 && k >= channel_start) {
            const auto index = static_cast<std::uint16_t>(static_cast<std::int8_t>(pp::get<std::uint8_t>(pp::channel)) - 1);
            const std::uint32_t w = dc_chan[index];
            dc_q = w >> 16;
            dc_i = w & 0xFFFF;
        } else {
            if ((entry & 0xFFFF'FF00u) != static_cast<unsigned>(codes[stage]) << 8) {
                stage = (stage + 1) & 0xFF;
            }
            const std::uint32_t w = dc_stage[stage];
            dc_q = w >> 16;
            dc_i = w & 0xFFFF;
        }
        if (vga_dc) {
            const unsigned steps = std::min(bit_count(entry, 3, 6), 3u);
            const std::uint32_t w = dc_vga_step[steps];
            vga_i = w >> 16;
            vga_q = w & 0xFFFF;
        }
        unsigned iq = 0;
        if (table == 0) {
            const unsigned b = (entry >> 3) & 0x1F;
            const unsigned any = std::min(bit_count(b, 0, 5), 1u);
            const auto v = pp::get<std::uint16_t>(pp::rxiq_result + 2 * any);
            iq = ((v >> 7) << 6) | (v & 0x3F);
        }
        const std::uint32_t low = (vga_i << 31) + (dc_i << 22) + (vga_q << 13) + ((iq & 0x7FF) << 2);
        const std::uint32_t high = (entry << 17) + (dc_q << 8) + (vga_i >> 1);
        rom::fn<void(std::uint32_t, std::uint32_t, unsigned)>(Fn::write_gain_mem)(high, low, (k + base) & 0xFF);
        if (vga != 0) {
            vga_gain = (vga_gain + 1) & 0xFF;
        }
    }
}

/// The RX gain memory's 82 entries at a neutral value (0x00010080/0x40200000), the last entries of
/// the RX gain tables 76 and 82, then the ROM's PHY register set-up and the AGC on.
void phy_rx_table_init() noexcept {
    pp::put<std::uint8_t>(pp::rx_gain_last, 82);
    pp::put<std::uint8_t>(pp::rx_gain_last_1, 76);
    for (unsigned i = 0; i < 82; ++i) {
        rom::fn<void(std::uint32_t, std::uint32_t, unsigned)>(Fn::write_gain_mem)(0x0001'0080u, 0x4020'0000u, i);
    }
    rom::fn<void()>(Fn::phy_reg_init)();
    rom::fn<void()>(Fn::enable_agc)();
}

/// The spur filters for channel `channel`: tone 0 for the 2448 MHz spur (USB's BBPLL kept on,
/// phy_param 0x2A6, and its power, 0x2D7, above 10, or `force`), tone 1 for `freq` when bit
/// (channel - 1) of `mask` and bit 14 are set (the shift taken modulo 32, as the CPU's) (and the ROM finds the spur in the band); a tone's
/// frequency word is the ROM's offset x 1024 / 100, 0 switches it off. Without a tone NRX 0x014 /
/// 0x018 bit 13 is cleared. BB 0xC48 bits 0..23 = (80 << bits 24..28) / the channel's MHz.
/// `bandwidth` >= 2 selects the 20 MHz search width (else 10); `mode` the spur's distance (0: 40,
/// 1: 26, 2: 24, else 40, 48 with the BBPLL kept on).
void spur_coef_cfg_new(std::int8_t channel, std::int8_t bandwidth, std::uint8_t force, std::uint8_t mode,
                       std::uint16_t mask, std::uint16_t freq, std::uint8_t search) noexcept {
    const int width = bandwidth >= 2 ? 20 : 10;
    const int mhz = rom::fn<int(int)>(Fn::chan_to_freq)(channel);
    const auto spur_cal = rom::fn<int(int, int, int, int)>(Fn::spur_cal);
    const auto write_tone = rom::fn<void(int, int)>(Fn::spur_reg_write_one_tone);
    const int distance = mode == 0 ? 40 : mode == 1 ? 26 : mode == 2 ? 24 : 40;
    const bool usb = phy_param[pp::bbpll_keep_5] != 0;
    if (force != 0 || (usb && phy_param[spur_2448_power] > 10)) {
        const int offset = spur_cal(mhz, width, usb ? 48 : distance, 1);
        write_tone(0, offset * 1024 / 100);
    } else {
        reg(nrx + 0x014) = reg(nrx + 0x014) & ~0x2000u;
    }
    if (mask != 0) {
        const int offset = spur_cal(mhz, width, freq, search);
        const auto bits = static_cast<std::uint8_t>(static_cast<int>(mask) >> ((channel - 1) & 31)) & (mask >> 14);
        write_tone(1, offset != 0 && (bits & 1u) != 0 ? offset * 1024 / 100 : 0);
    } else {
        reg(nrx + 0x018) = reg(nrx + 0x018) & ~0x2000u;
    }
    const unsigned shift = (reg(agc + 0xC48) >> 24) & 0x1F;
    const int value = (80 << shift) / mhz;
    reg(agc + 0xC48) = (reg(agc + 0xC48) & 0xFF00'0000u) | (static_cast<std::uint32_t>(value) & 0x00FF'FFFFu);
}

/// The 2448 MHz spur's power: channel 7 at 2443 MHz, RX gain forced to 54, a tone (step 128) on;
/// up to ten IQ estimates (count 4095): the power of the mean (I = FE 0x148 + 0x154, Q = 0x14C -
/// 0x150, (I^2 + Q^2) >> 38 in dB) and of FE 0x164 >> 9 (dB), both (+8) >> 4; the lowest second
/// value with its first is kept, stopping once it is 24 or less. phy_param 0x2D7 = first, 0x2D8 =
/// second; `print` logs both with the count and the time taken (MAC timer 0x60035000).
void phy_2448m_spur_pwr(std::uint8_t print) noexcept {
    const std::uint32_t start = reg(0x6003'5000);
    chip_v7_set_chan(7, 0);
    phy_set_freq(2443, 0);
    const auto gain_force = rom::fn<void(unsigned, unsigned)>(Fn::rx_gain_force);
    const auto linear_to_db = rom::fn<int(std::uint32_t, unsigned)>(Fn::linear_to_db);
    gain_force(1, 54);
    start_tx_tone_step(1, 128, 0, 0, 0, 0);
    unsigned first = 0;
    unsigned second = 0;
    unsigned count = 0;
    while (true) {
        iq_est_enable(1, 0xFFF);
        const std::uint32_t i_a = reg(fe + 0x148);  // libphy's reading order: 148, 14C, 150, 154
        const std::uint32_t q_a = reg(fe + 0x14C);
        const std::uint32_t q_b = reg(fe + 0x150);
        const auto i = static_cast<std::int32_t>(i_a + reg(fe + 0x154));
        const auto q = static_cast<std::int32_t>(q_a - q_b);
        const auto power = static_cast<std::uint64_t>(static_cast<std::int64_t>(i) * i) +
                           static_cast<std::uint64_t>(static_cast<std::int64_t>(q) * q);
        const int db_mean = linear_to_db(static_cast<std::uint32_t>(static_cast<std::int32_t>(power >> 32) >> 6), 0);
        const int db_power =
            (linear_to_db(static_cast<std::uint32_t>(static_cast<std::int32_t>(reg(fe + 0x164)) >> 9), 0) + 8) >> 4;
        iq_est_disable();
        if (static_cast<unsigned>(db_power) < second || count == 0) {
            first = static_cast<unsigned>((db_mean + 8) >> 4);
            second = static_cast<unsigned>(db_power);
        }
        if (second <= 24) {
            break;
        }
        count = (count + 1) & 0xFF;
        if (count == 10) {
            break;
        }
    }
    start_tx_tone_step(0, 128, 0, 0, 0, 0);
    gain_force(0, 54);
    phy_param[spur_2448_power] = static_cast<std::uint8_t>(first);
    phy_param[spur_2448_power + 1] = static_cast<std::uint8_t>(second);
    if (print != 0) {
        phy_printf("i=%d,%d,%d,%d\n", static_cast<int>(count), static_cast<int>(reg(0x6003'5000) - start),
                   static_cast<int>(first), static_cast<int>(second));
    }
}

}  // extern "C"
