// SPDX-License-Identifier: MIT
//
// TI ADS1115: 16-bit delta-sigma ADC with a 4-input multiplexer over I2C, address 0x48 (ADDR to
// GND), 0x49 (VDD), 0x4A (SDA), 0x4B (SCL). Single-shot conversions; gain and data rate are
// template arguments and become the CONFIG register at compile time.
//
//   using Adc = rtos::devices::Ads1115<I2c1, {.fsr = ads1115::Fsr::v4_096, .rate = ads1115::Rate::sps128}>;
//   Adc::start(ads1115::Mux::ain0_gnd);                        // then Adc::conversion_ms later:
//   if (auto uv = Adc::read_microvolts()) { ... }
//
// As a PolledSensor (i2c_sensor.hpp) it converts the inputs in `channels` (bit n: AINn against
// GND) one after the other; a Reading holds all of them:
//
//   rtos::devices::SensorRunner<Adc> adc;                      // adc.reading()->microvolts[2]
//
// CONFIG (0x01, big-endian): OS [15] start, MUX [14:12], PGA [11:9], MODE [8] = 1 single shot,
// DR [7:5], COMP_QUE [1:0] = 11 comparator off. CONVERSION (0x00): two's complement,
// LSB = FSR / 2^15. Conversion time: one period of the data rate (+ margin).
//
// Ported from espidf-components/ads1115 (MIT): register layout, waiting times per data rate.
#pragma once

#include <array>
#include <cstdint>
#include <optional>

#include "rtos/devices/i2c.hpp"
#include "rtos/devices/i2c_sensor.hpp"

namespace rtos::devices {

namespace ads1115 {
inline constexpr std::uint8_t address_gnd = 0x48, address_vdd = 0x49, address_sda = 0x4A, address_scl = 0x4B;
inline constexpr std::uint8_t reg_conversion = 0x00, reg_config = 0x01;
enum class Mux : std::uint8_t { ain0_ain1, ain0_ain3, ain1_ain3, ain2_ain3, ain0_gnd, ain1_gnd, ain2_gnd, ain3_gnd };
/// Full-scale range (PGA).
enum class Fsr : std::uint8_t { v6_144, v4_096, v2_048, v1_024, v0_512, v0_256 };
enum class Rate : std::uint8_t { sps8, sps16, sps32, sps64, sps128, sps250, sps475, sps860 };

inline constexpr std::array<std::uint32_t, 6> fsr_microvolts{6'144'000, 4'096'000, 2'048'000, 1'024'000, 512'000, 256'000};
inline constexpr std::array<std::uint8_t, 8> conversion_wait_ms{125, 63, 32, 16, 8, 4, 3, 2};

struct Config {
    Fsr fsr = Fsr::v4_096;
    Rate rate = Rate::sps128;
    std::uint8_t address = address_gnd;
    std::uint8_t channels = 0x0F;  ///< PolledSensor: bit n = AINn against GND
    std::uint32_t interval_ms = 100;
};

[[nodiscard]] constexpr std::uint16_t config_word(const Config& c, Mux mux) noexcept {
    return static_cast<std::uint16_t>(1u << 15 | static_cast<unsigned>(mux) << 12 | static_cast<unsigned>(c.fsr) << 9 |
                                      1u << 8 | static_cast<unsigned>(c.rate) << 5 | 0b11u);
}
[[nodiscard]] constexpr std::int32_t microvolts(std::int16_t raw, Fsr fsr) noexcept {
    return static_cast<std::int32_t>(std::int64_t{raw} * fsr_microvolts[static_cast<unsigned>(fsr)] / 32'768);
}

struct Reading {
    std::array<std::int32_t, 4> microvolts{};  ///< AIN0..3 against GND (only the configured channels)
};
}  // namespace ads1115

template <I2cBus Bus, ads1115::Config C = {}>
class Ads1115 {
    using Regs = I2cRegisters<Bus, C.address>;
    static_assert(C.channels != 0 && C.channels <= 0x0F, "ADS1115: channels is a mask of AIN0..3");

public:
    using Reading = ads1115::Reading;
    using bus = Bus;
    static constexpr std::uint8_t address = C.address;
    static constexpr std::uint32_t conversion_ms = ads1115::conversion_wait_ms[static_cast<unsigned>(C.rate)];

    /// Start one conversion of `mux`.
    static bool start(ads1115::Mux mux) noexcept { return Regs::write16(ads1115::reg_config, ads1115::config_word(C, mux)); }
    /// The last conversion, raw.
    [[nodiscard]] static std::optional<std::int16_t> read_raw() noexcept {
        const auto v = Regs::read16(ads1115::reg_conversion);
        return v ? std::optional<std::int16_t>(static_cast<std::int16_t>(*v)) : std::nullopt;
    }
    [[nodiscard]] static std::optional<std::int32_t> read_microvolts() noexcept {
        const auto raw = read_raw();
        return raw ? std::optional<std::int32_t>(ads1115::microvolts(*raw, C.fsr)) : std::nullopt;
    }

    // ---- PolledSensor ----
    [[nodiscard]] static bool probe() noexcept { return Regs::read16(ads1115::reg_config).has_value(); }
    static SensorStep init() noexcept {
        channel_ = next_channel(0);
        return SensorStep::done();
    }
    static SensorStep trigger() noexcept {
        return SensorStep::done_if(start(static_cast<ads1115::Mux>(static_cast<unsigned>(ads1115::Mux::ain0_gnd) + channel_)),
                                   conversion_ms);
    }
    static SensorStep readout(Reading& r) noexcept {
        const auto uv = read_microvolts();
        if (!uv) {
            return SensorStep::failed();
        }
        pending_.microvolts[channel_] = *uv;
        const unsigned next = next_channel(channel_ + 1);
        const bool wrapped = next <= channel_;
        channel_ = next;
        if (!wrapped) {  // more channels in this round
            trigger();   // failures show at the next read
            return SensorStep::again(conversion_ms);
        }
        r = pending_;
        return SensorStep::done(C.interval_ms);
    }

private:
    static constexpr unsigned next_channel(unsigned from) noexcept {
        for (unsigned i = 0; i < 4; ++i) {
            const unsigned c = (from + i) % 4;
            if ((C.channels >> c & 1u) != 0) {
                return c;
            }
        }
        return 0;
    }
    static inline unsigned channel_ = 0;
    static inline Reading pending_{};
};

}  // namespace rtos::devices
