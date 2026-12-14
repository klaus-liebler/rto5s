// SPDX-License-Identifier: MIT
//
// Encodings of the ESP32-S3's RF PHY (docs/esp32s3-wifi-hw/phy.md), shared by the own PHY
// functions (port/esp32s3/wifi/src/phy_*.cpp) and their host tests.
#pragma once

#include <array>
#include <cstdint>

namespace rtos::port::esp32s3::wifi::phy_format {

/// The RF PLL's divider for a channel frequency: integer part and two fraction bytes of
/// 4 * f / (3 * f_xtal) - 32, with f = mhz * 1000 + offset_khz in kHz (the reference is three
/// quarters of the crystal). Each step truncates towards zero, as the hardware's sigma-delta
/// modulator words expect. xtal_code: 1 = 26 MHz, 2 = 32 MHz, otherwise 40 MHz.
constexpr std::array<std::uint8_t, 3> rfpll_divider(std::uint32_t mhz, std::uint8_t xtal_code,
                                                    std::int16_t offset_khz) noexcept {
    const std::int32_t xtal_mhz = xtal_code == 1 ? 26 : (xtal_code == 2 ? 32 : 40);
    const std::int32_t ref = xtal_mhz * 3000;
    const std::int32_t f4 = static_cast<std::int32_t>(mhz * 1000u * 4u) + offset_khz * 4;
    std::int32_t rest = f4 - ref * 32;
    std::array<std::uint8_t, 3> out{};
    for (std::size_t i = 0; i < out.size(); ++i) {
        out[i] = static_cast<std::uint8_t>(rest / ref);
        rest = (rest - out[i] * ref) * 256;
    }
    return out;
}

}  // namespace rtos::port::esp32s3::wifi::phy_format
