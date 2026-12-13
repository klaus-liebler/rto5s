// SPDX-License-Identifier: MIT
//
// ESP32-S3 pulse counter (PCNT): four units, each a 16-bit signed counter with two channels. A
// channel counts the edges of its pulse input (rising and falling each: up, down or nothing); its
// control input's level changes that (keep, inverse, hold). For encoders, flow meters, frequency
// measurement, counting pulses of another peripheral.
//
//   using Encoder = Pcnt<{.unit = 0,
//                         .ch0 = {.pulse = 4, .control = 5, .rising = pcnt::Edge::increase,
//                                 .falling = pcnt::Edge::decrease, .low = pcnt::Level::inverse},
//                         .ch1 = {.pulse = 5, .control = 4, ...},
//                         .glitch_ns = 1000, .apb_hz = clocks.apb_hz()}>;
//   pcnt::enable();
//   Encoder::init();    // the pads as inputs (pulls as given), stopped at 0
//   Encoder::start();
//   ... Encoder::count() ...
//
// Limits: the counter goes back to 0 when it reaches high_limit (> 0) or low_limit (< 0), as on
// the chip (pcnt_ll.h). Events (pcnt::event_*, latched in status(), the unit's bit in
// INT_RAW/INT_ST, an interrupt on the PCNT source when enabled): reaching threshold0/1, a limit,
// zero. A pin of -1 is a constant low input, as ESP-IDF's "virtual IO".
//
// Glitch filter: pulses shorter than glitch_ns are ignored; FILTER_THRES counts APB cycles,
// 1..1023 (checked at compile time), 0 turns the filter off.
//
// Registers: ESP-IDF v6.0 components/soc/esp32s3/register/soc/pcnt_reg.h / pcnt_struct.h,
// reg_base.h (DR_REG_PCNT_BASE 0x60017000), system_reg.h (PERIP_CLK_EN0/RST_EN0 PCNT bit 10),
// gpio_sig_map.h (PCNT_SIG_CHc_INu 33 + 4u + c, PCNT_CTRL_CHc_INu 35 + 4u + c), interrupts.h
// (ETS_PCNT_INTR_SOURCE 41); sequences: esp_hal_pcnt/esp32s3/include/hal/pcnt_ll.h,
// esp_driver_pcnt/src/pulse_cnt.c (limits, glitch filter, virtual IO).
#pragma once

#include <array>
#include <cstdint>

#include "rtos/port/esp32s3/gpio.hpp"

namespace rtos::port::esp32s3::pcnt {

/// What an edge of the pulse input does (pcnt_channel_edge_action_t).
enum class Edge : std::uint8_t { hold = 0, increase = 1, decrease = 2 };
/// How the control input's level changes the edge action (pcnt_channel_level_action_t).
enum class Level : std::uint8_t { keep = 0, inverse = 1, hold = 2 };

struct Channel {
    int pulse = -1;                 ///< GPIO of the pulse input, -1: constant low
    int control = -1;               ///< GPIO of the control input, -1: constant low
    Edge rising = Edge::hold;
    Edge falling = Edge::hold;
    Level high = Level::keep;       ///< while the control input is high
    Level low = Level::keep;        ///< while it is low
};

/// Events of a unit (CONFn bits 11..15 enable them; STATUS latches them, as these bits >> 11 << 2..6).
inline constexpr std::uint32_t event_zero = 1u << 11, event_high_limit = 1u << 12, event_low_limit = 1u << 13,
                               event_threshold0 = 1u << 14, event_threshold1 = 1u << 15;

/// STATUS of a unit: which event was hit last.
inline constexpr std::uint32_t status_threshold1 = 1u << 2, status_threshold0 = 1u << 3, status_low_limit = 1u << 4,
                               status_high_limit = 1u << 5, status_zero = 1u << 6;

/// FILTER_THRES for a glitch width: APB cycles; 0 = off, ~0u = out of range.
[[nodiscard]] constexpr std::uint32_t filter_threshold(std::uint32_t apb_hz, std::uint32_t glitch_ns) noexcept {
    if (glitch_ns == 0) {
        return 0;
    }
    const std::uint64_t cycles = std::uint64_t{apb_hz} * glitch_ns / 1'000'000'000u;
    return cycles >= 1 && cycles <= 1023 ? static_cast<std::uint32_t>(cycles) : ~0u;
}

/// CONFn_CONF0 for a channel pair, events and filter.
[[nodiscard]] constexpr std::uint32_t conf0(const Channel& c0, const Channel& c1, std::uint32_t events,
                                            std::uint32_t filter) noexcept {
    const auto ch = [](const Channel& c) {
        return std::uint32_t(c.falling) | std::uint32_t(c.rising) << 2 | std::uint32_t(c.high) << 4 |
               std::uint32_t(c.low) << 6;
    };
    return (filter & 0x3FF) | (filter != 0 ? 1u << 10 : 0u) | events | ch(c0) << 16 | ch(c1) << 24;
}

namespace detail {
inline constexpr std::uintptr_t base = 0x6001'7000;
inline constexpr std::uintptr_t cnt0 = 0x30, int_raw = 0x40, int_ena = 0x48, int_clr = 0x4C, status0 = 0x50, ctrl = 0x60;
inline constexpr std::uintptr_t perip_clk_en0 = 0x600C'0018, perip_rst_en0 = 0x600C'0020;
inline constexpr std::uint32_t gate = 1u << 10;
inline constexpr std::uint32_t ctrl_clk_en = 1u << 16;
inline volatile std::uint32_t& reg(std::uintptr_t offset) noexcept {
    return *reinterpret_cast<volatile std::uint32_t*>(base + offset);
}
}  // namespace detail

/// The PCNT's clock gate out of reset, its register clock on, all units stopped and cleared.
/// Once, before the units' init.
inline void enable() noexcept {
    using namespace detail;
    auto& clk = *reinterpret_cast<volatile std::uint32_t*>(perip_clk_en0);
    auto& rs = *reinterpret_cast<volatile std::uint32_t*>(perip_rst_en0);
    clk = clk | gate;
    rs = rs | gate;
    rs = rs & ~gate;
    reg(ctrl) = ctrl_clk_en | 0xFFu;  // every unit: PULSE_CNT_RST and CNT_PAUSE
    reg(int_ena) = 0;
    reg(int_clr) = 0xF;
}

/// The unit's bits in INT_ST (one per unit); acknowledge with clear_interrupts().
[[nodiscard]] inline std::uint32_t pending() noexcept { return detail::reg(0x44); }
inline void clear_interrupts(std::uint32_t units) noexcept { detail::reg(detail::int_clr) = units; }

}  // namespace rtos::port::esp32s3::pcnt

namespace rtos::port::esp32s3 {

struct PcntConfig {
    std::uint8_t unit;              ///< 0..3
    pcnt::Channel ch0{};
    pcnt::Channel ch1{};
    std::int16_t high_limit = 32767;  ///< > 0
    std::int16_t low_limit = -32768;  ///< < 0
    std::int16_t threshold0 = 0;
    std::int16_t threshold1 = 0;
    std::uint32_t events = 0;       ///< pcnt::event_* to latch / interrupt on
    std::uint32_t glitch_ns = 0;    ///< 0: no filter
    std::uint32_t apb_hz = 80'000'000;
    gpio::Pull pull = gpio::Pull::None;  ///< for the input pads
};

/// Pulse counter unit Config.unit (see pcnt.hpp's head).
template <PcntConfig Config>
class Pcnt {
    static_assert(Config.unit < 4, "PCNT units: 0..3");
    static_assert(Config.high_limit > 0 && Config.low_limit < 0, "PCNT limits: high > 0 > low (pulse_cnt.c)");
    static constexpr std::uint32_t filter = pcnt::filter_threshold(Config.apb_hz, Config.glitch_ns);
    static_assert(filter != ~0u, "PCNT glitch filter: glitch_ns must be 1..1023 APB cycles");
    static_assert((Config.events & ~0xF800u) == 0, "PCNT events: pcnt::event_*");
    static constexpr bool pin_ok(int p) { return p == -1 || (p >= 0 && gpio::usable({static_cast<std::uint8_t>(p)})); }
    static_assert(pin_ok(Config.ch0.pulse) && pin_ok(Config.ch0.control) && pin_ok(Config.ch1.pulse) &&
                      pin_ok(Config.ch1.control),
                  "PCNT pins: -1 or a GPIO that exists and is not flash/PSRAM");

    static constexpr std::uintptr_t conf = 12u * Config.unit;
    static constexpr std::uint32_t rst = 1u << (2 * Config.unit), pause = 1u << (2 * Config.unit + 1);

    static constexpr gpio::InSignal signal(bool control, unsigned channel) {
        return static_cast<gpio::InSignal>(static_cast<unsigned>(gpio::InSignal::PCNT_SIG_CH0_IN0) + 4u * Config.unit +
                                           (control ? 2u : 0u) + channel);
    }
    template <int Pin, bool Control, unsigned Ch>
    static void connect() noexcept {
        if constexpr (Pin < 0) {
            gpio::constant_input(signal(Control, Ch), false);
        } else {
            constexpr std::array pins{gpio::peripheral_input({static_cast<std::uint8_t>(Pin)}, signal(Control, Ch), Config.pull)};
            gpio::configure<pins>();
        }
    }

public:
    static constexpr unsigned unit = Config.unit;
    static constexpr std::uint32_t interrupt_bit = 1u << Config.unit;
    static constexpr unsigned source = 41;  ///< ETS_PCNT_INTR_SOURCE, shared by the units

    /// Inputs routed, the unit configured, stopped and at 0 (start() counts).
    static void init() noexcept {
        using namespace pcnt::detail;
        reg(ctrl) = reg(ctrl) | rst | pause;
        connect<Config.ch0.pulse, false, 0>();
        connect<Config.ch0.control, true, 0>();
        connect<Config.ch1.pulse, false, 1>();
        connect<Config.ch1.control, true, 1>();
        reg(conf) = pcnt::conf0(Config.ch0, Config.ch1, Config.events, filter);
        reg(conf + 4) = static_cast<std::uint16_t>(Config.threshold0) | std::uint32_t{static_cast<std::uint16_t>(Config.threshold1)} << 16;
        reg(conf + 8) = static_cast<std::uint16_t>(Config.high_limit) | std::uint32_t{static_cast<std::uint16_t>(Config.low_limit)} << 16;
        reg(ctrl) = reg(ctrl) & ~rst;
        reg(int_clr) = interrupt_bit;
    }

    static void start() noexcept { pcnt::detail::reg(pcnt::detail::ctrl) = pcnt::detail::reg(pcnt::detail::ctrl) & ~pause; }
    static void stop() noexcept { pcnt::detail::reg(pcnt::detail::ctrl) = pcnt::detail::reg(pcnt::detail::ctrl) | pause; }
    static void clear() noexcept {
        using namespace pcnt::detail;
        reg(ctrl) = reg(ctrl) | rst;
        reg(ctrl) = reg(ctrl) & ~rst;
    }
    [[nodiscard]] static std::int16_t count() noexcept {
        return static_cast<std::int16_t>(pcnt::detail::reg(pcnt::detail::cnt0 + 4u * Config.unit) & 0xFFFF);
    }
    /// The latched events (pcnt::status_*): which one was hit last.
    [[nodiscard]] static std::uint32_t status() noexcept { return pcnt::detail::reg(pcnt::detail::status0 + 4u * Config.unit); }
    /// The unit's raw interrupt bit (set by an enabled event), and acknowledging it.
    [[nodiscard]] static bool event() noexcept { return (pcnt::detail::reg(pcnt::detail::int_raw) & interrupt_bit) != 0; }
    static void clear_event() noexcept { pcnt::detail::reg(pcnt::detail::int_clr) = interrupt_bit; }
    static void enable_interrupt(bool on) noexcept {
        using namespace pcnt::detail;
        reg(int_ena) = on ? reg(int_ena) | interrupt_bit : reg(int_ena) & ~interrupt_bit;
    }
};

}  // namespace rtos::port::esp32s3
