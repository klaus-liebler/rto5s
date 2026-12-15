// SPDX-License-Identifier: MIT
//
// Addressable LEDs (rtos/led): wire bytes of the chipsets, colours, the timer/DMA slots, patterns
// and the strip on a recording line.
#include <gtest/gtest.h>

#include <array>
#include <cstdint>
#include <span>
#include <vector>

#include "rtos/led/led.hpp"
#include "rtos/led/strip.hpp"

namespace {

using namespace rtos::led;

// basic: GRB order of the WS2812 family
TEST(Led, WireBytesGrb) {
    const std::array<Rgb, 2> colors{Rgb{0x11, 0x22, 0x33}, Rgb{0xA0, 0xB0, 0xC0, 0xD0}};
    std::array<std::uint8_t, 6> out{};
    ASSERT_EQ(wire_bytes(ws2812, colors, out), 6u);
    EXPECT_EQ(out, (std::array<std::uint8_t, 6>{0x22, 0x11, 0x33, 0xB0, 0xA0, 0xC0}));
    std::array<std::uint8_t, 5> small{};
    EXPECT_EQ(wire_bytes(ws2812, colors, small), 0u);
}

TEST(Led, WireBytesRgbw) {
    const std::array<Rgb, 1> colors{Rgb{1, 2, 3, 4}};
    std::array<std::uint8_t, 4> out{};
    ASSERT_EQ(wire_bytes(sk6812_rgbw, colors, out), 4u);
    EXPECT_EQ(out, (std::array<std::uint8_t, 4>{2, 1, 3, 4}));
}

TEST(Led, Colors) {
    static_assert(from_hex(0x123456) == Rgb{0x12, 0x34, 0x56});
    static_assert(from_hsv(0, 255, 255) == Rgb{255, 0, 0});
    static_assert(from_hsv(120, 255, 255) == Rgb{0, 255, 0});
    static_assert(from_hsv(240, 255, 255) == Rgb{0, 0, 255});
    static_assert(from_hsv(60, 0, 100) == Rgb{100, 100, 100});
    static_assert(scaled(Rgb{255, 128, 1, 255}, 255) == Rgb{255, 128, 1, 255});
    static_assert(scaled(Rgb{255, 128, 1}, 0) == Rgb{0, 0, 0});
    static_assert(scaled(Rgb{255, 128, 2}, 127) == Rgb{127, 64, 1});
}

// a timer at 250 MHz (FCU TIM15): 325 ticks per bit, 0 = 75 (300 ns), 1 = 175 (700 ns)
TEST(Led, PwmSlots) {
    constexpr PwmTiming t = pwm_timing(ws2812, 250'000'000);
    static_assert(t.period_ticks == 325 && t.zero == 75 && t.one == 175);
    static_assert(pwm_timing_ok(ws2812, 250'000'000));
    static_assert(pwm_timing_ok(ws2812, 72'000'000));  // F103 TIM2
    static_assert(!pwm_timing_ok(ws2812, 2'000'000));  // 500 ns ticks: a 0 bit of 500 ns
    std::array<std::uint16_t, pwm_slots(ws2812, 1)> slots{};
    const std::array<std::uint8_t, 3> bytes{0x80, 0x01, 0x00};
    ASSERT_EQ(encode_pwm(bytes, slots, t), 25u);
    EXPECT_EQ(slots[0], 175);
    EXPECT_EQ(slots[1], 75);
    EXPECT_EQ(slots[15], 175);
    EXPECT_EQ(slots[16], 75);
    EXPECT_EQ(slots[24], 0);
}

TEST(Led, Patterns) {
    constexpr Rgb red{255, 0, 0}, blue{0, 0, 255};
    constexpr Pattern b = Pattern::blink(red, 100, blue, 300);
    static_assert(b.at(0) == red && b.at(99) == red && b.at(100) == blue && b.at(399) == blue && b.at(400) == red);
    // 2 flashes of 150 ms, then a pause of 1000 ms: on 0..149, off 150..299, on 300..449, off to 1599
    constexpr Pattern f = Pattern::flashes(red, 2);
    static_assert(f.at(0) == red && f.at(150) == black && f.at(300) == red && f.at(450) == black && f.at(1599) == black &&
                  f.at(1600) == red);
    static_assert(Pattern::solid(blue).at(12345) == blue);
    static_assert(Pattern::flashes(red, 0).at(0) == black);
}

struct Recorder {
    static constexpr Chipset chipset = ws2812;
    static constexpr std::size_t max_bytes = 30;
    static inline std::vector<std::vector<std::uint8_t>> frames;
    static inline bool is_busy = false;
    static inline int inits = 0;
    static void init() { ++inits; }
    static bool send(std::span<const std::uint8_t> b) {
        frames.emplace_back(b.begin(), b.end());
        return true;
    }
    static bool busy() { return is_busy; }
    static void reset() {
        frames.clear();
        is_busy = false;
        inits = 0;
    }
};
static_assert(LedLine<Recorder>);

TEST(LedStrip, SendsOnlyChanges) {
    Recorder::reset();
    Strip<Recorder, 2> s;
    s.init();
    EXPECT_EQ(Recorder::inits, 1);
    EXPECT_TRUE(s.refresh(0));  // the first frame: everything off
    ASSERT_EQ(Recorder::frames.size(), 1u);
    EXPECT_EQ(Recorder::frames[0], std::vector<std::uint8_t>(6, 0));
    EXPECT_FALSE(s.refresh(5));
    EXPECT_TRUE(s.set(1, Rgb{10, 20, 30}));
    EXPECT_FALSE(s.set(2, Rgb{}));
    EXPECT_TRUE(s.refresh(6));
    EXPECT_EQ(Recorder::frames.back(), (std::vector<std::uint8_t>{0, 0, 0, 20, 10, 30}));
    EXPECT_EQ(s.color(1), (Rgb{10, 20, 30}));
    s.set_brightness(127);
    EXPECT_TRUE(s.refresh(7));
    EXPECT_EQ(Recorder::frames.back(), (std::vector<std::uint8_t>{0, 0, 0, 10, 5, 15}));
}

TEST(LedStrip, BusyLineKeepsTheChange) {
    Recorder::reset();
    Strip<Recorder, 1> s;
    s.init();
    (void)s.refresh(0);
    Recorder::is_busy = true;
    s.set(0, Rgb{1, 2, 3});
    EXPECT_FALSE(s.refresh(1));
    Recorder::is_busy = false;
    EXPECT_TRUE(s.refresh(2));
    EXPECT_EQ(Recorder::frames.back(), (std::vector<std::uint8_t>{2, 1, 3}));
}

// A repeated animate() with the same pattern keeps the running deadline: a caller that repeats
// its command periodically must not keep the pixel on for ever.
TEST(LedStrip, AutoOffAndRepeatedPattern) {
    Recorder::reset();
    Strip<Recorder, 1> s;
    s.init(Rgb{0, 0, 1});  // standby: dim blue
    const Pattern p = Pattern::blink(Rgb{255, 0, 0}, 100, black, 100);
    s.animate(0, p, 1000);
    (void)s.refresh(0);
    EXPECT_EQ(s.color(0), (Rgb{255, 0, 0}));
    (void)s.refresh(150);
    EXPECT_EQ(s.color(0), black);
    s.animate(0, p, 1000);  // again at 150: no new deadline
    (void)s.refresh(810);
    EXPECT_EQ(s.color(0), (Rgb{255, 0, 0}));  // 810 % 200 < 100
    (void)s.refresh(1000);
    EXPECT_EQ(s.color(0), (Rgb{0, 0, 1}));
    EXPECT_EQ(s.pattern(0), Pattern::solid(Rgb{0, 0, 1}));
    EXPECT_EQ(Recorder::frames.back(), (std::vector<std::uint8_t>{0, 0, 1}));
}

}  // namespace
