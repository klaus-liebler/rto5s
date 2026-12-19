// SPDX-License-Identifier: MIT
//
// All interrupts off for a few instructions (PRIMASK), nestable: a driver's read-modify-write of a
// register that an interrupt handler of any priority may change too. Not the kernel's lock (BASEPRI).
#pragma once

#include <cstdint>

namespace rtos::port::cortex_m {

/// Masks all interrupts; returns the previous state for restore_irq().
inline std::uint32_t mask_irq() noexcept {
    std::uint32_t primask;
    __asm volatile("mrs %0, primask \n cpsid i" : "=r"(primask)::"memory");
    return primask;
}
inline void restore_irq(std::uint32_t primask) noexcept { __asm volatile("msr primask, %0" ::"r"(primask) : "memory"); }

}  // namespace rtos::port::cortex_m
