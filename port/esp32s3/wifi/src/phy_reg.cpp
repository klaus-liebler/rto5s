// SPDX-License-Identifier: MIT
//
// The PHY's register-level settings in rto5s's own code (docs/esp32s3-wifi-open.md, phase 4; facts
// in docs/esp32s3-wifi-hw/phy.md, "Register settings"): the AGC on and off, the 11b receiver and
// AGC options, the TX tone generator, the frequency correction, the digital TX gains, the pbus
// registers, the front end's I2C clocking; the IQ correction registers, the RX saturation reset,
// TX/RX forcing, stopping a tone and the power detector's tone.
// These replace libphy's functions of the same name (port/esp32s3/wifi/phy/replaced.txt).
#include <algorithm>
#include <cstdint>

#include "rtos/port/esp32s3/wifi/phy_param.hpp"
#include "rtos/port/esp32s3/wifi/phy_rom.hpp"

extern "C" {
void ets_delay_us(std::uint32_t us);
// this file's functions that call each other
void rx_agc_reg_opt() noexcept;
void btbb_wifi_bb_cfg2() noexcept;
}

namespace {
namespace rom = rtos::port::esp32s3::wifi::phy_rom;
namespace pp = rtos::port::esp32s3::wifi::phy_param_field;

volatile std::uint32_t& reg(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }
/// Read-modify-write: the bits of `clear` off, then `set` on (one read, one write, as libphy).
void modify(std::uintptr_t a, std::uint32_t clear, std::uint32_t set) noexcept { reg(a) = (reg(a) & ~clear) | set; }
void clear(std::uintptr_t a, std::uint32_t bits) noexcept { reg(a) = reg(a) & ~bits; }
void set(std::uintptr_t a, std::uint32_t bits) noexcept { reg(a) = reg(a) | bits; }
void field(std::uintptr_t a, unsigned shift, unsigned width, std::uint32_t value) noexcept {
    const std::uint32_t mask = ((1u << width) - 1u) << shift;
    reg(a) = (reg(a) & ~mask) | ((value << shift) & mask);
}
std::uint8_t clamp(std::int8_t v, int limit) noexcept {
    return static_cast<std::uint8_t>(std::clamp<int>(v, -limit, limit));
}

// Register blocks (addresses as libphy's literals; ESP-IDF names them in the PHY's private headers
// only): FE 0x60006000, FE2 0x60005000 (via 0x600061xx), AGC/BB 0x6001C000, NRX 0x6001D000,
// BT baseband 0x60026000, analog I2C master 0x6000E000.
constexpr std::uintptr_t fe = 0x6000'6000;
constexpr std::uintptr_t agc = 0x6001'C000;
constexpr std::uintptr_t nrx = 0x6001'D000;
constexpr std::uintptr_t btbb = 0x6002'6000;
constexpr std::uintptr_t i2c_master = 0x6000'E000;

/// The frequency correction in the receiver's units: 2 x the offset / 5 (C division).
constexpr int freq_correction(int offset) { return 2 * offset / 5; }
static_assert(freq_correction(250) == 100 && freq_correction(-7) == -2 && freq_correction(2) == 0);
/// The AGC's tracking setting for a correction: 2 above +100, 61 below -100, else 31.
constexpr std::uint32_t freq_track_mode(int correction) {
    return correction > 100 ? 2 : (correction < -100 ? 61 : 31);
}
static_assert(freq_track_mode(101) == 2 && freq_track_mode(100) == 31 && freq_track_mode(-100) == 31 &&
              freq_track_mode(-101) == 61);

/// The digital TX gain word of a rate pair: byte 0 the first gain, bytes 1..3 the second.
constexpr std::uint32_t dig_gain_tail(std::uint8_t first, std::uint8_t second) {
    return first | static_cast<std::uint32_t>(second) * 0x0101'0100u;
}
static_assert(dig_gain_tail(1, 0xFE) == 0xFEFE'FE01u);
}  // namespace

extern "C" {

/// The AGC off: BB 0x01C bits 16..23 = 0x7F, 0x034 bit 7, 0x080 bit 0 (hold).
void ram_disable_wifi_agc() noexcept {
    modify(agc + 0x01C, 0x00FF'0000u, 0x007F'0000u);
    modify(agc + 0x034, 0, 0x80);
    modify(agc + 0x080, 0, 1);
}

/// The AGC on: BB 0x080 bit 0 off, 0x01C bits 16..23 = 0x20, 0x034 bit 7.
void ram_enable_wifi_agc() noexcept {
    modify(agc + 0x080, 1, 0);
    modify(agc + 0x01C, 0x00FF'0000u, 0x0020'0000u);
    modify(agc + 0x034, 0, 0x80);
}

/// The AGC's options: BB 0x1B0 bits 21..27 = 0x20, 0x068 = 0x404 (after a read), 0x05C bits
/// 0..18 = 20000, 0x134 bits 0..11 = 0xA60 and bits 24..26 = 5.
void rx_agc_reg_opt() noexcept {
    modify(agc + 0x1B0, 0x0FE0'0000u, 0x0400'0000u);
    [[maybe_unused]] const std::uint32_t discarded = reg(agc + 0x068);  // libphy reads it first
    reg(agc + 0x068) = 0x404;
    modify(agc + 0x05C, 0x0007'FFFFu, 20000);
    modify(agc + 0x134, 0x0000'0FFFu, 0x0A60);
    modify(agc + 0x134, 0x0700'0000u, 0x0500'0000u);
}

/// The 11b receiver's thresholds, on (`on`) or off, then BT baseband 0x010 bit 17 and the AGC's
/// options (rx_agc_reg_opt).
void rx_11b_opt(unsigned on) noexcept {
    const std::uint32_t first = reg(agc + 0x044);
    if ((on & 0xFF) != 0) {
        reg(agc + 0x044) = first | 0x003F'0000u;
        modify(agc + 0x044, 0x0000'3F00u, 0x2100);
        modify(agc + 0x124, 0x0000'FC00u, 0x8400);
        modify(agc + 0x124, 0xF, 3);
        modify(agc + 0x804, 0x0000'F000u, 0x9000);
        modify(agc + 0x104, 0x1FF, 0x1E2);
    } else {
        reg(agc + 0x044) = (first & 0xFFC0'FFFFu) | 0x003E'0000u;
        modify(agc + 0x044, 0x0000'3F00u, 0x1800);
        modify(agc + 0x124, 0x0000'FC00u, 0x6000);
        modify(agc + 0x124, 0xF, 4);
        modify(agc + 0x804, 0x0000'F000u, 0x6000);
        modify(agc + 0x104, 0x1FF, 0x1C8);
    }
    modify(btbb + 0x010, 0, 0x0002'0000u);
    rx_agc_reg_opt();
}

/// The six pbus words saved in phy_param 0x2AC (save_pbus_reg) back into FE 0x0E0..0x0F4.
void ram_set_pbus_reg() noexcept {
    for (std::uintptr_t i = 0; i < 6; ++i) {
        reg(fe + 0x0E0 + 4 * i) = pp::get<std::uint32_t>(pp::pbus_saved + 4 * i);
    }
}

/// The digital TX gains of the 14 rates: FE 0x024..0x02C four bytes each (rates 0..11), 0x030 =
/// rate 12's gain and rate 13's in bytes 1..3.
void ram_wifi_tx_dig_gain_reg(const std::int8_t* gains) noexcept {
    const auto* g = reinterpret_cast<const std::uint8_t*>(gains);
    for (std::uintptr_t w = 0; w < 3; ++w) {
        reg(fe + 0x024 + 4 * w) = g[4 * w] | static_cast<std::uint32_t>(g[4 * w + 1]) << 8 |
                                  static_cast<std::uint32_t>(g[4 * w + 2]) << 16 |
                                  static_cast<std::uint32_t>(g[4 * w + 3]) << 24;
    }
    reg(fe + 0x030) = dig_gain_tail(g[12], g[13]);
}

/// BT baseband 0x010 bits 0, 1, 3 and 16..19 on.
void btbb_wifi_bb_cfg2() noexcept { modify(btbb + 0x010, 0, 0x000F'000Bu); }

/// The front end's I2C clocking: master 0x058 bits 0..7 = 100, 0x060 bits 8..15 = 0x50, FE 0x000
/// bits 26 and 27, master gates 0x048 bits 9..16, FE 0x0FC bits 8..15 = 0xC8; BT baseband options
/// (btbb_wifi_bb_cfg2) and BBPLL register 5 from phy_param 0x2A1.
void ram_fe_i2c_reg_renew() noexcept {
    modify(i2c_master + 0x058, 0xFF, 100);
    modify(i2c_master + 0x060, 0x0000'FF00u, 0x5000);
    modify(fe + 0x000, 0, 0x0400'0000u);
    modify(fe + 0x000, 0, 0x0800'0000u);
    modify(i2c_master + 0x048, 0x0001'FFF0u, 0x0001'FE00u);
    modify(fe + 0x0FC, 0x0000'FF00u, 0xC800);
    btbb_wifi_bb_cfg2();
    rom::i2c_write(102, 0, 5, phy_param[pp::bbpll_5]);
}

/// Wi-Fi's part of the shared baseband on or off: BT baseband 0x00C bit 1.
void phy_wifi_enable_set(unsigned on) noexcept {
    const std::uint32_t v = reg(btbb + 0x00C);
    reg(btbb + 0x00C) = (on & 0xFF) != 0 ? v | 2u : v & ~2u;
}

/// The noise floor the AGC measured (BB 0x08C bits 0..11, a 12-bit two's complement in 0.25 dB),
/// in dB.
int read_hw_noisefloor() noexcept { return (static_cast<int>(reg(agc + 0x08C) & 0xFFF) - 0x1000) >> 2; }

/// The receiver's frequency correction for an offset of `offset` (kHz / ...: libphy's unit), or
/// off: NRX 0x030 bits 0..9 and FE 0x090 bits 0..8 = 250, FE 0x070 bit 30 off, FE 0x064 = 1000000
/// and 0x068 = 1000000 + the correction (bits 0..19 replaced, the sum OR-ed in), the AGC's
/// tracking (BB 0x850 bits 9..14) and the correction into BB 0x850 bits 0..8 and 0xC98 bits 0..9.
void phy_freq_correct(unsigned on, std::int16_t offset) noexcept {
    if ((on & 0xFF) == 0) {
        modify(nrx + 0x030, 0x3FF, 0);
        modify(fe + 0x090, 0x1FF, 0);
        modify(fe + 0x070, 0, 0x4000'0000u);
        modify(agc + 0x850, 0x7E00, 0x3E00);
        modify(agc + 0x850, 0x1FF, 0);
        modify(agc + 0xC98, 0x3FF, 0);
        return;
    }
    const int correction = freq_correction(offset);
    modify(nrx + 0x030, 0x3FF, 250);
    modify(fe + 0x090, 0x1FF, 250);
    modify(fe + 0x070, 0x4000'0000u, 0);
    modify(fe + 0x064, 0x000F'FFFFu, 1'000'000);
    modify(fe + 0x068, 0x000F'FFFFu, static_cast<std::uint32_t>(correction + 1'000'000));
    modify(agc + 0x850, 0x7E00, freq_track_mode(correction) << 9);
    modify(agc + 0x850, 0x1FF, static_cast<std::uint32_t>(correction) & 0x1FF);
    modify(agc + 0xC98, 0x3FF, static_cast<std::uint32_t>(correction) & 0x3FF);
}

/// The TX tone generator's two tones (on, frequency step, attenuation each; FE 0x040 and 0x044:
/// on << 18 | step | -attenuation << 10 in bits 0..27): FE 0x000 bit 26 off and FE2 0x1E4 bit 10
/// on while a tone is on, else the reverse. With FE 0x040 bit 29 (fine steps) the steps' bits
/// 0..1 go into FE 0x050 bits 0..1 and 2..3 and the rest (>> 2) into the tone words.
void start_tx_tone_step(unsigned on1, int step1, unsigned attenuation1, unsigned on2, int step2,
                        unsigned attenuation2) noexcept {
    const bool fine = ((reg(fe + 0x040) >> 29) & 1) != 0;
    const std::uint32_t en1 = on1 & 0xFF;
    const std::uint32_t en2 = on2 & 0xFF;
    const auto s1 = static_cast<std::int16_t>(step1);
    const auto s2 = static_cast<std::int16_t>(step2);
    const std::uint32_t att1 = (0u - attenuation1) & 0xFF;
    const std::uint32_t att2 = (0u - attenuation2) & 0xFF;
    if ((en1 | en2) != 0) {
        modify(fe + 0x000, 0x0400'0000u, 0);
        modify(fe + 0x1E4, 0, 0x400);
    } else {
        modify(fe + 0x000, 0, 0x0400'0000u);
        modify(fe + 0x1E4, 0x400, 0);
    }
    std::int32_t f1 = s1;
    std::int32_t f2 = s2;
    if (fine) {
        modify(fe + 0x050, 3, static_cast<std::uint32_t>(s1) & 3);
        modify(fe + 0x050, 0xC, (static_cast<std::uint32_t>(s2) & 3) << 2);
        f1 = s1 >> 2;
        f2 = s2 >> 2;
    }
    const auto word = [](std::uint32_t en, std::int32_t f, std::uint32_t att) {
        return (en << 18 | static_cast<std::uint32_t>(f) | att << 10) & 0x0FFF'FFFFu;
    };
    modify(fe + 0x040, 0x0FFF'FFFFu, word(en1, f1, att1));
    modify(fe + 0x044, 0x0FFF'FFFFu, word(en2, f2, att2));
}

/// TX IQ correction: phase (`phase` != 0) into FE 0x07C bits 0..4, limited to +-15; gain into
/// bits 5..10, limited to +-31. Returns the value written (two's complement byte).
std::uint8_t txiq_set_reg(std::int8_t value, std::uint8_t phase) noexcept {
    if (phase != 0) {
        const std::uint8_t v = clamp(value, 15);
        field(fe + 0x07C, 0, 5, v);
        return v;
    }
    const std::uint8_t v = clamp(value, 31);
    field(fe + 0x07C, 5, 6, v);
    return v;
}

/// RX IQ correction: phase (`phase` != 0, halved towards zero, then limited to +-15) into FE 0x07C
/// bits 16..20, returning twice the value written; gain (limited to +-31) into bits 21..26,
/// returning the value written.
std::uint8_t rxiq_set_reg(std::int8_t value, std::uint8_t phase) noexcept {
    if (phase != 0) {
        const std::uint8_t v = clamp(static_cast<std::int8_t>(value / 2), 15);
        field(fe + 0x07C, 16, 5, v);
        return static_cast<std::uint8_t>(v << 1);
    }
    const std::uint8_t v = clamp(value, 31);
    field(fe + 0x07C, 21, 6, v);
    return v;
}

/// Resets the RX saturation detector: AGC 0x068 = 0x404; AGC 0x05C bits 31, 30, 28, 24 and 19
/// set (`on`) or cleared, then its bits 0..18 = 0x800 (`on`) or 0x400.
void rfrx_sat_rst(std::uint8_t on) noexcept {
    reg(agc + 0x068) = 0x404;
    if (on != 0) {
        set(agc + 0x05C, 0xD108'0000u);
    } else {
        reg(agc + 0x05C) = reg(agc + 0x05C) & 0x2EF7'FFFFu;
    }
    reg(agc + 0x05C) = (reg(agc + 0x05C) & 0xFFF8'0000u) | (on != 0 ? 0x800u : 0x400u);
}

/// Forces TX and RX off (`on`) or releases them: FE 0x110 bits 8..11 = 0x8 then, 1 us later,
/// 0xA (`on`); or 0x2 then 0x0; another microsecond after each.
void force_txrx_off(std::uint8_t on) noexcept {
    field(fe + 0x110, 8, 4, on != 0 ? 0x8 : 0x2);
    ets_delay_us(1);
    field(fe + 0x110, 8, 4, on != 0 ? 0xA : 0x0);
    ets_delay_us(1);
}

/// Stops the test tone of `path` (1: FE 0x040, 2: FE 0x044, 3: FE 0x04C, other: all three) by
/// clearing bit 18; then FE 0x000 bit 26 set and FE 0x1E4 bit 10 cleared.
void stop_tx_tone(int path) noexcept {
    constexpr std::uint32_t tone = 1u << 18;
    if (path == 1 || (path != 2 && path != 3)) {
        clear(fe + 0x040, tone);
    }
    if (path == 2 || (path != 1 && path != 3)) {
        clear(fe + 0x044, tone);
    }
    if (path == 3 || (path != 1 && path != 2)) {
        clear(fe + 0x04C, tone);
    }
    set(fe + 0x000, 1u << 26);
    clear(fe + 0x1E4, 1u << 10);
}

/// A tone for the power detector: FE 0x040 bit 18 on, 1 us; regi2c 0x050 bit 1 pulsed low then
/// high, 2 us; wait until its bits 24..26 are all set; tone off.
void pwdet_tone_start() noexcept {
    set(fe + 0x040, 1u << 18);
    ets_delay_us(1);
    clear(i2c_master + 0x050, 1u << 1);
    set(i2c_master + 0x050, 1u << 1);
    ets_delay_us(2);
    while (((reg(i2c_master + 0x050) >> 24) & 0x7u) != 0x7u) {
    }
    clear(fe + 0x040, 1u << 18);
}

}  // extern "C"
