// SPDX-License-Identifier: MIT
//
// Xtensa LX7 (ESP32-S3 core configuration) implementation of rtos::CpuPort.
//
// Design (docs/esp32s3.md, stage 2; the assembly is in src/interrupts.S):
// * Kernel lock = interrupt level 2 (RSIL), the analogue of BASEPRI. Interrupt levels 1 and 2 are
//   kernel-aware, level 3 is zero-latency: never masked by the kernel, C++ allowed (it is still
//   EXCM_LEVEL, i.e. masked while exception code runs, so it never interrupts a window handler),
//   lock-free kernel services only. Levels 4, 5 and NMI are for assembly handlers only.
// * Kernel priority indices (Kernel::notify_from_isr<IrqLevel>, 0 = most urgent, like the NVIC):
//   index 0 = level 3, 1 = level 2, 2 = level 1; kernel_priority = 1.
// * A suspended thread is a pointer to its interrupt frame (frame.h). Every level-1 interrupt
//   spills the interrupted thread's register windows to its stack, so a context switch is the
//   exchange of that pointer at the end of the level-1 dispatch. The deferred switch
//   (request_context_switch) is the level-1 software interrupt 7, the analogue of PendSV.
// * Tick: CCOMPARE0 (internal timer interrupt 6, level 1) counting CPU cycles.
// * No stack limit register: the kernel checks the saved frame pointer against the stack's lower
//   end at every switch (contract) - size stacks from the deepest path; a frame needs 176 bytes.
// * The FPU is enabled for every context and always saved (f0..f15, FCR, FSR: 18 words per
//   interrupt). The ESP32-S3's PIE/SIMD unit (coprocessor 3) stays disabled: using it traps.
#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <span>

#include "rtos/kernel/port.hpp"
#include "rtos/port/xtensa/core.hpp"
#include "rtos/port/xtensa/frame.h"

extern "C" {
/// Trap for a thread function that returns (never happens: the kernel trampoline terminates
/// threads). Lands here only on a corrupted stack.
[[noreturn]] void rtos_port_thread_return_trap() noexcept;
[[noreturn]] void rtos_xtensa_start_first(void* frame) noexcept;
/// Per core: nesting depth of the C++ interrupt dispatch (0 = thread context).
extern std::uint32_t rtos_xtensa_isr_nesting[RTOS_XT_NUM_CORES];
/// Per core: CPU cycles per tick (XtensaPort::configure), used by the CCOMPARE0 handler.
extern std::uint32_t rtos_xtensa_tick_period[RTOS_XT_NUM_CORES];
/// The interrupt stacks (interrupts.S), RTOS_XT_ISR_STACK_SIZE per core.
extern char rtos_xtensa_isr_stack[];
}

namespace rtos::port::xtensa {

static_assert(RTOS_XT_EXCM_LEVEL == excm_level, "frame.h and core.hpp disagree on EXCM_LEVEL");
static_assert(RTOS_XT_ISR_STACK_SIZE == 4096, "interrupts.S tests 'on the interrupt stack' with a 12-bit shift");
static_assert(RTOS_XT_SWITCH_INT == int_software1);
static_assert(RTOS_XT_NUM_CORES == num_cores);

/// This core's interrupt stack into MISC0/MISC1 (interrupts.S): call on each core at start-up,
/// before it enables an interrupt.
inline void init_core_isr_stack() noexcept {
    const auto top = reinterpret_cast<std::uintptr_t>(rtos_xtensa_isr_stack) + (core_id() + 1) * RTOS_XT_ISR_STACK_SIZE;
    write_misc0(static_cast<std::uint32_t>(top));
    write_misc1(static_cast<std::uint32_t>(top - 16 - RTOS_XT_FRAME_SIZE));
}
static_assert(RTOS_XT_FRAME_SIZE % 16 == 0 && RTOS_XT_FRAME_F(15) + 4 == RTOS_XT_FRAME_SIZE);

/// Interrupt level of each CPU interrupt (core-isa.h XCHAL_INTn_LEVEL).
inline constexpr std::array<std::uint8_t, num_interrupts> int_level{
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 3, 1, 1, 7, 3, 5, 1, 1, 2, 2, 2, 3, 3, 4, 4, 5, 3, 4, 3, 4, 5};
/// CPU interrupts that are cleared through INTCLEAR (edge, software; core-isa.h XCHAL_INTn_TYPE).
/// Timer interrupts are cleared by writing their CCOMPARE, level interrupts at their source.
inline constexpr std::uint32_t intclear_mask = (1u << 7) | (1u << 10) | (1u << 22) | (1u << 28) | (1u << 29) | (1u << 30);

[[nodiscard]] consteval std::uint32_t level_mask(unsigned level) {
    std::uint32_t mask = 0;
    for (unsigned n = 0; n < num_interrupts; ++n) {
        if (int_level[n] == level) {
            mask |= 1u << n;
        }
    }
    return mask;
}

/// Enables CPU interrupt `n` (INTENABLE, read-modify-write under the highest C++ level).
inline void enable_interrupt(unsigned n) noexcept {
    std::uint32_t ps;
    __asm volatile("rsil %0, 3" : "=r"(ps)::"memory");
    write_intenable(read_intenable() | (1u << n));
    __asm volatile("wsr %0, ps \n rsync" ::"r"(ps) : "memory");
}
inline void disable_interrupt(unsigned n) noexcept {
    std::uint32_t ps;
    __asm volatile("rsil %0, 3" : "=r"(ps)::"memory");
    write_intenable(read_intenable() & ~(1u << n));
    __asm volatile("wsr %0, ps \n rsync" ::"r"(ps) : "memory");
}

struct XtensaPort {
    /// A kernel instance runs on one core. Two cores run two instances (AMP, RTOS_XTENSA_BIND_KERNELS):
    /// the port's state (interrupt stack, nesting, tick period) is per core already.
    static constexpr bool single_core = true;

    using LockState = std::uint32_t;

    /// Frame (176 B) + base save area + the entry frames of a thread function and the kernel calls.
    static constexpr std::size_t min_stack_bytes = 512;

    /// Kernel priority indices: 0 = level 3 (zero-latency), 1 = level 2, 2 = level 1.
    static constexpr unsigned priority_levels = 3;
    static constexpr unsigned kernel_priority = 1;
    /// The interrupt level of kernel priority index `index`.
    [[nodiscard]] static constexpr std::uint8_t priority(unsigned index) noexcept {
        return static_cast<std::uint8_t>(RTOS_XT_EXCM_LEVEL - index);
    }
    static_assert(RTOS_XT_EXCM_LEVEL - kernel_priority == RTOS_XT_KERNEL_LEVEL);

    static LockState lock() noexcept {
        std::uint32_t previous;
        __asm volatile("rsil %0, %1" : "=r"(previous) : "i"(RTOS_XT_KERNEL_LEVEL) : "memory");
        return previous;
    }
    static void unlock(LockState previous) noexcept { __asm volatile("wsr %0, ps \n rsync" ::"r"(previous) : "memory"); }

    static void request_context_switch() noexcept { write_intset(1u << RTOS_XT_SWITCH_INT); }

    static bool in_isr() noexcept { return __atomic_load_n(&rtos_xtensa_isr_nesting[core_id()], __ATOMIC_RELAXED) != 0; }

    /// Thread context or a handler of level 1 or 2 (also a thread that holds the lock: level 2).
    static bool may_lock() noexcept { return (read_ps() & ps::intlevel_mask) <= RTOS_XT_KERNEL_LEVEL; }

    static std::uint32_t cycle_count() noexcept { return read_ccount(); }

    static void idle_wait() noexcept { __asm volatile("waiti 0" ::: "memory"); }

    static void park() noexcept {
        for (;;) {
            __asm volatile("waiti 0");
        }
    }

    /// Initial frame: resumed like an interrupted context whose next instruction is `entry`'s
    /// ENTRY, as if called with CALL4 from a window whose a1 is the top of the stack:
    /// PS.CALLINC = 1, the arguments in a6/a7 (the callee's a2/a3), the return address in a4
    /// (top two bits = 01: CALL4).
    static void* init_stack(std::span<std::byte> stack, PortEntry entry, void* a0, void* a1) noexcept {
        const auto top = (reinterpret_cast<std::uintptr_t>(stack.data()) + stack.size()) & ~std::uintptr_t{15};
        auto* frame = reinterpret_cast<std::uint32_t*>(top - 16 - RTOS_XT_FRAME_SIZE);
        for (std::size_t i = 0; i < RTOS_XT_FRAME_SIZE / 4; ++i) {
            frame[i] = 0;
        }
        const auto word = [](auto* p) { return static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(p)); };
        frame[RTOS_XT_FRAME_PC / 4] = word(entry);
        frame[RTOS_XT_FRAME_PS / 4] =
            RTOS_XT_PS_UM | RTOS_XT_PS_WOE | RTOS_XT_PS_EXCM | RTOS_XT_PS_CALLINC(1) | RTOS_XT_PS_INTLEVEL(0);
        frame[RTOS_XT_FRAME_AR(1) / 4] = static_cast<std::uint32_t>(top);
        frame[RTOS_XT_FRAME_AR(4) / 4] = (word(&rtos_port_thread_return_trap) & 0x3FFF'FFFFu) | 0x4000'0000u;
        frame[RTOS_XT_FRAME_AR(6) / 4] = word(a0);
        frame[RTOS_XT_FRAME_AR(7) / 4] = word(a1);
        return frame;
    }

    /// `limit` is unused: no stack limit register.
    [[noreturn]] static void start_first_thread(void* sp, std::uintptr_t /*limit*/) noexcept { rtos_xtensa_start_first(sp); }

    /// Tick from CCOMPARE0 every `core_clock_hz / tick_hz` cycles; enables the tick and the
    /// switch interrupt. Call once from main() before Kernel::start().
    static void configure(std::uint32_t core_clock_hz, std::uint32_t tick_hz) noexcept {
        rtos_xtensa_tick_period[core_id()] = core_clock_hz / tick_hz;
        write_ccompare0(read_ccount() + rtos_xtensa_tick_period[core_id()]);
        enable_interrupt(int_timer0);
        enable_interrupt(RTOS_XT_SWITCH_INT);
    }
};

static_assert(rtos::CpuPort<XtensaPort>);

/// The CCOMPARE0 tick: the next compare one period later (writing CCOMPARE0 clears the interrupt);
/// if the handler came too late for that, one period from now (the lost ticks are not repeated).
inline void tick_rearm() noexcept {
    const std::uint32_t period = rtos_xtensa_tick_period[core_id()];
    const std::uint32_t next = read_ccompare0() + period;
    if (static_cast<std::int32_t>(next - read_ccount()) > 0) {
        write_ccompare0(next);
    } else {
        write_ccompare0(read_ccount() + period);
    }
}

}  // namespace rtos::port::xtensa

/// Two cores (AMP, esp32s3/app_cpu.hpp), one kernel instance each: core 0's and core 1's. Use
/// instead of RTOS_XTENSA_BIND_KERNEL, exactly once, at namespace scope.
#define RTOS_XTENSA_BIND_KERNELS(kernel_core0, kernel_core1)                                                 \
    extern "C" void* rtos_port_switch(void* sp) noexcept {                                                   \
        return ::rtos::port::xtensa::core_id() == 0 ? (kernel_core0).switch_context(sp).sp                   \
                                                    : (kernel_core1).switch_context(sp).sp;                  \
    }                                                                                                        \
    extern "C" void rtos_xtensa_irq_6() noexcept {                                                           \
        ::rtos::port::xtensa::tick_rearm();                                                                  \
        if (::rtos::port::xtensa::core_id() == 0) {                                                          \
            (kernel_core0).tick();                                                                           \
        } else {                                                                                             \
            (kernel_core1).tick();                                                                           \
        }                                                                                                    \
    }

/// Connects one kernel instance to the port. Use exactly once in the application, at namespace
/// scope:  RTOS_XTENSA_BIND_KERNEL(my_kernel)
#define RTOS_XTENSA_BIND_KERNEL(kernel_object)                                                               \
    extern "C" void* rtos_port_switch(void* sp) noexcept { return (kernel_object).switch_context(sp).sp; }   \
    extern "C" void rtos_xtensa_irq_6() noexcept {                                                           \
        ::rtos::port::xtensa::tick_rearm();                                                                  \
        (kernel_object).tick();                                                                              \
    }
