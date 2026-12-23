// SPDX-License-Identifier: MIT
//
// Self-test, what every Cortex-M target shares about faults: the four fault handlers, the stack
// protection and the fault record (cortex_m/fault_record.hpp).
//
// * The recoverable tests let a mechanism strike inside the running thread's own stack: the limit
//   (MPU guard, PSPLIM, MSPLIM) is raised to just below the current SP, a function uses more than
//   that, the handler records the fault, puts the limit back and returns; the instruction runs
//   again and succeeds. Nothing outside the stack is touched, on any platform.
// * The last test overflows a stack for good. Its handler is the port's (record, then a jump): the
//   record is written, the chip restarts, and the second run reads the record
//   first in its fault tests. (Below that stack lie 512 spare bytes, so the overflow does no
//   harm either where nothing stops it - then the test fails.)
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

#include "rtos/port/cortex_m/fault_record.hpp"
#include "selftest.hpp"

namespace selftest {
namespace {

namespace cm = rtos::port::cortex_m;
using Port = target::Port;
constexpr bool has_limit_registers = __ARM_ARCH >= 8;
/// The port guards the stacks with an MPU region (the core has an MPU). Deliberately not the
/// configuration: configured off, these tests fail.
template <class P>
constexpr bool has_mpu = [] {
    if constexpr (requires { P::guard_region; }) {
        return P::guard_region < 16;
    }
    return false;
}();

enum class Expect : std::uint32_t { nothing, undefined_instruction, thread_overflow, interrupt_overflow, restart };
volatile Expect expected = Expect::nothing;
volatile bool struck = false;
bool enforced = false;        // a recoverable test has seen the thread's limit strike
std::uintptr_t real_limit = 0;  // of the running thread, while a test has raised it

std::uint32_t process_sp() noexcept {
    std::uint32_t sp;
    __asm volatile("mrs %0, psp" : "=r"(sp));
    return sp;
}

/// The stack limit of the running thread, as a context switch would set it.
void set_thread_limit(std::uintptr_t limit) noexcept {
    kernel.current()->stack_limit = limit;
#if __ARM_ARCH >= 8
    __asm volatile("msr psplim, %0 \n isb" ::"r"(limit) : "memory");
#else
    if constexpr (has_mpu<Port>) {
        Port::thread_selected(limit);
        __asm volatile("isb" ::: "memory");
    }
#endif
}

[[gnu::noinline]] std::uint32_t use_stack() {
    std::array<volatile std::uint32_t, 80> buffer;
    for (auto& word : buffer) {
        word = 1;  // every word: the guard is 32 bytes somewhere in the middle
    }
    return buffer[0] + 2 * buffer[79];
}

void arm(Expect what) noexcept {
    cm::clear_last_fault();
    struck = false;
    expected = what;
}

/// The record of the fault that struck since arm(); forgets it.
std::optional<cm::FaultRecord> disarm() noexcept {
    expected = Expect::nothing;
    auto record = cm::last_fault();
    cm::clear_last_fault();
    return record;
}

// ---------------------------------------------------------------------------
// Fault record of an undefined instruction: who, where, with which stack pointer
// ---------------------------------------------------------------------------

[[gnu::naked, gnu::noinline]] void undefined_instruction() { __asm volatile("udf #0 \n bx lr"); }

void test_fault_record() {
    arm(Expect::undefined_instruction);
    const std::uint32_t sp = process_sp();
    undefined_instruction();
    const auto r = disarm();
    const auto pc = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(&undefined_instruction)) & ~1u;
    report("fault record: thread, PC, SP, status of an undefined instruction",
           struck && r && r->name() == "runner" && r->exception == 6 && r->frame_known() && r->pc == pc && r->sp == sp &&
               r->lr != 0 && (r->cfsr & cm::fault::cfsr_undefinstr) != 0 && !r->stack_overflow() && !r->in_interrupt());
    report("fault record: cleared", !cm::last_fault());
}

// ---------------------------------------------------------------------------
// The running thread's stack limit: MPU guard (Cortex-M4, M7) or PSPLIM (Cortex-M33)
// ---------------------------------------------------------------------------

void test_thread_limit(std::string_view name, std::string_view unsupported, std::uint32_t exception) {
    real_limit = kernel.current()->stack_limit;
    arm(Expect::thread_overflow);
    set_thread_limit((process_sp() - 192) & ~std::uintptr_t{31});
    const std::uint32_t used = use_stack();
    set_thread_limit(real_limit);
    const auto r = disarm();
    if (used == 3 && !struck) {
        report_unsupported(unsupported);
        return;
    }
    enforced = true;
    report(name, used == 3 && r && r->name() == "runner" && r->exception == exception && r->stack_overflow() &&
                     r->frame_known() && r->pc != 0 && !r->in_interrupt());
}

#if __ARM_ARCH < 8
template <class P>
bool guard_is_at_the_running_thread() noexcept {
    namespace mpu = rtos::port::cm4::mpu;
    const Kernel::Lock lock;  // a switch selects its region in RNR
    mpu::RNR::write(P::guard_region);
    return (mpu::CTRL::read() & mpu::ctrl_enable) != 0 && mpu::RASR::read() == rtos::port::cm4::StackGuard::rasr &&
           (mpu::RBAR::read() & ~0x1Fu) == kernel.current()->stack_limit - rtos::port::cm4::StackGuard::bytes;
}

volatile std::uint32_t idle_guard = 0;  // 1: at the idle thread's stack, 2: elsewhere

template <class P>
void test_guard() {
    if (rtos::port::cm4::StackGuard::regions() == 0) {
        report_unsupported("stack guard (no MPU)");
        return;
    }
    const bool here = guard_is_at_the_running_thread<P>();
    kernel.set_idle_hook([](void*) noexcept { idle_guard = guard_is_at_the_running_thread<P>() ? 1 : 2; }, nullptr);
    kernel.sleep(2);
    kernel.set_idle_hook(nullptr, nullptr);
    report("stack guard follows the running thread (idle thread included)",
           here && idle_guard == 1 && guard_is_at_the_running_thread<P>());
    // reading the guard is allowed: applications scan their painted stack from the bottom
    (void)*reinterpret_cast<const volatile std::uint32_t*>(kernel.current()->stack_limit - 4);
    test_thread_limit("stack guard (MPU) stops an overflow", "stack guard (MPU not enforced by this platform)", 4);
}
#else
// ---------------------------------------------------------------------------
// MSPLIM: the interrupt stack ends at the linker script's _msp_limit
// ---------------------------------------------------------------------------

std::uint32_t msplim() noexcept {
    std::uint32_t limit;
    __asm volatile("mrs %0, msplim" : "=r"(limit));
    return limit;
}
void set_msplim(std::uint32_t limit) noexcept { __asm volatile("msr msplim, %0 \n isb" ::"r"(limit) : "memory"); }
std::uint32_t linker_msp_limit() noexcept {
    return static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(&_msp_limit));
}

volatile std::uint32_t interrupt_used = 0;

void test_interrupt_limit() {
    report("interrupt stack: MSPLIM is the linker script's limit", msplim() == linker_msp_limit());
    arm(Expect::interrupt_overflow);
    target::trigger(0, target::IrqClass::kernel_aware);
    kernel.sleep(2);  // Renode takes a pended interrupt a little later
    const auto r = disarm();
    if (interrupt_used == 3 && !struck) {
        report_unsupported("stack limit (MSPLIM not enforced by this platform)");
        return;
    }
    report("stack limit (MSPLIM) stops an overflow in an interrupt",
           interrupt_used == 3 && r && r->exception == 6 && r->stack_overflow() && r->in_interrupt() && r->frame_known() &&
               (r->xpsr & 0x1FF) == 16 + target::spare_irqs[0]);
}
#endif

// ---------------------------------------------------------------------------
// A real overflow, the port's handler, a restart, and the record in the next run
// ---------------------------------------------------------------------------

constexpr std::size_t spare_bytes = 512;  // of finished_stack(), below the overflowing one
Kernel::Thread overflow_tcb;

/// Calls itself until `bottom` lies above SP. The deepest call sleeps: without a guard, the kernel's
/// check of the saved SP at that switch is what is left.
[[gnu::noinline]] std::uint32_t dig(std::uintptr_t bottom) {
    std::array<volatile std::uint32_t, 8> local;
    for (auto& word : local) {
        word = 1;
    }
    if (process_sp() > bottom) {
        return dig(bottom) + local[3];
    }
    kernel.sleep(1);
    return local[3];
}

void overflow_main(void*) {
    expected = Expect::restart;
    // 128 bytes too deep: the exception frames below that still end in the spare memory
    volatile std::uint32_t used = dig(reinterpret_cast<std::uintptr_t>(finished_stack().data()) + spare_bytes - 128);
    (void)used;
    expected = Expect::nothing;
    report("stack overflow stops the thread", false);
    signal_done();
}

void test_overflow_and_restart() {
    cm::clear_last_fault();
    target::print("[selftest]   overflowing a stack, then restart\n");
    target::flush();
    kernel.create_thread(overflow_tcb,
                         {.name = "overflow", .entry = &overflow_main, .stack = finished_stack().subspan(spare_bytes), .priority = 5});
    wait_done();
}

void check_record_of_the_last_run(const cm::FaultRecord& r) {
    target::print("[selftest]   the last run ended in thread ");
    target::print(r.name());
    target::print(r.stack_overflow() ? ": stack overflow, exception " : ", exception ");
    target::print_dec(r.exception);
    target::print(" PC=");
    target::print_hex(r.pc);
    target::print(" SP=");
    target::print_hex(r.sp);
    target::print(" CFSR=");
    target::print_hex(r.cfsr);
    target::print(" HFSR=");
    target::print_hex(r.hfsr);
    target::print("\n");
    report("fault record of a stack overflow after the restart", r.stack_overflow() && !r.interrupt_stack());
    // STKOF; or the MPU guard: the write itself, or the exception entry that found no room above it
    constexpr std::uint32_t hardware =
        has_limit_registers ? cm::fault::cfsr_stkof : cm::fault::cfsr_daccviol | cm::fault::cfsr_mstkerr;
    if (enforced) {
        report("the hardware stopped that overflow, not the kernel's check", (r.cfsr & hardware) != 0 && !r.in_interrupt());
    } else {  // abort()'s breakpoint: a HardFault without any other cause, inside PendSV
        report("the kernel's check stopped that overflow", r.exception == 3 && r.cfsr == 0 && r.in_interrupt());
    }
}

[[noreturn]] void restart() noexcept { Port::system_reset(); }

}  // namespace

void fault_tests() {
    const auto last = cm::last_fault();
    const bool second_run = last && last->name() == "overflow";
    test_fault_record();
#if __ARM_ARCH >= 8
    test_thread_limit("stack limit (PSPLIM)", "stack limit (PSPLIM not enforced by this platform)", 6);
    test_interrupt_limit();
#else
    if constexpr (has_mpu<Port>) {
        test_guard<Port>();
    }
#endif
    if (second_run) {
        check_record_of_the_last_run(*last);
    } else {
        test_overflow_and_restart();
    }
}

bool fault_test_interrupt() noexcept {
#if __ARM_ARCH >= 8
    if (expected == Expect::interrupt_overflow) {
        std::uint32_t msp;
        __asm volatile("mrs %0, msp" : "=r"(msp));
        set_msplim((msp - 192) & ~31u);
        interrupt_used = use_stack();
        set_msplim(linker_msp_limit());
        return true;
    }
#endif
    return false;
}

}  // namespace selftest

extern "C" {

/// The recoverable part of the handlers: record, repair, return into the code that faulted.
[[gnu::used]] void selftest_fault(std::uint32_t msp, std::uint32_t psp, std::uint32_t exc_return) noexcept {
    using namespace selftest;
    if constexpr (rtos::config::port::fault_record) {  // off: it links, and the tests of the record fail
        rtos_port_record_fault(msp, psp, exc_return);
    }
    std::uint32_t ipsr;
    __asm volatile("mrs %0, ipsr" : "=r"(ipsr));
    const Expect what = expected;
    if (what == Expect::nothing) {
        constexpr std::array<std::string_view, 4> names{"HardFault", "MemManage", "BusFault", "UsageFault"};
        fatal(names[(ipsr - 3) % names.size()]);
    }
    expected = Expect::nothing;  // a second fault is a real one
    struck = true;
    cm::scb::CFSR::write(cm::scb::CFSR::read());  // write 1 to clear
    if (what == Expect::undefined_instruction) {
        reinterpret_cast<std::uint32_t*>(std::uintptr_t{psp})[6] += 2;  // the stacked PC: after the UDF
    } else if (what == Expect::thread_overflow) {
        set_thread_limit(real_limit);
    }
#if __ARM_ARCH >= 8
    set_msplim(linker_msp_limit());
#endif
}

/// The port's handler with another end: record on a stack that may be unusable, then restart.
RTOS_CORTEX_M_FAULT_HANDLER(selftest_fault_restart, selftest::restart)

[[gnu::naked, gnu::used]] void selftest_fault_entry() noexcept {
    __asm volatile(
        "   ldr     r3, =%c0            \n"
        "   ldr     r3, [r3]            \n"
        "   cmp     r3, %1              \n"
        "   beq     selftest_fault_restart \n"
        "   mrs     r0, msp             \n"
        "   mrs     r1, psp             \n"
        "   mov     r2, lr              \n" RTOS_CORTEX_M_RELEASE_MSPLIM
        "   push    {r3, lr}            \n"
        "   bl      selftest_fault      \n"
        "   pop     {r3, pc}            \n"
        "   .ltorg                      \n" ::"i"(&selftest::expected),
        "i"(selftest::Expect::restart));
}

[[gnu::naked]] void HardFault_Handler() noexcept { __asm volatile("b selftest_fault_entry"); }
[[gnu::naked]] void MemManage_Handler() noexcept { __asm volatile("b selftest_fault_entry"); }
[[gnu::naked]] void BusFault_Handler() noexcept { __asm volatile("b selftest_fault_entry"); }
[[gnu::naked]] void UsageFault_Handler() noexcept { __asm volatile("b selftest_fault_entry"); }
}
