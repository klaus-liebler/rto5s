// SPDX-License-Identifier: MIT
//
// Cost of one context switch with and without the MPU stack guard (rto5s_config::port::stack_guard),
// in core cycles (DWT_CYCCNT). kbench measures whole kernel services; this program measures the
// switch alone and prints the median, which kbench does not.
//
//   one sample: thread A reads the counter and calls yield(); PendSV switches to thread B of the
//   same priority, which returns from its own yield() and reads the counter
//
// * Two images from this source per placement, SWITCHBENCH_STACK_GUARD 1 and 0. Everything else is
//   the same, fault_record included (config/rto5s_config.hpp).
// * SWITCHBENCH_PAD moves all code by that many bytes: where the switch lies relative to the
//   32-byte cache lines and the 64-bit fetches of the Cortex-M7 changes its cycles, and the guard's own
//   instructions move what follows them. Compare over all placements, not a single pair.
// * The SysTick is off while the samples are taken: no maximum contains a tick.
//
// The console ends with "SWITCH RESULT: PASS" (performance_comparisons/run_hw.py). Emulator values
// are instruction counts, not cycles.
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

#include "board/chip.hpp"
#include "board/fcu.hpp"
#include "rtos/port/cortex_m/cycle_counter.hpp"
#include "rtos/port/cortex_m/registers.hpp"
#include "rtos/rtos.hpp"

#define SWITCHBENCH_STR2(x) #x
#define SWITCHBENCH_STR(x) SWITCHBENCH_STR2(x)

// The first code of the image (this object is linked first): moves everything behind it.
__asm(".pushsection .text.0switchbench_pad, \"ax\", %progbits\n"
      ".balign 32\n"
      ".global switchbench_pad\n"
      "switchbench_pad:\n"
      ".space 32 + " SWITCHBENCH_STR(SWITCHBENCH_PAD) "\n"
      ".popsection\n");
extern "C" const std::byte switchbench_pad[];

using Port = board::Port;
using Kernel = rtos::Kernel<Port>;

Kernel kernel;
RTOS_BOARD_BIND_KERNEL(kernel)

namespace {

namespace cortex_m = rtos::port::cortex_m;
using cortex_m::CycleCounter;

constexpr std::size_t warm_up = 200;
constexpr std::size_t count = 10'000;
constexpr std::uint8_t priority = 10;

std::array<std::uint32_t, count> samples;
std::size_t taken = 0;  // warm-up included
volatile std::uint32_t t_start = 0;

/// Ends the sample the other thread began and begins the next one.
void hand_over() noexcept {
    t_start = CycleCounter::now();
    kernel.yield();
    const std::uint32_t cycles = CycleCounter::now() - t_start;
    if (taken >= warm_up && taken - warm_up < count) {
        samples[taken - warm_up] = cycles;
    }
    ++taken;
}

struct ThreadSlot {
    Kernel::Thread tcb;
    alignas(8) std::array<std::byte, 1024> stack;
};
ThreadSlot runner_slot;
ThreadSlot partner_slot;

void partner_main(void*) {
    for (;;) {
        hand_over();
    }
}

void print_value(const char* name, std::uint32_t value) {
    board::print(name);
    board::print_dec(value);
}

void runner_main(void*) {
    const std::uint32_t systick = cortex_m::systick::CTRL::read();
    cortex_m::systick::CTRL::write(systick & ~cortex_m::systick::ctrl_enable);
    while (taken < warm_up + count) {
        hand_over();
    }
    cortex_m::systick::CTRL::write(systick);

    std::ranges::sort(samples);
    print_value("SWITCH sysclk_hz: ", board::sysclk_hz);
    print_value("\nSWITCH one switch by yield(): min ", samples.front());
    print_value(" p25 ", samples[count / 4]);
    print_value(" median ", samples[count / 2]);
    print_value(" p75 ", samples[count * 3 / 4]);
    print_value(" p99 ", samples[count * 99 / 100]);
    print_value(" max ", samples.back());
    print_value(" n ", count);
    board::print("\nSWITCH RESULT: PASS\n");
    board::flush();
    for (;;) {
        kernel.sleep(1000);
    }
}

void create(ThreadSlot& slot, const char* name, Kernel::Entry entry) {
    kernel.create_thread(slot.tcb,
                         {.name = name, .entry = entry, .arg = nullptr, .stack = slot.stack, .priority = priority});
}

}  // namespace

int main() {
    board::init();
    CycleCounter::enable();
    board::print("\nrto5s switchbench guard=" SWITCHBENCH_STR(SWITCHBENCH_STACK_GUARD) " pad=" SWITCHBENCH_STR(
        SWITCHBENCH_PAD) "\n");
    if (reinterpret_cast<std::uintptr_t>(switchbench_pad) % 32 != 0) {  // refers to the padding: it stays linked
        board::print("SWITCH RESULT: FAIL (padding)\n");
    }
    Port::configure(board::sysclk_hz, 1000);
    create(runner_slot, "runner", &runner_main);
    create(partner_slot, "partner", &partner_main);
    kernel.start();
}
