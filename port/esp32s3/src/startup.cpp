// SPDX-License-Identifier: MIT
//
// ESP32-S3 start-up without a second-stage bootloader (docs/esp32s3.md, stage 1).
//
// The ROM has copied the image's segments (code, .rodata, .data) into SRAM and calls
// rtos_esp32s3_entry on the PRO CPU, on its own boot stack (0x3FCE9710..0x3FCEB710), windowed
// ABI, interrupts off (INTENABLE = 0), the APP CPU held in reset. What it does not do: .bss, the
// constructors, the vector table, the coprocessors - and it left watchdogs running.
//
// Contract violations: -fcontract-evaluation-semantic=quick_enforce traps (ILL instruction ->
// IllegalInstruction exception -> rtos_xtensa_fatal).
#include <cerrno>
#include <cstddef>
#include <cstdint>

#include "rtos/port/esp32s3/chip.hpp"
#include "rtos/port/xtensa/core.hpp"

namespace esp32s3 = rtos::port::esp32s3;
namespace xtensa = rtos::port::xtensa;

extern "C" {
extern std::uint32_t _sbss, _ebss;
extern void (*__init_array_start[])();
extern void (*__init_array_end[])();
extern char rtos_vector_table[];
int main();

/// Board hook for pin-level fixes that cannot wait for main(): runs before .bss is zeroed and the
/// constructors run. Peripheral register writes only. Default: nothing.
[[gnu::weak]] void board_early_init() noexcept {}

[[noreturn, gnu::used]] void rtos_esp32s3_entry() noexcept {
    esp32s3::watchdogs_off();
    board_early_init();
    xtensa::write_intenable(0);
    xtensa::write_vecbase(reinterpret_cast<std::uintptr_t>(rtos_vector_table));
    // User vector mode (level-1 interrupts through the user vector, the port's entry), window
    // overflow exceptions on, interrupt level 0 (nothing is enabled yet).
    xtensa::write_ps(xtensa::ps::um | xtensa::ps::woe);
    xtensa::write_cpenable(xtensa::cp_fpu);  // the FPU for everyone; the context switch saves it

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

[[noreturn]] void abort() noexcept {
    esp32s3::console::write("\n*** abort\n");
    esp32s3::console::flush();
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
