// SPDX-License-Identifier: MIT
//
// NXP PCA9685: 16-channel 12-bit PWM (LED, servo) controller over I2C, address 0x40..0x7F
// (A5..A0; 0x70 is the All Call address after reset). The PWM frequency is a template argument:
// the prescaler is computed and range-checked at compile time.
//
//   using Pwm = rtos::devices::Pca9685<I2c1, {.address = 0x40, .frequency_hz = 200}>;
//   Pwm::init();
//   Pwm::set(3, 0x8000);   // channel 3 to 50 % (0..65535; 0 = full off, 65535 = full on)
//   Pwm::flush();          // writes the channels that changed, in one transfer (auto increment)
//
// - PRE_SCALE = round(25 MHz / (4096 * f)) - 1, 3..255 (datasheet 7.3.5: 24 Hz .. 1526 Hz with
//   the internal oscillator); it can only be written in SLEEP.
// - MODE1: auto increment, no subaddresses, no All Call; MODE2: OUTDRV (totem pole / open drain),
//   INVRT, OUTNE. Outputs change on STOP.
// - flush() spreads the ON times of the channels over the period (each channel starts where the
//   one before ends) so they do not all switch at count 0: less current peak and EMI. Only the
//   range from the first to the last changed channel is written; nothing changed: no transfer
//   (flush() at a fixed rate costs nothing while the values stand still).
//
// Ported from espidf-components/pca9685 (MIT): register map, mode bits, the staggered update
// (Loop()) and the duty mapping (0 full off, 0xFFFF full on, else the top 12 bits).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>

#include "rtos/devices/i2c.hpp"
#include "rtos/devices/i2c_sensor.hpp"

namespace rtos::devices {

namespace pca9685 {
inline constexpr std::uint8_t reg_mode1 = 0x00, reg_mode2 = 0x01, reg_led0_on_l = 0x06, reg_all_led_on_l = 0xFA,
                              reg_prescale = 0xFE;
inline constexpr std::uint8_t mode1_sleep = 1u << 4, mode1_ai = 1u << 5;
inline constexpr std::uint8_t mode2_outdrv = 1u << 2, mode2_invrt = 1u << 4;
inline constexpr std::uint16_t full = 0x1000;  ///< bit 12 of ON or OFF: full on / full off
inline constexpr std::uint32_t oscillator_hz = 25'000'000;
inline constexpr std::uint8_t general_call = 0x00, swrst = 0x06;

enum class OutputNotEnabled : std::uint8_t { low = 0, outdrv_high = 1, high_z = 2 };
struct Config {
    std::uint8_t address = 0x40;
    std::uint32_t frequency_hz = 200;
    bool totem_pole = true;  ///< false: open drain
    bool inverted = false;
    OutputNotEnabled output_not_enabled = OutputNotEnabled::low;
};

[[nodiscard]] constexpr std::uint32_t prescale(std::uint32_t frequency_hz) noexcept {
    return (oscillator_hz + 2'048 * frequency_hz) / (4'096 * frequency_hz) - 1;  // round(25 MHz / (4096 f)) - 1
}
[[nodiscard]] constexpr std::uint8_t mode2(const Config& c) noexcept {
    return static_cast<std::uint8_t>((c.inverted ? mode2_invrt : 0) | (c.totem_pole ? mode2_outdrv : 0) |
                                     static_cast<unsigned>(c.output_not_enabled));
}

/// ON and OFF counts of all 16 channels for the duties (0..0xFFFF), ON times staggered.
[[nodiscard]] constexpr std::array<std::uint16_t, 32> counts(const std::array<std::uint16_t, 16>& duty) noexcept {
    std::array<std::uint16_t, 32> c{};
    std::uint16_t next_on = 0;
    for (std::size_t i = 0; i < 16; ++i) {
        if (duty[i] == 0) {
            c[2 * i] = 0;
            c[2 * i + 1] = full;
        } else if (duty[i] == 0xFFFF) {
            c[2 * i] = full;
            c[2 * i + 1] = 0;
        } else {
            c[2 * i] = next_on;
            next_on = static_cast<std::uint16_t>((next_on + (duty[i] >> 4)) % 4'096);
            c[2 * i + 1] = next_on;
        }
    }
    return c;
}
}  // namespace pca9685

template <I2cBus Bus, pca9685::Config C = {}>
class Pca9685 {
    static constexpr std::uint32_t pre = pca9685::prescale(C.frequency_hz);
    static_assert(C.frequency_hz > 0 && pre >= 3 && pre <= 255, "PCA9685: frequency out of 24..1526 Hz (PRE_SCALE 3..255)");
    static_assert(C.address >= 0x40 && C.address <= 0x7F && C.address != 0x70, "PCA9685: address 0x40..0x7F, not All Call");
    using Dev = I2cDevice<Bus, C.address>;
    using Regs = I2cRegisters<Bus, C.address>;

public:
    using bus = Bus;
    static constexpr std::uint8_t address = C.address;
    static constexpr std::uint8_t prescale = static_cast<std::uint8_t>(pre);

    [[nodiscard]] static bool probe() noexcept { return Dev::present(); }

    /// Frequency, modes, all channels off.
    static bool init() noexcept {
        duty_.fill(0);
        if (!(Regs::write8(pca9685::reg_mode1, pca9685::mode1_sleep) && Regs::write8(pca9685::reg_prescale, prescale) &&
              Regs::write8(pca9685::reg_mode1, pca9685::mode1_ai) && Regs::write8(pca9685::reg_mode2, pca9685::mode2(C)))) {
            return false;
        }
        written_ = pca9685::counts(duty_);
        return Dev::command(pca9685::reg_all_led_on_l, 0, 0, 0, pca9685::full >> 8);  // all: full off
    }

    /// The duty of `channel` (0..15) for the next flush(): 0 off, 0xFFFF full on.
    static void set(std::size_t channel, std::uint16_t duty) noexcept {
        contract_assert(channel < 16);
        duty_[channel] = duty;
    }
    [[nodiscard]] static std::uint16_t duty(std::size_t channel) noexcept { return duty_[channel]; }

    /// Write what changed since the last flush(). False if the transfer failed (it is repeated
    /// at the next flush()).
    static bool flush() noexcept {
        const auto c = pca9685::counts(duty_);
        std::size_t first = 16, last = 0;
        for (std::size_t i = 0; i < 16; ++i) {
            if (c[2 * i] != written_[2 * i] || c[2 * i + 1] != written_[2 * i + 1]) {
                first = first == 16 ? i : first;
                last = i;
            }
        }
        if (first == 16) [[likely]] {
            return true;
        }
        std::array<std::byte, 1 + 16 * 4> tx{};
        tx[0] = std::byte{static_cast<std::uint8_t>(pca9685::reg_led0_on_l + 4 * first)};
        std::size_t n = 1;
        for (std::size_t i = 2 * first; i <= 2 * last + 1; ++i) {
            tx[n++] = std::byte{static_cast<std::uint8_t>(c[i])};
            tx[n++] = std::byte{static_cast<std::uint8_t>(c[i] >> 8)};
        }
        if (!Dev::write(std::span<const std::byte>(tx.data(), n))) {
            return false;
        }
        written_ = c;
        return true;
    }

    /// Software reset of every PCA9685 on the bus (general call 0x00, SWRST 0x06).
    static bool reset_all() noexcept {
        const std::array<std::byte, 1> tx{std::byte{pca9685::swrst}};
        return I2cDevice<Bus, pca9685::general_call>::write(tx);
    }

private:
    static inline std::array<std::uint16_t, 16> duty_{};
    static inline std::array<std::uint16_t, 32> written_{};
};

}  // namespace rtos::devices
