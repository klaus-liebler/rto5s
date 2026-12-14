// SPDX-License-Identifier: MIT
//
// ESP32-S3 ULP-RISC-V coprocessor, from the main CPU: load a program into the RTC slow memory and
// let the ULP timer start it periodically - also while the chip sleeps (light or deep), where it
// can wake the main CPU. Programs are C for riscv32 (port/esp32s3/ulp, rtos_esp32s3_ulp_program in
// CMake), which generates rtos_ulp_<name>.hpp: the image and its variables' addresses.
//
//   ulp::load(rtos_ulp::counter::image);
//   ulp::var<std::uint32_t>(rtos_ulp::counter::address::input) = 7;
//   ulp::run(1000);  // every 1000 RTC_SLOW ticks
//
// Each run starts at the reset vector and ends with rtos_ulp_halt() (DONE: the coprocessor is
// reset, its timer counts the next period). The program's .data and .bss stay between runs.
// ESP-IDF v6.0: ulp/ulp_riscv/ulp_riscv.c (ulp_riscv_load_binary, ulp_riscv_config_and_run for the
// ESP32-S3, ulp_riscv_timer_stop), ulp/ulp_common/ulp_common.c (ulp_set_wakeup_period), register
// fields from soc/esp32s3/register/soc/rtc_cntl_reg.h.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>

extern "C" void ets_delay_us(std::uint32_t us);

namespace rtos::port::esp32s3::ulp {

namespace reg {
inline constexpr std::uintptr_t rtc_cntl = 0x6000'8000;
inline constexpr std::uintptr_t ulp_cp_timer = rtc_cntl + 0xFC, ulp_cp_ctrl = rtc_cntl + 0x100,
                                cocpu_ctrl = rtc_cntl + 0x104, ulp_cp_timer_1 = rtc_cntl + 0x134,
                                int_clr = rtc_cntl + 0x4C, int_raw = rtc_cntl + 0x44;
// ULP_CP_TIMER
inline constexpr std::uint32_t slp_timer_en = 1u << 31;
// ULP_CP_CTRL
inline constexpr std::uint32_t force_start_top = 1u << 30;
// COCPU_CTRL
inline constexpr std::uint32_t clk_fo = 1u << 0, shut_reset_en = 1u << 22, sel = 1u << 23,
                               done_force = 1u << 24, done = 1u << 25, clkgate_en = 1u << 27;
// ULP_CP_TIMER_1: SLP_CYCLE [31:8]
inline constexpr std::uint32_t slp_cycle_shift = 8, slp_cycle_max = 0xFF'FFFF;
// INT_RAW / INT_CLR
inline constexpr std::uint32_t ulp_cp_int = 1u << 5, cocpu_int = 1u << 13, cocpu_trap_int = 1u << 17;
}  // namespace reg

/// The RTC slow memory, the coprocessor's address 0.
inline constexpr std::uintptr_t rtc_slow_mem = 0x5000'0000;
/// What a program may use (port/esp32s3/ulp/ulp.ld; ESP-IDF's ULP_COPROC_RESERVE_MEM default).
inline constexpr std::size_t reserve = 4096;

namespace detail {
inline volatile std::uint32_t& at(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }
}  // namespace detail

/// A variable of the loaded program (its address from the generated header).
template <class T>
[[nodiscard]] inline volatile T& var(std::uintptr_t address) noexcept {
    return *reinterpret_cast<volatile T*>(address);
}

/// Stops the ULP timer: the current run (if any) finishes, no new one starts.
inline void stop() noexcept { detail::at(reg::ulp_cp_timer) = detail::at(reg::ulp_cp_timer) & ~reg::slp_timer_en; }

/// Copies `program` to the RTC slow memory and zeroes the rest of the reserved area (its .bss).
/// Stop the coprocessor first if it ran.
inline void load(std::span<const std::uint8_t> program) noexcept {
    contract_assert(program.size() <= reserve);
    auto* base = reinterpret_cast<volatile std::uint32_t*>(rtc_slow_mem);
    for (std::size_t i = 0; i < reserve / 4; ++i) {
        std::uint32_t w = 0;
        if (4 * i < program.size()) {
            std::memcpy(&w, program.data() + 4 * i, program.size() - 4 * i < 4 ? program.size() - 4 * i : 4);
        }
        base[i] = w;
    }
}

/// Starts the program every `period_ticks` RTC_SLOW ticks (ulp_set_wakeup_period, then
/// ulp_riscv_config_and_run with the timer as the wake-up source). The clock must be the
/// configured one (ets_delay_us).
inline void run(std::uint32_t period_ticks) noexcept {
    using namespace reg;
    using detail::at;
    contract_assert(period_ticks >= 1 && period_ticks <= slp_cycle_max);
    at(ulp_cp_timer_1) = (at(ulp_cp_timer_1) & 0xFF) | period_ticks << slp_cycle_shift;
    at(cocpu_ctrl) = at(cocpu_ctrl) | shut_reset_en;  // reset the coprocessor when powered on
    at(cocpu_ctrl) = at(cocpu_ctrl) | clk_fo;         // its trap signal has no stable reset value
    at(ulp_cp_timer) = at(ulp_cp_timer) & ~slp_timer_en;
    ets_delay_us(20);                                 // at least one RTC_SLOW cycle
    at(cocpu_ctrl) = at(cocpu_ctrl) | done_force;     // the RISC-V signals DONE
    at(cocpu_ctrl) = at(cocpu_ctrl) | clkgate_en;
    at(ulp_cp_ctrl) = at(ulp_cp_ctrl) & ~force_start_top;
    at(ulp_cp_timer) = at(ulp_cp_timer) | slp_timer_en;
    at(cocpu_ctrl) = at(cocpu_ctrl) & ~sel;           // the timer starts the RISC-V, not the FSM
    ets_delay_us(20);
    at(int_clr) = cocpu_int | cocpu_trap_int | ulp_cp_int;
}

/// Whether the coprocessor trapped (illegal instruction, bus error): INT_RAW.COCPU_TRAP.
[[nodiscard]] inline bool trapped() noexcept { return (detail::at(reg::int_raw) & reg::cocpu_trap_int) != 0; }

}  // namespace rtos::port::esp32s3::ulp
