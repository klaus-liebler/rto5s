// SPDX-License-Identifier: EUPL-1.2
//
// Vector table of the Xtensa LX7 core (relocatable vectors, VECBASE; offsets from the core
// overlay's core-isa.h, XCHAL_*_VECOFS) and the window overflow/underflow handlers of the
// windowed ABI (Xtensa ISA Reference Manual, "Windowed Procedure-Call Protocol": the standard
// sequences, which save/restore the base save area below the caller's stack pointer).
//
// Interrupt levels 1..3 go to the CPU port's entries (interrupts.S): level 1 through the user
// vector (threads and handlers run with PS.UM = 1), levels 2 and 3 through their own vectors.
// Everything else is fatal and ends in rtos_xtensa_fatal(vector, exccause, epc1, excvaddr) (C++,
// chip start-up): levels 4, 5 and NMI have no handlers yet (assembly only, docs/esp32s3.md), the
// kernel vector is unused (PS.UM is always 1), a double exception means a broken stack.
#include "rtos/port/xtensa/frame.h"

    .section .vectors, "ax"
    .align  1024
    .global rtos_vector_table
rtos_vector_table:

// ---- window overflow / underflow -----------------------------------------------------------------
    .org    0x000                   // overflow, call4 frame
_WindowOverflow4:
    s32e    a0, a5, -16
    s32e    a1, a5, -12
    s32e    a2, a5, -8
    s32e    a3, a5, -4
    rfwo

    .org    0x040                   // underflow, call4 frame
_WindowUnderflow4:
    l32e    a0, a5, -16
    l32e    a1, a5, -12
    l32e    a2, a5, -8
    l32e    a3, a5, -4
    rfwu

    .org    0x080                   // overflow, call8 frame
_WindowOverflow8:
    s32e    a0, a9, -16
    l32e    a0, a1, -12             // a0 = the caller's caller's sp: its extra save area
    s32e    a1, a9, -12
    s32e    a2, a9, -8
    s32e    a3, a9, -4
    s32e    a4, a0, -32
    s32e    a5, a0, -28
    s32e    a6, a0, -24
    s32e    a7, a0, -20
    rfwo

    .org    0x0C0                   // underflow, call8 frame
_WindowUnderflow8:
    l32e    a1, a9, -12
    l32e    a0, a9, -16
    l32e    a7, a1, -12
    l32e    a2, a9, -8
    l32e    a4, a7, -32
    l32e    a3, a9, -4
    l32e    a5, a7, -28
    l32e    a6, a7, -24
    l32e    a7, a7, -20
    rfwu

    .org    0x100                   // overflow, call12 frame
_WindowOverflow12:
    s32e    a0, a13, -16
    l32e    a0, a1, -12
    s32e    a1, a13, -12
    s32e    a2, a13, -8
    s32e    a3, a13, -4
    s32e    a4, a0, -48
    s32e    a5, a0, -44
    s32e    a6, a0, -40
    s32e    a7, a0, -36
    s32e    a8, a0, -32
    s32e    a9, a0, -28
    s32e    a10, a0, -24
    s32e    a11, a0, -20
    rfwo

    .org    0x140                   // underflow, call12 frame
_WindowUnderflow12:
    l32e    a1, a13, -12
    l32e    a0, a13, -16
    l32e    a11, a1, -12
    l32e    a2, a13, -8
    l32e    a4, a11, -48
    l32e    a8, a11, -32
    l32e    a3, a13, -4
    l32e    a5, a11, -44
    l32e    a6, a11, -40
    l32e    a7, a11, -36
    l32e    a9, a11, -28
    l32e    a10, a11, -24
    l32e    a11, a11, -20
    rfwu

// ---- interrupt levels 2..7, kernel, user, double exception --------------------------------------
// a0 goes to the EXCSAVE register of the level, then the port's entry or, with a0 = vector
// number, the common fatal entry.
    .macro  fatal_vector offset, excsave, number
    .org    \offset
    wsr     a0, \excsave
    movi    a0, \number
    j       rtos_xtensa_fatal_entry
    .endm

    .org    0x180                       // level 2: kernel-aware
    wsr     a0, excsave2
    j       rtos_xtensa_level2_entry
    .org    0x1C0                       // level 3: zero-latency
    wsr     a0, excsave3
    j       rtos_xtensa_level3_entry
    fatal_vector 0x200, excsave4, 4     // level 4
    fatal_vector 0x240, excsave5, 5     // level 5
    fatal_vector 0x280, excsave6, 6     // debug (level 6)
    fatal_vector 0x2C0, excsave7, 7     // NMI (level 7)
    fatal_vector 0x300, excsave1, 8     // kernel exception (PS.UM = 0)

    .org    0x340                       // user exception (PS.UM = 1), incl. level-1 interrupts
    wsr     a0, excsave1
    rsr     a0, exccause
    j       rtos_xtensa_level1_entry

    .org    0x3C0                       // double exception: the state is gone, stop here
_DoubleExceptionVector:
    wsr     a0, excsave1
    movi    a0, 10
    j       rtos_xtensa_fatal_entry
    .org    0x400

// ---- common fatal entry ------------------------------------------------------------------------------
// Leaves the exception state (PS.EXCM = 0, window overflows allowed, every maskable interrupt
// masked) so that the windowed C++ handler can run on the interrupted stack, and calls
// rtos_xtensa_fatal(vector, exccause, epc1, excvaddr). Never returns.
    .text
    .literal_position
    .align  4
    .global rtos_xtensa_fatal_entry
rtos_xtensa_fatal_entry:
    mov     a6, a0                      // the callee's a2..a5 = our a6..a9 (call4)
    rsr     a7, exccause
    rsr     a8, epc1
    rsr     a9, excvaddr
    movi    a0, 0x40025                 // PS: WOE | UM | INTLEVEL 5
    wsr     a0, ps
    rsync
    addi    a1, a1, -64                 // room below the interrupted frame
    movi    a3, rtos_xtensa_fatal
    callx4  a3
1:  waiti   15
    j       1b
