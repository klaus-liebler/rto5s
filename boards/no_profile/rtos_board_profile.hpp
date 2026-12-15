// SPDX-License-Identifier: MIT
//
// The board profile of a build tree without RTOS_BOARD (docs/build-pipeline.md, "Board profile"):
// empty. With RTOS_BOARD the builder generates this header into <build tree>/generated/board from
// the board archive (tools/builder/rto5s_builder, GenerateBoardProfile), with the same names.
// The firmware then takes its run-time paths: identity from the chip, PHY calibration at start.
#pragma once

#include <array>
#include <cstdint>
#include <string_view>

namespace rtos::board_profile {

inline constexpr bool present = false;
/// The board archive's folder name of the board.
inline constexpr std::string_view id = "";
inline constexpr std::string_view hostname = "";
/// ESP32: the base MAC address (eFuse), in transmission order.
inline constexpr std::array<std::uint8_t, 6> mac{};
/// The web UI's first account: the board's one-time password as PBKDF2-HMAC-SHA256 record
/// (rtos/auth/credentials.hpp); none here (iterations 0): the firmware's own default applies.
inline constexpr std::string_view web_admin_user = "";
inline constexpr std::uint32_t web_admin_iterations = 0;
inline constexpr std::array<std::uint8_t, 16> web_admin_salt{};
inline constexpr std::array<std::uint8_t, 32> web_admin_hash{};
/// ESP32-S3: the PHY's calibration data from a full calibration on this board (esp32s3_phy_cal),
/// the first bytes of esp_phy_calibration_data_t (version, MAC, phy_param, checksum); empty: none.
inline constexpr std::array<std::uint8_t, 0> esp32s3_phy_calibration{};

}  // namespace rtos::board_profile
