# Kernel

The kernel is header-only: `rtos::Kernel<Port, Config>` ([include/rtos/rtos.hpp](../include/rtos/rtos.hpp)). The CPU is a template parameter that satisfies the `rtos::CpuPort` concept, so the kernel compiles unchanged for the host (with `MockPort`) and for the Cortex-M33 (`Cm33Port`).

## Configuration

```cpp
struct MyConfig : rtos::DefaultConfig {
    static constexpr std::size_t max_threads = 8;        // application threads (idle is extra)
    static constexpr std::size_t priority_levels = 32;   // 0 = most urgent, last level = idle
    static constexpr std::size_t notify_slots = 4;       // notification slots per thread
    static constexpr std::size_t timer_wheel_slots = 32; // power of two
    static constexpr std::size_t idle_stack_bytes = 512;
    static constexpr rtos::Tick initial_tick = 0;        // optional: start near the 32-bit wrap in tests
    static constexpr bool run_statistics = true;         // optional: run_count/run_cycles per switch
};
```

The `KernelConfig` concept rejects invalid values at compile time ([config.hpp](../include/rtos/config.hpp)).

## Scheduling

- **Preemptive, fixed priorities**, with an O(1) ready queue: one 32-bit bitmap, one CLZ.
- **Round robin** between threads of equal priority.
- **Preemption threshold:** a thread can run with a threshold above its priority. Threads that share data get the same threshold (a ceiling). They never preempt each other and need no mutex, while more urgent threads still preempt them.
- **Run statistics** for task monitors: every thread counts how often it was switched in (`run_count`) and, with a port that has `cycle_count()` (Cortex-M33: DWT_CYCCNT, after `CycleCounter::enable()`), the CPU cycles it ran (`run_cycles`). A config with `run_statistics = false` drops this work from every context switch (about 15 instructions on the Cortex-M33).
- **Timeouts** are kept in a timer wheel. `Tick` is 32 bits (1 ms); `Kernel::now64()` extends it to 64 bits for clocks that must never wrap (OPC UA).
- **Comparing times:** 32-bit points in time (ticks, ms) are compared with `rtos::reached(now, deadline)` and `rtos::earlier(a, b)` ([time.hpp](../include/rtos/time.hpp)), never with `<`/`>=`: after the wrap a deadline ahead would look long past.

## Services and execution contexts

| Service | Thread | kernel-aware ISR (priority ≥ 5) | zero-latency ISR (priority < 5) |
|---|---|---|---|
| `Kernel::notify` / `notify_from_isr` | ✓ (kernel lock: readies the waiter at once, switches only if it is more urgent) | ✓ | ✓ (lock-free, the waiter is readied by the next PendSV) |
| `Kernel::resume` / `resume_from_isr` | ✓ | ✓ | – |
| `Kernel::defer` / `defer_from_isr` | ✓ | ✓ | ✓ (lock-free) |
| `Semaphore::take`, `give` / `give_from_isr` | ✓ | give | – |
| `MessageQueue::send`, `receive` / `try_send_from_isr`, `try_receive_from_isr` | ✓ | try | – |
| `ObjectPool::make(timeout)` | ✓ (blocking) | – | – |
| `ObjectPool::try_make`, `try_allocate` | ✓ | ✓ | ✓ (lock-free) |
| `ObjectPool::destroy` / `destroy_from_isr` | ✓ | ✓ (direct hand-over) | ✓ (lock-free, wake-up deferred) |
| `BlockPool` (`available()`, low-water mark `min_available()`) | ✓ | ✓ | ✓ (lock-free) |
| `SpscRing` | one producer, one consumer, any context | | |

- **Contracts check the context:** every `*_from_isr` service checks that it runs in an ISR; the normal services check the opposite. Services that take the kernel lock also check `Port::may_lock()` (the ISR priority is not above the kernel mask).
- **No "higher priority task woken" flag:** every service requests the context switch (PendSV) itself when the choice of thread can change.
- **Waiting order:** blocked threads are served first come, first served. A released unit (semaphore count, pool block, message) goes straight to the first waiter.
- **Two phases:** blocking calls also exist as `*_begin` plus `Kernel::wait_end()`. On the hardware the context switch happens between the two; host tests call both phases explicitly.
- **Interrupt level known at compile time:** `notify_from_isr<Level>`, `resume_from_isr<Level>` and `Semaphore::give_from_isr<Level>` take the interrupt's NVIC priority level as a template argument - the same constant that programs its NVIC register. A kernel-aware level (≥ the kernel priority) takes the lock `Kernel::IsrLock<Level>` without the run-time `may_lock()` check (an NVIC register read) and readies the waiter at once; for `notify_from_isr<Level>` a zero-latency level selects the lock-free path. `IsrLock` does not compile for a zero-latency level or a level beyond the NVIC's, and `give`/`resume` have no zero-latency path, so those do not compile either. What the compiler cannot see is whether the constant really is the interrupt's NVIC level: define one constant per interrupt and use it for both (`apps/kbench/main.cpp`, `level_kernel_aware`).
- **`yield()`** only sets a flag and pends PendSV; the switch rotates the yielding thread behind its peers under the lock it holds anyway (one lock round trip less per yield). If a time slice or a wake-up changed the ready list in between, the switch sees it: it rotates only if the thread is still ready, at the front of its level, and has peers.
- **`Kernel::Lock`:** a short critical section (BASEPRI on the Cortex-M33). The Modbus `RegisterBank` uses it to share registers between application threads and the network thread.

## Rules

- **Interrupt priorities:** ISRs with a priority `< rto5s_config::port::kernel_interrupt_priority` (default 5, [configuration](configuration.md)) are never masked by the kernel. They may only use the lock-free services in the table above.
- **Stacks:** static, 8-byte aligned. An overflow faults in the hardware ([below](#stack-overflow)). Still size stacks from the frames of the deepest path, and keep large buffers of single-threaded code static.
- **FPU:** lazy stacking. Only threads that use the FPU pay for the extra context.
- **Contracts:** the host uses `enforce` (report through the default handler). The target uses `quick_enforce` (`std::terminate` → `abort()` → breakpoint).
- **Workaround:** in `noexcept` functions, preconditions are written as `contract_assert` at the start of the body instead of `pre()`, because of a GCC 16 bug (see [CLAUDE.md](../CLAUDE.md)).

## Stack overflow

| Core | Threads | Interrupt stack |
|---|---|---|
| Cortex-M33 | PSPLIM, always | MSPLIM, with `stack_guard` |
| Cortex-M4, M7 | MPU region of 32 bytes at the lower end of the running thread's stack, with `stack_guard` | no hardware limit |
| Cortex-M3 (STM32F103: no MPU) | the kernel's check only | no hardware limit |

- **The kernel's check** of the saved SP runs at every switch on every core, whatever the configuration. It finds an overflow late: the memory below the stack has changed by then.
- **The MPU guard** (`rto5s_config::port::stack_guard`, [stack_guard.hpp](../port/cortex_m4/include/rtos/port/cm4/stack_guard.hpp)) is one region that moves with the running thread, the idle thread included: a switch writes one register (RBAR) before the next context is unstacked. It takes the highest region number (7 on the M4, 15 on the M7), so a board's own regions keep working below it: **leave that number free**. If the board has not enabled the MPU, the port does, with the default memory map for privileged code. A board that programs the MPU does so before `Kernel::start()`.
- **Time:** 9 cycles per context switch on the Cortex-M7 (STM32H743, 298 instead of 289 in the median, [measured](../performance_comparisons/RESULTS.md#cost-of-the-stack-guard)). The self-test's overflow and fault record passed on the same board (NUCLEO-H743ZI, 2026-12-30).
- The guard costs up to 64 bytes of each stack (32 bytes and their alignment); `Thread::stack_limit` lies above it. It is read-only, so scanning a painted stack still works.
- **Not caught by the guard:** a frame of more than 32 bytes that skips the guard without writing to it. PSPLIM has no such gap. The guard also does not separate threads from each other: any thread can still write to another one's memory through a stray pointer.
- An exception entry after the overflow can still write up to 72 bytes below the guard. Restart; do not resume.

## After a fault

With `rto5s_config::port::fault_record` a HardFault, MemManage, BusFault or UsageFault writes a record to RAM that the start-up does not clear (`.noinit`, with a checksum): thread, PC, LR, SP, CFSR, HFSR, MMFAR/BFAR and whether a stack overflowed. A violated contract arrives there too when no debugger is attached (its breakpoint becomes a HardFault).

```cpp
#include "rtos/port/cortex_m/fault_record.hpp"

if (const auto fault = rtos::port::cortex_m::last_fault()) {
    log(fault->name(), fault->pc, fault->stack_overflow());
    rtos::port::cortex_m::clear_last_fault();
}
```

`fcu_net` writes it to its log at the start ([apps/net/main.cpp](../apps/net/main.cpp), `report_last_fault`).

- After the record, the processor stops in `Default_Handler` (breakpoint, endless loop), as without it. **There is no automatic restart.** The record survives a reset (button, watchdog, debugger), not a power cycle.
- The handler does not use the stack of the thread that failed, and starts the main stack anew if that is used up.
- The first fault of a run counts; later ones do not replace it.
- **Own handlers:** an application that defines `HardFault_Handler` (or one of the others) gets its own, unchanged. `RTOS_CORTEX_M_FAULT_HANDLER(HardFault_Handler, restart)` defines one that records and then calls `restart`, a function that must not return; with the record switched off it only calls `restart`.
- **Linker script:** the chips' scripts have the section `.noinit` and the symbol `_msp_limit`. An application with a linker script of its own needs both, and the `PROVIDE` lines of the four handlers.

## CPU ports

A CPU port implements the `CpuPort` concept: PendSV/SVC context switches, the kernel lock (BASEPRI on
ARMv7-M and ARMv8-M), the stack limit ([above](#stack-overflow)), lazy FPU stacking, SysTick and the
DWT cycle counter (`CycleCounter`). One macro connects the exception handlers to the application's
kernel object: `RTOS_CM33_BIND_KERNEL(kernel)` ([port/cortex_m33](../port/cortex_m33)),
`RTOS_CM4_BIND_KERNEL` ([port/cortex_m4](../port/cortex_m4), the ARMv7-M switch), `RTOS_CM7_BIND_KERNEL`
([port/cortex_m7](../port/cortex_m7): the M4 port plus the L1 caches), `RTOS_CM3_BIND_KERNEL`
([port/cortex_m3](../port/cortex_m3)), `RTOS_XTENSA_BIND_KERNEL` ([port/xtensa_lx7](../port/xtensa_lx7),
ESP32-S3, in progress). What the Cortex-M ports share is in [port/cortex_m](../port/cortex_m).

## Measurements against FreeRTOS

[performance_comparisons](../performance_comparisons/README.md) runs `kbench` and the Thread-Metric suite on rto5s and on FreeRTOS on the same chip, compiler and flags (on a NUCLEO-H743ZI). Where the cycles of a wake-up path go - the lock-free interrupt notification, run statistics, preemption threshold, contracts, two-phase waits, DMB barriers - and which of them are by design: [Performance](performance.md#kernel-latency-where-the-cycles-go).

## Tests

- Host: [kernel_test.cpp](../tests/kernel_test.cpp), [sync_test.cpp](../tests/sync_test.cpp), [block_pool_test.cpp](../tests/block_pool_test.cpp) on the mock port. `KernelWrapTest` runs the kernel tests with `initial_tick` just below the 32-bit wrap.
- Target: [apps/selftest](../apps/selftest/main.cpp) in QEMU, Renode and on the board ([examples](examples.md#fcu_selftest-the-kernel-on-the-real-mechanisms)).
