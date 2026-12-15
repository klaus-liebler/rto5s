/* SPDX-License-Identifier: MIT
 *
 * ESP32-S3 boot selector (rtos/port/esp32s3/boot.hpp, apps/esp32s3/boot_selector.cpp): a RAM-only
 * image like esp32s3_ram.ld, but at the top of SRAM1 - 0x3FCD8000..0x3FCE96F0 in the data bus's
 * view (0x403C8000.. in the instruction bus's) - so that it can copy a firmware's RAM segments
 * below it and start that firmware. 70 KB for code, data and .bss together.
 */
ENTRY(rtos_esp32s3_entry)

/* ROM functions the port calls (ESP-IDF components/esp_rom/esp32s3/ld/esp32s3.rom.ld): the analog
 * configuration bus (clock_init.hpp), the ROM's CPU tick rate, the caches (start-up) */
PROVIDE(rom_i2c_writeReg = 0x40005d60);
PROVIDE(rom_i2c_writeReg_Mask = 0x40005d6c);
PROVIDE(ets_update_cpu_frequency = 0x40001a4c);
PROVIDE(ets_set_appcpu_boot_addr = 0x40000720);
PROVIDE(ets_delay_us = 0x40000600);
PROVIDE(ROM_Boot_Cache_Init = 0x40001668);
PROVIDE(rom_config_instruction_cache_mode = 0x40001a1c);
PROVIDE(rom_config_data_cache_mode = 0x40001a28);
PROVIDE(Cache_Invalidate_ICache_All = 0x400016d4);
PROVIDE(Cache_Invalidate_DCache_All = 0x400016e0);
PROVIDE(Cache_Disable_ICache = 0x4000186c);
PROVIDE(Cache_Enable_ICache = 0x40001878);
PROVIDE(Cache_Disable_DCache = 0x40001884);
PROVIDE(Cache_Enable_DCache = 0x40001890);
/* SPI flash for data (spi_flash.hpp, src/spi_flash.cpp) */
PROVIDE(esp_rom_spiflash_erase_sector = 0x400009fc);
PROVIDE(esp_rom_spiflash_write = 0x40000a14);
PROVIDE(esp_rom_spiflash_read = 0x40000a20);
PROVIDE(rom_Cache_Suspend_ICache = 0x4000189c);
PROVIDE(Cache_Resume_ICache = 0x400018a8);
PROVIDE(rom_Cache_Suspend_DCache = 0x400018b4);
PROVIDE(Cache_Resume_DCache = 0x400018c0);
/* PSRAM (psram.hpp, src/psram.cpp) */
PROVIDE(esp_rom_spi_cmd_config = 0x4000087c);
PROVIDE(esp_rom_spi_cmd_start = 0x40000888);
PROVIDE(esp_rom_spi_set_op_mode = 0x400008a0);
PROVIDE(esp_rom_spiflash_select_qio_pins = 0x40000a68);
PROVIDE(ets_efuse_get_spiconfig = 0x40001f74);
PROVIDE(ets_efuse_get_wp_pad = 0x40001fa4);
PROVIDE(Cache_Invalidate_Addr = 0x400016b0);


MEMORY
{
    /* the top 16 bytes below the ROM's region: the boot selector's handoff (boot.hpp) */
    iram (RX) : ORIGIN = 0x403C8000, LENGTH = 0x403D96F0 - 0x403C8000
    dram (RW) : ORIGIN = 0x3FCD8000, LENGTH = 0x3FCE96F0 - 0x3FCD8000
}

/* where the boot selector leaves the slot's image base (rtos/port/esp32s3/boot.hpp) */
_rtos_boot_handoff = 0x3FCE96F0;

SECTIONS
{
    .vectors ORIGIN(iram) :
    {
        KEEP(*(.vectors))
    } > iram

    .iram.text :
    {
        *(.iram1 .iram1.*)
        *(.literal .text .literal.* .text.* .stub .gnu.linkonce.literal.* .gnu.linkonce.t.*.literal .gnu.linkonce.t.*)
        *(.wifi0iram .wifi0iram.* .wifirxiram .wifirxiram.* .wifislpiram .wifislpiram.*)
        *(.wifislprxiram .wifislprxiram.* .wifiorslpiram .wifiorslpiram.* .wifiextrairam .wifiextrairam.*)
        . = ALIGN(16);
        _iram_end = ABSOLUTE(.);
    } > iram

    /* the data starts behind the bytes the code occupies, in the data bus's view */
    .data ORIGIN(dram) + (_iram_end - ORIGIN(iram)) :
    {
        . = ALIGN(16);
        *(.dram1 .dram1.*)
        *(.data .data.* .gnu.linkonce.d.* .sdata .sdata.*)
        *(.rodata .rodata.* .gnu.linkonce.r.*)
        /* libstdc++'s exception tables (unused without exceptions): here rather than as orphans
         * behind the code, where they would overlap .data (the same SRAM seen twice) */
        *(.gcc_except_table .gcc_except_table.*)
        *(.rodata_wlog_error .rodata_wlog_error.* .rodata_wlog_warning .rodata_wlog_warning.*)
        *(.rodata_wlog_info .rodata_wlog_info.* .rodata_wlog_debug .rodata_wlog_debug.*)
        *(.rodata_wlog_verbose .rodata_wlog_verbose.*)
        . = ALIGN(4);
        __init_array_start = .;
        KEEP(*(SORT_BY_INIT_PRIORITY(.init_array.*)))
        KEEP(*(.init_array .ctors))
        __init_array_end = .;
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

    /* External RAM (rtos/ext_ram.hpp, RTOS_EXT_RAM): zero-initialised objects in the PSRAM's top
     * 2 MB of the data bus, where psram.hpp maps the chip (a larger PSRAM starts lower, a smaller
     * one cannot hold the section: Psram::init() refuses). Nothing is loaded; Psram::init() zeroes it. */
    .ext_ram.bss 0x3E000000 - 0x200000 (NOLOAD) :
    {
        _rtos_ext_ram_bss_start = ABSOLUTE(.);
        *(.ext_ram.bss .ext_ram.bss.*)
        . = ALIGN(4);
        _rtos_ext_ram_bss_end = ABSOLUTE(.);
    }
    ASSERT(_rtos_ext_ram_bss_end <= 0x3E000000, "RTOS_EXT_RAM objects exceed the 2 MB PSRAM window")

    /* RTC fast memory (rtos/port/esp32s3/sleep.hpp, RTOS_RTC_NOINIT): kept across deep sleep, never
     * initialised (the ROM does not load it) */
    .rtc_noinit 0x600FE000 (NOLOAD) :
    {
        *(.rtc_noinit .rtc_noinit.*)
        . = ALIGN(4);
        _rtos_rtc_noinit_end = ABSOLUTE(.);
    }
    ASSERT(_rtos_rtc_noinit_end <= 0x60100000, "RTOS_RTC_NOINIT objects exceed the 8 KB RTC fast memory")

    /* no flash part */
    _rtos_xip_pages = 0;
    _rtos_xip_flash_offset = 0x10000;

    .xtensa.info 0 : { *(.xtensa.info) }
    .xt.prop 0 : { KEEP(*(.xt.prop .xt.prop.* .gnu.linkonce.prop.*)) }
    .xt.lit 0 : { KEEP(*(.xt.lit .xt.lit.* .gnu.linkonce.p.*)) }
    /* no unwinding (-fno-exceptions, .eh_frame gone): libstdc++'s exception tables (a std::string_view::
     * substr pulls functexcept.o in) would land as orphans behind .flash.text, on the pages of
     * .flash.rodata (tools/esp_image.py: "overlaps another one in the shared MMU pages") */
    /DISCARD/ : { *(.eh_frame .eh_frame_hdr .gcc_except_table .gcc_except_table.* .note.GNU-stack) }
}
