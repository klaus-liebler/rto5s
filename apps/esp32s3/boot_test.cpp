// SPDX-License-Identifier: EUPL-1.2
//
// ESP32-S3 boot self-test (docs/esp32s3.md, stage 1): what the start-up must have done before
// main() - the ROM loaded the image without a second-stage bootloader, .data holds its start
// values, .bss is zero, the constructors ran, our vector table handles the window overflows of a
// deep call chain, the FPU is enabled, the cycle counter runs. Ends with exactly one line
//
//     SELFTEST RESULT: PASS (n/n)      or      SELFTEST RESULT: FAIL (k/n)
#include <array>
#include <cstdint>
#include <string_view>

#include "rtos/port/esp32s3/chip.hpp"
#include "rtos/port/xtensa/core.hpp"

extern "C" char rtos_vector_table[];

namespace con = rtos::port::esp32s3::console;
namespace xtensa = rtos::port::xtensa;

namespace {

unsigned passed = 0;
unsigned failed = 0;

void report(std::string_view name, bool ok) {
    con::write(ok ? "[selftest] PASS " : "[selftest] FAIL ");
    con::write_dec(passed + failed + 1);
    con::write(" ");
    con::write(name);
    con::write("\n");
    (ok ? passed : failed)++;
}

// .data: start values that only the image can bring
std::uint32_t data_word = 0x1234'5678;
std::array<std::uint8_t, 5> data_bytes{1, 2, 3, 4, 5};

// .bss: the start-up zeroes it (the ROM does not; QEMU's RAM starts zeroed, the chip's does not)
std::array<std::uint32_t, 64> bss_words;

// a constructor that the start-up must run
struct Constructed {
    std::uint32_t value;
    Constructed() noexcept : value(0xC0DE) {}
};
Constructed constructed;

// A call chain deeper than the 64 physical registers: every level holds a call8 frame, so the
// windows spill to the stacks (our overflow vectors) and come back (our underflow vectors).
[[gnu::noinline]] std::uint32_t deep(std::uint32_t depth, std::uint32_t salt) {
    volatile std::uint32_t local = salt * 3 + depth;  // lives in the frame across the inner call
    if (depth == 0) {
        return local;
    }
    std::uint32_t inner = deep(depth - 1, salt + 1);
    __asm volatile("" : "+r"(inner));  // no tail-recursion elimination: the frames must stay
    return inner + local;
}
std::uint32_t deep_expected(std::uint32_t depth, std::uint32_t salt) {
    std::uint32_t sum = 0;
    for (std::uint32_t d = depth + 1; d-- > 0; ++salt) {
        sum += salt * 3 + d;
    }
    return sum;
}

[[gnu::noinline]] float fpu_work(float a, float b) { return a / b + a * b; }

}  // namespace

int main() {
    con::write("\nrto5s boot test - ESP32-S3, PRO CPU ");
    con::write_dec(xtensa::read_prid() >> 13 & 1);
    con::write("\n");

    report(".data start values", data_word == 0x1234'5678 && data_bytes[4] == 5);
    bool zero = true;
    for (auto w : bss_words) {
        zero = zero && w == 0;
    }
    report(".bss zeroed", zero);
    report("constructors ran", constructed.value == 0xC0DE);
    report("vector table at VECBASE", xtensa::read_vecbase() == reinterpret_cast<std::uintptr_t>(rtos_vector_table));
    report("window overflow/underflow (call depth 100)", deep(100, 7) == deep_expected(100, 7));
    volatile float a = 7.5f;
    volatile float b = 2.5f;
    report("FPU enabled", (xtensa::read_cpenable() & xtensa::cp_fpu) != 0 && fpu_work(a, b) == 3.0f + 18.75f);
    const std::uint32_t c0 = xtensa::read_ccount();
    for (int i = 0; i < 1000; ++i) {
        asm volatile("" ::: "memory");  // keeps the loop
    }
    // > 0 only: QEMU derives CCOUNT from virtual time (-icount: 250 MIPS) at the 40 MHz clock, so
    // the loop's ~4000 instructions count only ~650 cycles there; the hardware counts >= 4000.
    report("cycle counter runs", xtensa::read_ccount() - c0 > 0);

    con::write(failed == 0 ? "SELFTEST RESULT: PASS (" : "SELFTEST RESULT: FAIL (");
    con::write_dec(passed);
    con::write("/");
    con::write_dec(passed + failed);
    con::write(")\n");
    con::flush();
    return 0;
}
