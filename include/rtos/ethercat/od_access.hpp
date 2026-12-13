// SPDX-License-Identifier: EUPL-1.2
//
// Reading and writing one object dictionary entry (object_dictionary.hpp) - shared by the two SDO
// servers over the same dictionary: CoE (coe.hpp, EtherCAT mailbox) and CANopen (rtos/canopen,
// CAN frames). The abort codes are CiA 301's, which ETG.1000.6 table 41 repeats.
//
//   read_entry()    the entry's value, little endian: a constant, a string, or registers of the map
//   write_entry()   a value into the holding registers of the map; 0 or an abort code
//
// Register values go through the application's rtos::modbus::RegisterMap: reads and writes exactly as
// Modbus and OPC UA do them, the write filter (e.g. a PLC that owns the outputs) and write hook included.
// A 32-bit value (two registers, high word first in the map) is one UDINT/DINT; an octet string of n
// registers is the registers in order, each word little endian.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "rtos/ethercat/object_dictionary.hpp"
#include "rtos/modbus/modbus.hpp"
#include "rtos/trace.hpp"

namespace rtos::ethercat {

/// SDO abort codes (CiA 301 7.2.4.3.17, ETG.1000.6 table 41).
namespace sdo_abort {
inline constexpr std::uint32_t toggle = 0x0503'0000, timeout = 0x0504'0000, command = 0x0504'0001,
                               block_size = 0x0504'0002, sequence = 0x0504'0003, crc = 0x0504'0004,
                               out_of_memory = 0x0504'0005, unsupported_access = 0x0601'0000,
                               write_only = 0x0601'0001, read_only = 0x0601'0002, no_object = 0x0602'0000,
                               length_mismatch = 0x0607'0010, too_long = 0x0607'0012, too_short = 0x0607'0013,
                               no_subindex = 0x0609'0011, value_range = 0x0609'0030, general = 0x0800'0000,
                               not_stored = 0x0800'0020, local_control = 0x0800'0021, device_state = 0x0800'0022;
}

/// The read/write access bit of `access` for an AL state (2 PRE-OP, 4 SAFE-OP, 8 OP). CANopen maps
/// PRE-OPERATIONAL to 2 and OPERATIONAL to 8.
[[nodiscard]] constexpr bool may_read(std::uint16_t a, std::uint8_t state) noexcept {
    return state == 2 ? (a & access::read_preop) != 0 : state == 4 ? (a & access::read_safeop) != 0 : state == 8 ? (a & access::read_op) != 0 : false;
}
[[nodiscard]] constexpr bool may_write(std::uint16_t a, std::uint8_t state) noexcept {
    return state == 2 ? (a & access::write_preop) != 0 : state == 4 ? (a & access::write_safeop) != 0 : state == 8 ? (a & access::write_op) != 0 : false;
}

namespace od_detail {
inline void put8(std::span<std::byte> b, std::size_t i, std::uint32_t v) noexcept { b[i] = std::byte(v & 0xFF); }
inline void put16(std::span<std::byte> b, std::size_t i, std::uint32_t v) noexcept { put8(b, i, v), put8(b, i + 1, v >> 8); }
inline void put32(std::span<std::byte> b, std::size_t i, std::uint32_t v) noexcept { put16(b, i, v), put16(b, i + 2, v >> 16); }
inline std::uint16_t u16(std::span<const std::byte> b, std::size_t i) noexcept {
    return static_cast<std::uint16_t>(std::to_integer<std::uint8_t>(b[i]) | (std::to_integer<std::uint8_t>(b[i + 1]) << 8));
}
inline std::uint32_t u32(std::span<const std::byte> b, std::size_t i) noexcept { return u16(b, i) | (std::uint32_t{u16(b, i + 2)} << 16); }
}  // namespace od_detail

/// The bytes of an entry's value (registers: 2 per register; a constant up to 4; a string its length).
[[nodiscard]] constexpr std::size_t entry_bytes(const OdEntry& e) noexcept {
    if (e.source == Source::string) return e.text.size();
    if (e.source == Source::constant) return std::min<std::size_t>(std::max<std::size_t>(1, e.bits / 8), 4);
    return e.bits / 8;
}

/// The value of a constant, string or register entry, little endian, into `v`; its length (0: could not
/// be read - an assignment entry, registers beyond the map, `v` too short, the map refused).
inline std::size_t read_entry(const OdEntry& e, std::span<std::byte> v, modbus::RegisterMap& map) noexcept {
    using namespace od_detail;
    switch (e.source) {
        case Source::constant: {
            const std::size_t n = entry_bytes(e);
            if (v.size() < n) return 0;
            for (std::size_t i = 0; i < n; ++i) put8(v, i, e.value >> (8 * i));
            return n;
        }
        case Source::string: {
            const std::size_t n = std::min(e.text.size(), v.size());
            for (std::size_t i = 0; i < n; ++i) v[i] = std::byte(static_cast<unsigned char>(e.text[i]));
            return n;
        }
        case Source::input:
        case Source::holding: {
            const std::size_t words = e.bits / 16;
            std::array<std::uint16_t, 32> w{};
            if (words == 0 || words > w.size() || 2 * words > v.size()) return 0;
            const modbus::Table table = e.source == Source::input ? modbus::Table::Input : modbus::Table::Holding;
            if (std::uint32_t{e.address} + words > map.size(table)) return 0;
            if (map.read(table, e.address, std::span(w).first(words)) != modbus::Exception::None) return 0;
            if (words == 2 && e.data_type != dtype::octet_string) {  // one 32-bit value: high word first in the map
                put32(v, 0, (std::uint32_t{w[0]} << 16) | w[1]);
            } else {
                for (std::size_t i = 0; i < words; ++i) put16(v, 2 * i, w[i]);
            }
            return 2 * words;
        }
        default: return 0;  // the assignment objects: their server answers
    }
}

/// `d` (at least the entry's bytes) into the holding registers of a holding entry; 0 or the abort code.
inline std::uint32_t write_entry(const OdEntry& e, std::span<const std::byte> d, modbus::RegisterMap& map) noexcept {
    using namespace od_detail;
    if (e.source != Source::holding) return sdo_abort::read_only;
    const std::size_t words = e.bits / 16;
    std::array<std::uint16_t, 32> w{};
    if (words == 0 || words > w.size() || d.size() < 2 * words) return sdo_abort::too_short;
    if (words == 2 && e.data_type != dtype::octet_string) {
        const std::uint32_t v = u32(d, 0);
        w[0] = static_cast<std::uint16_t>(v >> 16), w[1] = static_cast<std::uint16_t>(v);
    } else {
        for (std::size_t i = 0; i < words; ++i) w[i] = u16(d, 2 * i);
    }
    if (std::uint32_t{e.address} + words > map.size(modbus::Table::Holding)) return sdo_abort::general;
    switch (map.write(e.address, std::span<const std::uint16_t>(w.data(), words))) {
        case modbus::Exception::None: return 0;
        case modbus::Exception::IllegalDataAddress: return sdo_abort::local_control;  // the write filter (a PLC owns it)
        case modbus::Exception::IllegalDataValue: return sdo_abort::value_range;
        default: return sdo_abort::not_stored;
    }
}

/// The name of an entry for the trace ("": none; `object` may be nullptr).
[[nodiscard]] inline std::string_view entry_name(const OdObject* object, std::uint8_t sub) noexcept {
    const OdEntry* e = object != nullptr ? object->entry(sub) : nullptr;
    return e == nullptr ? std::string_view{} : e->name.empty() || sub == 0 ? object->name : e->name;
}
/// A finished SDO transfer (CoE, CANopen) for the trace: its length, and its value up to 4 bytes.
[[nodiscard]] inline trace::Operation sdo_operation(std::uint16_t code, std::uint16_t index, std::uint8_t sub,
                                                    std::span<const std::byte> data, std::string_view name) noexcept {
    trace::Operation op{.code = code, .count = static_cast<std::uint16_t>(data.size()), .object = index, .item = sub, .text = name};
    if (data.size() <= 4) {
        op.kind = trace::ValueKind::Unsigned;
        for (std::size_t i = 0; i < data.size(); ++i) op.value |= std::to_integer<std::uint32_t>(data[i]) << (8 * i);
    }
    return op;
}
[[nodiscard]] inline trace::Operation sdo_abort_operation(std::uint16_t index, std::uint8_t sub, std::uint32_t code,
                                                          std::string_view name) noexcept {
    return {.code = trace::abort, .error = true, .object = index, .item = sub, .status = code, .text = name};
}

}  // namespace rtos::ethercat
