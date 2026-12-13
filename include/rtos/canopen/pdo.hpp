// SPDX-License-Identifier: EUPL-1.2
//
// CANopen PDO defaults (CiA 301 7.5.2.35-38): one PDO's communication parameter (1400h/1800h + n) and
// mapping parameter (1600h/1A00h + n) as they are after power-on and the communication reset. The
// tables are generated from the register schema (universal_register_access CanOpenGenerator,
// register_map_canopen.hpp): each region's process registers in pieces of at most 8 bytes; the first
// four PDOs of each direction valid with the COB-IDs of the pre-defined connection set.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace rtos::canopen {

/// Transmission types (CiA 301 table 72): 0 acyclic synchronous, 1..240 every n-th SYNC,
/// 254/255 event-driven (manufacturer / device profile).
namespace transmission {
inline constexpr std::uint8_t synchronous_acyclic = 0, event_manufacturer = 254, event_profile = 255;
}

/// COB-ID bit 31: the PDO does not exist / is not valid.
inline constexpr std::uint32_t cob_invalid = 0x8000'0000;

/// One PDO after power-on and the communication reset, compact for flash (10 bytes): its number is its
/// position in the table + 1 (1400h/1600h or 1800h/1A00h + position), its mapped entries are `count`
/// entries of the table's mapping pool from `first`.
struct PdoDefault {
    std::uint16_t function_code = 0;  ///< 180h/280h/380h/480h (TPDO), 200h..500h (RPDO): + node ID; 0: not valid
    std::uint8_t transmission = transmission::event_manufacturer;
    std::uint8_t count = 0;           ///< mapped objects
    std::uint16_t inhibit_100us = 0;  ///< TPDO: 1800h:03
    std::uint16_t event_ms = 0;       ///< TPDO: 1800h:05, 0: off
    std::uint16_t first = 0;          ///< the first mapped entry in PdoTables::map

    [[nodiscard]] constexpr bool valid() const noexcept { return function_code != 0; }
    /// The COB-ID for a node (sub 1 of the communication parameter).
    [[nodiscard]] constexpr std::uint32_t cob_id(std::uint8_t node) const noexcept {
        return valid() ? std::uint32_t{function_code} + node : cob_invalid;
    }
};

/// The PDO defaults of a device: the RPDOs, the TPDOs and one pool of mapping entries
/// (index << 16 | subindex << 8 | bits) they share.
struct PdoTables {
    std::span<const PdoDefault> rpdo{}, tpdo{};
    std::span<const std::uint32_t> map{};

    /// Mapped entry `i` (sub i + 1 of the mapping parameter; 0 beyond the PDO's entries).
    [[nodiscard]] constexpr std::uint32_t entry(const PdoDefault& p, std::size_t i) const noexcept {
        return i < p.count && p.first + i < map.size() ? map[p.first + i] : 0;
    }
    /// The mapped bits (at most 64 on classic CAN).
    [[nodiscard]] constexpr std::uint32_t bits(const PdoDefault& p) const noexcept {
        std::uint32_t b = 0;
        for (std::size_t i = 0; i < p.count; ++i) b += entry(p, i) & 0xFF;
        return b;
    }
};

/// The tables' invariants (static_assert at the application): at most 512 PDOs a direction, at most 8
/// entries and 8 whole bytes each, inside the pool, a valid PDO with a function code of the pre-defined set.
[[nodiscard]] constexpr bool valid_pdos(const PdoTables& t) noexcept {
    if (t.rpdo.size() > 512 || t.tpdo.size() > 512) return false;
    const auto ok = [&](const PdoDefault& p) {
        if (p.count > 8 || p.first + p.count > t.map.size() || t.bits(p) > 64 || t.bits(p) % 8 != 0) return false;
        return !p.valid() || (p.function_code >= 0x180 && p.function_code <= 0x500 && (p.function_code & 0x7F) == 0);
    };
    for (const auto& p : t.rpdo) {
        if (!ok(p)) return false;
    }
    for (const auto& p : t.tpdo) {
        if (!ok(p)) return false;
    }
    return true;
}

}  // namespace rtos::canopen
