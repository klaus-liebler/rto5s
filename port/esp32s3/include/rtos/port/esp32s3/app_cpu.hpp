// SPDX-License-Identifier: MIT
//
// ESP32-S3 APP CPU (core 1) for asymmetric multiprocessing: core 1 runs its own kernel instance,
// the cores talk through shared memory (all internal SRAM is shared and uncached: rtos::Seqlock,
// rtos::SpscRing) and the software interrupt sources FROM_CPU_INTR0..3, which each core routes
// through its own interrupt matrix (intmatrix::map(source, core)).
//
//   alignas(16) std::array<std::byte, 4096> core1_stack;
//   void core1() noexcept { Port::configure(...); kernel1.create_thread(...); kernel1.start(); }
//   app_cpu::start(&core1, core1_stack);     // on core 0
//
// start() opens core 1's cache buses (code and constants in flash), takes it out of stall, clock
// gate and reset, and gives the ROM the entry (src/startup.cpp: rtos_esp32s3_entry_core1); core 1
// then sets its vectors, FPU and interrupt stack and calls `entry` on `stack`. start() returns
// once core 1 runs. The kernel binding for two cores: RTOS_XTENSA_BIND_KERNELS (port.hpp).
//
// Until then core 1 is parked: park(), called by the start-up (power.hpp), lets it run into
// `waiti 15` with every interrupt off. Core 1 in its reset state (held in reset, clock gate off)
// keeps the CPU clock of core 0 running in `waiti`: the clock stops only when both cores wait.
// Measured on the board at 240 MHz: docs/esp32s3-wifi-open.md.
//
// ESP-IDF v6.0: esp_system/port/cpu_start.c start_other_core / call_start_cpu1,
// hal/esp32s3/include/hal/cpu_utility_ll.h (clock and reset), cache_ll.h cache_ll_l1_enable_bus
// (core 1: ICACHE_SHUT_CORE1_BUS, DCACHE_SHUT_CORE0_BUS - the data bus names are swapped),
// esp_cpu_unstall (RTC_CNTL SW_STALL_APPCPU_C0/C1), register/soc/system_reg.h, esp32s3.rom.ld.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

extern "C" {
extern void (*volatile rtos_esp32s3_core1_entry)() noexcept;
extern volatile std::uint32_t rtos_esp32s3_core1_stack_top;
extern volatile std::uint32_t rtos_esp32s3_core1_up;
void rtos_esp32s3_entry_core1();
void rtos_esp32s3_park_core1();
void ets_set_appcpu_boot_addr(std::uint32_t address);
}

namespace rtos::port::esp32s3::app_cpu {

namespace reg {
inline constexpr std::uintptr_t core_1_control_0 = 0x600C'0000;  // SYSTEM_CORE_1_CONTROL_0_REG
inline constexpr std::uint32_t runstall = 1u << 0, clkgate_en = 1u << 1, reseting = 1u << 2;
inline constexpr std::uintptr_t rtc_options0 = 0x6000'8000;      // SW_STALL_APPCPU_C0 [1:0]
inline constexpr std::uintptr_t rtc_sw_cpu_stall = 0x6000'80BC;  // SW_STALL_APPCPU_C1 [25:20]
inline constexpr std::uint32_t stall_appcpu_c0 = 0x3u, stall_appcpu_c1 = 0x3Fu << 20;
inline constexpr std::uintptr_t icache_ctrl1 = 0x600C'4064;      // ICACHE_SHUT_CORE1_BUS [1]
inline constexpr std::uintptr_t dcache_ctrl1 = 0x600C'4004;      // DCACHE_SHUT_CORE0_BUS [0]: core 1's
inline constexpr std::uint32_t icache_shut_core1_bus = 1u << 1, dcache_shut_core1_bus = 1u << 0;
}  // namespace reg

using Entry = void (*)() noexcept;

namespace detail {
/// Takes core 1 out of stall and through a reset with its clock on; the ROM then runs it at
/// `address`. The old address is cleared first: the ROM would start a parked core there again.
inline void restart(void (*address)()) noexcept {
    const auto r = [](std::uintptr_t a) -> volatile std::uint32_t& { return *reinterpret_cast<volatile std::uint32_t*>(a); };
    ets_set_appcpu_boot_addr(0);
    r(reg::rtc_options0) = r(reg::rtc_options0) & ~reg::stall_appcpu_c0;
    r(reg::rtc_sw_cpu_stall) = r(reg::rtc_sw_cpu_stall) & ~reg::stall_appcpu_c1;
    r(reg::core_1_control_0) = r(reg::core_1_control_0) | reg::clkgate_en;
    r(reg::core_1_control_0) = r(reg::core_1_control_0) & ~reg::runstall;
    r(reg::core_1_control_0) = r(reg::core_1_control_0) | reg::reseting;
    r(reg::core_1_control_0) = r(reg::core_1_control_0) & ~reg::reseting;
    ets_set_appcpu_boot_addr(static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(address)));
}
}  // namespace detail

/// Parks core 1 in `waiti`, so that core 0's `waiti` stops the CPU clock. Once, at start-up.
inline void park() noexcept { detail::restart(&rtos_esp32s3_park_core1); }

/// Starts core 1 at `entry` on `stack` (any 16-byte aligned memory that stays reserved for it);
/// returns once core 1 runs. Call once, from core 0.
inline void start(Entry entry, std::span<std::byte> stack) noexcept {
    const auto r = [](std::uintptr_t a) -> volatile std::uint32_t& { return *reinterpret_cast<volatile std::uint32_t*>(a); };
    contract_assert(entry != nullptr && stack.size() >= 1024);
    rtos_esp32s3_core1_entry = entry;
    rtos_esp32s3_core1_stack_top =
        static_cast<std::uint32_t>((reinterpret_cast<std::uintptr_t>(stack.data()) + stack.size()) & ~std::uintptr_t{15});
    r(reg::icache_ctrl1) = r(reg::icache_ctrl1) & ~reg::icache_shut_core1_bus;
    r(reg::dcache_ctrl1) = r(reg::dcache_ctrl1) & ~reg::dcache_shut_core1_bus;
    detail::restart(&rtos_esp32s3_entry_core1);
    while (__atomic_load_n(&rtos_esp32s3_core1_up, __ATOMIC_ACQUIRE) == 0) {
    }
}

/// Whether core 1 has been started and runs its entry.
[[nodiscard]] inline bool running() noexcept { return __atomic_load_n(&rtos_esp32s3_core1_up, __ATOMIC_ACQUIRE) != 0; }

}  // namespace rtos::port::esp32s3::app_cpu
