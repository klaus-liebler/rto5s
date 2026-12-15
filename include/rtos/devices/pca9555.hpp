// SPDX-License-Identifier: MIT
//
// NXP/TI PCA9555: 16-bit I/O expander over I2C, address 0x20..0x27 (A2..A0). Ports 0 and 1 are
// one 16-bit value here (port 0 = bits 0..7); register pairs (input 0x00, output 0x02, polarity
// 0x04, configuration 0x06) are written and read as two bytes, port 0 first (the chip steps
// between the two registers of a pair by itself).
//
//   using Io = rtos::devices::Pca9555<I2c1, {.address = 0x20, .inputs = 0x00FF}>;  // port 0 in, port 1 out
//   Io::init();
//   Io::write_outputs(0x0100);
//   if (auto in = Io::read_inputs()) { ... }
//
// init() writes the outputs before the direction, so a pin turns into an output at its start
// level (the predecessor set the direction first: a short pulse at the power-on level 1).
// The INT output (open drain, low on an input change, released by reading the inputs) can raise
// an EXTI interrupt; read_inputs() in its handler's thread.
//
// Ported from espidf-components/pca9555 (MIT).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

#include "rtos/devices/i2c.hpp"
#include "rtos/devices/i2c_sensor.hpp"

namespace rtos::devices {

namespace pca9555 {
inline constexpr std::uint8_t address_base = 0x20;
inline constexpr std::uint8_t reg_input = 0x00, reg_output = 0x02, reg_polarity = 0x04, reg_config = 0x06;
struct Config {
    std::uint8_t address = address_base;
    std::uint16_t inputs = 0xFFFF;    ///< configuration: 1 = input (the power-on state), 0 = output
    std::uint16_t inverted = 0x0000;  ///< polarity inversion of inputs
    std::uint16_t outputs = 0x0000;   ///< start level of the outputs
};
}  // namespace pca9555

template <I2cBus Bus, pca9555::Config C = {}>
class Pca9555 {
    static_assert(C.address >= 0x20 && C.address <= 0x27, "PCA9555: address 0x20..0x27");
    using Dev = I2cDevice<Bus, C.address>;

    static bool write_pair(std::uint8_t reg, std::uint16_t v) noexcept {
        return Dev::command(reg, v & 0xFF, v >> 8);
    }

public:
    using bus = Bus;
    static constexpr std::uint8_t address = C.address;

    [[nodiscard]] static bool probe() noexcept { return Dev::present(); }

    static bool init() noexcept {
        outputs_ = C.outputs;
        return write_pair(pca9555::reg_output, C.outputs) && write_pair(pca9555::reg_polarity, C.inverted) &&
               write_pair(pca9555::reg_config, C.inputs);
    }
    [[nodiscard]] static std::optional<std::uint16_t> read_inputs() noexcept {
        std::array<std::byte, 2> rx{};
        const std::array<std::byte, 1> tx{std::byte{pca9555::reg_input}};
        if (!Dev::write_read(tx, rx)) {
            return std::nullopt;
        }
        return static_cast<std::uint16_t>(std::to_integer<unsigned>(rx[0]) | std::to_integer<unsigned>(rx[1]) << 8);
    }
    static bool write_outputs(std::uint16_t v) noexcept {
        if (!write_pair(pca9555::reg_output, v)) {
            return false;
        }
        outputs_ = v;
        return true;
    }
    /// Set and clear output bits (read-modify-write of the cached output value).
    static bool modify_outputs(std::uint16_t set, std::uint16_t clear) noexcept {
        return write_outputs(static_cast<std::uint16_t>((outputs_ & ~clear) | set));
    }
    [[nodiscard]] static std::uint16_t outputs() noexcept { return outputs_; }
    static bool set_directions(std::uint16_t inputs) noexcept { return write_pair(pca9555::reg_config, inputs); }

private:
    static inline std::uint16_t outputs_ = C.outputs;
};

}  // namespace rtos::devices
