/* SPDX-License-Identifier: MIT
 * STM32G431xB (e.g. CBU6, RBT6): 128 KB flash, 32 KB contiguous SRAM (SRAM1 16K + SRAM2 6K +
 * CCM SRAM 10K aliased at 0x20005800; stm32g431xx.h). No data cache: DMA works on any SRAM.
 */
ENTRY(Reset_Handler)

MEMORY
{
  FLASH   (rx)  : ORIGIN = 0x08000000, LENGTH = 128K
  RAM     (rw)  : ORIGIN = 0x20000000, LENGTH = 32K
}

/* Main (MSP) stack: used by main() until Kernel::start(), then by interrupts only. */
_min_msp_size = 1K;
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

  .isr_vector : ALIGN(512)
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

  /* End of flash content, 8-byte rounded (flash programming granule: one double word). */
  __flash_used_end = ALIGN(LOADADDR(.data) + SIZEOF(.data), 8);
  /* Flash kept for data (file systems, settings) from rtos_flash_data_start to the end:
     rtos_add_firmware(... FLASH_DATA_START <address>) defines it; without one, none. */
  PROVIDE(rtos_flash_data_start = ORIGIN(FLASH) + LENGTH(FLASH));
  ASSERT(__flash_used_end <= rtos_flash_data_start, "flash overflow: the image reaches into the data region")

  .bss (NOLOAD) :
  {
    . = ALIGN(8);
    _sbss = .;
    *(.bss .bss.* COMMON)
    *(.dma_buffer .dma_buffer.*)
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

  /* the DMA buffers are part of .bss here (zeroed with it): no ranges of their own */
  PROVIDE(__dma_start = _ebss);
  PROVIDE(__dma_end = _ebss);
  PROVIDE(__sdmmc_start = _ebss);
  PROVIDE(__sdmmc_end = _ebss);

  ASSERT(_msp_limit + _min_msp_size <= _estack, "RAM overflow: no room for the main stack")
}
