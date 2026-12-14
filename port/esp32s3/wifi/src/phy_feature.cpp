// SPDX-License-Identifier: MIT
//
// PHY features in rto5s's own code (docs/esp32s3-wifi-open.md, phase 4; facts in
// docs/esp32s3-wifi-hw/phy.md). They replace libphy's functions of the same name (listed in
// port/esp32s3/wifi/phy/replaced.txt) for libphy's other code and for the libraries.
#include <cstdint>

extern "C" void ets_delay_us(std::uint32_t us);

namespace {
inline constexpr std::uintptr_t agc = 0x6001'C000;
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

}  // extern "C"
