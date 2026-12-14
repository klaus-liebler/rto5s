// SPDX-License-Identifier: MIT
//
// C++ side of the Xtensa LX7 interrupt entries (interrupts.S): the dispatch of the CPU interrupts
// of levels 1..3 to their handlers and the context switch at the end of level 1.
//
// Handlers: CPU interrupt n calls the extern "C" function rtos_xtensa_irq_<n>. Every one is weak and
// reports an unhandled interrupt; a driver or the application defines the ones it enables (a
// peripheral reaches a CPU interrupt through the chip's interrupt matrix). Interrupt 6 is the tick
// and 7 the context switch (RTOS_XTENSA_BIND_KERNEL).
#include <bit>
#include <cstdint>

#include "rtos/port/xtensa/port.hpp"

namespace xt = rtos::port::xtensa;

extern "C" {

std::uint32_t rtos_xtensa_isr_nesting[RTOS_XT_NUM_CORES] = {};
std::uint32_t rtos_xtensa_tick_period[RTOS_XT_NUM_CORES] = {};

[[noreturn]] void rtos_xtensa_fatal(std::uint32_t vector, std::uint32_t exccause, std::uint32_t epc1,
                                    std::uint32_t excvaddr) noexcept;

[[noreturn]] void rtos_port_thread_return_trap() noexcept { rtos_xtensa_fatal(11, 0, 0, 0); }

/// No kernel bound (start-up tests): the switch interrupt resumes the interrupted context.
[[gnu::weak]] void* rtos_port_switch(void* sp) noexcept { return sp; }

[[noreturn, gnu::noinline]] static void unhandled(unsigned n) noexcept { rtos_xtensa_fatal(100 + n, 0, 0, 0); }

#define RTOS_XT_WEAK_IRQ(n) \
    [[gnu::weak]] void rtos_xtensa_irq_##n() noexcept { unhandled(n); }
RTOS_XT_WEAK_IRQ(0) RTOS_XT_WEAK_IRQ(1) RTOS_XT_WEAK_IRQ(2) RTOS_XT_WEAK_IRQ(3) RTOS_XT_WEAK_IRQ(4)
RTOS_XT_WEAK_IRQ(5) RTOS_XT_WEAK_IRQ(6) RTOS_XT_WEAK_IRQ(8) RTOS_XT_WEAK_IRQ(9)
RTOS_XT_WEAK_IRQ(10) RTOS_XT_WEAK_IRQ(11) RTOS_XT_WEAK_IRQ(12) RTOS_XT_WEAK_IRQ(13) RTOS_XT_WEAK_IRQ(15)
RTOS_XT_WEAK_IRQ(17) RTOS_XT_WEAK_IRQ(18) RTOS_XT_WEAK_IRQ(19) RTOS_XT_WEAK_IRQ(20) RTOS_XT_WEAK_IRQ(21)
RTOS_XT_WEAK_IRQ(22) RTOS_XT_WEAK_IRQ(23) RTOS_XT_WEAK_IRQ(27) RTOS_XT_WEAK_IRQ(29)
#undef RTOS_XT_WEAK_IRQ

}  // extern "C"

namespace {

using Handler = void (*)() noexcept;

/// The handlers of the C++ levels; levels 4, 5 and NMI never reach C++ (nullptr).
constexpr std::array<Handler, xt::num_interrupts> handlers{
    rtos_xtensa_irq_0,  rtos_xtensa_irq_1,  rtos_xtensa_irq_2,  rtos_xtensa_irq_3,  rtos_xtensa_irq_4,
    rtos_xtensa_irq_5,  rtos_xtensa_irq_6,  nullptr /* 7: switch */, rtos_xtensa_irq_8, rtos_xtensa_irq_9,
    rtos_xtensa_irq_10, rtos_xtensa_irq_11, rtos_xtensa_irq_12, rtos_xtensa_irq_13, nullptr /* 14: NMI */,
    rtos_xtensa_irq_15, nullptr /* 16: level 5 */, rtos_xtensa_irq_17, rtos_xtensa_irq_18, rtos_xtensa_irq_19,
    rtos_xtensa_irq_20, rtos_xtensa_irq_21, rtos_xtensa_irq_22, rtos_xtensa_irq_23, nullptr, nullptr, nullptr,
    rtos_xtensa_irq_27, nullptr, rtos_xtensa_irq_29, nullptr, nullptr};

/// Runs the handlers of every pending, enabled interrupt of `level`; returns whether the switch
/// interrupt was among them (level 1 only).
template <unsigned Level>
bool run_handlers() noexcept {
    constexpr std::uint32_t mask = xt::level_mask(Level) & ~(Level == 1 ? 1u << RTOS_XT_SWITCH_INT : 0u);
    bool switch_requested = false;
    for (;;) {
        const std::uint32_t active = xt::read_interrupt() & xt::read_intenable();
        if constexpr (Level == 1) {
            if (active & (1u << RTOS_XT_SWITCH_INT)) {
                xt::write_intclear(1u << RTOS_XT_SWITCH_INT);
                switch_requested = true;
                continue;
            }
        }
        const std::uint32_t pending = active & mask;
        if (pending == 0) {
            return switch_requested;
        }
        const unsigned n = static_cast<unsigned>(std::countr_zero(pending));
        if ((1u << n) & xt::intclear_mask) {
            xt::write_intclear(1u << n);
        }
        handlers[n]();
    }
}

}  // namespace

extern "C" {

/// Level 1 (interrupts.S): the interrupted thread is `frame`, its windows are in memory. Returns the
/// frame to resume - the next thread's when the switch interrupt was pending.
[[gnu::used]] void* rtos_xtensa_dispatch_level1(void* frame) noexcept {
    std::uint32_t& nesting = rtos_xtensa_isr_nesting[xt::core_id()];
    ++nesting;
    if (run_handlers<1>()) {
        frame = rtos_port_switch(frame);
    }
    --nesting;
    return frame;
}

[[gnu::used]] void rtos_xtensa_dispatch_level2() noexcept {
    std::uint32_t& nesting = rtos_xtensa_isr_nesting[xt::core_id()];
    ++nesting;
    run_handlers<2>();
    --nesting;
}

[[gnu::used]] void rtos_xtensa_dispatch_level3() noexcept {
    std::uint32_t& nesting = rtos_xtensa_isr_nesting[xt::core_id()];
    ++nesting;
    run_handlers<3>();
    --nesting;
}

}  // extern "C"
