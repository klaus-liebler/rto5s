// SPDX-License-Identifier: MIT
//
// The fault record (rto5s_config::port::fault_record): what a MemManage, BusFault, UsageFault or
// HardFault leaves behind for the next start - thread, PC, LR, SP, the fault status registers and
// whether a stack overflowed - in RAM that the start-up does not clear (.noinit).
//
//     if (const auto fault = rtos::port::cortex_m::last_fault()) {
//         log(fault->name(), fault->pc, ...);
//         rtos::port::cortex_m::clear_last_fault();
//     }
//
// After the record is written the processor stops as without it: Default_Handler (breakpoint,
// endless loop). There is no automatic restart; the record waits for the reset button, a watchdog
// or the debugger. It does not survive a power cycle.
//
// How the handlers find their way here: the RTOS_CMx_BIND_KERNEL macro defines
// rtos_port_fault if the record is configured. The chip's linker script resolves the four fault
// handlers of the vector table to it (PROVIDE), or to Default_Handler if it does not exist. An
// application that defines a fault handler of its own gets its own, as ever; such a handler can
// still record: RTOS_CORTEX_M_FAULT_HANDLER below.
//
// The first fault counts: what follows from it in the same run (the HardFault by the
// breakpoint without a debugger, a fault in the handler) does not replace it. A violated contract
// arrives here too when no debugger is attached: abort() executes a breakpoint, which escalates to
// a HardFault (HFSR.DEBUGEVT) - with the thread, and as stack overflow if the kernel's check of the
// saved SP was the contract.
//
// The memory: whole aligned words are written, and one more word after them. The SRAMs of the STM32H7 and
// H5 have ECC and hold back the last incomplete word, which a reset would lose (ST AN5342). On
// the STM32H743 .noinit lies in the DTCM, which the data cache does not cover.
#pragma once

#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

#include "rtos/app_config.hpp"
#include "rtos/port/cortex_m/registers.hpp"

namespace rtos::port::cortex_m {

namespace fault {
// CFSR (ARMv7-M / ARMv8-M Architecture Reference Manual): MMFSR 7:0, BFSR 15:8, UFSR 31:16
inline constexpr std::uint32_t cfsr_daccviol = 1u << 1;
inline constexpr std::uint32_t cfsr_mstkerr = 1u << 4;
inline constexpr std::uint32_t cfsr_mmarvalid = 1u << 7;
inline constexpr std::uint32_t cfsr_stkerr = 1u << 12;
inline constexpr std::uint32_t cfsr_bfarvalid = 1u << 15;
inline constexpr std::uint32_t cfsr_undefinstr = 1u << 16;
inline constexpr std::uint32_t cfsr_stkof = 1u << 20;  // ARMv8-M: PSPLIM/MSPLIM
// EXC_RETURN
inline constexpr std::uint32_t exc_return_psp = 1u << 2;       // the frame is on the process stack
inline constexpr std::uint32_t exc_return_thread = 1u << 3;    // a thread was interrupted, not a handler
inline constexpr std::uint32_t exc_return_no_fp = 1u << 4;     // standard frame of 8 words
inline constexpr std::uint32_t xpsr_realigned = 1u << 9;       // the entry skipped a word
/// Size of the ARMv7-M stack guard (cm4/stack_guard.hpp), directly below Thread::stack_limit.
inline constexpr std::uint32_t guard_bytes = 32;
}  // namespace fault

struct FaultRecord {
    static constexpr std::uint32_t magic_value = 0x3154'4C46;  // "FLT1": the layout below
    static constexpr std::uint32_t flag_frame = 1u << 0;       // pc, lr, xpsr are known
    static constexpr std::uint32_t flag_stack_overflow = 1u << 1;

    std::uint32_t magic = 0;
    std::array<char, 16> thread{};  ///< name of the running thread, cut to 15 characters
    std::uint32_t exception = 0;    ///< 3 HardFault, 4 MemManage, 5 BusFault, 6 UsageFault
    std::uint32_t pc = 0;           ///< of the faulting code; 0 if !frame_known()
    std::uint32_t lr = 0;           ///< its link register; 0 if !frame_known()
    std::uint32_t xpsr = 0;         ///< bits 8:0: the exception that was running (0: a thread)
    std::uint32_t sp = 0;           ///< stack pointer before the fault (of the frame if !frame_known())
    std::uint32_t exc_return = 0;
    std::uint32_t cfsr = 0;
    std::uint32_t hfsr = 0;
    std::uint32_t mmfar = 0;  ///< see memory_address()
    std::uint32_t bfar = 0;   ///< see bus_address()
    std::uint32_t flags = 0;
    std::uint32_t checksum = 0;

    /// False if the exception entry could not store its frame (no room on the stack): the PC is lost.
    [[nodiscard]] constexpr bool frame_known() const noexcept { return (flags & flag_frame) != 0; }
    [[nodiscard]] constexpr bool stack_overflow() const noexcept { return (flags & flag_stack_overflow) != 0; }
    /// With stack_overflow(): it was the interrupt stack (MSPLIM, Cortex-M33), not the thread's.
    [[nodiscard]] constexpr bool interrupt_stack() const noexcept {
        return stack_overflow() && (cfsr & fault::cfsr_stkof) != 0 && (exc_return & fault::exc_return_psp) == 0;
    }
    /// The fault happened in an interrupt handler; `thread` is the thread it interrupted. (The kernel's own
    /// check of a thread's stack runs in the context switch, an interrupt too.)
    [[nodiscard]] constexpr bool in_interrupt() const noexcept { return (exc_return & fault::exc_return_thread) == 0; }
    /// The address of a forbidden access (MMFAR), if the processor knows it.
    [[nodiscard]] constexpr std::optional<std::uint32_t> memory_address() const noexcept {
        return (cfsr & fault::cfsr_mmarvalid) != 0 ? std::optional{mmfar} : std::nullopt;
    }
    /// The address of a failed bus access (BFAR), if the processor knows it.
    [[nodiscard]] constexpr std::optional<std::uint32_t> bus_address() const noexcept {
        return (cfsr & fault::cfsr_bfarvalid) != 0 ? std::optional{bfar} : std::nullopt;
    }
    /// Name of the thread; empty before Kernel::start().
    [[nodiscard]] constexpr std::string_view name() const noexcept {
        std::size_t n = 0;
        while (n < thread.size() && thread[n] != '\0') {
            ++n;
        }
        return {thread.data(), n};
    }
};

namespace fault {

inline constexpr std::size_t record_words = sizeof(FaultRecord) / sizeof(std::uint32_t);
using RecordWords = std::array<std::uint32_t, record_words>;
static_assert(sizeof(FaultRecord) == sizeof(RecordWords));

/// FNV-1a over the words before the checksum.
[[nodiscard]] constexpr std::uint32_t checksum(const RecordWords& words) noexcept {
    std::uint32_t hash = 0x811C'9DC5u;
    for (std::size_t i = 0; i + 1 < words.size(); ++i) {
        hash = (hash ^ words[i]) * 0x0100'0193u;
    }
    return hash;
}

[[nodiscard]] constexpr RecordWords sealed(FaultRecord record) noexcept {
    record.magic = FaultRecord::magic_value;
    auto words = std::bit_cast<RecordWords>(record);
    words.back() = checksum(words);
    return words;
}

/// The record in `words`, if there is an undamaged one (RAM is random after power-on).
[[nodiscard]] constexpr std::optional<FaultRecord> parse(const RecordWords& words) noexcept {
    const auto record = std::bit_cast<FaultRecord>(words);
    if (record.magic != FaultRecord::magic_value || record.checksum != checksum(words)) {
        return std::nullopt;
    }
    return record;
}

/// What the handler finds: registers at its entry, fault status, the running thread.
struct State {
    std::uint32_t msp = 0, psp = 0, exc_return = 0;
    std::uint32_t exception = 0, cfsr = 0, hfsr = 0, mmfar = 0, bfar = 0;
    std::uint32_t msp_limit = 0;    ///< lower end of the interrupt stack
    std::uint32_t stack_limit = 0;  ///< Thread::stack_limit; 0: no thread runs yet
    std::uint32_t saved_sp = 0;     ///< Thread::sp of its last switch
    std::array<char, 16> thread{};

    [[nodiscard]] constexpr bool on_process_stack() const noexcept { return (exc_return & exc_return_psp) != 0; }
    [[nodiscard]] constexpr std::uint32_t frame() const noexcept { return on_process_stack() ? psp : msp; }
};

/// The exception frame can be read and is this fault's: the stacking reported no error. With STKOF the entry
/// may have failed as well; ARMv8-M then sets SP to the limit.
[[nodiscard]] constexpr bool frame_usable(const State& s) noexcept {
    if ((s.cfsr & (cfsr_mstkerr | cfsr_stkerr)) != 0 || s.frame() == 0 || s.frame() % 4 != 0) {
        return false;
    }
    return (s.cfsr & cfsr_stkof) == 0 || s.frame() > (s.on_process_stack() ? s.stack_limit : s.msp_limit);
}

/// Was it a stack that overflowed? The stack limit registers say so (ARMv8-M); the guard was
/// written to; the thread's SP lies below its limit now (a frame jumped over the guard, or the entry
/// had no room), or did at the switch the kernel's check stopped.
[[nodiscard]] constexpr bool stack_overflowed(const State& s) noexcept {
    if ((s.cfsr & cfsr_stkof) != 0) {
        return true;
    }
    if (s.stack_limit == 0) {
        return false;
    }
    constexpr std::uint32_t guard_hit = cfsr_daccviol | cfsr_mmarvalid;
    return ((s.cfsr & guard_hit) == guard_hit && s.mmfar >= s.stack_limit - guard_bytes && s.mmfar < s.stack_limit) ||
           s.psp < s.stack_limit || s.saved_sp < s.stack_limit;
}

/// The record of `s`; `frame` are the 8 words the exception entry stored (nullptr: not usable).
[[nodiscard]] constexpr FaultRecord describe(const State& s, const std::uint32_t* frame) noexcept {
    FaultRecord r{.thread = s.thread, .exception = s.exception, .sp = s.frame(), .exc_return = s.exc_return,
                  .cfsr = s.cfsr, .hfsr = s.hfsr, .mmfar = s.mmfar, .bfar = s.bfar};
    if (stack_overflowed(s)) {
        r.flags |= FaultRecord::flag_stack_overflow;
    }
    if (frame != nullptr) {  // r0-r3, r12, lr, pc, xPSR [, s0-s15, FPSCR, reserved]
        r.flags |= FaultRecord::flag_frame;
        r.lr = frame[5];
        r.pc = frame[6];
        r.xpsr = frame[7];
        r.sp += ((s.exc_return & exc_return_no_fp) != 0 ? 32u : 104u) + ((r.xpsr & xpsr_realigned) != 0 ? 4u : 0u);
    }
    return r;
}

}  // namespace fault
}  // namespace rtos::port::cortex_m

extern "C" {
/// The record's memory, the word written after it, and "this run has recorded its fault"
/// (RTOS_CORTEX_M_BIND_FAULT_RECORD).
extern volatile std::uint32_t rtos_port_fault_words[rtos::port::cortex_m::fault::record_words + 1];
extern volatile std::uint32_t rtos_port_fault_taken;
/// Lower end of the interrupt (main) stack's room: linker script.
extern std::uint32_t _msp_limit;
/// Breakpoint and endless loop (the chip's vectors.cpp).
void Default_Handler() noexcept;
}

namespace rtos::port::cortex_m {

/// The fault that ended the run before the last reset; nothing if there was none, it was cleared,
/// or the record is configured off.
[[nodiscard]] inline std::optional<FaultRecord> last_fault() noexcept {
    if constexpr (config::port::fault_record) {
        fault::RecordWords words;
        for (std::size_t i = 0; i < words.size(); ++i) {
            words[i] = rtos_port_fault_words[i];
        }
        return fault::parse(words);
    } else {
        return std::nullopt;
    }
}

/// Forgets the record (after it was reported); the next fault is recorded again.
inline void clear_last_fault() noexcept {
    if constexpr (config::port::fault_record) {
        rtos_port_fault_words[0] = 0;
        rtos_port_fault_words[fault::record_words] = 0;
        rtos_port_fault_taken = 0;
    }
}

namespace fault {

inline void store(const FaultRecord& record) noexcept {
    const RecordWords words = sealed(record);
    for (std::size_t i = 0; i < words.size(); ++i) {
        rtos_port_fault_words[i] = words[i];
    }
    rtos_port_fault_words[record_words] = 0;
    __asm volatile("dsb" ::: "memory");
}

/// Handler part, on the main stack. In two steps, because the memory of the kernel and the
/// stack may be damaged and reading it may fault again: first what the registers say, then the
/// thread and the frame.
template <class Kernel>
void record(const Kernel& kernel, std::uint32_t msp, std::uint32_t psp, std::uint32_t exc_return) noexcept {
    if (rtos_port_fault_taken != 0) {
        return;
    }
    rtos_port_fault_taken = 1;
    std::uint32_t ipsr;
    __asm volatile("mrs %0, ipsr" : "=r"(ipsr));
    State s{.msp = msp, .psp = psp, .exc_return = exc_return, .exception = ipsr & 0x1FFu,
            .cfsr = scb::CFSR::read(), .hfsr = scb::HFSR::read(), .mmfar = scb::MMFAR::read(), .bfar = scb::BFAR::read(),
            .msp_limit = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(&_msp_limit))};
    store(describe(s, nullptr));

    if (const auto* thread = kernel.current(); thread != nullptr) {
        s.stack_limit = static_cast<std::uint32_t>(thread->stack_limit);
        s.saved_sp = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(thread->sp));
        if (const char* name = thread->name; name != nullptr) {
            for (std::size_t i = 0; i + 1 < s.thread.size() && name[i] != '\0'; ++i) {
                s.thread[i] = name[i];
            }
        }
        store(describe(s, nullptr));
    }
    if (frame_usable(s)) {
        store(describe(s, reinterpret_cast<const std::uint32_t*>(std::uintptr_t{s.frame()})));
    }
}

}  // namespace fault
}  // namespace rtos::port::cortex_m

#if __ARM_ARCH >= 8
/// The handler may need the stack below an MSPLIM that was hit.
#define RTOS_CORTEX_M_RELEASE_MSPLIM "   movs    r3, #0          \n   msr     msplim, r3      \n"
#else
#define RTOS_CORTEX_M_RELEASE_MSPLIM ""
#endif

extern "C" {
/// Writes the record and returns (RTOS_CORTEX_M_BIND_FAULT_RECORD); the arguments are the registers at
/// the entry of the fault handler: MSP, PSP, LR.
void rtos_port_record_fault(std::uint32_t msp, std::uint32_t psp, std::uint32_t exc_return) noexcept;
}

/// Body of a naked fault handler: writes the record, then jumps to `next`, which must not return. It does
/// not trust the stack it finds: with less than 512 bytes left it starts the main stack anew.
#define RTOS_CORTEX_M_FAULT_HANDLER_BODY(next)                                                       \
    __asm volatile("   mrs     r0, msp         \n"                                                   \
                   "   mrs     r1, psp         \n"                                                   \
                   "   mov     r2, lr          \n" RTOS_CORTEX_M_RELEASE_MSPLIM                      \
                   "   movw    r3, #:lower16:(%c0 + 512) \n"                                         \
                   "   movt    r3, #:upper16:(%c0 + 512) \n"                                         \
                   "   cmp     r0, r3          \n"                                                   \
                   "   mov     r3, r0          \n"                                                   \
                   "   bhs     1f              \n"                                                   \
                   "   movw    r3, #0xED08     \n" /* VTOR -> vector 0: the initial MSP */           \
                   "   movt    r3, #0xE000     \n"                                                   \
                   "   ldr     r3, [r3]        \n"                                                   \
                   "   ldr     r3, [r3]        \n"                                                   \
                   "1: bic     r3, r3, #7      \n"                                                   \
                   "   mov     sp, r3          \n"                                                   \
                   "   bl      %c1             \n"                                                   \
                   "   b       %c2             \n" ::"i"(&_msp_limit), "i"(&rtos_port_record_fault), \
                   "i"(&next))

/// A fault handler of the application that records and then goes on with `next` (a noreturn function),
/// e.g. to restart instead of stopping. With rto5s_config::port::fault_record off it only goes on with `next`:
///
///     [[noreturn]] void restart() noexcept { Port::system_reset(); }
///     RTOS_CORTEX_M_FAULT_HANDLER(HardFault_Handler, restart)
#define RTOS_CORTEX_M_FAULT_HANDLER(name, next)                                \
    extern "C" [[gnu::naked, gnu::used]] void name() noexcept {                \
        if constexpr (rtos::config::port::fault_record) {                      \
            RTOS_CORTEX_M_FAULT_HANDLER_BODY(next);                            \
        } else {                                                               \
            __asm volatile("b %c0" ::"i"(&next));                              \
        }                                                                      \
    }

/// The record's memory and handler for one kernel; part of RTOS_CMx_BIND_KERNEL.
///
/// The functions are inline, so the compiler emits them only where something refers to them: the
/// RTOS_CORTEX_M_KEEP_FAULT_RECORD of the same macro, if the record is configured. Without it the image
/// has neither code nor RAM of it (the linker drops the unreferenced variables).
#define RTOS_CORTEX_M_BIND_FAULT_RECORD(kernel_object)                                                          \
    extern "C" {                                                                                                \
    [[gnu::section(".noinit.rtos_port_fault_words")]] volatile std::uint32_t                                    \
        rtos_port_fault_words[rtos::port::cortex_m::fault::record_words + 1];                                   \
    volatile std::uint32_t rtos_port_fault_taken;                                                               \
    [[gnu::noinline, gnu::externally_visible]] inline void rtos_port_record_fault(                              \
        std::uint32_t msp, std::uint32_t psp, std::uint32_t exc_return) noexcept {                              \
        rtos::port::cortex_m::fault::record(kernel_object, msp, psp, exc_return);                               \
    }                                                                                                           \
    [[gnu::naked, gnu::noinline, gnu::externally_visible]] inline void rtos_port_fault() noexcept {             \
        RTOS_CORTEX_M_FAULT_HANDLER_BODY(Default_Handler);                                                      \
    }                                                                                                           \
    }

/// Inside a function of the binding: refers to the handler, without an instruction.
#define RTOS_CORTEX_M_KEEP_FAULT_RECORD()                      \
    if constexpr (rtos::config::port::fault_record) {          \
        __asm volatile("" ::"i"(&rtos_port_fault));            \
    }
