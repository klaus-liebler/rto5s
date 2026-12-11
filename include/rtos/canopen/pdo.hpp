// SPDX-License-Identifier: MIT
//
// CANopen PDO defaults (CiA 301 7.5.2.35-38): one PDO's communication parameter (1400h/1800h + n) and
// mapping parameter (1600h/1A00h + n) as they are after power-on and the communication reset. The
// tables are generated from the register schema (universal_register_access CanOpenGenerator,
// register_map_canopen.hpp): each region's process registers in pieces of at most 8 bytes; the first
// four PDOs of each direction valid with the COB-IDs of the pre-defined connection set.
#pragma once

#include <array>
#include <cstdint>

namespace rtos::canopen {

/// Transmission types (CiA 301 table 72): 0 acyclic synchronous, 1..240 every n-th SYNC,
/// 254/255 event-driven (manufacturer / device profile).
namespace transmission {
inline constexpr std::uint8_t synchronous_acyclic = 0, event_manufacturer = 254, event_profile = 255;
}

/// COB-ID bit 31: the PDO does not exist / is not valid.
inline constexpr std::uint32_t cob_invalid = 0x8000'0000;

struct PdoDefault {
    std::uint16_t number = 1;            ///< 1..512: 1400h/1600h (RPDO) or 1800h/1A00h (TPDO) + number - 1
    std::uint16_t function_code = 0;     ///< 180h/280h/380h/480h (TPDO), 200h..500h (RPDO): + node ID when valid
    bool valid = false;                  ///< else the COB-ID is cob_invalid
    std::uint8_t transmission = transmission::event_manufacturer;
    std::uint16_t inhibit_100us = 0;     ///< TPDO: 1800h:03
    std::uint16_t event_ms = 0;          ///< TPDO: 1800h:05, 0: off
    std::uint8_t count = 0;              ///< mapped objects
    std::array<std::uint32_t, 8> map{};  ///< index << 16 | subindex << 8 | bits

    /// The COB-ID for a node (sub 1 of the communication parameter).
    [[nodiscard]] constexpr std::uint32_t cob_id(std::uint8_t node) const noexcept {
        return valid ? std::uint32_t{function_code} + node : cob_invalid;
    }
    /// The mapped bits (at most 64 on classic CAN).
    [[nodiscard]] constexpr std::uint32_t bits() const noexcept {
        std::uint32_t b = 0;
        for (std::uint8_t i = 0; i < count && i < map.size(); ++i) b += map[i] & 0xFF;
        return b;
    }
};

/// The table's invariants (static_assert at the application): numbers 1..n without gaps, at most 8
/// bytes and 8 entries each, a valid PDO with a function code of the pre-defined set.
template <std::size_t N>
[[nodiscard]] constexpr bool valid_pdos(const std::array<PdoDefault, N>& pdos) noexcept {
    for (std::size_t i = 0; i < N; ++i) {
        const PdoDefault& p = pdos[i];
        if (p.number != i + 1 || p.number > 512 || p.count > 8 || p.bits() > 64 || p.bits() % 8 != 0) return false;
        if (p.valid && (p.function_code < 0x180 || p.function_code > 0x500 || (p.function_code & 0x7F) != 0)) return false;
    }
    return true;
}

}  // namespace rtos::canopen
