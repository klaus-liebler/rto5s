// SPDX-License-Identifier: MIT
//
// Maxim DS18B20 1-Wire thermometers on any onewire::OneWireMaster (DS2482 ...).
//
//   rtos::devices::Ds18b20Bus<Ow, 8, {.resolution = Ds18b20Resolution::bits12}> temps;
//   temps.discover();                       // ROM search for family 0x28, resolution set
//   loop:  if (temps.poll(now_ms)) { for (i < temps.count()) temps.reading(i) ... }
//
// One conversion for all (Skip ROM + Convert T), then after tCONV one scratchpad read per
// sensor (Match ROM + Read Scratchpad, CRC checked). Parasite-powered sensors get the master's
// strong pullup during the conversion (`parasite_power`); reading ends it, so tCONV counts from the
// end of the command on the line (`command_ms`).
//
// Taken over from espidf-components/ds18b20ext (Klaus, MIT; it used ESP-IDF's onewire_bus):
// no heap (an inplace_vector of sensors instead of `new` and std::vector), any master.
// Datasheet: DS18B20 (Maxim, 19-7487).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <inplace_vector>
#include <optional>

#include "rtos/devices/onewire.hpp"
#include "rtos/time.hpp"

namespace rtos::devices {

enum class Ds18b20Resolution : std::uint8_t { bits9, bits10, bits11, bits12 };

namespace ds18b20 {

inline constexpr std::uint8_t family = 0x28;

namespace cmd {
inline constexpr std::uint8_t convert = 0x44;
inline constexpr std::uint8_t write_scratchpad = 0x4E;
inline constexpr std::uint8_t read_scratchpad = 0xBE;
inline constexpr std::uint8_t copy_scratchpad = 0x48;
inline constexpr std::uint8_t recall = 0xB8;
inline constexpr std::uint8_t read_power_supply = 0xB4;
}  // namespace cmd

/// Configuration register: 0 R1 R0 1 1 1 1 1 (figure 7).
[[nodiscard]] constexpr std::uint8_t config_register(Ds18b20Resolution r) noexcept {
    return static_cast<std::uint8_t>((static_cast<unsigned>(r) << 5) | 0x1Fu);
}
/// Max conversion time (table 3): 93.75 ms × 2^(bits - 9).
[[nodiscard]] constexpr std::uint32_t conversion_ms(Ds18b20Resolution r) noexcept {
    return (94u << static_cast<unsigned>(r));  // 94, 188, 376, 752 ms (rounded up)
}
static_assert(config_register(Ds18b20Resolution::bits12) == 0x7F && config_register(Ds18b20Resolution::bits9) == 0x1F);

/// Temperature in 1/100 °C from the scratchpad's first two bytes (two's complement, LSB 1/16 °C);
/// bits below the resolution are masked (undefined at lower resolutions).
[[nodiscard]] constexpr std::int32_t centi_celsius(std::uint8_t lsb, std::uint8_t msb, std::uint8_t config) noexcept {
    constexpr std::array<std::uint8_t, 4> mask{0x07, 0x03, 0x01, 0x00};
    const auto raw = static_cast<std::int16_t>((msb << 8) | (lsb & ~mask[(config >> 5) & 0x03u]));
    return raw * 100 / 16;
}
static_assert(centi_celsius(0x50, 0x05, 0x7F) == 8'500);   // +85 °C (power-on value)
static_assert(centi_celsius(0x5E, 0xFF, 0x7F) == -1'012);  // -10.125 °C (FF5Eh)
static_assert(centi_celsius(0x91, 0x01, 0x7F) == 2'506);   // +25.0625 °C (0191h)

/// Power-on value of the temperature register: a sensor that read 85 °C without a conversion.
inline constexpr std::int32_t power_on_centi_celsius = 8'500;

}  // namespace ds18b20

/// One sensor: Match ROM addressing.
template <onewire::OneWireMaster M>
struct Ds18b20 {
    /// Convert T for one sensor (rom) or all (nullopt).
    static bool convert(const std::optional<onewire::Rom>& rom, bool parasite_power = false) noexcept {
        if (!onewire::select<M>(rom)) {
            return false;
        }
        return parasite_power ? M::write_byte_power(ds18b20::cmd::convert) : M::write_byte(ds18b20::cmd::convert);
    }

    /// Temperature in 1/100 °C; nullopt: no answer or CRC error.
    static std::optional<std::int32_t> read(const onewire::Rom& rom) noexcept {
        std::array<std::uint8_t, 9> sp{};
        if (!onewire::select<M>(rom) || !M::write_byte(ds18b20::cmd::read_scratchpad) || !onewire::read<M>(sp)) {
            return std::nullopt;
        }
        if (onewire::crc8(std::span{sp}.first<8>()) != sp[8] || sp == std::array<std::uint8_t, 9>{}) {
            return std::nullopt;
        }
        return ds18b20::centi_celsius(sp[0], sp[1], sp[4]);
    }

    /// TH, TL and the resolution into the scratchpad (all three bytes, as the datasheet demands);
    /// volatile until copy_to_eeprom().
    static bool configure(const std::optional<onewire::Rom>& rom, Ds18b20Resolution r, std::uint8_t th = 0x4B,
                          std::uint8_t tl = 0x46) noexcept {
        return onewire::select<M>(rom) && M::write_byte(ds18b20::cmd::write_scratchpad) && M::write_byte(th) &&
               M::write_byte(tl) && M::write_byte(ds18b20::config_register(r));
    }
};

struct Ds18b20Config {
    Ds18b20Resolution resolution = Ds18b20Resolution::bits12;
    bool parasite_power = false;
    std::uint32_t interval_ms = 1'000;  ///< from one conversion start to the next (at least command_ms + tCONV)
    /// From poll()'s now_ms until Convert T is out: reset and two bytes (2.5 to 4 ms), and the threads
    /// that may interrupt the caller meanwhile. More for a thread that others hold up longer.
    std::uint32_t command_ms = 10;
};

/// All DS18B20 on one master: discovery, a conversion for all, the readings.
template <onewire::OneWireMaster M, std::size_t MaxSensors, Ds18b20Config C = {}>
class Ds18b20Bus {
    static constexpr std::uint32_t conversion_ms = C.command_ms + ds18b20::conversion_ms(C.resolution);
    static_assert(C.interval_ms >= conversion_ms, "the interval must cover the command and the conversion time");
    using Sensor = Ds18b20<M>;

public:
    /// ROM search for DS18B20s (up to MaxSensors), resolution written to all. Returns the count.
    std::size_t discover() noexcept {
        sensors_.clear();
        onewire::Search<M> search{ds18b20::family};
        while (sensors_.size() < MaxSensors) {
            const auto rom = search.next();
            if (!rom) {
                break;
            }
            sensors_.push_back({.rom = *rom});
        }
        if (!sensors_.empty()) {
            (void)Sensor::configure(std::nullopt, C.resolution);
        }
        converting_ = false;
        return sensors_.size();
    }

    /// Start conversions and read them command_ms + tCONV later. True when new readings came in.
    bool poll(std::uint32_t now_ms) noexcept {
        if (sensors_.empty() || !rtos::reached(now_ms, next_ms_)) {
            return false;
        }
        if (converting_) {  // tCONV passed: read everyone, the next conversion one interval after this one
            for (Entry& s : sensors_) {
                s.centi_celsius = Sensor::read(s.rom);
                if (!s.centi_celsius) {
                    ++s.errors;
                }
            }
            converting_ = false;
            next_ms_ = started_ms_ + C.interval_ms;
            return true;
        }
        started_ms_ = now_ms;
        converting_ = Sensor::convert(std::nullopt, C.parasite_power);
        next_ms_ = now_ms + (converting_ ? conversion_ms : C.interval_ms);
        return false;
    }

    [[nodiscard]] std::size_t count() const noexcept { return sensors_.size(); }
    [[nodiscard]] const onewire::Rom& rom(std::size_t i) const noexcept { return sensors_[i].rom; }
    /// Last reading of sensor i in 1/100 °C; nullopt before the first or after a failed read.
    [[nodiscard]] std::optional<std::int32_t> reading(std::size_t i) const noexcept { return sensors_[i].centi_celsius; }
    [[nodiscard]] unsigned errors(std::size_t i) const noexcept { return sensors_[i].errors; }

private:
    struct Entry {
        onewire::Rom rom{};
        std::optional<std::int32_t> centi_celsius{};
        unsigned errors = 0;
    };
    std::inplace_vector<Entry, MaxSensors> sensors_{};
    std::uint32_t next_ms_ = 0, started_ms_ = 0;
    bool converting_ = false;
};

}  // namespace rtos::devices
