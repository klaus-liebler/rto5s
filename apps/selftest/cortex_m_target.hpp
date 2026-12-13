// SPDX-License-Identifier: EUPL-1.2
//
// The part of the self-test target that every Cortex-M chip shares: software-triggered spare
// interrupts through the NVIC, the fault status registers, the DWT cycle counter. Included at the
// end of a Cortex-M target's selftest_target.hpp (after Port and spare_irqs).
#pragma once

#include <cstdint>

#include "rtos/port/cortex_m/cycle_counter.hpp"
#include "rtos/port/cortex_m/registers.hpp"

namespace target {

/// The class of a spare interrupt: kernel-aware (masked by the kernel lock, may take it) or
/// zero-latency (never masked, lock-free services only).
enum class IrqClass { kernel_aware, zero_latency };

/// Pends spare interrupt `index` at NVIC priority 6 (kernel-aware) or 1 (zero-latency).
inline void trigger(unsigned index, IrqClass irq_class) noexcept {
    namespace cm = rtos::port::cortex_m;
    const unsigned n = spare_irqs[index];
    cm::nvic::ipr(n) = Port::priority(irq_class == IrqClass::zero_latency ? 1 : 6);
    cm::nvic::enable(n);
    cm::nvic::pend(n);
}

inline void print_fault_registers() noexcept {
    namespace cm = rtos::port::cortex_m;
    print(" CFSR=");
    print_hex(cm::scb::CFSR::read());
    print(" HFSR=");
    print_hex(cm::scb::HFSR::read());
}

inline void interrupts_off() noexcept { __asm volatile("cpsid i" ::: "memory"); }

[[noreturn]] inline void halt() noexcept {
    for (;;) {
        __asm volatile("wfi");
    }
}

/// DWT_CYCCNT; false if the core has no cycle counter.
inline bool cycle_counter_enable() noexcept { return rtos::port::cortex_m::CycleCounter::enable(); }
inline std::uint32_t cycle_count() noexcept { return rtos::port::cortex_m::CycleCounter::now(); }

}  // namespace target
