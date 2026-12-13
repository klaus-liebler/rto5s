// SPDX-License-Identifier: MIT
//
// Self-test, the ESP32-S3 part: kernel binding, spare interrupts through the interrupt matrix,
// fault registers.
#include <cstdint>

#include "rtos/port/esp32s3/registers.hpp"
#include "rtos/port/xtensa/port.hpp"
#include "selftest.hpp"

RTOS_XTENSA_BIND_KERNEL(kernel)

namespace {
namespace s3 = rtos::port::esp32s3;
namespace xt = rtos::port::xtensa;

// ---- window regression test (see target_tests) ----
volatile bool window_test = false;  // the spare interrupts run window_isr instead of the kernel tests' handlers
volatile std::uint32_t isr_sink = 0;

/// A call chain whose frames are live in the register file when the interrupt comes (CALL8/CALL12
/// windows: several values stay live across each call).
[[gnu::noinline]] std::uint32_t chain(unsigned depth, std::uint32_t a, std::uint32_t b, bool interrupt) noexcept;

/// A handler with a deep chain of its own: its windows overflow the interrupted ones.
[[gnu::noinline]] std::uint32_t isr_chain(unsigned depth, std::uint32_t x) noexcept {
    asm volatile("" ::: "memory");
    return depth == 0 ? x : isr_chain(depth - 1, x * 3u + 1u) + depth;
}

void window_isr() noexcept { isr_sink = isr_chain(12, isr_sink); }

std::uint32_t chain(unsigned depth, std::uint32_t a, std::uint32_t b, bool interrupt) noexcept {
    const std::uint32_t c = a * 7u + b;
    const std::uint32_t d = b ^ (a << 3);
    const std::uint32_t e = c + d * 5u;
    std::uint32_t r;
    if (depth == 0) {
        if (interrupt) {
            target::trigger(0, target::IrqClass::zero_latency);  // level 3
            target::trigger(1, target::IrqClass::kernel_aware);  // level 2
            ::kernel.sleep(1);                                   // level 1 with a context switch
        }
        r = c ^ d ^ e;
    } else {
        r = chain(depth - 1, c, e, interrupt);
    }
    asm volatile("" ::: "memory");
    return r + a + b + c + d + e + depth;  // every value used after the call: kept in the window
}

/// Every raised spare source that drives CPU interrupt `cpu_int`: cleared, then its test handler.
void spare_sources(unsigned cpu_int) noexcept {
    for (unsigned i = 0; i < target::spare_irqs.size(); ++i) {
        if (s3::intmatrix::map(target::spare_irqs[i]) == cpu_int && (s3::cpu_intr_from_cpu(i) & 1u) != 0) {
            s3::cpu_intr_from_cpu(i) = 0;  // level source: deasserted before the handler returns
            if (window_test) {
                window_isr();
            } else {
                selftest::spare_irq(i);
            }
        }
    }
}
}  // namespace

namespace target {

void trigger(unsigned index, IrqClass irq_class) noexcept {
    const unsigned cpu_int = irq_class == IrqClass::zero_latency ? zero_latency_int : kernel_aware_int;
    s3::intmatrix::map(spare_irqs[index]) = cpu_int;
    xt::enable_interrupt(cpu_int);
    s3::cpu_intr_from_cpu(index) = 1;
}

void print_fault_registers() noexcept {
    print(" EXCCAUSE=");
    print_dec(xt::read_exccause());
    print(" EPC1=");
    print_hex(xt::read_epc1());
    print(" EXCVADDR=");
    print_hex(xt::read_excvaddr());
}

}  // namespace target

// Regression test for the register-window spill of the interrupt entries (interrupts.S): a thread
// deep in a call chain is interrupted at levels 3, 2 and 1 (with a context switch), and every
// handler runs on the interrupt stack with a deep call chain of its own. The combination that
// broke it: the windowed ABI stores a caller's a0..a3 16 bytes below its callee's stack pointer
// when the caller's window overflows, the entries moved a1 to the frame / the interrupt stack
// before the older windows were spilled, and the handlers' own calls then overflowed the thread's
// caller window relative to that a1. The thread later returned to that caller with a0..a3 read
// from below its real stack pointer: garbage (crash, or a wrong sum).
void selftest::target_tests() {
    const std::uint32_t expected = chain(14, 1, 2, false);
    window_test = true;
    const std::uint32_t got = chain(14, 1, 2, true);
    window_test = false;
    report("register windows survive interrupts at levels 1-3", got == expected && isr_sink != 0);
}

extern "C" {
void rtos_xtensa_irq_19() noexcept { spare_sources(target::kernel_aware_int); }
void rtos_xtensa_irq_23() noexcept { spare_sources(target::zero_latency_int); }
}
