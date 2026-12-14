/* SPDX-License-Identifier: MIT
 *
 * ULP-RISC-V runtime (ESP-IDF v6.0 ulp/ulp_riscv/ulp_core/ulp_riscv_utils.c).
 */
#include "rtos_ulp.h"

void rtos_ulp_rescue_from_monitor(void) { rtos_ulp_rescue_from_monitor_inline(); }

_Noreturn void rtos_ulp_halt(void) {
    /* the delay after DONE, so that the reset happens in time; then DONE and reset together */
    RTOS_ULP_COCPU_CTRL = (RTOS_ULP_COCPU_CTRL & ~RTOS_ULP_COCPU_SHUT_2_CLK_DIS_MASK) | (0x3Fu << 14);
    RTOS_ULP_COCPU_CTRL |= RTOS_ULP_COCPU_DONE | RTOS_ULP_COCPU_SHUT_RESET_EN;
    for (;;) {
    }
}
