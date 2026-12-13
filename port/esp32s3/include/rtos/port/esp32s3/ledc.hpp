// SPDX-License-Identifier: MIT
//
// ESP32-S3 LEDC: PWM, 4 timers and 8 channels (low-speed mode, the only one the S3 has).
//
//   using Pwm = ledc::Timer<{.source_hz = clocks.apb_hz(), .frequency_hz = 20'000, .resolution_bits = 10}, 0>;
//   using Led = ledc::Channel<Pwm, {.channel = 0, .pin = {8}}>;
//   Pwm::init();                // clock, divider, resolution; the counter runs
//   Led::init(256);             // 25 % duty, the pad driven through the GPIO matrix
//   Led::set_duty(768);         // takes effect at the start of the next period
//   Led::stop();                // the pad goes to the idle level
//
// A timer counts 0 .. 2^resolution_bits - 1 with a clock divided from the LEDC clock by a
// fixed-point divider (10 integer bits, 8 fraction bits: a fractional divider dithers the period
// between two lengths); its period is the PWM period. A channel drives its output high from
// hpoint until hpoint + duty, on the counter of the timer it is bound to. Duty runs 0 ..
// 2^resolution_bits (100 %), except at the full 14 bits, where 2^14 corrupts the hardware's duty
// calculation (an erratum ESP-IDF names in ledc.c): there the highest duty is 2^14 - 1.
//
// The configuration is a template argument: the divider is computed at compile time as
// ESP-IDF's ledc_calculate_divisor does (rounded) and checked against 1.0 .. 1023.99; the
// frequency the timer really produces is frequency_mhz() (thousandths of a hertz).
//
// The LEDC clock (LEDC_CONF.APB_CLK_SEL) is one for all four timers: APB (80 MHz), XTAL (40 MHz)
// or RC_FAST (~17.5 MHz, not calibrated); every timer of a firmware must name the same one.
//
// Not used: the hardware duty fade (CONF1 duty_inc/num/cycle/scale: one step of 0 here), the
// overflow counter, the fade interrupts.
//
// Registers: ESP-IDF v6.0 components/soc/esp32s3/register/soc/ledc_reg.h, reg_base.h
// (DR_REG_LEDC_BASE 0x60019000), system_reg.h (PERIP_CLK_EN0/RST_EN0 LEDC bit 11), gpio_sig_map.h
// (LEDC_LS_SIG_OUT0..7: 73..80); sequences: esp_hal_ledc/esp32s3/include/hal/ledc_ll.h,
// esp_driver_ledc/src/ledc.c (ledc_timer_config, ledc_channel_config, ledc_update_duty, ledc_stop).
#pragma once

#include <array>
#include <cstdint>

#include "rtos/port/esp32s3/gpio.hpp"

namespace rtos::port::esp32s3::ledc {

enum class Clock : std::uint8_t { apb = 1, rc_fast = 2, xtal = 3 };  // LEDC_CONF.APB_CLK_SEL

struct TimerConfig {
    std::uint32_t source_hz;               ///< the LEDC clock: clocks.apb_hz(), 40 MHz XTAL, ...
    std::uint32_t frequency_hz;            ///< PWM frequency
    std::uint8_t resolution_bits = 10;     ///< duty steps: 2^resolution_bits (1 .. 14)
    Clock clock = Clock::apb;
};

inline constexpr std::uint32_t fraction_bits = 8;
inline constexpr std::uint32_t divider_min = 1u << fraction_bits;  // 1.0
inline constexpr std::uint32_t divider_max = 0x3'FFFF;              // LEDC_CLK_DIV_LSTIMER0_V
inline constexpr std::uint8_t max_resolution_bits = 14;             // SOC_LEDC_TIMER_BIT_WIDTH

/// The timer's clock divider in 1/256 (ledc_calculate_divisor: rounded to the nearest); 0 if the
/// frequency and resolution are out of the divider's reach or the resolution out of range.
[[nodiscard]] constexpr std::uint32_t divider(const TimerConfig& c) noexcept {
    if (c.resolution_bits < 1 || c.resolution_bits > max_resolution_bits || c.frequency_hz == 0) {
        return 0;
    }
    const std::uint64_t steps = std::uint64_t{c.frequency_hz} << c.resolution_bits;
    const std::uint64_t d = ((std::uint64_t{c.source_hz} << fraction_bits) + steps / 2) / steps;
    return d >= divider_min && d <= divider_max ? static_cast<std::uint32_t>(d) : 0u;
}

/// The frequency the timer produces, in thousandths of a hertz (the mean, for a fractional divider).
[[nodiscard]] constexpr std::uint64_t frequency_mhz(const TimerConfig& c) noexcept {
    const std::uint32_t d = divider(c);
    if (d == 0) {
        return 0;
    }
    return (std::uint64_t{c.source_hz} << fraction_bits) * 1000 / (std::uint64_t{d} << c.resolution_bits);
}

/// The highest duty value: 2^bits (100 %), 2^14 - 1 at 14 bits (the erratum above).
[[nodiscard]] constexpr std::uint32_t max_duty(std::uint8_t resolution_bits) noexcept {
    return resolution_bits >= max_resolution_bits ? (1u << max_resolution_bits) - 1 : 1u << resolution_bits;
}

/// LSTIMERn_CONF without the update/reset/pause bits: divider [21:4], resolution [3:0].
[[nodiscard]] constexpr std::uint32_t timer_conf(const TimerConfig& c) noexcept {
    return divider(c) << 4 | c.resolution_bits;
}

namespace detail {
inline constexpr std::uintptr_t base = 0x6001'9000;
inline constexpr std::uintptr_t ch_conf0 = 0x00, ch_hpoint = 0x04, ch_duty = 0x08, ch_conf1 = 0x0C, ch_duty_r = 0x10,
                                ch_stride = 0x14;
inline constexpr std::uintptr_t timer_conf0 = 0xA0, timer_stride = 0x08;  // LSTIMER0_CONF
inline constexpr std::uintptr_t timer_value = 0x04;                           // relative to LSTIMERn_CONF
inline constexpr std::uintptr_t conf = 0xD0;
inline constexpr std::uintptr_t perip_clk_en0 = 0x600C'0018, perip_rst_en0 = 0x600C'0020;
inline constexpr std::uint32_t gate = 1u << 11;
// CHn_CONF0
inline constexpr std::uint32_t sig_out_en = 1u << 2, idle_lv = 1u << 3, ch_para_up = 1u << 4;
// CHn_CONF1: duty_start, increase, num = 1, cycle = 1, scale = 0 (ledc_set_duty_with_hpoint)
inline constexpr std::uint32_t conf1_start = 1u << 31 | 1u << 30 | 1u << 20 | 1u << 10;
// LSTIMERn_CONF
inline constexpr std::uint32_t timer_pause = 1u << 22, timer_rst = 1u << 23, timer_para_up = 1u << 25;
// LEDC_CONF
inline constexpr std::uint32_t clk_en = 1u << 31;

inline volatile std::uint32_t& reg(std::uintptr_t offset) noexcept {
    return *reinterpret_cast<volatile std::uint32_t*>(base + offset);
}
inline volatile std::uint32_t& ch(unsigned n, std::uintptr_t r) noexcept { return reg(n * ch_stride + r); }
inline volatile std::uint32_t& tim(unsigned n, std::uintptr_t r) noexcept { return reg(timer_conf0 + n * timer_stride + r); }
}  // namespace detail

template <TimerConfig Config, unsigned Index>
struct Timer {
    static_assert(Index < 4, "LEDC timers 0..3");
    static_assert(Config.resolution_bits >= 1 && Config.resolution_bits <= max_resolution_bits,
                  "LEDC resolution 1..14 bits");
    static_assert(divider(Config) != 0,
                  "LEDC: source_hz / (frequency_hz * 2^resolution_bits) is outside the divider's 1 .. 1023.99");

    static constexpr unsigned index = Index;
    static constexpr TimerConfig config = Config;
    static constexpr std::uint32_t divider_value = divider(Config);
    static constexpr std::uint32_t conf_value = timer_conf(Config);
    static constexpr std::uint32_t max_duty = ledc::max_duty(Config.resolution_bits);
    static constexpr std::uint32_t period_ticks = 1u << Config.resolution_bits;

    /// Clock gate (first timer only: resets the block), LEDC clock, divider and resolution; the
    /// counter starts from 0.
    static void init() noexcept {
        using namespace detail;
        auto& clk = *reinterpret_cast<volatile std::uint32_t*>(perip_clk_en0);
        auto& rst = *reinterpret_cast<volatile std::uint32_t*>(perip_rst_en0);
        if ((clk & gate) == 0) {
            clk = clk | gate;
            rst = rst | gate;
            rst = rst & ~gate;
        }
        reg(conf) = clk_en | static_cast<std::uint32_t>(Config.clock);
        tim(Index, 0) = conf_value | timer_para_up;  // ledc_set_timer_params + ledc_ls_timer_update
        tim(Index, 0) = conf_value | timer_rst;      // ledc_timer_resume + ledc_timer_rst
        tim(Index, 0) = conf_value;
    }
    static void pause() noexcept { detail::tim(Index, 0) = conf_value | detail::timer_pause; }
    static void resume() noexcept { detail::tim(Index, 0) = conf_value; }
    /// The counter, 0 .. 2^resolution_bits - 1.
    [[nodiscard]] static std::uint32_t count() noexcept { return detail::tim(Index, detail::timer_value) & 0x3FFF; }
};

struct ChannelConfig {
    unsigned channel;          ///< 0..7
    gpio::Pin pin;
    bool idle_high = false;    ///< the level after stop()
};

template <class TimerT, ChannelConfig Config>
struct Channel {
    static_assert(Config.channel < 8, "LEDC channels 0..7");
    static_assert(gpio::usable(Config.pin), "LEDC pin: a GPIO that exists and is not flash/PSRAM");

    static constexpr unsigned channel = Config.channel;
    static constexpr std::uint32_t max_duty = TimerT::max_duty;
    static constexpr std::uint32_t conf0_base = TimerT::index | (Config.idle_high ? detail::idle_lv : 0u);

    /// Duty and phase, bound to the timer, output on; then the pin.
    static void init(std::uint32_t duty, std::uint32_t hpoint = 0) noexcept {
        contract_assert(duty <= max_duty && hpoint < TimerT::period_ticks);
        using namespace detail;
        write_duty(duty, hpoint);
        ch(channel, ch_conf0) = conf0_base | sig_out_en | ch_para_up;
        constexpr auto sig = static_cast<gpio::OutSignal>(static_cast<unsigned>(gpio::OutSignal::LEDC_LS_SIG_OUT0) + channel);
        constexpr std::array pins{gpio::peripheral_output(Config.pin, sig)};
        gpio::configure<pins>();
    }
    /// New duty (and phase); the channel takes it at the start of the timer's next period.
    static void set_duty(std::uint32_t duty, std::uint32_t hpoint = 0) noexcept {
        contract_assert(duty <= max_duty && hpoint < TimerT::period_ticks);
        write_duty(duty, hpoint);
        detail::ch(channel, detail::ch_conf0) = conf0_base | detail::sig_out_en | detail::ch_para_up;
    }
    /// The duty the channel is putting out now (LSCHn_DUTY_R).
    [[nodiscard]] static std::uint32_t duty() noexcept { return detail::ch(channel, detail::ch_duty_r) >> 4 & 0x7FFF; }
    /// Output off: the signal goes to the idle level (ledc_stop).
    static void stop() noexcept { detail::ch(channel, detail::ch_conf0) = conf0_base | detail::ch_para_up; }

private:
    static void write_duty(std::uint32_t duty, std::uint32_t hpoint) noexcept {
        using namespace detail;
        ch(channel, ch_hpoint) = hpoint;
        ch(channel, ch_duty) = duty << 4;  // 4 fraction bits
        ch(channel, ch_conf1) = conf1_start;
    }
};

}  // namespace rtos::port::esp32s3::ledc
