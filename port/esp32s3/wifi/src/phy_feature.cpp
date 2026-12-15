// SPDX-License-Identifier: MIT
//
// PHY features in rto5s's own code (docs/esp32s3-wifi-open.md, phase 4; facts in
// docs/esp32s3-wifi-hw/phy.md). They replace libphy's functions of the same name (listed in
// port/esp32s3/wifi/phy/replaced.txt) for libphy's other code and for the libraries.
#include <algorithm>
#include <array>
#include <cstdint>

#include "rtos/port/esp32s3/wifi/phy_param.hpp"
#include "rtos/port/esp32s3/wifi/phy_rom.hpp"

extern "C" {
void ets_delay_us(std::uint32_t us);
int read_hw_noisefloor() noexcept;
}

namespace {
namespace rom = rtos::port::esp32s3::wifi::phy_rom;
inline constexpr std::uintptr_t agc = 0x6001'C000;
inline constexpr std::uintptr_t syscon = 0x6002'6000;
volatile std::uint32_t& reg(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }
}  // namespace

extern "C" {

/// No 1 and 2 Mb/s (DSSS) reception: AGC 0x860 bits 10 and 11, AGC 0x87C bit 11 off (the PHY half
/// of hal_mac_disable_low_rate; phy_enable_low_rate sets the same bits).
void phy_disable_low_rate() noexcept {
    reg(agc + 0x860) = reg(agc + 0x860) & ~(1u << 10);
    reg(agc + 0x860) = reg(agc + 0x860) & ~(1u << 11);
    reg(agc + 0x87C) = reg(agc + 0x87C) & ~(1u << 11);
}

/// The seed of the TX scrambler: AGC 0x400 bits 0..6.
void phy_set_tx_seed(std::uint8_t seed) noexcept {
    reg(agc + 0x400) = (reg(agc + 0x400) & ~0x7Fu) | (seed & 0x7Fu);
}

/// Latches a forced RX gain: AGC 0x02C bits 24..31 = 0x46, then a 1 us pulse on bit 23.
void phy_force_rx_gain_trig() noexcept {
    reg(agc + 0x02C) = (reg(agc + 0x02C) & 0x00FF'FFFFu) | 0x4600'0000u;
    reg(agc + 0x02C) = reg(agc + 0x02C) | (1u << 23);
    ets_delay_us(1);
    reg(agc + 0x02C) = reg(agc + 0x02C) & ~(1u << 23);
}

/// Empty in libphy for the S3.
void ram_set_noise_floor() noexcept {}
void phy_set_pwdet_power(unsigned) noexcept {}

/// The four bytes of `value`, least significant first.
void phy_set_mac_data(std::uint8_t* out, std::uint32_t value) noexcept {
    for (int i = 0; i < 4; ++i) {
        out[i] = static_cast<std::uint8_t>(value >> (8 * i));
    }
}

/// The package version from the eFuse: EFUSE_RD_MAC_SPI_SYS_3_REG (0x60007050) bits 21..23
/// (ESP-IDF efuse_reg.h, EFUSE_PKG_VERSION).
std::uint32_t esp_phy_efuse_get_chip_ver_pkg() noexcept { return (reg(0x6000'7050) >> 21) & 0x7u; }

/// 802.11p (5/10 MHz channels): phy_param 0x0EF = `on`, 0x0F0 = `half` (10 MHz). On: SYSCON
/// 0x00C bits 2..4 = 4 (5 MHz) or 5 (10 MHz), AGC 0x030 bit 5 off, and block 103 registers 4, 5,
/// 12, 13, 6, 7, 14, 15 = min(103 x (RC measurement + 56) / 100 (50 for 10 MHz) - 8, 63). Off:
/// bits 2..4 = 0, AGC 0x030 bit 5 on, the registers back to phy_param 0x167 (4, 5, 12, 13) and
/// 0x168 (6, 7, 14, 15).
void phy_11p_set(std::uint8_t on, std::uint8_t half) noexcept {
    phy_param[0x0EF] = on;
    phy_param[0x0F0] = half;
    constexpr std::array<unsigned, 8> regs = {4, 5, 12, 13, 6, 7, 14, 15};
    if (on != 0) {
        const unsigned clock = half != 0 ? 5 : 4;
        const int divisor = half != 0 ? 50 : 100;
        reg(syscon + 0x00C) = (reg(syscon + 0x00C) & ~0x1Cu) | clock << 2;
        reg(agc + 0x030) = reg(agc + 0x030) & ~0x20u;
        const int value = std::min(103 * (phy_param[0x166] + 56) / divisor - 8, 63);
        for (const unsigned r : regs) {
            rom::i2c_write(103, 0, r, static_cast<unsigned>(value));
        }
        return;
    }
    reg(syscon + 0x00C) = reg(syscon + 0x00C) & ~0x1Cu;
    reg(agc + 0x030) = reg(agc + 0x030) | 0x20u;
    for (std::size_t i = 0; i < regs.size(); ++i) {
        rom::i2c_write(103, 0, regs[i], phy_param[i < 4 ? 0x167 : 0x168]);
    }
}

/// The RX sensitivity `level` (0: the defaults) relative to the measured noise floor nf: t =
/// 2 level - (nf + 1) / 2 (16 bits), u = (level + 256) x 4 (16 bits). AGC 0x01C bits 16..23 =
/// 0x20 (t <= 32 or default) else 1; 0x010 bits 23..31 = 12 (t <= 12 or default) else t; 0x014
/// bits 23..31 = 2 (t < 3 or default) else t; 0x0CC bits 0..9 and 20..29 = 680 (u <= 680 or
/// default) else u, bits 10..19 = 654 (u <= 654 or default) else u; 0x044 bits 0..7 = 254 (t < -1
/// or default) else t; 0x124 bits 16..23 = 0x20 (as 0x01C) else t.
void set_rx_sense(std::int8_t level) noexcept {
    const int nf = read_hw_noisefloor() + 1;
    const auto t = static_cast<std::int16_t>(2 * level - nf / 2);
    const auto u = static_cast<std::int16_t>((level + 256) * 4);
    const auto tw = static_cast<std::uint32_t>(static_cast<std::uint16_t>(t));
    const auto uw = static_cast<std::uint32_t>(static_cast<std::uint16_t>(u)) & 0x3FF;
    const bool standard = level == 0;
    const bool low = standard || t <= 32;
    reg(agc + 0x01C) = (reg(agc + 0x01C) & 0xFF00'FFFFu) | (low ? 0x0020'0000u : 0x0001'0000u);
    reg(agc + 0x010) = (reg(agc + 0x010) & 0x007F'FFFFu) | (t <= 12 || standard ? 0x0600'0000u : tw << 23);
    reg(agc + 0x014) = (reg(agc + 0x014) & 0x007F'FFFFu) | (t < 3 || standard ? 0x0100'0000u : tw << 23);
    const bool narrow = standard || u <= 0x2A8;
    reg(agc + 0x0CC) = (reg(agc + 0x0CC) & 0xFFFF'FC00u) | (narrow ? 0x2A8u : uw);
    reg(agc + 0x0CC) = (reg(agc + 0x0CC) & 0xFFF0'03FFu) | (u <= 0x28E || standard ? 0x28Eu << 10 : uw << 10);
    reg(agc + 0x0CC) = (reg(agc + 0x0CC) & 0xC00F'FFFFu) | (narrow ? 0x2A8u << 20 : uw << 20);
    reg(agc + 0x044) = (reg(agc + 0x044) & 0xFFFF'FF00u) | (t < -1 || standard ? 254u : tw & 0xFF);
    reg(agc + 0x124) = (reg(agc + 0x124) & 0xFF00'FFFFu) | (low ? 0x0020'0000u : (tw & 0xFF) << 16);
}

}  // extern "C"
