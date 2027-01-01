// SPDX-License-Identifier: MIT
//
// ESP32-S3 start-up without a second-stage bootloader (docs/esp32s3.md, stage 1).
//
// The ROM has copied the image's RAM segments (vectors, start-up, IRAM code, .data) into SRAM and calls
// rtos_esp32s3_entry on the PRO CPU, on its own boot stack (0x3FCE9710..0x3FCEB710), windowed
// ABI, interrupts off (INTENABLE = 0), the APP CPU held in reset. What it does not do: .bss, the
// constructors, the vector table, the coprocessors, the flash mapping for the code and constant
// data that execute in place (esp32s3.ld, xip.hpp) - and it left watchdogs running.
//
// This file is linked into the RAM part: the flash mapping runs first and touches nothing in flash.
//
// Contract violations: -fcontract-evaluation-semantic=quick_enforce traps (ILL instruction ->
// IllegalInstruction exception -> rtos_xtensa_fatal).
#include <cerrno>
#include <cstddef>
#include <cstdint>

#include "rtos/log/stdio_retarget.hpp"
#include "rtos/port/esp32s3/boot.hpp"
#include "rtos/port/esp32s3/chip.hpp"
#include "rtos/port/esp32s3/power.hpp"
#include "rtos/port/esp32s3/xip.hpp"
#include "rtos/port/xtensa/core.hpp"
#include "rtos/port/xtensa/port.hpp"

namespace esp32s3 = rtos::port::esp32s3;
namespace xtensa = rtos::port::xtensa;

extern "C" {
extern std::uint32_t _sbss, _ebss;
extern void (*__init_array_start[])();
extern void (*__init_array_end[])();
extern char rtos_vector_table[];
extern char _rtos_xip_flash_offset[], _rtos_xip_pages[];  // linker script values (their addresses)
int main();

// In .data, not .bss: map_flash() sets it before .bss is zeroed (boot.hpp)
[[gnu::section(".data.rtos_esp32s3_image_base")]] std::uint32_t rtos_esp32s3_image_base = 0;

// ROM (esp32s3.rom.ld, rom/cache.h)
void ROM_Boot_Cache_Init();
void rom_config_instruction_cache_mode(std::uint32_t size, std::uint8_t ways, std::uint8_t line);
void rom_config_data_cache_mode(std::uint32_t size, std::uint8_t ways, std::uint8_t line);
std::uint32_t Cache_Disable_ICache();
std::uint32_t Cache_Disable_DCache();
void Cache_Enable_ICache(std::uint32_t autoload);
void Cache_Enable_DCache(std::uint32_t autoload);
void Cache_Invalidate_ICache_All();
void Cache_Invalidate_DCache_All();

/// Board hook for pin-level fixes that cannot wait for main(): runs before .bss is zeroed and the
/// constructors run. Peripheral register writes only. Default: nothing.
[[gnu::weak]] void board_early_init() noexcept {}

/// Maps the flash part (bootloader_utility.c set_cache_and_start_app): caches off, every MMU entry
/// invalid, pages 0..n-1 of both buses to the flash pages behind the boot image, core 0's buses on,
/// caches invalidated and on (no autoload). Volatile accesses and ROM calls only: nothing here may
/// live in flash. The APP CPU's buses stay shut until it is started.
///
/// The boot image lies at flash offset 0 (the ROM loaded it), or at the image base the boot
/// selector hands over (boot.hpp): its flash part then lies that much further. The handoff is
/// cleared, so a reset without the selector does not take it up again.
[[gnu::always_inline]] inline void map_flash() noexcept {
    namespace x = esp32s3::xip;
    namespace b = esp32s3::boot;
    const auto reg = [](std::uintptr_t a) -> volatile std::uint32_t& { return *reinterpret_cast<volatile std::uint32_t*>(a); };
    auto* handoff = reinterpret_cast<volatile std::uint32_t*>(_rtos_boot_handoff);
    std::uint32_t base = 0;
    if (handoff[0] == b::handoff_magic && handoff[2] == (handoff[1] ^ ~b::handoff_magic) && handoff[1] % x::page_size == 0) {
        base = handoff[1];
    }
    handoff[0] = 0;
    rtos_esp32s3_image_base = base;
    const auto first_page =
        (base + static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(_rtos_xip_flash_offset))) / x::page_size;
    const auto pages = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(_rtos_xip_pages));
    // A direct boot is a "RAM app" to the ROM: it has not initialised the cache, its owners and the
    // MMU (esp_rom_caps.h ESP_ROM_RAM_APP_NEEDS_MMU_INIT; mmu_hal_init calls this). QEMU does not
    // need it, the chip does.
    ROM_Boot_Cache_Init();
    // Cache geometry as ESP-IDF's call_start_cpu0 sets it (Kconfig defaults): instruction cache
    // 16 KB in SRAM0 below the IRAM, data cache 32 KB in the upper half of SRAM2 (neither is
    // memory of this image), 8 ways, 32-byte lines. Without it the instruction cache of a direct
    // boot has no memory: fetches from the instruction bus fault while data bus reads work.
    rom_config_instruction_cache_mode(0x4000, 8, 32);
    rom_config_data_cache_mode(0x8000, 8, 32);
    Cache_Disable_ICache();
    Cache_Disable_DCache();
    for (unsigned i = 0; i < x::mmu_entries; ++i) {
        reg(x::reg::mmu_table + 4 * i) = i < pages ? x::mmu_flash_entry(first_page + i) : x::field::mmu_invalid;
    }
    reg(x::reg::icache_ctrl1) = reg(x::reg::icache_ctrl1) & ~x::field::icache_shut_core0_bus;
    reg(x::reg::dcache_ctrl1) = reg(x::reg::dcache_ctrl1) & ~x::field::dcache_shut_core1_bus;
    Cache_Invalidate_ICache_All();
    Cache_Invalidate_DCache_All();
    Cache_Enable_ICache(0);
    Cache_Enable_DCache(0);
}

[[noreturn, gnu::used]] void rtos_esp32s3_entry() noexcept {
    map_flash();
    esp32s3::watchdogs_off();
    // ESP-IDF's start-up power settings (clock gating in waiti and of memories, no forced
    // regulators, unused peripherals off): power.hpp
    esp32s3::power::startup();
    board_early_init();
    xtensa::write_intenable(0);
    xtensa::write_vecbase(reinterpret_cast<std::uintptr_t>(rtos_vector_table));
    // User vector mode (level-1 interrupts through the user vector, the port's entry), window
    // overflow exceptions on, interrupt level 0 (nothing is enabled yet).
    xtensa::write_ps(xtensa::ps::um | xtensa::ps::woe);
    xtensa::write_cpenable(xtensa::cp_fpu);  // the FPU for everyone; the context switch saves it
    xtensa::init_core_isr_stack();

    for (std::uint32_t* dst = &_sbss; dst < &_ebss;) {
        *dst++ = 0;
    }
    for (auto* ctor = __init_array_start; ctor != __init_array_end; ++ctor) {
        (*ctor)();
    }
    main();
    for (;;) {
        __asm volatile("waiti 0");
    }
}

// ---- APP CPU (app_cpu.hpp) ------------------------------------------------------------------------
// The ROM starts the APP CPU at the address ets_set_appcpu_boot_addr gave it, on a stack of its
// own, windowed. rtos_esp32s3_entry_core1 drops that context (only the current window stays live,
// as rtos_xtensa_start_first does) and calls rtos_esp32s3_core1_main on the stack app_cpu::start
// set up. Both are in the RAM part (this file): the APP CPU's cache buses may be shut until then.
void (*volatile rtos_esp32s3_core1_entry)() noexcept = nullptr;
volatile std::uint32_t rtos_esp32s3_core1_stack_top = 0;
volatile std::uint32_t rtos_esp32s3_core1_up = 0;
void ets_set_appcpu_boot_addr(std::uint32_t address);

[[noreturn, gnu::used]] void rtos_esp32s3_core1_main() noexcept {
    ets_set_appcpu_boot_addr(0);
    xtensa::write_intenable(0);
    xtensa::write_vecbase(reinterpret_cast<std::uintptr_t>(rtos_vector_table));
    xtensa::write_ps(xtensa::ps::um | xtensa::ps::woe);
    xtensa::write_cpenable(xtensa::cp_fpu);
    xtensa::init_core_isr_stack();
    __atomic_store_n(&rtos_esp32s3_core1_up, 1u, __ATOMIC_RELEASE);
    rtos_esp32s3_core1_entry();
    for (;;) {
        __asm volatile("waiti 0");
    }
}

/// Every fatal vector ends here (port/xtensa_lx7/src/vectors.S): report and stop. The vector number
/// is 2..7 for interrupt levels 2..7, 8 kernel exception, 9 user exception, 10 double exception.
[[noreturn, gnu::used]] void rtos_xtensa_fatal(std::uint32_t vector, std::uint32_t exccause, std::uint32_t epc1,
                                               std::uint32_t excvaddr) noexcept {
    namespace con = esp32s3::console;
    con::write("\n*** FATAL vector=");
    con::write_dec(vector);
    con::write(" EXCCAUSE=");
    con::write_dec(exccause);
    con::write(" EPC1=");
    con::write_hex(epc1);
    con::write(" EXCVADDR=");
    con::write_hex(excvaddr);
    con::write("\n");
    con::flush();
    for (;;) {
        __asm volatile("waiti 15");
    }
}

// No heap at run time: newlib-nano's printf family references malloc, so _sbrk exists - and always refuses.
[[gnu::used]] void* _sbrk(std::ptrdiff_t) noexcept {
    errno = ENOMEM;
    return reinterpret_cast<void*>(-1);
}

/// A violated contract ends here through std::terminate: the return address alone is always the
/// same, so the callers follow - for xtensa-esp32s3-elf-addr2line -Cfipe <elf> <addresses>.
[[noreturn, gnu::noinline]] void abort() noexcept {
    namespace con = esp32s3::console;
    std::uint32_t pc, sp;
    // All live windows but this one to their stacks (interrupts.S, spill_all_windows), then the
    // chain of the windowed ABI: a0 and a1 of the caller are saved below this frame's sp.
    __asm volatile(
        "rsil a2, 3\n"
        "and a12, a12, a12\n rotw 3\n and a12, a12, a12\n rotw 3\n and a12, a12, a12\n rotw 3\n"
        "and a12, a12, a12\n rotw 3\n and a12, a12, a12\n rotw 4\n" ::: "a2", "memory");
    __asm volatile("mov %0, a0\n mov %1, a1" : "=r"(pc), "=r"(sp));
    con::write("\n*** abort (a contract violation: std::terminate), called from");
    for (unsigned i = 0; i < 16; ++i) {
        // the top two bits of a return address hold the window increment; - 3: into the call
        const std::uint32_t at = ((pc & 0x3FFF'FFFFu) | 0x4000'0000u) - 3;
        if (pc == 0 || sp % 4 != 0 || sp < 0x3FC8'8010u || sp >= 0x3FD0'0000u) {
            break;
        }
        con::write(" ");
        con::write_hex(at);
        const auto* saved = reinterpret_cast<const std::uint32_t*>(sp - 16);
        pc = saved[0];
        if (saved[1] <= sp) {
            break;  // the stack grows down: a caller's frame lies above
        }
        sp = saved[1];
    }
    con::write("\n");
    con::flush();
    for (;;) {
        __asm volatile("waiti 15");
    }
}
}

namespace rtos::port::esp32s3::console {

void write_hex(std::uint32_t value) noexcept {
    put('0');
    put('x');
    for (int shift = 28; shift >= 0; shift -= 4) {
        put("0123456789ABCDEF"[(value >> shift) & 0xF]);
    }
}

void write_dec(std::uint32_t value) noexcept {
    char buf[10];
    int n = 0;
    do {
        buf[n++] = static_cast<char>('0' + value % 10);
        value /= 10;
    } while (value != 0);
    while (n > 0) {
        put(buf[--n]);
    }
}

}  // namespace rtos::port::esp32s3::console

// The APP CPU's first instructions (see rtos_esp32s3_core1_main): PS with EXCM (no window
// exceptions), WINDOWSTART = the current window only, the new stack, PS for C++, CALL4.
asm(R"(
    .section .iram1.core1_entry, "ax"
    .literal_position
    .align  4
    .global rtos_esp32s3_entry_core1
    .type   rtos_esp32s3_entry_core1, @function
rtos_esp32s3_entry_core1:
    entry   a1, 32
    movi    a3, 0x33                    /* PS: UM, EXCM, INTLEVEL 3 */
    wsr     a3, ps
    rsync
    rsr     a3, windowbase
    ssl     a3
    movi    a4, 1
    sll     a4, a4
    wsr     a4, windowstart
    rsync
    movi    a3, rtos_esp32s3_core1_stack_top
    l32i    a1, a3, 0
    movi    a3, 0x40020                 /* PS: WOE, UM, INTLEVEL 0 */
    wsr     a3, ps
    rsync
    movi    a3, rtos_esp32s3_core1_main
    callx4  a3
1:  waiti   0
    j       1b

    /* Core 1 while no one uses it (app_cpu::park): no interrupt enabled, waiting. In RAM and
       without data accesses: its cache buses are shut. */
    .align  4
    .global rtos_esp32s3_park_core1
    .type   rtos_esp32s3_park_core1, @function
rtos_esp32s3_park_core1:
    entry   a1, 32
    movi    a3, 0
    wsr     a3, intenable
    rsync
2:  waiti   15
    j       2b
)");
