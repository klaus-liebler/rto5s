// SPDX-License-Identifier: MIT
//
// PHY features in rto5s's own code (docs/esp32s3-wifi-open.md, phase 4; facts in
// docs/esp32s3-wifi-hw/phy.md). They replace libphy's functions of the same name (listed in
// port/esp32s3/wifi/phy/replaced.txt) for libphy's other code and for the libraries.
#include <cstdint>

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

}  // extern "C"
