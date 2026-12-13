// SPDX-License-Identifier: EUPL-1.2
//
// Self-test target: bare ESP32-S3 (Xtensa LX7, PRO CPU only), no board package. The console is
// UART0 as the ROM left it (115200 baud). The CPU runs at 240 MHz from the 480 MHz BBPLL
// (clock_init.hpp), set up first thing in init().
// Spare interrupts: the software sources FROM_CPU_INTR0..3, routed through the interrupt matrix to
// CPU interrupt 19 (level 2, kernel-aware) or 23 (level 3, zero-latency).
#pragma once

#include <array>
#include <cstdint>
#include <string_view>

#include "rtos/port/esp32s3/chip.hpp"
#include "rtos/port/esp32s3/clock.hpp"
#include "rtos/port/xtensa/port.hpp"

namespace target {

using Port = rtos::port::xtensa::XtensaPort;
inline constexpr rtos::port::esp32s3::clock::ClockTree clocks{};  // PLL 480 MHz, CPU 240 MHz, APB 80 MHz
inline constexpr std::uint32_t sysclk_hz = clocks.cpu_hz();
inline constexpr std::string_view name = "ESP32-S3 (bare chip, PRO CPU)";

/// The software interrupt sources FROM_CPU_INTR0..3.
inline constexpr std::array<unsigned, 4> spare_irqs{79, 80, 81, 82};

/// The clock tree (target.cpp).
void init() noexcept;
inline void print(std::string_view text) noexcept { rtos::port::esp32s3::console::write(text); }
inline void print_dec(std::uint32_t value) noexcept { rtos::port::esp32s3::console::write_dec(value); }
inline void print_hex(std::uint32_t value) noexcept { rtos::port::esp32s3::console::write_hex(value); }
inline void flush() noexcept { rtos::port::esp32s3::console::flush(); }
inline void led_toggle() noexcept {}

enum class IrqClass { kernel_aware, zero_latency };

/// CPU interrupts of the two classes (core-isa.h: 19 = level 2, 23 = level 3, both level-triggered).
inline constexpr unsigned kernel_aware_int = 19;
inline constexpr unsigned zero_latency_int = 23;
static_assert(rtos::port::xtensa::int_level[kernel_aware_int] == Port::priority(Port::kernel_priority));
static_assert(rtos::port::xtensa::int_level[zero_latency_int] == Port::priority(0));

/// Routes spare source `index` to the CPU interrupt of the class and raises it.
void trigger(unsigned index, IrqClass irq_class) noexcept;

void print_fault_registers() noexcept;

inline void interrupts_off() noexcept { __asm volatile("rsil a2, 15" ::: "a2", "memory"); }

[[noreturn]] inline void halt() noexcept {
    for (;;) {
        __asm volatile("waiti 15");
    }
}

/// CCOUNT always runs.
inline bool cycle_counter_enable() noexcept { return true; }
inline std::uint32_t cycle_count() noexcept { return rtos::port::xtensa::read_ccount(); }

}  // namespace target
