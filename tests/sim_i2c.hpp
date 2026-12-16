// SPDX-License-Identifier: MIT
//
// A simulated I2C bus for the device tests: one model per address, every transfer logged.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <span>
#include <vector>

#include "rtos/devices/i2c.hpp"

namespace sim {

using Bytes = std::vector<std::uint8_t>;

// ---- the bus: one model per address, every transfer logged --------------------------------------

struct Model {
    std::function<bool(const Bytes&)> write;   ///< false: NACK
    std::function<bool(Bytes&)> read;          ///< fills rx (sized); false: NACK
};

struct Transfer {
    std::uint8_t address;
    Bytes tx;
    std::size_t rx;
};

struct SimI2c {
    enum class Result { Ok, Nack };
    static inline std::map<std::uint8_t, Model> models;
    static inline std::vector<Transfer> log;

    static Result write_read(std::uint8_t address, std::span<const std::byte> tx, std::span<std::byte> rx) {
        Bytes t;
        for (auto b : tx) t.push_back(std::to_integer<std::uint8_t>(b));
        log.push_back({address, t, rx.size()});
        const auto it = models.find(address);
        if (it == models.end()) return Result::Nack;
        if (!t.empty() && it->second.write && !it->second.write(t)) return Result::Nack;
        if (!rx.empty()) {
            Bytes r(rx.size());
            if (!it->second.read || !it->second.read(r)) return Result::Nack;
            for (std::size_t i = 0; i < rx.size(); ++i) rx[i] = std::byte{r[i]};
        }
        return Result::Ok;
    }
    static void reset() {
        models.clear();
        log.clear();
    }
};
static_assert(rtos::devices::I2cBus<SimI2c>);

/// A register file with a pointer (the first byte of a write), auto increment.
struct RegisterFile {
    std::array<std::uint8_t, 256> r{};
    std::uint8_t pointer = 0;
    std::vector<Bytes> writes;  ///< every write with data, pointer first
    Model model() {
        return {[this](const Bytes& t) {
                    pointer = t[0];
                    if (t.size() > 1) {
                        writes.push_back(t);
                        for (std::size_t i = 1; i < t.size(); ++i) r[static_cast<std::uint8_t>(pointer + i - 1)] = t[i];
                    }
                    return true;
                },
                [this](Bytes& rx) {
                    for (std::size_t i = 0; i < rx.size(); ++i) rx[i] = r[static_cast<std::uint8_t>(pointer + i)];
                    return true;
                }};
    }
};

}  // namespace sim
