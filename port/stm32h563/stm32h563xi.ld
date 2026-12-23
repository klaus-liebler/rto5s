/* SPDX-License-Identifier: MIT
 * STM32H563xI (e.g. VIT6, ZIT6): 2 MB flash, 640 KB contiguous SRAM (SRAM1 256K + SRAM2 64K + SRAM3 320K).
 * The top 64 KB of SRAM3 are reserved for DMA buffers (MPU: Normal Non-cacheable).
 */
ENTRY(Reset_Handler)

MEMORY
{
  FLASH   (rx)  : ORIGIN = 0x08000000, LENGTH = 2048K
  RAM     (rw)  : ORIGIN = 0x20000000, LENGTH = 576K
  RAM_DMA (rw)  : ORIGIN = 0x20090000, LENGTH = 64K
}

/* Main (MSP) stack: used by main() until Kernel::start(), then by interrupts only. */
_min_msp_size = 2K;
_estack = ORIGIN(RAM) + LENGTH(RAM);

/* The fault handlers an application does not define: rtos_port_fault, which writes the fault
   record (cortex_m/fault_record.hpp), or Default_Handler if the program has none. */
PROVIDE(rtos_port_fault = Default_Handler);
PROVIDE(HardFault_Handler = rtos_port_fault);
PROVIDE(MemManage_Handler = rtos_port_fault);
PROVIDE(BusFault_Handler = rtos_port_fault);
PROVIDE(UsageFault_Handler = rtos_port_fault);

SECTIONS
{
  /* no external RAM here: RTOS_EXT_RAM objects (rtos/ext_ram.hpp) must not link (ld reports a
   * reference to a discarded section) instead of landing in internal RAM as an orphan section */
  /DISCARD/ : { *(.ext_ram.bss .ext_ram.bss.*) }

  .isr_vector : ALIGN(1024)
  {
    KEEP(*(.isr_vector))
  } > FLASH

  .text :
  {
    *(.text .text.*)
    *(.rodata .rodata.*)
    . = ALIGN(4);
  } > FLASH

  .ARM.exidx :
  {
    *(.ARM.exidx* .gnu.linkonce.armexidx.*)
  } > FLASH

  .init_array :
  {
    . = ALIGN(4);
    __init_array_start = .;
    KEEP(*(SORT(.init_array.*)))
    KEEP(*(.init_array))
    __init_array_end = .;
  } > FLASH

  _sidata = LOADADDR(.data);
  .data :
  {
    . = ALIGN(8);
    _sdata = .;
    *(.data .data.*)
    . = ALIGN(8);
    _edata = .;
  } > RAM AT > FLASH

  /* End of flash content, 32-byte rounded for the MPU limit. */
  __flash_used_end = ALIGN(LOADADDR(.data) + SIZEOF(.data), 32);
  /* Flash kept for data (file systems, settings) from rtos_flash_data_start to the end:
     rtos_add_firmware(... FLASH_DATA_START <address>) defines it; without one, none. */
  PROVIDE(rtos_flash_data_start = ORIGIN(FLASH) + LENGTH(FLASH));
  ASSERT(__flash_used_end <= rtos_flash_data_start, "flash overflow: the image reaches into the data region")

  .bss (NOLOAD) :
  {
    . = ALIGN(8);
    _sbss = .;
    *(.bss .bss.* COMMON)
    . = ALIGN(8);
    _ebss = .;
  } > RAM AT > RAM  /* load = run address: ld would continue .data's flash LMA (tools/check_noload.py) */

  /* Not cleared at start-up: what a program keeps over a reset (the fault record). */
  .noinit (NOLOAD) :
  {
    . = ALIGN(8);
    *(.noinit .noinit.*)
    . = ALIGN(8);
  } > RAM AT > RAM
  /* Lower end of the main stack's room (MSPLIM on the Cortex-M33). */
  _msp_limit = ADDR(.noinit) + SIZEOF(.noinit);

  /* DMA buffers: zeroed at start-up like .bss (startup.cpp), then __init_array constructs what
     has a constructor. Not loaded: an initial value other than 0 would be lost -
     tools/check_noload.py refuses the image then. */
  .dma_buffer (NOLOAD) :
  {
    . = ALIGN(32);
    __dma_start = .;
    *(.dma_buffer .dma_buffer.*)
    . = ALIGN(32);
    __dma_end = .;
  } > RAM_DMA
  /* no SDMMC buffer section on the H5 (startup.cpp zeroes an empty range) */
  PROVIDE(__sdmmc_start = __dma_end);
  PROVIDE(__sdmmc_end = __dma_end);

  ASSERT(_msp_limit + _min_msp_size <= _estack, "RAM overflow: no room for the main stack")
}
