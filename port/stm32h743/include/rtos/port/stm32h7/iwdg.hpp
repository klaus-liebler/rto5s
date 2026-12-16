// SPDX-License-Identifier: MIT
//
// STM32H743 independent watchdog IWDG1: the shared driver (stm32/iwdg.hpp; RM0433 chapter IWDG,
// SVD v2.4: IWDG at 0x5800'4800, KR/PR/RLR/SR as on the F1/F4, plus WINR - its reset value 0xFFF
// leaves the window off) with the H7's LSI bounds (STM32CubeMX database, RCC-STM32H7_rcc_v1_0:
// LSI_VALUE 31.4 .. 32.6 kHz):
//
//   using Watchdog = Iwdg<{.pclk1_hz = clocks.pclk1_hz(), .timeout_ms = 5000}>;
//   freeze_iwdg_in_debug();  Watchdog::start();  ...  Watchdog::kick();
//
// freeze_iwdg_in_debug() stops the watchdog's counter while the debugger halts the core
// (DBGMCU_APB4FZ1.DBG_IWDG1), so a breakpoint does not reset the chip.
#pragma once

#include <cstdint>

#include "rtos/port/stm32/iwdg.hpp"
#include "rtos/port/stm32h7/chip.hpp"

namespace rtos::port::stm32h7 {

using stm32::IwdgConfig, stm32::IwdgRegisters;

inline constexpr std::uint32_t lsi_min_hz = 31'400, lsi_max_hz = 32'600;

inline constexpr stm32::IwdgHw iwdg_hw{.base = 0x5800'4800, .lsi_min_hz = lsi_min_hz, .lsi_max_hz = lsi_max_hz};

/// Prescaler and reload for `timeout_ms` at the H7's LSI bounds.
[[nodiscard]] constexpr IwdgRegisters iwdg_registers(std::uint32_t timeout_ms) noexcept {
    return stm32::iwdg_registers(timeout_ms, lsi_min_hz, lsi_max_hz);
}

template <IwdgConfig Config>
using Iwdg = stm32::Iwdg<iwdg_hw, Config>;

/// DBGMCU_APB4FZ1 (SVD: DBGMCU 0x5C00'1000 + 0x54) DBG_IWDG1 (bit 18): IWDG1 frozen while the core
/// is halted by the debugger.
inline void freeze_iwdg_in_debug() noexcept {
    using DBGMCU_APB4FZ1 = Reg<0x5C00'1054>;
    DBGMCU_APB4FZ1::write(DBGMCU_APB4FZ1::read() | (1u << 18));
}

}  // namespace rtos::port::stm32h7
