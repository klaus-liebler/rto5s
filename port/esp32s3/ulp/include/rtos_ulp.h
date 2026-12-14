/* SPDX-License-Identifier: MIT
 *
 * ULP-RISC-V program support (C, built with GCC 16 for riscv32-unknown-elf, -march=rv32im): the
 * RTC_CNTL registers the coprocessor uses on itself, as ESP-IDF v6.0 ulp/ulp_riscv/ulp_core
 * ulp_riscv_utils.c does. Variables the main CPU shares are plain globals; the build generates their
 * main-CPU addresses (tools/ulp_embed.py). Mark them volatile where both sides may change them.
 */
#pragma once

#include <stdint.h>

#define RTOS_ULP_REG(offset) (*(volatile uint32_t*)(0x8000u + (offset)))  /* RTC_CNTL, ULP's view */
#define RTOS_ULP_COCPU_CTRL RTOS_ULP_REG(0x104)
#define RTOS_ULP_STATE0 RTOS_ULP_REG(0x18)
#define RTOS_ULP_COCPU_DONE (1u << 25)
#define RTOS_ULP_COCPU_SHUT_RESET_EN (1u << 22)
#define RTOS_ULP_COCPU_SHUT_2_CLK_DIS_MASK (0xFFu << 14)
#define RTOS_ULP_SW_CPU_INT (1u << 0)

/* Out of the monitor state the halt leaves (ulp_riscv_rescue_from_monitor). */
static inline void rtos_ulp_rescue_from_monitor_inline(void) {
    RTOS_ULP_COCPU_CTRL &= ~(RTOS_ULP_COCPU_DONE | RTOS_ULP_COCPU_SHUT_RESET_EN);
}

/* Wakes the main CPU from sleep (RTC_CNTL_STATE0.SW_CPU_INT, ulp_riscv_wakeup_main_processor). */
static inline void rtos_ulp_wakeup_main_processor(void) { RTOS_ULP_STATE0 |= RTOS_ULP_SW_CPU_INT; }

void rtos_ulp_rescue_from_monitor(void);
/* Ends this run: DONE and reset; the ULP timer starts the next one (ulp_riscv_halt). */
_Noreturn void rtos_ulp_halt(void);
