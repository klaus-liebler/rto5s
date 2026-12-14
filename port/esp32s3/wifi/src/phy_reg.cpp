// SPDX-License-Identifier: MIT
//
// Register-level PHY helpers in rto5s's own code: IQ correction, test tone, TX/RX forcing
// (docs/esp32s3-wifi-open.md, phase 4; facts in docs/esp32s3-wifi-hw/phy.md, "Own PHY
// functions"). They replace libphy's functions of the same name (port/esp32s3/wifi/phy/replaced.txt).
#include <algorithm>
#include <cstdint>

extern "C" void ets_delay_us(std::uint32_t us);

namespace {
inline constexpr std::uintptr_t fe = 0x6000'6000;       // RF front end
inline constexpr std::uintptr_t agc = 0x6001'C000;      // AGC
inline constexpr std::uintptr_t i2c_mst = 0x6000'E000;  // analog I2C master (regi2c)
volatile std::uint32_t& reg(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }
void clear(std::uintptr_t a, std::uint32_t bits) noexcept { reg(a) = reg(a) & ~bits; }
void set(std::uintptr_t a, std::uint32_t bits) noexcept { reg(a) = reg(a) | bits; }
void field(std::uintptr_t a, unsigned shift, unsigned width, std::uint32_t value) noexcept {
    const std::uint32_t mask = ((1u << width) - 1u) << shift;
    reg(a) = (reg(a) & ~mask) | ((value << shift) & mask);
}
std::uint8_t clamp(std::int8_t v, int limit) noexcept {
    return static_cast<std::uint8_t>(std::clamp<int>(v, -limit, limit));
}
}  // namespace

extern "C" {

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
    clear(i2c_mst + 0x050, 1u << 1);
    set(i2c_mst + 0x050, 1u << 1);
    ets_delay_us(2);
    while (((reg(i2c_mst + 0x050) >> 24) & 0x7u) != 0x7u) {
    }
    clear(fe + 0x040, 1u << 18);
}

}  // extern "C"
