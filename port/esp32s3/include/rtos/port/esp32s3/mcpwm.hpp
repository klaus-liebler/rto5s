// SPDX-License-Identifier: MIT
//
// ESP32-S3 MCPWM (motor control PWM): two groups of three timers and three operators, each
// operator with two generators (outputs A and B). This driver runs one timer counting up with its
// own operator: edge-aligned PWM on A and (optionally) B, the duty of each set by its comparator -
// for motor drivers, servos, power stages that need two related outputs at one frequency.
//
//   using Motor = Mcpwm<{.group = 0, .timer = 0, .pin_a = {6}, .pin_b = {7},
//                        .resolution_hz = 10'000'000, .frequency_hz = 20'000}>;   // 500 ticks
//   Motor::init();          // outputs low
//   Motor::set_duty_a(125); Motor::set_duty_b(375);    // ticks high per period
//   Motor::start();
//
// Clock: PLL_F160M (160 MHz) / group prescale (1..256) / timer prescale (1..256) = resolution_hz,
// both prescales found at compile time (the group's shared by its timers: all timers of a group
// need the same group prescale, here the smallest that allows the resolution). A period has
// resolution_hz / frequency_hz ticks (2..65536). Generator actions: high when the timer is 0,
// low when it equals the comparator, so the duty is compare / period ticks; a comparator of 0 is
// low all the time, one of the period ticks high all the time. New comparator values take effect
// when the timer next passes 0 (no glitch). Carrier, fault and capture are not used.
//
// Dead time (McpwmConfig::dead_time, for half bridges): B becomes A's complement, and neither
// switches on until the other has been off for its delay - A's rising edge is delayed by
// rising_ticks, B's (A's falling edge, inverted) by falling_ticks, in timer ticks:
//
//   using Bridge = Mcpwm<{..., .pin_a = {6}, .pin_b = {7}, ..., .dead_time = {.rising_ticks = 50,
//                                                                            .falling_ticks = 50}}>;
//   Bridge::set_duty_a(500);   // A high 450 of 1000 ticks, B high 450, both low 2 x 50
//
// That is ESP-IDF's "active high complementary" topology (mcpwm_generator_set_dead_time on
// generator A for both outputs, esp_driver_mcpwm/src/mcpwm_gen.c): RED and FED both take PWMA
// (RED_INSEL = FED_INSEL = 0), output A is the RED path, output B the FED path inverted
// (FED_OUTINVERT), no swap, no dual-edge mode; the delays count the timer's prescaled clock
// (DT_CLK_SEL 1) and take effect at once (UPMETHOD 0). Generator B and set_duty_b are unused then.
//
// Registers: ESP-IDF v6.0 components/soc/esp32s3/register/soc/mcpwm_reg.h (timers at 0x04 + 0x10 t,
// operators at 0x3C + 0x38 o, UPDATE_CFG 0x10C, CLK 0x120), reg_base.h (PWM0 0x6001E000, PWM1
// 0x6002C000), system_reg.h (PERIP_CLK_EN0/RST_EN0 PWM0 bit 17, PWM1 bit 20), gpio_sig_map.h
// (PWMg_OUTnA = 160 + 6 g + 2 n, B one more); sequences: esp_hal_mcpwm/esp32s3/include/hal/mcpwm_ll.h,
// esp_driver_mcpwm/src/mcpwm_timer.c, mcpwm_oper.c, mcpwm_gen.c, mcpwm_cmpr.c.
#pragma once

#include <array>
#include <cstdint>

#include "rtos/port/esp32s3/gpio.hpp"

namespace rtos::port::esp32s3::mcpwm {

inline constexpr std::uint32_t source_hz = 160'000'000;  // PLL_F160M

struct Prescale {
    std::uint32_t group, timer;  ///< 1..256 each; 0: the resolution is not reachable
};

/// Group and timer prescale for a resolution: source_hz / resolution_hz must be a whole number
/// that is the product of two 1..256; the smallest group prescale that works.
[[nodiscard]] constexpr Prescale prescale(std::uint32_t resolution_hz) noexcept {
    if (resolution_hz == 0 || source_hz % resolution_hz != 0) {
        return {0, 0};
    }
    const std::uint32_t total = source_hz / resolution_hz;
    for (std::uint32_t g = 1; g <= 256; ++g) {
        if (total % g == 0 && total / g <= 256) {
            return {g, total / g};
        }
    }
    return {0, 0};
}

namespace detail {
inline constexpr std::array<std::uintptr_t, 2> base{0x6001'E000, 0x6002'C000};
inline constexpr std::array<std::uint32_t, 2> gate{1u << 17, 1u << 20};
inline constexpr std::uintptr_t perip_clk_en0 = 0x600C'0018, perip_rst_en0 = 0x600C'0020;
inline constexpr std::uintptr_t clk_cfg = 0x0, operator_timersel = 0x38, update_cfg = 0x10C, clk = 0x120;
[[nodiscard]] constexpr std::uintptr_t timer_cfg0(unsigned t) noexcept { return 0x04 + 0x10 * t; }
[[nodiscard]] constexpr std::uintptr_t timer_cfg1(unsigned t) noexcept { return 0x08 + 0x10 * t; }
[[nodiscard]] constexpr std::uintptr_t timer_status(unsigned t) noexcept { return 0x10 + 0x10 * t; }
[[nodiscard]] constexpr std::uintptr_t op(unsigned o, std::uintptr_t off) noexcept { return 0x3C + 0x38 * o + off; }
inline constexpr std::uintptr_t gen_stmp_cfg = 0x00, gen_tstmp_a = 0x04, gen_tstmp_b = 0x08, gen_cfg0 = 0x0C,
                                gen_force = 0x10, gen_a = 0x14, gen_b = 0x18, dt_cfg = 0x1C, dt_fed_cfg = 0x20,
                                dt_red_cfg = 0x24;
// generator actions (GENn_A/B): 0 none, 1 low, 2 high, 3 toggle; UTEZ [1:0], UTEA [5:4], UTEB [7:6]
inline constexpr std::uint32_t gen_a_value = 2u << 0 | 1u << 4;  // high at 0, low at compare A
inline constexpr std::uint32_t gen_b_value = 2u << 0 | 1u << 6;  // high at 0, low at compare B
inline constexpr std::uint32_t stmp_on_tez = 1u | 1u << 4;        // A and B comparators: shadow -> active at TEZ
inline constexpr std::uint32_t dt_bypass = 1u << 15 | 1u << 16;   // DT_A/B_OUTBYPASS (reset value)
// DTn_CFG: RED_INSEL [11] = FED_INSEL [12] = 0 (PWMA), FED_OUTINVERT [14], no bypass, CLK_SEL [17] 1
inline constexpr std::uint32_t dt_complementary = 1u << 14 | 1u << 17;
inline constexpr std::uint32_t mod_up = 1u << 3, start_no_stop = 2u, stop_at_zero = 0u;
}  // namespace detail

}  // namespace rtos::port::esp32s3::mcpwm

namespace rtos::port::esp32s3 {

/// Dead time between the complementary outputs A and B, in timer ticks (1..65536 each); both 0:
/// no dead-time generator, A and B independent.
struct McpwmDeadTime {
    std::uint32_t rising_ticks = 0;   ///< A switches on this long after B switched off
    std::uint32_t falling_ticks = 0;  ///< B switches on this long after A switched off
};

struct McpwmConfig {
    std::uint8_t group;              ///< 0..1
    std::uint8_t timer;              ///< 0..2, with the operator of the same number
    gpio::Pin pin_a;
    gpio::Pin pin_b = {0xFF};        ///< 0xFF: no B output
    std::uint32_t resolution_hz;     ///< timer ticks per second
    std::uint32_t frequency_hz;      ///< PWM periods per second
    McpwmDeadTime dead_time = {};    ///< nonzero: B is A's complement with these delays
};

template <McpwmConfig Config>
class Mcpwm {
    static constexpr mcpwm::Prescale pre = mcpwm::prescale(Config.resolution_hz);
    static_assert(Config.group < 2 && Config.timer < 3, "MCPWM: group 0..1, timer 0..2");
    static_assert(pre.group != 0, "MCPWM resolution: 160 MHz / resolution_hz must be a whole product of two 1..256");
    static_assert(Config.frequency_hz != 0 && Config.resolution_hz % Config.frequency_hz == 0,
                  "MCPWM frequency: a whole number of ticks per period");
    static_assert(gpio::usable(Config.pin_a), "MCPWM pin A: a GPIO that exists and is not flash/PSRAM");
    static constexpr bool has_b = Config.pin_b.number != 0xFF;
    static_assert(!has_b || gpio::usable(Config.pin_b), "MCPWM pin B: a GPIO that exists and is not flash/PSRAM");
    static constexpr bool has_dead_time = Config.dead_time.rising_ticks != 0 || Config.dead_time.falling_ticks != 0;
    static_assert(!has_dead_time || (has_b && Config.dead_time.rising_ticks >= 1 && Config.dead_time.falling_ticks >= 1 &&
                                     Config.dead_time.rising_ticks <= 65536 && Config.dead_time.falling_ticks <= 65536),
                  "MCPWM dead time: pin B, and both delays 1..65536 ticks");

    static constexpr std::uintptr_t base = mcpwm::detail::base[Config.group];
    static volatile std::uint32_t& reg(std::uintptr_t off) noexcept {
        return *reinterpret_cast<volatile std::uint32_t*>(base + off);
    }
    static volatile std::uint32_t& sys(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }
    static constexpr unsigned signal_a = 160 + 6u * Config.group + 2u * Config.timer;

public:
    static constexpr std::uint32_t period_ticks = Config.resolution_hz / Config.frequency_hz;
    static_assert(period_ticks >= 2 && period_ticks <= 65536, "MCPWM period: 2..65536 ticks");
    static constexpr mcpwm::Prescale prescales = pre;

    /// Clock (if the group is not running yet), timer stopped at period_ticks, operator and
    /// generators set, duties 0 (outputs low), pins to the generators.
    static void init() noexcept {
        using namespace mcpwm::detail;
        const std::uint32_t g = gate[Config.group];
        if ((sys(perip_clk_en0) & g) == 0) {
            sys(perip_clk_en0) = sys(perip_clk_en0) | g;
            sys(perip_rst_en0) = sys(perip_rst_en0) | g;
            sys(perip_rst_en0) = sys(perip_rst_en0) & ~g;
        }
        reg(clk) = 1;
        reg(clk_cfg) = pre.group - 1;
        reg(timer_cfg1(Config.timer)) = stop_at_zero;  // paused
        reg(timer_cfg0(Config.timer)) = (pre.timer - 1) | (period_ticks - 1) << 8;  // period updated at once
        reg(operator_timersel) = (reg(operator_timersel) & ~(3u << (2 * Config.timer))) | Config.timer << (2 * Config.timer);
        reg(op(Config.timer, gen_stmp_cfg)) = stmp_on_tez;
        reg(op(Config.timer, gen_tstmp_a)) = 0;
        reg(op(Config.timer, gen_tstmp_b)) = 0;
        reg(op(Config.timer, gen_cfg0)) = 0;
        reg(op(Config.timer, gen_a)) = gen_a_value;
        reg(op(Config.timer, gen_b)) = gen_b_value;
        if constexpr (has_dead_time) {
            static_assert(Config.dead_time.rising_ticks + Config.dead_time.falling_ticks < period_ticks,
                          "MCPWM dead time: both delays together shorter than a period");
            reg(op(Config.timer, dt_red_cfg)) = Config.dead_time.rising_ticks - 1;
            reg(op(Config.timer, dt_fed_cfg)) = Config.dead_time.falling_ticks - 1;
            reg(op(Config.timer, dt_cfg)) = dt_complementary;
        } else {
            reg(op(Config.timer, dt_cfg)) = dt_bypass;
        }
        constexpr auto pins = [] {
            if constexpr (has_b) {
                return std::array{gpio::peripheral_output(Config.pin_a, static_cast<gpio::OutSignal>(signal_a)),
                                  gpio::peripheral_output(Config.pin_b, static_cast<gpio::OutSignal>(signal_a + 1))};
            } else {
                return std::array{gpio::peripheral_output(Config.pin_a, static_cast<gpio::OutSignal>(signal_a))};
            }
        }();
        gpio::configure<pins>();
    }

    /// The timer counts up, period after period.
    static void start() noexcept {
        using namespace mcpwm::detail;
        reg(timer_cfg1(Config.timer)) = mod_up | start_no_stop;
    }
    /// The timer stops when it next reaches 0 (outputs as the actions leave them: high at 0).
    static void stop() noexcept {
        using namespace mcpwm::detail;
        reg(timer_cfg1(Config.timer)) = mod_up | stop_at_zero;
    }

    /// Ticks high per period (0..period_ticks), from the next period on.
    static void set_duty_a(std::uint32_t ticks) noexcept {
        contract_assert(ticks <= period_ticks);
        reg(mcpwm::detail::op(Config.timer, mcpwm::detail::gen_tstmp_a)) = ticks;
    }
    static void set_duty_b(std::uint32_t ticks) noexcept
        requires(!has_dead_time)
    {
        contract_assert(ticks <= period_ticks);
        reg(mcpwm::detail::op(Config.timer, mcpwm::detail::gen_tstmp_b)) = ticks;
    }

    /// The timer's count now (0..period_ticks - 1).
    [[nodiscard]] static std::uint32_t count() noexcept { return reg(mcpwm::detail::timer_status(Config.timer)) & 0xFFFF; }
};

}  // namespace rtos::port::esp32s3
