// SPDX-License-Identifier: MIT
//
// A strip of N addressable LEDs on a line (led.hpp, concept LedLine): a colour per pixel, or a
// pattern (blink, flashes) that refresh() animates, each with an optional auto-off after which the
// pixel returns to its standby colour. The rto5s successor of espidf-components/led (SingleLed,
// RgbStrip, AnimationPattern, AutoOffDeadline) without heap and without virtual calls: a pattern is
// a value, not an object behind a pointer.
//
//   rtos::led::Strip<Line, 8> strip;
//   strip.init();
//   strip.set(0, rtos::led::from_hex(0xFF8000));
//   strip.animate(1, rtos::led::Pattern::blink(rtos::led::from_hex(0x0000FF), 200, rtos::led::black, 800), 10'000);
//   for (;;) { strip.refresh(now_ms()); ... }     // sends only when a pixel changed
//
// One thread owns the strip (no locks): call set/animate/refresh from the same thread.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "rtos/led/led.hpp"

namespace rtos::led {

/// What a pixel shows over time. now and the times are milliseconds.
struct Pattern {
    enum class Kind : std::uint8_t { constant, blink, flashes };
    Kind kind = Kind::constant;
    Rgb on{}, off{};
    std::uint32_t on_ms = 0, off_ms = 0;  ///< blink: the two phases; flashes: on_ms per flash, off_ms the pause
    std::uint8_t count = 0;               ///< flashes per cycle

    [[nodiscard]] static constexpr Pattern solid(Rgb c) noexcept { return {.kind = Kind::constant, .on = c}; }
    [[nodiscard]] static constexpr Pattern blink(Rgb on, std::uint32_t on_ms, Rgb off, std::uint32_t off_ms) noexcept {
        return {.kind = Kind::blink, .on = on, .off = off, .on_ms = on_ms, .off_ms = off_ms};
    }
    /// `count` flashes of flash_ms on and flash_ms off, then pause_ms of `off`.
    [[nodiscard]] static constexpr Pattern flashes(Rgb on, std::uint8_t count, std::uint32_t pause_ms = 1000,
                                                   std::uint32_t flash_ms = 150, Rgb off = black) noexcept {
        return {.kind = Kind::flashes, .on = on, .off = off, .on_ms = flash_ms, .off_ms = pause_ms, .count = count};
    }

    /// The colour `elapsed` ms after the pattern started.
    [[nodiscard]] constexpr Rgb at(std::uint32_t elapsed) const noexcept {
        switch (kind) {
            case Kind::blink: {
                const std::uint32_t cycle = on_ms + off_ms;
                return cycle == 0 || elapsed % cycle < on_ms ? on : off;
            }
            case Kind::flashes: {
                const std::uint32_t burst = 2u * count * on_ms, cycle = burst + off_ms;
                if (count == 0 || on_ms == 0 || cycle == 0) {
                    return off;
                }
                const std::uint32_t t = elapsed % cycle;
                return t < burst && (t / on_ms) % 2 == 0 ? on : off;
            }
            default: return on;
        }
    }
    friend constexpr bool operator==(const Pattern&, const Pattern&) = default;
};

template <LedLine Line, std::size_t N>
class Strip {
    static_assert(N >= 1);
    static constexpr Chipset chip = Line::chipset;
    static constexpr std::size_t bytes = N * chip.bytes_per_led;
    static_assert(bytes <= Line::max_bytes, "the line cannot send that many LEDs in one frame");

public:
    static constexpr std::size_t size() noexcept { return N; }

    /// The line's pins and clock; every pixel off (sent at the first refresh()).
    void init(Rgb standby = black) noexcept {
        Line::init();
        for (auto& p : pixels_) {
            p = Pixel{.pattern = Pattern::solid(standby), .standby = standby};
        }
        dirty_ = true;
    }

    /// Brightness 0..255 applied to every colour when it is sent.
    void set_brightness(std::uint8_t b) noexcept {
        dirty_ = dirty_ || b != brightness_;
        brightness_ = b;
    }
    [[nodiscard]] std::uint8_t brightness() const noexcept { return brightness_; }

    /// A fixed colour (ends a pattern). False: no such pixel.
    bool set(std::size_t i, Rgb c) noexcept { return animate(i, Pattern::solid(c), 0); }

    /// A pattern, for auto_off_ms (0: for ever), then the pixel's standby colour. The same pattern
    /// again leaves a running one (and its auto-off deadline) as it is: a caller that repeats its
    /// command (a periodic health check) does not keep the pixel on for ever.
    bool animate(std::size_t i, const Pattern& p, std::uint32_t auto_off_ms) noexcept {
        if (i >= N) {
            return false;
        }
        Pixel& px = pixels_[i];
        if (px.pattern == p && px.started) {
            return true;
        }
        px.pattern = p;
        px.auto_off_ms = auto_off_ms;
        px.started = false;  // the start time is taken at the next refresh()
        dirty_ = true;
        return true;
    }

    /// The colour a pixel shows now (its last computed colour).
    [[nodiscard]] Rgb color(std::size_t i) const noexcept { return i < N ? shown_[i] : black; }
    [[nodiscard]] const Pattern& pattern(std::size_t i) const noexcept { return pixels_[i < N ? i : 0].pattern; }

    /// Animates and sends when a colour changed (or `force`). Returns true when a frame went out.
    /// A busy line (the previous frame, its reset low) leaves the change for the next call.
    bool refresh(std::uint32_t now, bool force = false) noexcept {
        for (std::size_t i = 0; i < N; ++i) {
            Pixel& px = pixels_[i];
            if (!px.started) {
                px.started = true;
                px.start = now;
            }
            if (px.auto_off_ms != 0 && now - px.start >= px.auto_off_ms) {
                px.pattern = Pattern::solid(px.standby);
                px.auto_off_ms = 0;
            }
            const Rgb c = px.pattern.at(now - px.start);
            if (c != shown_[i]) {
                shown_[i] = c;
                dirty_ = true;
            }
        }
        if ((!dirty_ && !force) || Line::busy()) {
            return false;
        }
        std::array<Rgb, N> out{};
        for (std::size_t i = 0; i < N; ++i) {
            out[i] = scaled(shown_[i], brightness_);
        }
        std::array<std::uint8_t, bytes> wire{};
        (void)wire_bytes(chip, out, wire);
        if (!Line::send(wire)) {
            return false;
        }
        dirty_ = false;
        return true;
    }

    /// When refresh() must run next for the patterns (ms from now; 0xFFFFFFFF: only on changes).
    [[nodiscard]] std::uint32_t next_refresh_ms() const noexcept {
        for (const Pixel& px : pixels_) {
            if (px.pattern.kind != Pattern::Kind::constant || px.auto_off_ms != 0) {
                return 10;
            }
        }
        return dirty_ ? 1 : 0xFFFF'FFFFu;
    }

private:
    struct Pixel {
        Pattern pattern{};
        Rgb standby{};
        std::uint32_t start = 0, auto_off_ms = 0;
        bool started = false;
    };
    std::array<Pixel, N> pixels_{};
    std::array<Rgb, N> shown_{};
    std::uint8_t brightness_ = 255;
    bool dirty_ = true;
};

}  // namespace rtos::led
