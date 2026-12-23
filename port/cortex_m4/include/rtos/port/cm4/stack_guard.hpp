// SPDX-License-Identifier: MIT
//
// The hardware stack guard of the ARMv7-M ports (rto5s_config::port::stack_guard): one 32-byte MPU
// region, read-only, at the lower end of the running thread's stack. A push or a store that
// runs over the end of the stack raises MemManage at the instruction that does it, before the
// memory below the stack changes. (ARMv8-M has a register for it: PSPLIM, the Cortex-M33 port.)
//
//   stack memory   | <alignment> | guard, 32 bytes | usable stack ............ |
//                  ^ bottom      ^ 32-byte aligned ^ Thread::stack_limit
//
// * Thread::stack_limit is the end of the guard, so the kernel's check of the saved SP takes the
//   guard into account, and the region's base follows from it without a load: a switch writes
//   one register (RBAR), before the next thread's context is unstacked.
// * Read-only, not "no access": applications scan their painted stack from the bottom to
//   report its use, also from the thread itself.
// * The highest region number wins where regions overlap: the boards' static maps use the low
//   numbers (stm32h7/mpu.hpp: 0..4) and are neither read nor changed.
// * Memory attributes (they replace those of the RAM below the guard, which matters on the
//   Cortex-M7 with its D-cache): write-back, read and write allocate, not shareable - what
//   configure_mpu() gives the AXI SRAM (.data, .bss) and the default memory map every internal
//   SRAM; the DTCM is never cached. A stack in memory that a region makes non-cacheable
//   (.dma_buffer, .sdmmc_buffer) is guarded as well: the guard is never written, so no dirty line
//   can arise, only a scan of the stack may see old contents in these 32 bytes.
//
// What it does not catch: a stack frame larger than the guard that is not written near its lower end
// jumps over it (wolfCrypt has frames of 8.6 KB). The kernel's check at the next switch
// remains for that; size the stacks from the deepest call path. And the exception entry after
// an overflow stores its frame (32 bytes, 104 with FPU) below SP: up to 72 bytes below the
// guard can be overwritten then - the fault is reported, but do not resume the application.
#pragma once

#include <cstdint>

#include "rtos/port/cm4/mpu.hpp"

namespace rtos::port::cm4 {

struct StackGuard {
    static constexpr std::uint32_t bytes = 32;  ///< the smallest region of the ARMv7-M MPU
    /// Stack memory the guard can cost: itself and the alignment of its base.
    static constexpr std::uint32_t max_stack_bytes = 2 * bytes;

    /// The lowest address a thread may use when its stack memory starts at `bottom`.
    [[nodiscard]] static constexpr std::uintptr_t stack_limit(std::uintptr_t bottom) noexcept {
        return ((bottom + bytes - 1) & ~std::uintptr_t{bytes - 1}) + bytes;
    }

    /// RBAR (address, VALID, region number) of the guard below `limit` (= stack_limit(bottom)).
    [[nodiscard]] static constexpr std::uint32_t rbar(unsigned region, std::uintptr_t limit) noexcept {
        return static_cast<std::uint32_t>(limit) - bytes + (1u << 4) + region;
    }

    static constexpr std::uint32_t rasr = mpu::rasr({.base = 0,
                                                     .bytes = bytes,
                                                     .memory = mpu::Memory::NormalWriteBack,
                                                     .access = mpu::Access::PrivRo,
                                                     .execute_never = true});

    /// Number of regions the MPU has, 0 without MPU (MPU_TYPE.DREGION).
    [[nodiscard]] static std::uint32_t regions() noexcept { return (mpu::TYPE::read() >> 8) & 0xFFu; }

    /// Moves the guard to the stack that ends at `limit`. The DSB completes the write; the
    /// exception return into the thread synchronises the context.
    static void select(unsigned region, std::uintptr_t limit) noexcept {
        mpu::RBAR::write(rbar(region, limit));
        __asm volatile("dsb" ::: "memory");
    }

    /// Sets the region up for the first thread and enables the MPU, with the default map for
    /// privileged code, if the board has not. Its own regions and settings stay as they are.
    static void start(unsigned region, std::uintptr_t limit) noexcept {
        if (regions() == 0) {
            return;  // a core built without MPU: RBAR ignores the writes of select()
        }
        contract_assert(region < regions());
        select(region, limit);
        mpu::RASR::write(rasr);
        if ((mpu::CTRL::read() & mpu::ctrl_enable) == 0) {
            mpu::enable();
        } else {
            __asm volatile("dsb \n isb" ::: "memory");
        }
    }
};

}  // namespace rtos::port::cm4
