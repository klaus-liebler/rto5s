// SPDX-License-Identifier: MIT
//
// ARM Cortex-M4 (ARMv7E-M, FPv4-SP) implementation of rtos::CpuPort. The Cortex-M7 runs it
// unchanged (cm7/port.hpp: same ARMv7-M exception model and FP frame).
//
// Everything but the context switch is the Cortex-M core both ports share (cortex_m/core.hpp:
// BASEPRI kernel lock, PendSV, SysTick, FPU stacking (not lazy here: erratum 776924), the initial thread frame).
// Differences to the Cortex-M33 port:
// * No stack limit register (PSPLIM is ARMv8-M). Instead an MPU region guards the end of the
//   running thread's stack (cm4/stack_guard.hpp, rto5s_config::port::stack_guard): an overflow
//   raises MemManage. A stack frame that jumps over the 32 bytes, a core without MPU and the guard
//   configured off leave the kernel's check: the saved SP against the stack's lower end at every
//   context switch (contract), which catches overflows that are still there when the thread is
//   switched out - size the stacks from the deepest call path.
// * No security states: the EXC_RETURN of a fresh thread is the one the start-up SVC sees,
//   with PSP selected (0xFFFFFFFD).
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <type_traits>

#include "rtos/app_config.hpp"
#include "rtos/kernel/port.hpp"
#include "rtos/port/cm4/stack_guard.hpp"
#include "rtos/port/cortex_m/core.hpp"
#include "rtos/port/cortex_m/cycle_counter.hpp"
#include "rtos/port/cortex_m/fault_record.hpp"
#include "rtos/port/cortex_m/registers.hpp"


extern "C" {
/// Initial PSP of the first thread, consumed by SVC_Handler.
extern std::uint32_t rtos_port_start_sp;
/// Starts the first thread (port.cpp); never returns.
[[noreturn]] void rtos_port_start_first_thread(void* sp) noexcept;
}

namespace rtos::port::cm4 {

// The core registers and the cycle counter of the Cortex-M family (cm4::nvic, cm4::CycleCounter, ...).
using namespace cortex_m;

/// No lazy FP stacking: Arm erratum 776924 (ES0431 2.1.2, VDIV/VSQRT and very short ISRs), see
/// cortex_m/core.hpp.
using Core = cortex_m::CoreServices<config::port::nvic_priority_bits, config::port::kernel_interrupt_priority, /*LazyFpStacking*/ false>;
inline constexpr std::uint32_t kernel_basepri = Core::kernel_basepri;
inline constexpr std::uint32_t lowest_priority = Core::lowest_priority;
inline constexpr unsigned no_mpu = ~0u;

/// The ARMv7-M port. `GuardRegion`: the MPU region of the stack guard, the highest one the core
/// has (it wins over the board's static regions); no_mpu: the core has none.
template <unsigned GuardRegion>
struct Armv7mPort : Core {
    static constexpr bool stack_guard = config::port::stack_guard && GuardRegion != no_mpu;

    /// Software frame (r4-r11, EXC_RETURN) 36 B + extended HW frame 104 B
    /// + s16-s31 64 B = 204 B worst case per switch, plus margin for the entry call; and the guard.
    static constexpr std::size_t min_stack_bytes = 256 + (stack_guard ? StackGuard::max_stack_bytes : 0);

    static constexpr unsigned guard_region = GuardRegion;

    /// The lowest usable address of a stack that starts at `bottom` (rtos::StackGuardingPort).
    [[nodiscard]] static constexpr std::uintptr_t stack_limit(std::uintptr_t bottom) noexcept
        requires(stack_guard)
    {
        return StackGuard::stack_limit(bottom);
    }

    /// Switch hook: the thread whose stack ends at `limit` runs next.
    static void thread_selected([[maybe_unused]] std::uintptr_t limit) noexcept {
        if constexpr (stack_guard) {
            StackGuard::select(GuardRegion, limit);
        }
    }

    static void start_first_thread(void* sp, [[maybe_unused]] std::uintptr_t limit) noexcept {
        if constexpr (stack_guard) {
            StackGuard::start(GuardRegion, limit);
        }
        rtos_port_start_first_thread(sp);
    }
};

/// The Cortex-M4 of the STM32 has 8 MPU regions.
using Cm4Port = Armv7mPort<7>;

static_assert(rtos::CpuPort<Cm4Port>);

}  // namespace rtos::port::cm4

/// Connects one kernel instance to the port's exception handlers. Use exactly once
/// in the application, at namespace scope:  RTOS_CM4_BIND_KERNEL(my_kernel)
///
/// rtos_port_switch is called from the PendSV assembly; it moves the stack guard to the next
/// thread's stack and returns its PSP.
#define RTOS_CM4_BIND_KERNEL(kernel_object)                                                       \
    RTOS_CORTEX_M_BIND_FAULT_RECORD(kernel_object)                                                \
    extern "C" [[gnu::used]] void* rtos_port_switch(void* sp) noexcept {                          \
        RTOS_CORTEX_M_KEEP_FAULT_RECORD()                                                         \
        auto& next = (kernel_object).switch_context(sp);                                          \
        std::remove_cvref_t<decltype(kernel_object)>::PortType::thread_selected(next.stack_limit); \
        return next.sp;                                                                           \
    }                                                                                             \
    extern "C" void SysTick_Handler() noexcept { (kernel_object).tick(); }
