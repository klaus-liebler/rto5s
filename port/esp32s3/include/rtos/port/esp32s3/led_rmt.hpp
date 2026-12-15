// SPDX-License-Identifier: MIT
//
// ESP32-S3: an LED line (rtos/led/led.hpp, concept LedLine) on an RMT transmit channel - one RMT
// symbol per bit (high t0h/t1h, low for the rest of the bit), a last symbol that holds the line low
// for the chipset's reset time.
//
//   using Line = rmt::LedLine<{.channel = 0, .pin = {48}, .source_hz = clocks.apb_hz(),
//                              .resolution_hz = 20'000'000, .mem_blocks = 2}, rtos::led::ws2812>;
//   rmt::enable();
//   rtos::led::Strip<Line, 3> strip;   strip.init(); ...
//
// Capacity: the channel's RAM (TxConfig::mem_blocks) holds 48 * blocks - 1 symbols; one LED takes
// 24 (RGB) or 32 (RGBW) plus one for the reset: 1 RGB LED per block, 7 with four blocks. Longer
// strips need refilling the RAM while it is sent (wrap mode, not used by rmt::Tx yet).
//
// The resolution must resolve the high times within the chipset's tolerance and the reset in one
// symbol (2 * 32767 ticks): checked at compile time. 20 MHz (APB / 4): 50 ns per tick.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "rtos/led/led.hpp"
#include "rtos/port/esp32s3/rmt.hpp"

namespace rtos::port::esp32s3::rmt {

/// The RMT ticks of a chipset's bit parts at `resolution_hz`.
struct LedTicks {
    std::uint32_t t0h = 0, t0l = 0, t1h = 0, t1l = 0, reset = 0;
};

[[nodiscard]] constexpr LedTicks led_ticks(const rtos::led::Chipset& chip, std::uint32_t resolution_hz) noexcept {
    const auto ticks = [resolution_hz](std::uint64_t ns) {
        return static_cast<std::uint32_t>((ns * resolution_hz + 500'000'000u) / 1'000'000'000u);
    };
    const std::uint32_t bit = ticks(chip.bit_ns), t0h = ticks(chip.t0h_ns), t1h = ticks(chip.t1h_ns);
    return {t0h, bit - t0h, t1h, bit - t1h, ticks(std::uint64_t{chip.reset_us} * 1000u)};
}

/// Whether `resolution_hz` meets the chipset: high times within tolerance, every part at least one
/// tick, the reset in one symbol.
[[nodiscard]] constexpr bool led_ticks_ok(const rtos::led::Chipset& chip, std::uint32_t resolution_hz) noexcept {
    const LedTicks t = led_ticks(chip, resolution_hz);
    const auto near = [&](std::uint32_t ticks, std::int64_t want) {
        const std::int64_t d = static_cast<std::int64_t>(std::uint64_t{ticks} * 1'000'000'000u / resolution_hz) - want;
        return d <= chip.tolerance_ns && -d <= chip.tolerance_ns;
    };
    return t.t0h >= 1 && t.t0l >= 1 && t.t1h >= 1 && t.t1l >= 1 && t.reset <= 2u * max_duration && near(t.t0h, chip.t0h_ns) &&
           near(t.t1h, chip.t1h_ns);
}

/// The symbols of `bytes` (8 per byte, MSB first) and the reset symbol into `out`; returns how many
/// (0: `out` too small).
[[nodiscard]] constexpr std::size_t led_symbols(std::span<const std::uint8_t> bytes, const LedTicks& t,
                                                std::span<Symbol> out) noexcept {
    const std::size_t n = bytes.size() * 8 + 1;
    if (out.size() < n) {
        return 0;
    }
    const Symbol zero = symbol(true, t.t0h, false, t.t0l), one = symbol(true, t.t1h, false, t.t1l);
    std::size_t i = 0;
    for (const std::uint8_t byte : bytes) {
        for (int bit = 7; bit >= 0; --bit) {
            out[i++] = (byte >> bit) & 1u ? one : zero;
        }
    }
    // the reset: low in both halves (a duration of 0 would end the transmission early)
    const std::uint32_t half = (t.reset + 1) / 2;
    out[i++] = symbol(false, half, false, half);
    return n;
}

template <TxConfig Config, rtos::led::Chipset Chip>
class LedLine {
    static_assert(rtos::led::valid(Chip));
    static_assert(!Config.idle_high, "LED line: the line idles low (a high idle would be a bit)");
    static_assert(led_ticks_ok(Chip, Config.resolution_hz),
                  "RMT resolution does not meet the chipset's high times (or the reset does not fit a symbol)");
    using Channel = Tx<Config>;
    static constexpr LedTicks ticks = led_ticks(Chip, Config.resolution_hz);

public:
    static constexpr rtos::led::Chipset chipset = Chip;
    static constexpr std::size_t max_bytes = (Channel::max_symbols - 1) / 8;

    /// The channel and its pad (rmt::enable() first, once for the RMT).
    static void init() noexcept { Channel::init(); }

    static bool send(std::span<const std::uint8_t> bytes) noexcept {
        if (bytes.empty() || bytes.size() > max_bytes || busy()) {
            return false;
        }
        std::array<Symbol, Channel::max_symbols> symbols{};
        const std::size_t n = led_symbols(bytes, ticks, symbols);
        Channel::send(std::span<const Symbol>(symbols.data(), n));
        sent_ = true;
        return true;
    }
    /// The frame or its reset low is still going out.
    [[nodiscard]] static bool busy() noexcept { return sent_ && !Channel::done(); }

private:
    static inline bool sent_ = false;
};

}  // namespace rtos::port::esp32s3::rmt
