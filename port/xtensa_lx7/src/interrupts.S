// SPDX-License-Identifier: MIT
//
// Interrupt entries and the context switch of the Xtensa LX7 port (windowed ABI).
//
// Level 1 (all threads run at interrupt level 0, PS.UM = 1, so level-1 interrupts come through
// the user vector):
//   1. The interrupted context goes into a frame (frame.h) on the interrupted stack, 16 bytes below
//      its stack pointer. Still in exception mode (PS.EXCM = 1): every level <= 3 is masked and no
//      window exception may happen - only registers a0..a15 of the current window are used.
//   2. spill_all_windows (INTLEVEL 3, window overflows allowed, a1 = the interrupted stack
//      pointer): every older window of the interrupted thread overflows onto its own stack, the
//      caller's base save area 16 bytes below the interrupted a1 included. Afterwards the thread
//      is the frame plus memory - nothing of it is left in the register file. The spill needs no
//      stack of its own, and a1 must be the interrupted one: with a1 already on the interrupt
//      stack (or at the frame) the caller's a0..a3 would land there, and the thread's return to
//      its caller would read garbage (the first QEMU run of the self-test did exactly that).
//   3. Switch to the interrupt stack and lower to INTLEVEL 1. From the interrupted window only
//      CALL4 is used.
//   4. rtos_xtensa_dispatch_level1 (C++) runs the handlers and, when the switch interrupt was
//      pending, asks the kernel for the next thread: it returns the frame to resume.
//   5. Restore that frame and RFE. The only live window is the current one (WINDOWSTART), so the
//      resumed thread finds its older frames in memory and the window underflow brings them back.
//
// Levels 2 (kernel-aware) and 3 (zero-latency): the same frame, on the interrupt stack (nested
// below the current stack pointer if they interrupt a handler), the same spill (for the same
// reason: the handlers run on another stack), no switch - a handler that makes a thread ready requests the switch, which the level-1 software interrupt
// performs once the level drops to 0.
#include "rtos/port/xtensa/frame.h"

#define F_AR(n) RTOS_XT_FRAME_AR(n)

// Overflows every live window but the current one to its stack (64 address registers = 16 window
// units: each AND touches a12, i.e. the units 1..3 above the current base, and so raises the
// overflow of a live frame there; the rotations visit all 15 other units and end where they
// began). Needs PS.EXCM = 0 and PS.WOE = 1, interrupts up to level 3 masked (a nested entry
// would find a rotated window), and a1 = the current frame's real stack pointer. Registers are
// not changed.
    .macro  spill_all_windows
    and     a12, a12, a12
    rotw    3
    and     a12, a12, a12
    rotw    3
    and     a12, a12, a12
    rotw    3
    and     a12, a12, a12
    rotw    3
    and     a12, a12, a12
    rotw    4
    .endm

// a2..a15 and the special registers into the frame at a1; a0 is the scratch register.
    .macro  save_rest
    s32i    a2, a1, F_AR(2)
    s32i    a3, a1, F_AR(3)
    s32i    a4, a1, F_AR(4)
    s32i    a5, a1, F_AR(5)
    s32i    a6, a1, F_AR(6)
    s32i    a7, a1, F_AR(7)
    s32i    a8, a1, F_AR(8)
    s32i    a9, a1, F_AR(9)
    s32i    a10, a1, F_AR(10)
    s32i    a11, a1, F_AR(11)
    s32i    a12, a1, F_AR(12)
    s32i    a13, a1, F_AR(13)
    s32i    a14, a1, F_AR(14)
    s32i    a15, a1, F_AR(15)
    rsr     a0, sar
    s32i    a0, a1, RTOS_XT_FRAME_SAR
    rsr     a0, lbeg
    s32i    a0, a1, RTOS_XT_FRAME_LBEG
    rsr     a0, lend
    s32i    a0, a1, RTOS_XT_FRAME_LEND
    rsr     a0, lcount
    s32i    a0, a1, RTOS_XT_FRAME_LCOUNT
    movi    a0, 0                        // no loop-back inside the handler
    wsr     a0, lcount
    rsr     a0, scompare1
    s32i    a0, a1, RTOS_XT_FRAME_SCOMPARE1
    rsr     a0, acclo
    s32i    a0, a1, RTOS_XT_FRAME_ACCLO
    rsr     a0, acchi
    s32i    a0, a1, RTOS_XT_FRAME_ACCHI
    rsr     a0, br
    s32i    a0, a1, RTOS_XT_FRAME_BR
    rur.fcr a0
    s32i    a0, a1, RTOS_XT_FRAME_FCR
    rur.fsr a0
    s32i    a0, a1, RTOS_XT_FRAME_FSR
    ssi     f0, a1, RTOS_XT_FRAME_F(0)
    ssi     f1, a1, RTOS_XT_FRAME_F(1)
    ssi     f2, a1, RTOS_XT_FRAME_F(2)
    ssi     f3, a1, RTOS_XT_FRAME_F(3)
    ssi     f4, a1, RTOS_XT_FRAME_F(4)
    ssi     f5, a1, RTOS_XT_FRAME_F(5)
    ssi     f6, a1, RTOS_XT_FRAME_F(6)
    ssi     f7, a1, RTOS_XT_FRAME_F(7)
    ssi     f8, a1, RTOS_XT_FRAME_F(8)
    ssi     f9, a1, RTOS_XT_FRAME_F(9)
    ssi     f10, a1, RTOS_XT_FRAME_F(10)
    ssi     f11, a1, RTOS_XT_FRAME_F(11)
    ssi     f12, a1, RTOS_XT_FRAME_F(12)
    ssi     f13, a1, RTOS_XT_FRAME_F(13)
    ssi     f14, a1, RTOS_XT_FRAME_F(14)
    ssi     f15, a1, RTOS_XT_FRAME_F(15)
    .endm

// The special registers and a2..a15 from the frame at a1; a0 is the scratch register.
    .macro  restore_rest
    lsi     f0, a1, RTOS_XT_FRAME_F(0)
    lsi     f1, a1, RTOS_XT_FRAME_F(1)
    lsi     f2, a1, RTOS_XT_FRAME_F(2)
    lsi     f3, a1, RTOS_XT_FRAME_F(3)
    lsi     f4, a1, RTOS_XT_FRAME_F(4)
    lsi     f5, a1, RTOS_XT_FRAME_F(5)
    lsi     f6, a1, RTOS_XT_FRAME_F(6)
    lsi     f7, a1, RTOS_XT_FRAME_F(7)
    lsi     f8, a1, RTOS_XT_FRAME_F(8)
    lsi     f9, a1, RTOS_XT_FRAME_F(9)
    lsi     f10, a1, RTOS_XT_FRAME_F(10)
    lsi     f11, a1, RTOS_XT_FRAME_F(11)
    lsi     f12, a1, RTOS_XT_FRAME_F(12)
    lsi     f13, a1, RTOS_XT_FRAME_F(13)
    lsi     f14, a1, RTOS_XT_FRAME_F(14)
    lsi     f15, a1, RTOS_XT_FRAME_F(15)
    l32i    a0, a1, RTOS_XT_FRAME_FCR
    wur.fcr a0
    l32i    a0, a1, RTOS_XT_FRAME_FSR
    wur.fsr a0
    l32i    a0, a1, RTOS_XT_FRAME_BR
    wsr     a0, br
    l32i    a0, a1, RTOS_XT_FRAME_ACCHI
    wsr     a0, acchi
    l32i    a0, a1, RTOS_XT_FRAME_ACCLO
    wsr     a0, acclo
    l32i    a0, a1, RTOS_XT_FRAME_SCOMPARE1
    wsr     a0, scompare1
    l32i    a0, a1, RTOS_XT_FRAME_LBEG
    wsr     a0, lbeg
    l32i    a0, a1, RTOS_XT_FRAME_LEND
    wsr     a0, lend
    l32i    a0, a1, RTOS_XT_FRAME_LCOUNT
    wsr     a0, lcount
    l32i    a0, a1, RTOS_XT_FRAME_SAR
    wsr     a0, sar
    l32i    a2, a1, F_AR(2)
    l32i    a3, a1, F_AR(3)
    l32i    a4, a1, F_AR(4)
    l32i    a5, a1, F_AR(5)
    l32i    a6, a1, F_AR(6)
    l32i    a7, a1, F_AR(7)
    l32i    a8, a1, F_AR(8)
    l32i    a9, a1, F_AR(9)
    l32i    a10, a1, F_AR(10)
    l32i    a11, a1, F_AR(11)
    l32i    a12, a1, F_AR(12)
    l32i    a13, a1, F_AR(13)
    l32i    a14, a1, F_AR(14)
    l32i    a15, a1, F_AR(15)
    .endm

// ---- interrupt stacks ------------------------------------------------------------------------------
// One per core, core n's from rtos_xtensa_isr_stack + n * RTOS_XT_ISR_STACK_SIZE. Each core keeps
// its top in MISC0 and the place of the first frame (top - 16 - frame) in MISC1
// (xtensa::init_core_isr_stack), so the entries need no core number.
    .section .bss.rtos_xtensa_isr_stack, "aw", @nobits
    .align  16
    .global rtos_xtensa_isr_stack
rtos_xtensa_isr_stack:
    .space  RTOS_XT_ISR_STACK_SIZE * RTOS_XT_NUM_CORES

    .text
    .literal_position

// ---- level 1 -----------------------------------------------------------------------------------------
// From the user vector: a0 = EXCCAUSE, the interrupted a0 in EXCSAVE1, PS.EXCM = 1.
    .align  4
    .global rtos_xtensa_level1_entry
rtos_xtensa_level1_entry:
    bnei    a0, 4, .Luser_exception          // EXCCAUSE 4 = level-1 interrupt
    addi    a0, a1, -(16 + RTOS_XT_FRAME_SIZE)
    s32i    a1, a0, F_AR(1)
    mov     a1, a0
    rsr     a0, excsave1
    s32i    a0, a1, F_AR(0)
    rsr     a0, epc1
    s32i    a0, a1, RTOS_XT_FRAME_PC
    rsr     a0, ps                           // the interrupted PS, with EXCM set: RFE clears it
    s32i    a0, a1, RTOS_XT_FRAME_PS
    save_rest
    mov     a2, a1                           // the frame: a0..a3 survive CALL4s
    l32i    a1, a2, F_AR(1)                  // the interrupted stack pointer, for the spill
    movi    a0, RTOS_XT_PS_UM | RTOS_XT_PS_WOE | RTOS_XT_PS_INTLEVEL(RTOS_XT_EXCM_LEVEL)
    wsr     a0, ps
    rsync
    spill_all_windows
    rsr     a1, misc0                        // this core's interrupt stack
    movi    a0, RTOS_XT_PS_UM | RTOS_XT_PS_WOE | RTOS_XT_PS_INTLEVEL(1)
    wsr     a0, ps
    rsync
    mov     a6, a2                           // dispatch(frame) -> frame to resume
    movi    a3, rtos_xtensa_dispatch_level1
    callx4  a3
    mov     a1, a6
    // fall through

// Resume the frame at a1 (level 1: RFE). Every window but the current one is in memory.
    .global rtos_xtensa_restore_level1
rtos_xtensa_restore_level1:
    l32i    a0, a1, RTOS_XT_FRAME_PS         // EXCM = 1: levels <= 3 masked, no window exceptions
    wsr     a0, ps
    rsync
    restore_rest
    l32i    a0, a1, RTOS_XT_FRAME_PC
    wsr     a0, epc1
    l32i    a0, a1, F_AR(0)
    l32i    a1, a1, F_AR(1)
    rsync
    rfe

.Luser_exception:                            // a synchronous exception: fatal (EXCSAVE1 = a0)
    movi    a0, 9
    movi    a2, rtos_xtensa_fatal_entry      // a2 is lost: the state is reported, not resumed
    jx      a2

// ---- levels 2 and 3 ----------------------------------------------------------------------------------
    .macro  medium_level level
    .align  4
    .global rtos_xtensa_level\level\()_entry
rtos_xtensa_level\level\()_entry:            // the interrupted a0 in EXCSAVEn
    rsr     a0, misc0                        // on this core's interrupt stack: 0 < top - a1 <= 4096
    sub     a0, a0, a1
    addi    a0, a0, -1
    srli    a0, a0, 12                       // RTOS_XT_ISR_STACK_SIZE = 4096 (port.hpp checks it)
    bnez    a0, 1f
    addi    a0, a1, -(16 + RTOS_XT_FRAME_SIZE)  // nested in a handler: below its stack pointer
    j       2f
1:  rsr     a0, misc1
2:  s32i    a1, a0, F_AR(1)
    mov     a1, a0
    rsr     a0, excsave\level
    s32i    a0, a1, F_AR(0)
    rsr     a0, epc\level
    s32i    a0, a1, RTOS_XT_FRAME_PC
    rsr     a0, eps\level
    s32i    a0, a1, RTOS_XT_FRAME_PS
    save_rest
    mov     a2, a1                           // the frame
    l32i    a1, a2, F_AR(1)                  // the interrupted stack pointer, for the spill
    movi    a0, RTOS_XT_PS_UM | RTOS_XT_PS_WOE | RTOS_XT_PS_INTLEVEL(RTOS_XT_EXCM_LEVEL)
    wsr     a0, ps
    rsync
    spill_all_windows
    mov     a1, a2                           // the handlers' stack: below the frame
    movi    a0, RTOS_XT_PS_UM | RTOS_XT_PS_WOE | RTOS_XT_PS_INTLEVEL(\level)
    wsr     a0, ps
    rsync
    movi    a3, rtos_xtensa_dispatch_level\level
    callx4  a3
    movi    a0, RTOS_XT_PS_UM | RTOS_XT_PS_EXCM | RTOS_XT_PS_INTLEVEL(\level)
    wsr     a0, ps
    rsync
    l32i    a0, a1, RTOS_XT_FRAME_PS
    wsr     a0, eps\level
    l32i    a0, a1, RTOS_XT_FRAME_PC
    wsr     a0, epc\level
    restore_rest
    l32i    a0, a1, F_AR(0)
    l32i    a1, a1, F_AR(1)
    rsync
    rfi     \level
    .endm

    medium_level 2
    medium_level 3

// ---- first thread ----------------------------------------------------------------------------------------
// rtos_xtensa_start_first(frame): abandons the boot context (its windows are dropped, its stack is
// not used again) and resumes the first thread's initial frame.
    .align  4
    .global rtos_xtensa_start_first
rtos_xtensa_start_first:
    entry   a1, 32
    movi    a3, RTOS_XT_PS_UM | RTOS_XT_PS_EXCM | RTOS_XT_PS_INTLEVEL(RTOS_XT_EXCM_LEVEL)
    wsr     a3, ps
    rsync
    rsr     a3, windowbase                   // only the current window stays live
    ssl     a3
    movi    a4, 1
    sll     a4, a4
    wsr     a4, windowstart
    rsync
    mov     a1, a2
    j       rtos_xtensa_restore_level1
