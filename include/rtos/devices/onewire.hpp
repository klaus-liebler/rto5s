// SPDX-License-Identifier: MIT
//
// 1-Wire: what a bus master offers (concept OneWireMaster), ROM codes, the Dallas CRC and the
// ROM search. Masters: DS2482-100 over I2C (ds2482.hpp); devices: DS18B20 (ds18b20.hpp).
//
// A master is a static class like the I2C buses. Its operations block the calling thread for
// the length of the 1-Wire slots (reset ~1.25 ms, a byte ~0.6 ms at standard speed): an I/O
// thread, never the network thread.
#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

namespace rtos::devices::onewire {

/// ROM commands (DS18B20 datasheet, "ROM Commands").
namespace rom_command {
inline constexpr std::uint8_t search = 0xF0;
inline constexpr std::uint8_t read = 0x33;
inline constexpr std::uint8_t match = 0x55;
inline constexpr std::uint8_t skip = 0xCC;
inline constexpr std::uint8_t alarm_search = 0xEC;
}  // namespace rom_command

/// The 1-Wire CRC (DS18B20 datasheet, "CRC Generation"): X^8 + X^5 + X^4 + 1, shift register
/// starting at 0, data shifted in least significant bit first.
[[nodiscard]] constexpr std::uint8_t crc8(std::span<const std::uint8_t> data, std::uint8_t crc = 0) noexcept {
    for (std::uint8_t byte : data) {
        for (int i = 0; i < 8; ++i) {
            const bool mix = ((crc ^ byte) & 0x01u) != 0;
            crc = static_cast<std::uint8_t>(crc >> 1);
            if (mix) {
                crc ^= 0x8Cu;  // the polynomial, reflected (bits 7, 3, 2: X^0, X^4, X^5)
            }
            byte = static_cast<std::uint8_t>(byte >> 1);
        }
    }
    return crc;
}

/// 64-bit ROM code: family code (byte 0), 48-bit serial number, CRC (byte 7) - in the order the
/// bits go over the wire.
struct Rom {
    std::array<std::uint8_t, 8> bytes{};

    [[nodiscard]] constexpr std::uint8_t family() const noexcept { return bytes[0]; }
    [[nodiscard]] constexpr bool valid() const noexcept {
        return bytes[0] != 0 && crc8(std::span{bytes}.first<7>()) == bytes[7];
    }
    /// As a number, family code in the low byte (the usual way to print it: %016llX).
    [[nodiscard]] constexpr std::uint64_t value() const noexcept {
        std::uint64_t v = 0;
        for (std::size_t i = 8; i-- > 0;) {
            v = (v << 8) | bytes[i];
        }
        return v;
    }
    constexpr bool operator==(const Rom&) const = default;
};

/// The result of a search triplet: the two read bits and the direction taken.
struct Triplet {
    bool id_bit = false;
    bool complement_bit = false;
    bool direction = false;
};

template <class M>
concept OneWireMaster = requires(std::uint8_t byte, bool bit) {
    { M::reset() } -> std::same_as<bool>;                         // true: a presence pulse
    { M::write_byte(byte) } -> std::same_as<bool>;                // false: master error
    { M::read_byte() } -> std::same_as<std::optional<std::uint8_t>>;
    { M::triplet(bit) } -> std::same_as<std::optional<Triplet>>;
    // Strong pullup after the next byte (parasite-powered devices): Convert T, Copy Scratchpad.
    { M::write_byte_power(byte) } -> std::same_as<bool>;
};

/// Reset, then address one device (rom) or all (nullopt: Skip ROM).
template <OneWireMaster M>
bool select(const std::optional<Rom>& rom) noexcept {
    if (!M::reset()) {
        return false;
    }
    if (!rom) {
        return M::write_byte(rom_command::skip);
    }
    if (!M::write_byte(rom_command::match)) {
        return false;
    }
    for (const std::uint8_t b : rom->bytes) {
        if (!M::write_byte(b)) {
            return false;
        }
    }
    return true;
}

/// Read `out.size()` bytes.
template <OneWireMaster M>
bool read(std::span<std::uint8_t> out) noexcept {
    for (std::uint8_t& b : out) {
        const auto v = M::read_byte();
        if (!v) {
            return false;
        }
        b = *v;
    }
    return true;
}

/// The ROM search (binary tree walk, Maxim application note 187), one device per next().
///   Search<Master> s;  while (auto rom = s.next()) { ... }
/// `family` restricts the search to one family code (0: all); `alarm_only` uses Alarm Search.
template <OneWireMaster M>
class Search {
public:
    constexpr explicit Search(std::uint8_t family = 0, bool alarm_only = false) noexcept
        : family_(family), alarm_only_(alarm_only) {
        restart();
    }

    constexpr void restart() noexcept {
        rom_ = {};
        last_discrepancy_ = 0;
        done_ = false;
        if (family_ != 0) {
            rom_.bytes[0] = family_;
            last_discrepancy_ = 64;  // take the family's branch for bits 1..8
        }
    }

    /// The next device; nullopt when all were found, nobody answered, or the bus failed
    /// (`failed()` tells which).
    std::optional<Rom> next() noexcept {
        failed_ = false;
        if (done_) {
            return std::nullopt;
        }
        if (!M::reset()) {
            done_ = true;
            return std::nullopt;
        }
        if (!M::write_byte(alarm_only_ ? rom_command::alarm_search : rom_command::search)) {
            return fail();
        }
        int last_zero = 0;
        for (int bit = 1; bit <= 64; ++bit) {
            const std::size_t byte = static_cast<std::size_t>(bit - 1) / 8;
            const auto mask = static_cast<std::uint8_t>(1u << ((bit - 1) % 8));
            bool direction;
            if (bit < last_discrepancy_) {
                direction = (rom_.bytes[byte] & mask) != 0;
            } else {
                direction = bit == last_discrepancy_;
            }
            const auto t = M::triplet(direction);
            if (!t) {
                return fail();
            }
            if (t->id_bit && t->complement_bit) {
                done_ = true;  // nobody answered
                return std::nullopt;
            }
            if (!t->id_bit && !t->complement_bit && !t->direction) {
                last_zero = bit;  // a discrepancy, 0 taken: the 1 branch is left for later
            }
            if (t->direction) {
                rom_.bytes[byte] |= mask;
            } else {
                rom_.bytes[byte] &= static_cast<std::uint8_t>(~mask);
            }
        }
        last_discrepancy_ = last_zero;
        if (last_zero == 0) {
            done_ = true;
        }
        if (!rom_.valid()) {
            return fail();
        }
        if (family_ != 0 && rom_.family() != family_) {
            done_ = true;  // past the family's branch
            return std::nullopt;
        }
        return rom_;
    }

    [[nodiscard]] bool failed() const noexcept { return failed_; }

private:
    std::optional<Rom> fail() noexcept {
        failed_ = true;
        done_ = true;
        return std::nullopt;
    }

    Rom rom_{};
    std::uint8_t family_;
    bool alarm_only_;
    int last_discrepancy_ = 0;
    bool done_ = false;
    bool failed_ = false;
};

}  // namespace rtos::devices::onewire
