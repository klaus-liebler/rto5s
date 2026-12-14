/* SPDX-License-Identifier: MIT
 *
 * Interrupt frame of the Xtensa LX7 port: what an interrupt entry saves of the interrupted
 * context, on the interrupted stack, 16 bytes below its stack pointer (the windowed ABI reserves
 * those 16 bytes below every stack pointer for the caller's a0..a3: the base save area).
 * A suspended thread is a pointer to its frame; a context switch is the exchange of that pointer.
 *
 * Plain #defines: included by the assembly (interrupts.S) and by C++ (port.hpp, which checks the
 * layout with static_asserts).
 */
#ifndef RTOS_PORT_XTENSA_FRAME_H
#define RTOS_PORT_XTENSA_FRAME_H

#define RTOS_XT_FRAME_PC 0         /* EPC1 / EPCn: where the interrupted code continues */
#define RTOS_XT_FRAME_PS 4         /* PS of the interrupted code (level 1: with EXCM set) */
#define RTOS_XT_FRAME_A0 8         /* a0..a15 of the interrupted window, a1 = its stack pointer */
#define RTOS_XT_FRAME_AR(n) (8 + 4 * (n))
#define RTOS_XT_FRAME_SAR 72
#define RTOS_XT_FRAME_LBEG 76      /* zero-overhead loop: GCC emits LOOP instructions */
#define RTOS_XT_FRAME_LEND 80
#define RTOS_XT_FRAME_LCOUNT 84
#define RTOS_XT_FRAME_SCOMPARE1 88 /* S32C1I compare value (atomics) */
#define RTOS_XT_FRAME_ACCLO 92     /* MAC16 accumulator */
#define RTOS_XT_FRAME_ACCHI 96
#define RTOS_XT_FRAME_BR 100       /* boolean registers: results of FP comparisons */
#define RTOS_XT_FRAME_FCR 104      /* FPU control and status */
#define RTOS_XT_FRAME_FSR 108
#define RTOS_XT_FRAME_F(n) (112 + 4 * (n)) /* f0..f15 */
#define RTOS_XT_FRAME_SIZE 176     /* 44 words, a multiple of 16 */

/* PS fields (Xtensa ISA Reference Manual) */
#define RTOS_XT_PS_INTLEVEL(l) (l)
#define RTOS_XT_PS_EXCM 0x10
#define RTOS_XT_PS_UM 0x20
#define RTOS_XT_PS_CALLINC(c) ((c) << 16)
#define RTOS_XT_PS_WOE 0x40000

/* The kernel lock masks interrupt levels 1 and 2. Level 3 (= EXCM_LEVEL, still masked while an
 * exception is handled, so C++ is safe there) is the zero-latency level; 4, 5 and NMI are for
 * assembly handlers only. */
#define RTOS_XT_KERNEL_LEVEL 2
#define RTOS_XT_EXCM_LEVEL 3

/* CPU interrupt of the deferred context switch: the level-1 software interrupt (core-isa.h). */
#define RTOS_XT_SWITCH_INT 7

/* Size of the interrupt stack (levels 1..3 nest on it). */
#define RTOS_XT_ISR_STACK_SIZE 4096
#define RTOS_XT_NUM_CORES 2         /* one interrupt stack each */

#endif
