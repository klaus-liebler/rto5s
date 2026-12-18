// SPDX-License-Identifier: MIT
//
// Benchmark of the PLC bytecode VM (docs/plc.md): how many IEC 61131-3 bytecode instructions per
// second the chip executes. program.st, compiled by the FCU web UI's compiler (compile.mjs), holds
//
//   MACHINE      a typical automation program (a filling and capping station: interlocks, timers,
//                counters, a step sequence, analog scaling, a PI controller, an alarm list) with a
//                simulated plant, which runs between its cycles and is not measured
//   B_BITS ...   one group of instructions each
//
// Each is a task of one image. A row: the PLC cycle's time (Vm::run_cycle, DWT_CYCCNT), the core
// cycles per bytecode instruction and the instructions per second. The SysTick (1 kHz) keeps
// running, as in a product. The image runs from RAM, as docs/plc.md describes.
//
// The run is checked: every task must execute exactly the instructions, and leave exactly the data
// segment, of the compiler's TypeScript VM (expected.hpp). The console ends with
// "PLCBENCH RESULT: PASS". On a NUCLEO-H743ZI (performance_comparisons/run_hw.py); in the emulators
// the numbers mean nothing (they count instructions, not cycles).
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "board/chip.hpp"
#include "board/fcu.hpp"
#include "expected.hpp"
#include "rtos/plc/vm.hpp"
#include "rtos/port/cortex_m/cycle_counter.hpp"
#include "rtos/rtos.hpp"

namespace {

struct Config : rtos::DefaultConfig {
    static constexpr std::size_t max_threads = 1;
    static constexpr std::size_t notify_slots = 1;
};
using Kernel = rtos::Kernel<board::Port, Config>;

}  // namespace

Kernel kernel;
RTOS_BOARD_BIND_KERNEL(kernel)

namespace {

using rtos::port::cortex_m::CycleCounter;
namespace plc = rtos::plc;

constexpr std::uint8_t image_in_flash[] = {
#embed "program.img"
};
alignas(4) std::array<std::uint8_t, sizeof(image_in_flash)> image;
alignas(8) std::array<std::uint8_t, expected::data_size> data;
std::array<plc::Context, plc::max_tasks> contexts;
plc::Vm vm{data, contexts};

Kernel::Thread bench_tcb;
alignas(8) std::array<std::byte, 4096> bench_stack;

/// v / 10^decimals as a decimal fraction
void print_fixed(std::uint64_t v, unsigned decimals) {
    std::uint32_t scale = 1;
    for (unsigned i = 0; i < decimals; ++i) scale *= 10;
    board::print_dec(static_cast<std::uint32_t>(v / scale));
    board::print(".");
    const auto fraction = static_cast<std::uint32_t>(v % scale);
    for (std::uint32_t s = scale / 10; s > 1 && fraction < s; s /= 10) board::print("0");
    board::print_dec(fraction);
}

void print_us(std::uint32_t cycles) { print_fixed(std::uint64_t{cycles} * 100 / (board::sysclk_hz / 1'000'000), 2); }

[[noreturn]] void finish(const char* failure) {
    board::print("PLCBENCH RESULT: ");
    board::print(failure == nullptr ? "PASS" : "FAIL ");
    if (failure != nullptr) board::print(failure);
    board::print("\n");
    board::flush();
    for (;;) kernel.sleep(1000);
}

void run_task(std::size_t task, const expected::Task& want) {
    std::uint64_t cycles = 0;
    std::uint64_t instructions = 0;
    std::uint32_t shortest = UINT32_MAX;
    std::uint32_t longest = 0;
    for (std::uint32_t k = 0; k < want.cycles; ++k) {
        const std::uint32_t now_ms = k * expected::dt_ms;
        if (task == 0 && vm.run_cycle(expected::sim_task, now_ms).state != plc::RunState::done) finish("SIM trapped");
        const std::uint32_t t0 = CycleCounter::now();
        const plc::RunResult r = vm.run_cycle(task, now_ms);
        const std::uint32_t t = CycleCounter::now() - t0;
        if (r.state != plc::RunState::done) finish(want.name);
        cycles += t;
        instructions += r.instructions;
        shortest = std::min(shortest, t);
        longest = std::max(longest, t);
    }
    board::print("PLCBENCH ");
    board::print(want.name);
    board::print(": ");
    print_fixed(instructions * 10 / want.cycles, 1);
    board::print(" instructions per PLC cycle, cycle time us min ");
    print_us(shortest);
    board::print(" avg ");
    print_us(static_cast<std::uint32_t>(cycles / want.cycles));
    board::print(" max ");
    print_us(longest);
    board::print(", ");
    print_fixed(cycles * 100 / instructions, 2);
    board::print(" core cycles per instruction, ");
    board::print_dec(static_cast<std::uint32_t>(instructions * board::sysclk_hz / cycles));
    board::print(" instructions/s\n");
    board::flush();
    if (instructions != want.instructions) finish("instruction count differs from the TypeScript VM");
}

void bench(void*) {
    board::print("PLCBENCH core clock Hz: ");
    board::print_dec(board::sysclk_hz);
    board::print("\n");
    std::ranges::copy(image_in_flash, image.begin());
    if (const plc::LoadError e = vm.load(image); e != plc::LoadError::none) finish(plc::to_string(e));
    for (std::size_t i = 0; i < expected::tasks.size(); ++i) run_task(i, expected::tasks[i]);
    if (plc::crc32(vm.data()) != expected::data_crc) finish("data segment differs from the TypeScript VM");
    finish(nullptr);
}

}  // namespace

int main() {
    board::init();
    board::print("\nrto5s plcbench (VM " PLCBENCH_VARIANT ") - ");
    board::print(board::mcu_name);
    board::print("\n");
    CycleCounter::enable();
    board::Port::configure(board::sysclk_hz, 1000);
    kernel.create_thread(bench_tcb, {.name = "bench", .entry = &bench, .stack = bench_stack, .priority = 10});
    kernel.start();
}
