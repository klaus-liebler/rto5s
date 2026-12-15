// SPDX-License-Identifier: MIT
//
// Addressable RGB(W) LEDs with a one-wire NRZ protocol - WS2812(B), WS2815, SK6812, SK6812 RGBW -
// independent of the chip that drives them. The port only supplies a line (concept LedLine) that
// sends a chipset's wire bytes as pulses: the ESP32-S3 with its RMT (rtos/port/esp32s3/led_rmt.hpp),
// an STM32 with a timer channel and DMA (the compare slots of pwm_slots()/encode_pwm() below).
//
//   using Line = rtos::port::esp32s3::RmtLedLine<{.channel = 0, .pin = {48}, ...}, rtos::led::ws2812>;
//   rtos::led::Strip<Line, 1> led;                    // strip.hpp: pixels, patterns, auto-off
//   led.init();
//   led.set(0, rtos::led::Rgb{255, 80, 0});
//   led.refresh(now_ms);                             // periodically: patterns, auto-off, sends when dirty
//
// Wire format (all four chipsets): per LED the colour bytes in the chipset's order (GRB, SK6812
// RGBW: GRBW), most significant bit first; a 0 bit is a short high pulse, a 1 bit a long one, each
// followed by low for the rest of the bit period; a low of at least reset_us latches the colours.
//
// Timing: the datasheets disagree between vendors and revisions (WS2815B: T1H 580..840 ns,
// T0L >= 900 ns in one, other windows in another revision; WS2812B v5: T0H 220..380 ns, reset
// >= 280 us; SK6812: shorter reset). The values below sit inside every window seen: T0H 300 ns,
// T1H 700 ns, bit period 1300 ns (T0L 1000 ns, T1L 600 ns), reset 300 us. Only the high times are
// critical; a line checks at compile time that its tick resolution meets them within tolerance_ns.
// Datasheets: Worldsemi WS2812B (v5), WS2815B (V1, LEDYi copy; Akizuki copy), Opscco SK6812.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

namespace rtos::led {

/// A colour; w is the white channel of RGBW chipsets (ignored by RGB ones).
struct Rgb {
    std::uint8_t r = 0, g = 0, b = 0, w = 0;
    friend constexpr bool operator==(const Rgb&, const Rgb&) = default;
};

inline constexpr Rgb black{};

/// 0xRRGGBB
[[nodiscard]] constexpr Rgb from_hex(std::uint32_t rgb) noexcept {
    return {static_cast<std::uint8_t>(rgb >> 16), static_cast<std::uint8_t>(rgb >> 8), static_cast<std::uint8_t>(rgb), 0};
}

/// Hue 0..359 degrees, saturation and value 0..255 (integer HSV, six sectors).
[[nodiscard]] constexpr Rgb from_hsv(std::uint16_t hue, std::uint8_t sat, std::uint8_t val) noexcept {
    hue %= 360;
    const unsigned sector = hue / 60, rest = hue % 60;
    const unsigned p = val * (255u - sat) / 255u;
    const unsigned q = val * (255u - sat * rest / 60u) / 255u;
    const unsigned t = val * (255u - sat * (60u - rest) / 60u) / 255u;
    const auto c = [](unsigned x) { return static_cast<std::uint8_t>(x); };
    switch (sector) {
        case 0: return {c(val), c(t), c(p)};
        case 1: return {c(q), c(val), c(p)};
        case 2: return {c(p), c(val), c(t)};
        case 3: return {c(p), c(q), c(val)};
        case 4: return {c(t), c(p), c(val)};
        default: return {c(val), c(p), c(q)};
    }
}

/// Every channel scaled by brightness/255 (rounded down; 255 keeps the colour).
[[nodiscard]] constexpr Rgb scaled(Rgb c, std::uint8_t brightness) noexcept {
    const auto s = [brightness](std::uint8_t x) { return static_cast<std::uint8_t>(x * (brightness + 1u) >> 8); };
    return {s(c.r), s(c.g), s(c.b), s(c.w)};
}

/// Which colour goes in which wire byte.
enum class Channel : std::uint8_t { r, g, b, w };

/// A chipset: byte order and bit timing (structural: a template argument of the lines).
struct Chipset {
    std::array<Channel, 4> order{};
    std::uint8_t bytes_per_led = 3;   ///< 3: RGB, 4: RGBW
    std::uint16_t t0h_ns = 300;       ///< high time of a 0 bit
    std::uint16_t t1h_ns = 700;       ///< high time of a 1 bit
    std::uint16_t bit_ns = 1300;      ///< the whole bit (high + low)
    std::uint16_t reset_us = 300;     ///< low time that latches
    std::uint16_t tolerance_ns = 100; ///< how far a line may round the high times
};

inline constexpr Chipset ws2812{.order = {Channel::g, Channel::r, Channel::b, Channel::w}, .bytes_per_led = 3};
inline constexpr Chipset ws2815 = ws2812;  ///< 12 V, a backup data line; the same protocol
inline constexpr Chipset sk6812 = ws2812;
inline constexpr Chipset sk6812_rgbw{.order = {Channel::g, Channel::r, Channel::b, Channel::w}, .bytes_per_led = 4};

[[nodiscard]] constexpr bool valid(const Chipset& c) noexcept {
    return (c.bytes_per_led == 3 || c.bytes_per_led == 4) && c.t0h_ns > 0 && c.t0h_ns < c.t1h_ns && c.t1h_ns < c.bit_ns &&
           c.reset_us >= 50;
}
static_assert(valid(ws2812) && valid(sk6812_rgbw));

[[nodiscard]] constexpr std::uint8_t channel(Rgb c, Channel ch) noexcept {
    switch (ch) {
        case Channel::r: return c.r;
        case Channel::g: return c.g;
        case Channel::b: return c.b;
        default: return c.w;
    }
}

/// The wire bytes of `colors` (bytes_per_led each) into `out`; returns how many were written
/// (0: `out` too small).
[[nodiscard]] constexpr std::size_t wire_bytes(const Chipset& chip, std::span<const Rgb> colors,
                                               std::span<std::uint8_t> out) noexcept {
    const std::size_t n = colors.size() * chip.bytes_per_led;
    if (out.size() < n) {
        return 0;
    }
    std::size_t i = 0;
    for (const Rgb& c : colors) {
        for (std::size_t k = 0; k < chip.bytes_per_led; ++k) {
            out[i++] = channel(c, chip.order[k]);
        }
    }
    return n;
}

/// A line sends wire bytes as one frame followed by the reset low. send() starts it (false: still
/// busy, or more bytes than the line can hold: max_bytes); busy() until the reset has passed.
template <class L>
concept LedLine = requires(std::span<const std::uint8_t> bytes) {
    { L::init() };
    { L::send(bytes) } -> std::same_as<bool>;
    { L::busy() } -> std::same_as<bool>;
    { L::max_bytes } -> std::convertible_to<std::size_t>;
};

// ---- timer + DMA lines (STM32): one compare value per bit ------------------------------------

/// Compare values of a PWM channel whose timer counts at timer_hz: the period (ARR + 1) of one bit
/// and the compare values of a 0 and a 1.
struct PwmTiming {
    std::uint32_t period_ticks = 0;
    std::uint16_t zero = 0, one = 0;
    std::uint32_t reset_slots = 0;  ///< bit periods of compare value 0 that make the reset low
};

[[nodiscard]] constexpr PwmTiming pwm_timing(const Chipset& chip, std::uint32_t timer_hz) noexcept {
    const auto ticks = [timer_hz](std::uint32_t ns) {
        return static_cast<std::uint32_t>((std::uint64_t{ns} * timer_hz + 500'000'000u) / 1'000'000'000u);
    };
    const std::uint32_t period = ticks(chip.bit_ns);
    return {period, static_cast<std::uint16_t>(ticks(chip.t0h_ns)), static_cast<std::uint16_t>(ticks(chip.t1h_ns)),
            (std::uint32_t{chip.reset_us} * 1000u + chip.bit_ns - 1) / chip.bit_ns};
}

/// Whether the timer resolves the chipset's high times within its tolerance.
[[nodiscard]] constexpr bool pwm_timing_ok(const Chipset& chip, std::uint32_t timer_hz) noexcept {
    const PwmTiming t = pwm_timing(chip, timer_hz);
    const auto ns = [timer_hz](std::uint32_t ticks) { return static_cast<std::int64_t>(std::uint64_t{ticks} * 1'000'000'000u / timer_hz); };
    const auto near = [&](std::uint32_t ticks, std::int64_t want) {
        const std::int64_t d = ns(ticks) - want;
        return d <= chip.tolerance_ns && -d <= chip.tolerance_ns;
    };
    return t.period_ticks > t.one && near(t.zero, chip.t0h_ns) && near(t.one, chip.t1h_ns);
}

/// Compare slots for `leds` LEDs: one per bit plus one 0 slot that ends the frame (the timer then
/// stops or the DMA leaves the compare at 0 for the reset).
[[nodiscard]] constexpr std::size_t pwm_slots(const Chipset& chip, std::size_t leds) noexcept {
    return leds * chip.bytes_per_led * 8 + 1;
}

/// The compare values of `bytes` into `slots` (at least bytes.size() * 8 + 1); returns how many.
constexpr std::size_t encode_pwm(std::span<const std::uint8_t> bytes, std::span<std::uint16_t> slots,
                                 const PwmTiming& t) noexcept {
    if (slots.size() < bytes.size() * 8 + 1) {
        return 0;
    }
    std::size_t i = 0;
    for (const std::uint8_t byte : bytes) {
        for (int bit = 7; bit >= 0; --bit) {
            slots[i++] = (byte >> bit) & 1u ? t.one : t.zero;
        }
    }
    slots[i++] = 0;
    return i;
}

}  // namespace rtos::led
