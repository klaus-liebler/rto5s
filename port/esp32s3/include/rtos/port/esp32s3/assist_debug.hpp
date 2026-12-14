// SPDX-License-Identifier: MIT
//
// ESP32-S3 debug assistant (ASSIST_DEBUG), the PRO CPU's monitors:
// - stack pointer: an event when SP leaves [SP_MIN, SP_MAX] (SP_SPILL_MIN below, SP_SPILL_MAX
//   above), with the PC that moved it (SP_PC) - a stack bound in hardware, as PSPLIM on ARMv8-M;
// - two data-bus areas (DRAM0, internal SRAM through the data bus) and two peripheral-bus areas
//   (PIF), each with read and write events, recording the access's PC and SP (AREA_PC/AREA_SP).
// The events are raw flags (raw()) and the interrupt source 83 (ASSIST_DEBUG_INTR, level) for
// the enabled ones. An event stays set until clear(); its bounds can change while it is enabled.
//
//   assist_debug::enable();
//   assist_debug::watch_stack(stack_lo, stack_hi);
//   ...
//   if (assist_debug::raw() & assist_debug::sp_below) { /* overflow, at stack_pc() */ }
//
// Sources: ESP-IDF v6.0 components/soc/esp32s3/register/soc/assist_debug_reg.h (base 0x600CE000:
// CORE_0_INTERRUPT_ENA 0x00, _RAW 0x04, _CLR 0x0C, AREA_DRAM0_0_MIN 0x10 .. PIF_1_MAX 0x2C,
// AREA_SP 0x30, AREA_PC 0x34, SP_MIN 0x3C, SP_MAX 0x40, SP_PC 0x44; DATE 0x1FC = 0x2003040),
// system_reg.h (SYSTEM_CPU_PERI_CLK_EN/RST_EN ASSIST_DEBUG bit 6), interrupt_core0_reg.h
// (ASSIST_DEBUG_INTR_MAP at 0x14C: source 83). ESP-IDF does not use the S3's monitors; their
// behaviour here is the board's (self-test "Debug assistant").
#pragma once

#include <cstdint>

namespace rtos::port::esp32s3::assist_debug {

/// INTERRUPT_ENA/RAW/CLR bits (core 0)
inline constexpr std::uint32_t dram0_0_read = 1u << 0, dram0_0_write = 1u << 1, dram0_1_read = 1u << 2,
                               dram0_1_write = 1u << 3, pif_0_read = 1u << 4, pif_0_write = 1u << 5,
                               pif_1_read = 1u << 6, pif_1_write = 1u << 7, sp_below = 1u << 8, sp_above = 1u << 9;
inline constexpr unsigned irq_source = 83;

enum class Area : std::uint8_t { dram0_0, dram0_1, pif_0, pif_1 };

/// The read and write event bits of an area.
[[nodiscard]] constexpr std::uint32_t area_bits(Area a, bool read, bool write) noexcept {
    const unsigned i = static_cast<unsigned>(a);
    return (read ? 1u << (2 * i) : 0u) | (write ? 2u << (2 * i) : 0u);
}

namespace detail {
inline constexpr std::uintptr_t base = 0x600C'E000;
inline constexpr std::uintptr_t ena = base + 0x00, raw = base + 0x04, clr = base + 0x0C, area0 = base + 0x10,
                                area_sp = base + 0x30, area_pc = base + 0x34, sp_min = base + 0x3C,
                                sp_max = base + 0x40, sp_pc = base + 0x44, date = base + 0x1FC;
inline constexpr std::uintptr_t cpu_peri_clk_en = 0x600C'0008, cpu_peri_rst_en = 0x600C'000C;
inline constexpr std::uint32_t gate = 1u << 6;
inline volatile std::uint32_t& at(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }
}  // namespace detail

/// Clock on, out of reset, nothing enabled.
inline void enable() noexcept {
    using namespace detail;
    at(cpu_peri_clk_en) = at(cpu_peri_clk_en) | gate;
    at(cpu_peri_rst_en) = at(cpu_peri_rst_en) & ~gate;
    at(ena) = 0;
}

[[nodiscard]] inline std::uint32_t version() noexcept { return detail::at(detail::date) & 0x0FFF'FFFF; }

/// Events when SP leaves [lo, hi] (inclusive bounds).
inline void watch_stack(std::uint32_t lo, std::uint32_t hi) noexcept {
    using namespace detail;
    contract_assert(lo <= hi);
    at(sp_min) = lo;
    at(sp_max) = hi;
    at(ena) = at(ena) | sp_below | sp_above;
}

/// Events for reads and/or writes in [lo, hi] (inclusive) of an area.
inline void watch_area(Area a, std::uint32_t lo, std::uint32_t hi, bool read, bool write) noexcept {
    using namespace detail;
    contract_assert(lo <= hi);
    const std::uintptr_t r = area0 + 8 * static_cast<unsigned>(a);
    at(r) = lo;
    at(r + 4) = hi;
    at(ena) = (at(ena) & ~area_bits(a, true, true)) | area_bits(a, read, write);
}

/// Stop watching the events in `bits`.
inline void disable(std::uint32_t bits) noexcept { detail::at(detail::ena) = detail::at(detail::ena) & ~bits; }

[[nodiscard]] inline std::uint32_t raw() noexcept { return detail::at(detail::raw); }

/// Clear the events in `bits` (CLR is a level: set, then released).
inline void clear(std::uint32_t bits) noexcept {
    detail::at(detail::clr) = bits;
    detail::at(detail::clr) = 0;
}

/// The PC of the instruction that moved SP out of bounds (the last stack event).
[[nodiscard]] inline std::uint32_t stack_pc() noexcept { return detail::at(detail::sp_pc); }
/// PC and SP of the last area access that raised an event.
[[nodiscard]] inline std::uint32_t area_pc() noexcept { return detail::at(detail::area_pc); }
[[nodiscard]] inline std::uint32_t area_sp() noexcept { return detail::at(detail::area_sp); }

}  // namespace rtos::port::esp32s3::assist_debug
