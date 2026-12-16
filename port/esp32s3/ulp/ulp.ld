/* SPDX-License-Identifier: MIT
 *
 * ULP-RISC-V program (port/esp32s3/ulp, rtos_esp32s3_ulp_program in port/esp32s3/CMakeLists.txt):
 * the coprocessor sees the RTC slow memory at 0 (the main CPUs' 0x50000000). The program owns its
 * first RTOS_ULP_RESERVE bytes (rtos/port/esp32s3/ulp.hpp ulp::reserve): code from the reset
 * vector at 0, data, .bss (ulp::load zeroes the whole area), the stack at the top.
 * As ESP-IDF v6.0 ulp/ld/ulp_riscv.ld; the RTC peripherals as ulp/ld/esp32s3.peripherals.ld.
 */
ENTRY(rtos_ulp_reset)

PROVIDE(RTCCNTL = 0x8000);
PROVIDE(RTCIO = 0xA400);
PROVIDE(SENS = 0xC800);

MEMORY
{
    ram (RWX) : ORIGIN = 0, LENGTH = 4096
}

SECTIONS
{
    .text :
    {
        KEEP(*(.text.reset))  /* the reset vector at 0 */
        *(.text .text.*)
    } > ram
    .rodata ALIGN(4) : { *(.rodata .rodata.* .srodata .srodata.*) } > ram
    .data ALIGN(4) : { *(.data .data.* .sdata .sdata.*) } > ram
    .bss ALIGN(4) (NOLOAD) : { *(.bss .bss.* .sbss .sbss.* COMMON) } > ram
    __stack_top = ORIGIN(ram) + LENGTH(ram);
    ASSERT(ADDR(.bss) + SIZEOF(.bss) <= __stack_top - 256, "ULP program: less than 256 bytes left for the stack")
    /DISCARD/ : { *(.comment .riscv.attributes .note.*) }
}
