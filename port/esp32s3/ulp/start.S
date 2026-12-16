/* SPDX-License-Identifier: MIT
 *
 * ULP-RISC-V start-up (ESP-IDF v6.0 ulp/ulp_riscv/ulp_core/start.S, ulp_riscv_vectors.S): the reset
 * vector at 0, the stack, out of the monitor state, main(), halt. Every wake-up of the ULP timer
 * starts here again; .data and .bss keep their values between runs (they are not reloaded).
 */
    .section .text.reset, "ax"
    .global rtos_ulp_reset
rtos_ulp_reset:
    j       rtos_ulp_start

    .text
rtos_ulp_start:
    la      sp, __stack_top
    call    rtos_ulp_rescue_from_monitor
    call    main
    call    rtos_ulp_halt
1:  j       1b
