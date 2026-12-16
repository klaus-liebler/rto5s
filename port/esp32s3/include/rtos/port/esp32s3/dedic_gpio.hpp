// SPDX-License-Identifier: MIT
//
// ESP32-S3 dedicated GPIO: eight output and eight input channels of the PRO CPU, written and read
// by single instructions (no bus access): `wur.gpio_out`, `ee.wr_mask_gpio_out`, `rur.gpio_out`,
// `ee.get_gpio_in`. The channels reach the pads through the GPIO matrix (PRO_ALONEGPIO_OUTn /
// PRO_ALONEGPIO_INn, signals 221..228), so the pad's timing still goes through the matrix.
//
//   using Fast = DedicatedGpio<{.outputs = 2, .out = {{{6}, {7}}}, .inputs = 1, .in = {{{4}}}}>;
//   Fast::init();
//   Fast::write(0b01, 0b11);        // channel 0 high, channel 1 untouched
//   const auto in = Fast::read_in(); // bit 0: GPIO4
//
// A pad can be an output channel and an input channel at once (the input reads the pad's level).
// Only the CPU that runs the code (the PRO CPU here; the APP CPU is parked) drives the outputs.
//
// Sources: ESP-IDF v6.0 esp_hal_gpio/esp32s3/include/hal/dedic_gpio_cpu_ll.h (the instructions),
// dedic_gpio_ll.h and system_reg.h (SYSTEM_CPU_PERI_CLK_EN_REG 0x600C0008 / _RST_EN_REG 0x600C000C,
// DEDICATED_GPIO bit 7), gpio_sig_map.h (PRO_ALONEGPIO_IN/OUT0..7 = 221..228).
#pragma once

#include <array>
#include <cstdint>

#include "rtos/port/esp32s3/gpio.hpp"

namespace rtos::port::esp32s3 {

struct DedicGpioConfig {
    std::uint8_t outputs = 0;              ///< output channels 0..outputs-1
    std::array<gpio::Pin, 8> out{};         ///< their pads
    std::uint8_t inputs = 0;               ///< input channels 0..inputs-1
    std::array<gpio::Pin, 8> in{};          ///< their pads
};

namespace dedic_gpio {

inline constexpr unsigned signal0 = 221;  // PRO_ALONEGPIO_IN0 / _OUT0

/// The pad list: output channels drive their pad (and read it back when it is an input channel
/// too), input channels read theirs.
template <DedicGpioConfig C>
[[nodiscard]] consteval auto pin_list() {
    std::array<gpio::PinConfig, C.outputs + C.inputs> pins{};
    std::size_t n = 0;
    for (unsigned i = 0; i < C.outputs; ++i) {
        pins[n++] = {.pin = C.out[i], .mode = gpio::Mode::Output, .has_out_signal = true,
                     .out_signal = static_cast<gpio::OutSignal>(signal0 + i)};
    }
    for (unsigned i = 0; i < C.inputs; ++i) {
        bool merged = false;
        for (std::size_t k = 0; k < n; ++k) {
            if (pins[k].pin == C.in[i] && !pins[k].has_in_signal) {
                pins[k].has_in_signal = true;
                pins[k].in_signal = static_cast<gpio::InSignal>(signal0 + i);
                merged = true;
                break;
            }
        }
        if (!merged) {
            pins[n++] = gpio::input(C.in[i]);
            pins[n - 1].has_in_signal = true;
            pins[n - 1].in_signal = static_cast<gpio::InSignal>(signal0 + i);
        }
    }
    return pins;
}

/// How many entries of pin_list are used (an input on an output's pad shares its entry).
template <DedicGpioConfig C>
[[nodiscard]] consteval std::size_t pin_count() {
    std::size_t n = C.outputs;
    for (unsigned i = 0; i < C.inputs; ++i) {
        bool shared = false;
        for (unsigned k = 0; k < C.outputs; ++k) {
            shared = shared || C.out[k] == C.in[i];
        }
        n += shared ? 0 : 1;
    }
    return n;
}

template <DedicGpioConfig C>
[[nodiscard]] consteval auto pins() {
    constexpr auto all = pin_list<C>();
    std::array<gpio::PinConfig, pin_count<C>()> used{};
    for (std::size_t i = 0; i < used.size(); ++i) {
        used[i] = all[i];
    }
    return used;
}

namespace detail {
inline constexpr std::uintptr_t cpu_peri_clk_en = 0x600C'0008, cpu_peri_rst_en = 0x600C'000C;
inline constexpr std::uint32_t gate = 1u << 7;
inline volatile std::uint32_t& at(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }
}  // namespace detail

}  // namespace dedic_gpio

template <DedicGpioConfig Config>
class DedicatedGpio {
    static_assert(Config.outputs <= 8 && Config.inputs <= 8, "dedicated GPIO: eight channels each way");
    static constexpr std::uint32_t out_mask = (1u << Config.outputs) - 1;

public:
    /// Clock on, out of reset, outputs low, the pads to the channels.
    static void init() noexcept {
        using namespace dedic_gpio::detail;
        at(cpu_peri_clk_en) = at(cpu_peri_clk_en) | gate;
        at(cpu_peri_rst_en) = at(cpu_peri_rst_en) & ~gate;
        write_all(0);
        gpio::configure<dedic_gpio::pins<Config>()>();
    }

    /// The channels in `mask` to the bits of `value`; the others keep their level.
    [[gnu::always_inline]] static void write(std::uint32_t mask, std::uint32_t value) noexcept {
        asm volatile("ee.wr_mask_gpio_out %0, %1" : : "r"(value), "r"(mask & out_mask));
    }
    /// All output channels at once (bit n = channel n).
    [[gnu::always_inline]] static void write_all(std::uint32_t value) noexcept {
        asm volatile("wur.gpio_out %0" : : "r"(value & out_mask));
    }
    /// What the output channels drive.
    [[nodiscard, gnu::always_inline]] static std::uint32_t read_out() noexcept {
        std::uint32_t v;
        asm volatile("rur.gpio_out %0" : "=r"(v));
        return v & out_mask;
    }
    /// The input channels' levels (bit n = channel n).
    [[nodiscard, gnu::always_inline]] static std::uint32_t read_in() noexcept {
        std::uint32_t v;
        asm volatile("ee.get_gpio_in %0" : "=r"(v));
        return v & ((1u << Config.inputs) - 1);
    }
};

}  // namespace rtos::port::esp32s3
