/* SPDX-License-Identifier: MIT
 *
 * ESP32-S3, RAM-only image (docs/esp32s3.md, stage 1): the ROM loads every segment into SRAM1 and
 * jumps to rtos_esp32s3_entry. SRAM1 is one memory seen twice: the instruction bus at 0x40378000
 * and the data bus at 0x3FC88000 (0x6F0000 apart). The code comes first (I-bus addresses), the data
 * follows behind it (D-bus addresses of the bytes after the code).
 *
 * Upper end: the ROM's stacks and its own .bss/.data lie at 0x3FCE9710..0x3FCF0000 (ESP-IDF
 * bootloader.ld.in, esp32s3) and must survive the loading. The PRO CPU's boot stack
 * (0x3FCE9710..0x3FCEB710) stays the stack of main() and later the interrupt stack.
 * SRAM0 (0x40370000..0x40377FFF) is left to the instruction cache.
 */
ENTRY(rtos_esp32s3_entry)

/* ROM functions the port calls (ESP-IDF components/esp_rom/esp32s3/ld/esp32s3.rom.ld): the analog
 * configuration bus (clock_init.hpp) and the ROM's CPU tick rate */
PROVIDE(rom_i2c_writeReg = 0x40005d60);
PROVIDE(rom_i2c_writeReg_Mask = 0x40005d6c);
PROVIDE(ets_update_cpu_frequency = 0x40001a4c);

MEMORY
{
    iram (RX) : ORIGIN = 0x40378000, LENGTH = 0x403D9700 - 0x40378000
    dram (RW) : ORIGIN = 0x3FC88000, LENGTH = 0x3FCE9700 - 0x3FC88000
}

SECTIONS
{
    .vectors ORIGIN(iram) :
    {
        KEEP(*(.vectors))
    } > iram

    .text :
    {
        *(.literal .text .literal.* .text.* .stub .gnu.linkonce.literal.* .gnu.linkonce.t.*.literal .gnu.linkonce.t.*)
        . = ALIGN(16);
        _iram_end = ABSOLUTE(.);
    } > iram

    /* the data starts behind the bytes the code occupies, in the data bus's view */
    .rodata ORIGIN(dram) + (_iram_end - ORIGIN(iram)) :
    {
        . = ALIGN(16);
        *(.rodata .rodata.* .gnu.linkonce.r.*)
        . = ALIGN(4);
        __init_array_start = .;
        KEEP(*(SORT_BY_INIT_PRIORITY(.init_array.*)))
        KEEP(*(.init_array .ctors))
        __init_array_end = .;
    } > dram

    .data :
    {
        . = ALIGN(4);
        *(.data .data.* .gnu.linkonce.d.* .sdata .sdata.*)
        . = ALIGN(4);
    } > dram

    .bss (NOLOAD) :
    {
        . = ALIGN(4);
        _sbss = .;
        *(.bss .bss.* .sbss .sbss.* COMMON)
        . = ALIGN(4);
        _ebss = .;
    } > dram

    .xtensa.info 0 : { *(.xtensa.info) }
    .xt.prop 0 : { KEEP(*(.xt.prop .xt.prop.* .gnu.linkonce.prop.*)) }
    .xt.lit 0 : { KEEP(*(.xt.lit .xt.lit.* .gnu.linkonce.p.*)) }
    /DISCARD/ : { *(.eh_frame .eh_frame_hdr .note.GNU-stack) }
}
