// SPDX-License-Identifier: EUPL-1.2
//
// The value mappings of the Wi-Fi adapter (adapter.hpp) that need no hardware: computed at
// compile time where possible, tested on the host (tests/port_config_esp32s3_test.cpp).
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>

namespace rtos::port::esp32s3::wifi {

/// The station MAC address from eFuse (esp_efuse_mac_get_default: the 48-bit field, most
/// significant byte first in the address), and the derived ones (esp_read_mac, four universal
/// addresses: station, soft-AP = +1, Bluetooth = +2, Ethernet = +3 on the last byte).
[[nodiscard]] constexpr std::array<std::uint8_t, 6> mac_from_efuse(std::uint32_t word0, std::uint32_t word1,
                                                                   unsigned type) noexcept {
    std::array<std::uint8_t, 6> mac{
        static_cast<std::uint8_t>(word1 >> 8), static_cast<std::uint8_t>(word1), static_cast<std::uint8_t>(word0 >> 24),
        static_cast<std::uint8_t>(word0 >> 16), static_cast<std::uint8_t>(word0 >> 8), static_cast<std::uint8_t>(word0)};
    mac[5] = static_cast<std::uint8_t>(mac[5] + type);
    return mac;
}

/// FreeRTOS priority (0..24, 24 most urgent) -> rto5s priority (0 most urgent).
[[nodiscard]] constexpr std::uint8_t map_priority(std::uint32_t freertos, std::uint8_t base, std::uint8_t lowest) noexcept {
    constexpr std::uint32_t top = 24;  // configMAX_PRIORITIES - 1
    const std::uint32_t offset = top - std::min(freertos, top);
    return static_cast<std::uint8_t>(std::min<std::uint32_t>(base + offset, lowest));
}

/// RTC slow clock period in microseconds, Q13.19 (esp_clk_slowclk_cal_get) for the internal
/// 136 kHz RC oscillator at its nominal frequency, until the start-up calibrates it.
inline constexpr std::uint32_t nominal_slowclk_cal = static_cast<std::uint32_t>((1'000'000ull << 19) / 136'000);

}  // namespace rtos::port::esp32s3::wifi
