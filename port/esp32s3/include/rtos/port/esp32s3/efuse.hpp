// SPDX-License-Identifier: MIT
//
// ESP32-S3 eFuse, read only: the factory MAC address and the chip's identity (wafer revision,
// package, eFuse block versions), as ESP-IDF's efuse_hal / esptool report them. The eFuse
// controller's read registers hold the values the ROM loaded at reset; nothing is programmed here
// (burning an eFuse cannot be undone).
//
// Registers: ESP-IDF v6.0 components/soc/esp32s3/register/soc/efuse_reg.h (EFUSE 0x60007000:
// RD_REPEAT_DATA4 0x40 [DISABLE_WAFER_VERSION_MAJOR 0], RD_MAC_SPI_SYS_0 0x44 [MAC_0], _1 0x48
// [MAC_1 15:0], _3 0x50 [WAFER_VERSION_MINOR_LO 20:18, PKG_VERSION 23:21, BLK_VERSION_MINOR
// 26:24], _5 0x58 [WAFER_VERSION_MINOR_HI 23, WAFER_VERSION_MAJOR 25:24], RD_SYS_PART1_DATA4 0x6C
// [BLK_VERSION_MAJOR 1:0]); hal/esp32s3/include/hal/efuse_ll.h, efuse_hal.c,
// esp_efuse_mac_get_default (the address is the 48-bit field, its most significant byte first).
#pragma once

#include <array>
#include <cstdint>

namespace rtos::port::esp32s3::efuse {
namespace detail {
inline constexpr std::uintptr_t base = 0x6000'7000;
inline constexpr std::uintptr_t rd_repeat_data4 = base + 0x40, rd_mac_0 = base + 0x44, rd_mac_1 = base + 0x48,
                                rd_mac_spi_sys_3 = base + 0x50, rd_mac_spi_sys_5 = base + 0x58,
                                rd_sys_part1_data4 = base + 0x6C;
inline std::uint32_t read(std::uintptr_t a) noexcept { return *reinterpret_cast<const volatile std::uint32_t*>(a); }
}  // namespace detail

/// The MAC address from MAC_0 / MAC_1: the 48-bit field, most significant byte first.
[[nodiscard]] constexpr std::array<std::uint8_t, 6> mac_from_words(std::uint32_t mac0, std::uint32_t mac1) noexcept {
    return {static_cast<std::uint8_t>(mac1 >> 8),  static_cast<std::uint8_t>(mac1),
            static_cast<std::uint8_t>(mac0 >> 24), static_cast<std::uint8_t>(mac0 >> 16),
            static_cast<std::uint8_t>(mac0 >> 8),  static_cast<std::uint8_t>(mac0)};
}

struct ChipVersion {
    std::uint8_t major;     ///< WAFER_VERSION_MAJOR
    std::uint8_t minor;     ///< WAFER_VERSION_MINOR: HI << 3 | LO
    friend constexpr bool operator==(const ChipVersion&, const ChipVersion&) = default;
};

/// The wafer version from RD_MAC_SPI_SYS_3 / _5 (efuse_ll_get_chip_wafer_version_*).
[[nodiscard]] constexpr ChipVersion chip_version(std::uint32_t sys3, std::uint32_t sys5) noexcept {
    return {static_cast<std::uint8_t>((sys5 >> 24) & 3),
            static_cast<std::uint8_t>(((sys5 >> 23) & 1) << 3 | ((sys3 >> 18) & 7))};
}

/// PKG_VERSION (0: QFN56, as esptool names it).
[[nodiscard]] constexpr std::uint8_t package(std::uint32_t sys3) noexcept { return static_cast<std::uint8_t>((sys3 >> 21) & 7); }

/// BLOCK2's version: BLK_VERSION_MAJOR, BLK_VERSION_MINOR (the calibration data's layout).
[[nodiscard]] constexpr ChipVersion block_version(std::uint32_t sys3, std::uint32_t part1_data4) noexcept {
    return {static_cast<std::uint8_t>(part1_data4 & 3), static_cast<std::uint8_t>((sys3 >> 24) & 7)};
}

// ---- the chip's values -----------------------------------------------------------------------

[[nodiscard]] inline std::array<std::uint8_t, 6> mac() noexcept {
    return mac_from_words(detail::read(detail::rd_mac_0), detail::read(detail::rd_mac_1));
}
[[nodiscard]] inline ChipVersion chip_version() noexcept {
    return chip_version(detail::read(detail::rd_mac_spi_sys_3), detail::read(detail::rd_mac_spi_sys_5));
}
[[nodiscard]] inline std::uint8_t package() noexcept { return package(detail::read(detail::rd_mac_spi_sys_3)); }
[[nodiscard]] inline ChipVersion block_version() noexcept {
    return block_version(detail::read(detail::rd_mac_spi_sys_3), detail::read(detail::rd_sys_part1_data4));
}

}  // namespace rtos::port::esp32s3::efuse
