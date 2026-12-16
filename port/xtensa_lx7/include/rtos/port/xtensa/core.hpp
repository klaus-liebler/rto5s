// SPDX-License-Identifier: MIT
//
// Xtensa LX7 core (ESP32-S3 configuration, core overlay xtensa_esp32s3): special registers and
// the facts of the core configuration the port depends on. The values come from the overlay's
// core-isa.h (XCHAL_*) and the Xtensa ISA Reference Manual (PS layout); the static_asserts in the
// port keep them in one place.
#pragma once

#include <cstdint>

namespace rtos::port::xtensa {

/// Interrupt levels: 1 (via the user/kernel exception vector), 2..5 (own vectors), 7 = NMI;
/// level 6 is the debug level. Levels up to EXCM_LEVEL may run C++ handlers (core-isa.h:
/// XCHAL_EXCM_LEVEL = 3); 4 and 5 are high-priority (assembly entry).
inline constexpr unsigned excm_level = 3;
inline constexpr unsigned num_interrupts = 32;

/// Internal interrupts of the core (core-isa.h XCHAL_INTn_TYPE / LEVEL).
inline constexpr unsigned int_timer0 = 6;     // CCOMPARE0, level 1
inline constexpr unsigned int_software1 = 7;  // software, level 1
inline constexpr unsigned int_timer1 = 15;    // CCOMPARE1, level 3
inline constexpr unsigned int_timer2 = 16;    // CCOMPARE2, level 5
inline constexpr unsigned int_software3 = 29;  // software, level 3

/// Processor state (PS) fields (Xtensa ISA RM, "Processor Status Special Register").
namespace ps {
inline constexpr std::uint32_t intlevel_mask = 0xFu;
inline constexpr std::uint32_t excm = 1u << 4;
inline constexpr std::uint32_t um = 1u << 5;   // user vector mode: level-1 interrupts use the user vector
inline constexpr std::uint32_t woe = 1u << 18;  // window overflow exceptions enabled
}  // namespace ps

// Special register access. The register is part of the instruction, so each one is a function.
#define RTOS_XTENSA_SR(name)                                                                     \
    inline std::uint32_t read_##name() noexcept {                                                \
        std::uint32_t v;                                                                         \
        __asm volatile("rsr %0, " #name : "=r"(v));                                              \
        return v;                                                                                \
    }                                                                                            \
    inline void write_##name(std::uint32_t v) noexcept { __asm volatile("wsr %0, " #name "\n rsync" ::"r"(v) : "memory"); }
RTOS_XTENSA_SR(ps)
RTOS_XTENSA_SR(vecbase)
RTOS_XTENSA_SR(ccount)
RTOS_XTENSA_SR(ccompare0)
RTOS_XTENSA_SR(intenable)
RTOS_XTENSA_SR(cpenable)
RTOS_XTENSA_SR(exccause)
RTOS_XTENSA_SR(epc1)
RTOS_XTENSA_SR(excvaddr)
RTOS_XTENSA_SR(prid)
RTOS_XTENSA_SR(misc0)  // the port's: this core's interrupt stack top (interrupts.S)
RTOS_XTENSA_SR(misc1)  // the port's: where the first frame on it goes
#undef RTOS_XTENSA_SR

/// The cores of the ESP32-S3 (PRO CPU 0, APP CPU 1) and which one runs this code: PRID bit 13
/// (0xCDCD / 0xABAB, ESP-IDF xt_utils_get_core_id).
inline constexpr unsigned num_cores = 2;
[[nodiscard]] inline unsigned core_id() noexcept { return (read_prid() >> 13) & 1u; }

/// INTERRUPT is read-only; software interrupts are raised through INTSET and acknowledged (edge
/// and software interrupts) through INTCLEAR.
inline std::uint32_t read_interrupt() noexcept {
    std::uint32_t v;
    __asm volatile("rsr %0, interrupt" : "=r"(v));
    return v;
}
inline void write_intset(std::uint32_t mask) noexcept { __asm volatile("wsr %0, intset\n rsync" ::"r"(mask) : "memory"); }
inline void write_intclear(std::uint32_t mask) noexcept { __asm volatile("wsr %0, intclear\n rsync" ::"r"(mask) : "memory"); }

/// Coprocessor enable bits (CPENABLE; tie.h of the ESP32-S3: XCHAL_CP_MASK 0x09): CP0 = FPU,
/// CP3 = "cop_ai" (the PIE/SIMD unit), which stays off - using it traps.
inline constexpr std::uint32_t cp_fpu = 1u << 0;

}  // namespace rtos::port::xtensa
