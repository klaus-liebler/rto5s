// SPDX-License-Identifier: MIT
//
// Self-test, the ESP32-S3 part: kernel binding, spare interrupts through the interrupt matrix,
// fault registers.
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "rtos/port/esp32s3/aes.hpp"
#include "rtos/port/esp32s3/camera.hpp"
#include "rtos/port/esp32s3/clock_init.hpp"
#include "rtos/port/esp32s3/efuse.hpp"
#include "rtos/port/esp32s3/gpio.hpp"
#include "rtos/port/esp32s3/mpi.hpp"
#include "rtos/port/esp32s3/rng.hpp"
#include "rtos/port/esp32s3/sha.hpp"
#include "rtos/port/esp32s3/timer_group.hpp"
#include "rtos/port/esp32s3/twai.hpp"
#include "rtos/port/esp32s3/lcd_i80.hpp"
#include "rtos/port/esp32s3/ledc.hpp"
#include "rtos/port/esp32s3/adc.hpp"
#include "rtos/port/esp32s3/i2s.hpp"
#include "rtos/port/esp32s3/mcpwm.hpp"
#include "rtos/port/esp32s3/psram.hpp"
#include "rtos/port/esp32s3/rtc_wdt.hpp"
#include "rtos/port/esp32s3/sdm.hpp"
#include "rtos/port/esp32s3/sdmmc.hpp"
#include "rtos/port/esp32s3/dedic_gpio.hpp"
#include "rtos/port/esp32s3/app_cpu.hpp"
#include "rtos/port/esp32s3/ulp.hpp"
#include "rtos_ulp_ulp_selftest.hpp"
#include "rtos/port/esp32s3/assist_debug.hpp"
#include "rtos/sync/seqlock.hpp"
#include "rtos/port/esp32s3/idle_sleep.hpp"
#include "rtos/port/esp32s3/sleep.hpp"
#include "rtos/ext_ram.hpp"
#include "rtos/port/esp32s3/touch.hpp"
#include "rtos/port/esp32s3/uhci.hpp"
#include "rtos/port/esp32s3/pcnt.hpp"
#include "rtos/port/esp32s3/rmt.hpp"
#include "rtos/port/esp32s3/temperature.hpp"
#include "rtos/port/esp32s3/spi.hpp"
#include "rtos/port/esp32s3/spi_flash.hpp"
#include "rtos/fs/flash_fs.hpp"
#include "rtos/storage/flash_memory.hpp"
#include "rtos/port/esp32s3/uart.hpp"
#include "rtos/port/esp32s3/registers.hpp"
#include "rtos/port/xtensa/port.hpp"
#include "selftest.hpp"

// The APP CPU's kernel (test_amp): one kernel instance per core.
selftest::Kernel kernel1;
RTOS_XTENSA_BIND_KERNELS(kernel, kernel1)

namespace {
namespace s3 = rtos::port::esp32s3;
namespace xt = rtos::port::xtensa;

// ---- window regression test (see target_tests) ----
volatile bool window_test = false;  // the spare interrupts run window_isr instead of the kernel tests' handlers
volatile std::uint32_t isr_sink = 0;

/// A call chain whose frames are live in the register file when the interrupt comes (CALL8/CALL12
/// windows: several values stay live across each call).
[[gnu::noinline]] std::uint32_t chain(unsigned depth, std::uint32_t a, std::uint32_t b, bool interrupt) noexcept;

/// A handler with a deep chain of its own: its windows overflow the interrupted ones.
[[gnu::noinline]] std::uint32_t isr_chain(unsigned depth, std::uint32_t x) noexcept {
    asm volatile("" ::: "memory");
    return depth == 0 ? x : isr_chain(depth - 1, x * 3u + 1u) + depth;
}

void window_isr() noexcept { isr_sink = isr_chain(12, isr_sink); }

std::uint32_t chain(unsigned depth, std::uint32_t a, std::uint32_t b, bool interrupt) noexcept {
    const std::uint32_t c = a * 7u + b;
    const std::uint32_t d = b ^ (a << 3);
    const std::uint32_t e = c + d * 5u;
    std::uint32_t r;
    if (depth == 0) {
        if (interrupt) {
            target::trigger(0, target::IrqClass::zero_latency);  // level 3
            target::trigger(1, target::IrqClass::kernel_aware);  // level 2
            ::kernel.sleep(1);                                   // level 1 with a context switch
        }
        r = c ^ d ^ e;
    } else {
        r = chain(depth - 1, c, e, interrupt);
    }
    asm volatile("" ::: "memory");
    return r + a + b + c + d + e + depth;  // every value used after the call: kept in the window
}

/// Every raised spare source that drives CPU interrupt `cpu_int`: cleared, then its test handler.
void spare_sources(unsigned cpu_int) noexcept {
    for (unsigned i = 0; i < target::spare_irqs.size(); ++i) {
        if (s3::intmatrix::map(target::spare_irqs[i]) == cpu_int && (s3::cpu_intr_from_cpu(i) & 1u) != 0) {
            s3::cpu_intr_from_cpu(i) = 0;  // level source: deasserted before the handler returns
            if (window_test) {
                window_isr();
            } else {
                selftest::spare_irq(i);
            }
        }
    }
}

// ---- deep sleep (target::init and test_deep_sleep) ----
// The first boot marks the RTC fast memory and sleeps deeply for deep_sleep_ticks; the wake-up
// boots the image again, and init() finds the mark and the reset cause. The kernel tests then run
// once, after the wake-up.
constexpr std::uint32_t deep_sleep_magic = 0xD5EE'9A11u;
constexpr std::uint32_t deep_sleep_ticks = 2000;
struct DeepSleepMark {
    std::uint32_t magic;
    std::uint32_t alarm_lo;  // RTC time the sleep should end at
    std::uint32_t alarm_hi;
};
RTOS_RTC_NOINIT DeepSleepMark deep_mark;
struct {
    bool woke;
    bool rejected;
    std::uint32_t cause;
    std::uint64_t alarm;
    std::uint64_t now;
} deep_result;

void deep_sleep_stage() noexcept {
    namespace sl = s3::sleep;
    if (sl::reset_cause() == sl::deep_sleep_reset && deep_mark.magic == deep_sleep_magic) {
        deep_result.woke = true;
        deep_result.cause = sl::wakeup_cause();
        deep_result.alarm = static_cast<std::uint64_t>(deep_mark.alarm_hi) << 32 | deep_mark.alarm_lo;
        deep_result.now = sl::rtc_time();
        deep_mark.magic = 0;
        return;
    }
    const std::uint64_t alarm = sl::rtc_time() + deep_sleep_ticks;
    deep_mark = {deep_sleep_magic, static_cast<std::uint32_t>(alarm), static_cast<std::uint32_t>(alarm >> 32)};
    s3::console::write("\n[selftest] deep sleep for 2000 RTC ticks\n");
    s3::console::flush();
    deep_result.rejected = sl::deep_sleep<target::clocks>(deep_sleep_ticks).rejected;
    deep_mark.magic = 0;
}
}  // namespace

namespace target {

void init() noexcept {
    rtos::port::esp32s3::clock::configure<clocks>();
    s3::systimer::enable();
    deep_sleep_stage();
}

void trigger(unsigned index, IrqClass irq_class) noexcept {
    const unsigned cpu_int = irq_class == IrqClass::zero_latency ? zero_latency_int : kernel_aware_int;
    s3::intmatrix::map(spare_irqs[index]) = cpu_int;
    xt::enable_interrupt(cpu_int);
    s3::cpu_intr_from_cpu(index) = 1;
}

void print_fault_registers() noexcept {
    print(" EXCCAUSE=");
    print_dec(xt::read_exccause());
    print(" EPC1=");
    print_hex(xt::read_epc1());
    print(" EXCVADDR=");
    print_hex(xt::read_excvaddr());
}

}  // namespace target

// Regression test for the register-window spill of the interrupt entries (interrupts.S): a thread
// deep in a call chain is interrupted at levels 3, 2 and 1 (with a context switch), and every
// handler runs on the interrupt stack with a deep call chain of its own. The combination that
// broke it: the windowed ABI stores a caller's a0..a3 16 bytes below its callee's stack pointer
// when the caller's window overflows, the entries moved a1 to the frame / the interrupt stack
// before the older windows were spilled, and the handlers' own calls then overflowed the thread's
// caller window relative to that a1. The thread later returned to that caller with a0..a3 read
// from below its real stack pointer: garbage (crash, or a wrong sum).
namespace {
// The chain runs in a thread of its own with a stack sized for it: 14 frames with their spilled
// windows plus the interrupt frames are close to the runner's 1 KB (the kernel's stack check
// stopped the runner there once the code layout changed).
selftest::Kernel::Thread window_thread;
alignas(16) std::array<std::byte, 4096> window_stack;
volatile bool window_done = false;
volatile bool window_ok = false;

void window_main(void*) {
    const std::uint32_t expected = chain(14, 1, 2, false);
    window_test = true;
    const std::uint32_t got = chain(14, 1, 2, true);
    window_test = false;
    window_ok = got == expected && isr_sink != 0;
    window_done = true;
}

[[gnu::noinline]] void test_register_windows() {
    ::kernel.create_thread(window_thread, {.name = "windows", .entry = &window_main, .stack = window_stack, .priority = 19});
    for (unsigned i = 0; i < 1000 && !window_done; ++i) {
        ::kernel.sleep(1);
    }
    selftest::report("register windows survive interrupts at levels 1-3", window_done && window_ok);
}

/// CCOUNT cycles while SYSTIMER (16 MHz from the crystal, independent of the CPU clock) counts 1 ms.
std::uint32_t cycles_per_ms() noexcept {
    const std::uint32_t t0 = s3::systimer::now32();
    const std::uint32_t c0 = xt::read_ccount();
    while (s3::systimer::now32() - t0 < s3::systimer::hz / 1000) {
    }
    return xt::read_ccount() - c0;
}

// The clock tree took effect: the SYSTEM registers hold the configuration's values, and CCOUNT
// counts the configured CPU clock against the crystal-derived SYSTIMER (+-2 %).
[[gnu::noinline]] void test_clock_tree() {
    namespace clk = rtos::port::esp32s3::clock;
    constexpr clk::ClockRegisters regs = clk::clock_registers(target::clocks);
    const std::uint32_t per_conf = *reinterpret_cast<volatile std::uint32_t*>(clk::system_reg::cpu_per_conf);
    const std::uint32_t sysclk = *reinterpret_cast<volatile std::uint32_t*>(clk::system_reg::sysclk_conf);
    const bool registers_ok = (per_conf & clk::system_reg::cpuperiod_sel_mask) == regs.cpuperiod_sel &&
                              ((per_conf & clk::system_reg::pll_freq_sel) != 0) == regs.pll_480 &&
                              ((sysclk & clk::system_reg::soc_clk_sel_mask) >> clk::system_reg::soc_clk_sel_shift) ==
                                  regs.soc_clk_sel;
    const std::uint32_t cycles = cycles_per_ms();
    constexpr std::uint32_t expected = target::sysclk_hz / 1000;
    target::print("[selftest]   1 ms of SYSTIMER = ");
    target::print_dec(cycles);
    target::print(" CPU cycles\n");
    selftest::report("CPU clock from the clock tree (CCOUNT vs. SYSTIMER +-2 %)",
           registers_ok && cycles > expected / 100 * 98 && cycles < expected / 100 * 102);
}

// Regression test for the CPU clock switch in the emulator: switching XTAL -> PLL and back keeps
// CCOUNT continuous. The combination: CCOUNT is derived from the time since reset times the core
// clock, and a rate change without re-basing made it jump (backwards when slowing down), which
// stalls a CCOMPARE tick until CCOUNT wraps.
[[gnu::noinline]] void test_clock_switch() {
    namespace clk = rtos::port::esp32s3::clock;
    const std::uint32_t ps = xt::read_ps();
    target::interrupts_off();
    const std::uint32_t c0 = xt::read_ccount();
    clk::configure<clk::ClockTree{.source = clk::Source::Xtal, .cpu_mhz = 40}>();
    const std::uint32_t c1 = xt::read_ccount();
    clk::configure<target::clocks>();
    const std::uint32_t c2 = xt::read_ccount();
    xt::write_ps(ps);
    const std::uint32_t after = cycles_per_ms();
    selftest::report("CPU clock switch keeps CCOUNT continuous", c1 - c0 < 1'000'000 && c2 - c1 < 1'000'000 &&
                                                         after > target::sysclk_hz / 1000 / 100 * 98);
}
}  // namespace

namespace {
// GPIO through the matrix: an output reads back through its own input path (IO_MUX FUN_IE), the
// pulls set the level of an undriven input, and a rising edge raises the pad interrupt (source
// GPIO_INTR -> CPU interrupt 1, level 1) once, a falling edge not.
namespace gpio = rtos::port::esp32s3::gpio;
constexpr gpio::Pin gpio_out{4};
constexpr gpio::Pin gpio_in{5};
constexpr unsigned gpio_cpu_int = 1;
static_assert(xt::int_level[gpio_cpu_int] == 1);
volatile std::uint32_t gpio_edges = 0;

// The pad needs time: a pull (~45 kOhm) charges the pad and what is wired to it in microseconds,
// the matrix's input synchronizer and the interrupt path take a few APB cycles. Reading at once
// failed now and then on the board.
void gpio_settle() {
    const std::uint32_t t0 = s3::systimer::now32();
    while (s3::systimer::now32() - t0 < 20 * (s3::systimer::hz / 1'000'000)) {
    }
}

[[gnu::noinline]] void test_gpio() {
    constexpr auto pull_up = std::array{gpio::output(gpio_out), gpio::input(gpio_in, gpio::Pull::Up)};
    constexpr auto pull_down = std::array{gpio::input(gpio_in, gpio::Pull::Down)};
    constexpr auto edge = std::array{gpio::PinConfig{.pin = gpio_out, .mode = gpio::Mode::Output,
                                                     .interrupt = gpio::Interrupt::Rising}};
    gpio::configure<pull_up>();
    gpio_settle();
    const bool up = gpio::read(gpio_in);
    gpio::configure<pull_down>();
    gpio_settle();
    const bool down = gpio::read(gpio_in);
    const bool low = gpio::read(gpio_out);
    gpio::write(gpio_out, true);
    gpio_settle();
    const bool high = gpio::read(gpio_out);
    gpio::write(gpio_out, false);
    gpio_settle();

    gpio::configure<edge>();
    gpio::clear(~0ull);
    s3::intmatrix::map(s3::source::gpio) = gpio_cpu_int;
    xt::enable_interrupt(gpio_cpu_int);
    gpio::write(gpio_out, true);   // rising: one interrupt
    gpio_settle();
    gpio::write(gpio_out, false);  // falling: none
    gpio_settle();
    const std::uint32_t edges = gpio_edges;
    xt::disable_interrupt(gpio_cpu_int);
    s3::intmatrix::map(s3::source::gpio) = s3::intmatrix::disabled;
    const bool pass = up && !down && !low && high && edges == 1;
    if (!pass) {
        s3::console::write("[selftest] gpio: up ");
        s3::console::write_dec(up ? 1u : 0u);
        s3::console::write(" down ");
        s3::console::write_dec(down ? 1u : 0u);
        s3::console::write(" low ");
        s3::console::write_dec(low ? 1u : 0u);
        s3::console::write(" high ");
        s3::console::write_dec(high ? 1u : 0u);
        s3::console::write(" edges ");
        s3::console::write_dec(edges);
        s3::console::write("\n");
    }
    selftest::report("GPIO output, input, pulls and edge interrupt", pass);
}
}  // namespace

namespace {
// UART1 in loopback, interrupt-driven: a message longer than the TX FIFO's refill threshold and
// not a multiple of the RX threshold comes back whole (TXFIFO_EMPTY refills, RXFIFO_FULL and the
// RX timeout drain), without errors.
constexpr unsigned uart_cpu_int = 2;
static_assert(xt::int_level[uart_cpu_int] == 1);
rtos::port::esp32s3::BufferedUart<rtos::port::esp32s3::uart1_hw, rtos::port::esp32s3::UartConfig{.loopback = true}> uart1;
// UART1 and UART2 crossed over pads (test_uart_pins)
rtos::port::esp32s3::BufferedUart<rtos::port::esp32s3::uart1_hw, rtos::port::esp32s3::UartConfig{}> uart1_pads;
rtos::port::esp32s3::BufferedUart<rtos::port::esp32s3::uart2_hw, rtos::port::esp32s3::UartConfig{}> uart2_pads;
volatile bool uart_pads_active = false;

template <class Tx, class Rx>
bool send_and_compare(Tx& tx, Rx& rx, std::span<const std::byte> sent) {
    std::array<std::byte, 256> got{};
    const std::size_t queued = tx.write(sent);
    std::size_t n = 0;
    const std::uint32_t t0 = s3::systimer::now32();
    while (n < sent.size() && s3::systimer::now32() - t0 < s3::systimer::hz / 10) {
        n += rx.read(std::span(got).subspan(n));
    }
    bool same = queued == sent.size() && n == sent.size();
    for (std::size_t i = 0; same && i < n; ++i) {
        same = got[i] == sent[i];
    }
    return same;
}

[[gnu::noinline]] void test_uart() {
    uart1.start();
    s3::intmatrix::map(decltype(uart1)::source) = uart_cpu_int;
    xt::enable_interrupt(uart_cpu_int);
    std::array<std::byte, 200> sent{};
    for (std::size_t i = 0; i < sent.size(); ++i) {
        sent[i] = static_cast<std::byte>(i * 7 + 3);
    }
    const std::size_t queued = uart1.write(sent);
    std::array<std::byte, 256> got{};
    std::size_t n = 0;
    const std::uint32_t t0 = s3::systimer::now32();
    while (n < sent.size() && s3::systimer::now32() - t0 < s3::systimer::hz / 10) {  // 200 bytes: 17 ms at 115200
        n += uart1.read(std::span(got).subspan(n));
    }
    xt::disable_interrupt(uart_cpu_int);
    s3::intmatrix::map(decltype(uart1)::source) = s3::intmatrix::disabled;
    bool same = n == sent.size();
    for (std::size_t i = 0; same && i < n; ++i) {
        same = got[i] == sent[i];
    }
    const auto& st = uart1.stats();
    selftest::report("UART interrupt-driven loopback (200 bytes)", queued == sent.size() && same && st.overruns == 0 &&
                                                                     st.frame_errors == 0 && st.rx_dropped == 0);
}
// Peripheral signals through the GPIO matrix, by name: UART1 TX drives GPIO6, which UART2 RX reads;
// UART2 TX drives GPIO7, which UART1 RX reads. No wires: a pad's input sees what the pad drives
// (IO_MUX FUN_IE), so the test runs on a bare module as well.
[[gnu::noinline]] void test_uart_pins() {
    namespace gpio = rtos::port::esp32s3::gpio;
    using gpio::InSignal;
    using gpio::OutSignal;
    gpio::configure<std::array{
        gpio::PinConfig{.pin = {6}, .mode = gpio::Mode::Output, .pull = gpio::Pull::Up, .has_out_signal = true,
                        .out_signal = OutSignal::U1TXD, .has_in_signal = true, .in_signal = InSignal::U2RXD},
        gpio::PinConfig{.pin = {7}, .mode = gpio::Mode::Output, .pull = gpio::Pull::Up, .has_out_signal = true,
                        .out_signal = OutSignal::U2TXD, .has_in_signal = true, .in_signal = InSignal::U1RXD},
    }>();
    uart1_pads.start();
    uart2_pads.start();
    uart_pads_active = true;
    s3::intmatrix::map(decltype(uart1_pads)::source) = uart_cpu_int;
    s3::intmatrix::map(decltype(uart2_pads)::source) = uart_cpu_int;
    xt::enable_interrupt(uart_cpu_int);
    std::array<std::byte, 150> a{};
    std::array<std::byte, 90> b{};
    for (std::size_t i = 0; i < a.size(); ++i) {
        a[i] = static_cast<std::byte>(i * 11 + 1);
    }
    for (std::size_t i = 0; i < b.size(); ++i) {
        b[i] = static_cast<std::byte>(0xA5 ^ i);
    }
    const bool one_to_two = send_and_compare(uart1_pads, uart2_pads, a);
    const bool two_to_one = send_and_compare(uart2_pads, uart1_pads, b);
    xt::disable_interrupt(uart_cpu_int);
    s3::intmatrix::map(decltype(uart1_pads)::source) = s3::intmatrix::disabled;
    s3::intmatrix::map(decltype(uart2_pads)::source) = s3::intmatrix::disabled;
    uart_pads_active = false;
    const auto ok = [](const auto& st) { return st.overruns == 0 && st.frame_errors == 0 && st.rx_dropped == 0; };
    selftest::report("UART1 <-> UART2 over GPIO6/7 through the GPIO matrix",
                     one_to_two && two_to_one && ok(uart1_pads.stats()) && ok(uart2_pads.stats()));
}
}  // namespace

namespace {
// Execute in place: this code runs from the instruction bus (0x42000000..), its constant table is
// read through the data bus (0x3C000000..), both mapped by the start-up to the flash part behind
// the boot image (esp32s3.ld, xip.hpp).
constexpr std::array<std::uint32_t, 8> xip_table{0x01234567, 0x89ABCDEF, 0xDEADBEEF, 0xFEEDF00D,
                                                 0x0BADCAFE, 0x13579BDF, 0x2468ACE0, 0x55AA55AA};
[[gnu::noinline]] std::uint32_t xip_sum(const std::uint32_t* p) noexcept {
    std::uint32_t sum = 0;
    for (std::size_t i = 0; i < xip_table.size(); ++i) {
        sum = sum * 31 + p[i];
    }
    return sum;
}

[[gnu::noinline]] void test_xip() {
    static constexpr std::array<std::uint32_t, 8> table = xip_table;  // static: in .flash.rodata
    const volatile std::uint32_t* const volatile tp = table.data();
    const auto code = reinterpret_cast<std::uintptr_t>(&xip_sum);
    const auto data = reinterpret_cast<std::uintptr_t>(const_cast<const std::uint32_t*>(tp));
    constexpr std::uint32_t expected = [] {
        std::uint32_t sum = 0;
        for (const std::uint32_t v : xip_table) {
            sum = sum * 31 + v;
        }
        return sum;
    }();
    selftest::report("code and constants execute in place from flash",
                     code >= 0x4200'0000 && code < 0x4400'0000 && data >= 0x3C00'0000 && data < 0x3E00'0000 &&
                         xip_sum(const_cast<const std::uint32_t*>(tp)) == expected);
}
}  // namespace

namespace {
// The RSA accelerator's modular multiplication: mod 2^255 - 19 ((p-1)^2 = 1, 2^128 * 2^128 = 2^256
// = 38) and mod a 64-bit number against a product computed at compile time.
[[gnu::noinline]] void test_mpi() {
    namespace mpi = rtos::port::esp32s3::mpi;
    using P = mpi::ModMul<mpi::montgomery(std::array<std::uint32_t, 8>{0xFFFF'FFEDu, 0xFFFF'FFFFu, 0xFFFF'FFFFu, 0xFFFF'FFFFu,
                                                                     0xFFFF'FFFFu, 0xFFFF'FFFFu, 0xFFFF'FFFFu, 0x7FFF'FFFFu})>;
    constexpr std::uint64_t m = 0xC000'0000'0000'0061ull, a = 0x8765'4321'0FED'CBA9ull, b = 0x1234'5678'9ABC'DEF0ull;
    constexpr std::uint64_t expected = [] {  // a * b mod m by shift-and-add
        std::uint64_t r = 0, x = a % m;
        for (std::uint64_t y = b; y != 0; y >>= 1) {
            const auto add = [](std::uint64_t u, std::uint64_t v) { return u >= m - v ? u - (m - v) : u + v; };
            if ((y & 1u) != 0) {
                r = add(r, x);
            }
            x = add(x, x);
        }
        return r;
    }();
    using Q = mpi::ModMul<mpi::montgomery(std::array<std::uint32_t, 2>{static_cast<std::uint32_t>(m), static_cast<std::uint32_t>(m >> 32)})>;
    mpi::enable();
    P::load();
    std::array<std::uint32_t, 8> pm1 = P::modulus();
    pm1[0] -= 1;
    std::array<std::uint32_t, 8> r{}, h{0, 0, 0, 0, 1, 0, 0, 0};
    P::mul(r, pm1, pm1);
    const bool one = r == std::array<std::uint32_t, 8>{1};
    P::mul(r, h, h);
    const bool t38 = r == std::array<std::uint32_t, 8>{38};
    Q::load();
    std::array<std::uint32_t, 2> q{};
    Q::mul(q, {static_cast<std::uint32_t>(a), static_cast<std::uint32_t>(a >> 32)},
           {static_cast<std::uint32_t>(b), static_cast<std::uint32_t>(b >> 32)});
    selftest::report("RSA accelerator: modular multiplication (256 and 64 bit)",
                     one && t38 && ((std::uint64_t{q[1]} << 32) | q[0]) == expected);
}
}  // namespace

namespace {
template <std::size_t N>
consteval std::array<std::byte, N / 2> unhex(const char (&s)[N]) {
    std::array<std::byte, N / 2> r{};
    const auto nib = [](char c) { return c <= '9' ? c - '0' : c - 'a' + 10; };
    for (std::size_t i = 0; i + 1 < N; i += 2) {
        r[i / 2] = static_cast<std::byte>(nib(s[i]) << 4 | nib(s[i + 1]));
    }
    return r;
}
template <std::size_t N>
std::span<const std::byte> text(const char (&s)[N]) {
    return std::as_bytes(std::span(s, N - 1));
}

// SHA accelerator: FIPS 180-2 "abc" digests of SHA-1/256/384/512, the two-block 56-byte message,
// and two SHA-256 streams in turns (the unit's state saved and resumed between them).
[[gnu::noinline]] void test_sha() {
    namespace s3 = rtos::port::esp32s3;
    s3::sha::enable();
    static s3::Sha1 h1;
    static s3::Sha256 h256, other;
    static s3::Sha384 h384;
    static s3::Sha512 h512;
    h1.update(text("abc"));
    bool ok = h1.finish() == unhex("a9993e364706816aba3e25717850c26c9cd0d89d");
    h256.update(text("abc"));
    ok = ok && h256.finish() == unhex("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
    h384.update(text("abc"));
    ok = ok && h384.finish() == unhex("cb00753f45a35e8bb5a03d699ac65007272c32ab0eded1631a8b605a43ff5bed"
                                      "8086072ba1e7cc2358baeca134c825a7");
    h512.update(text("abc"));
    ok = ok && h512.finish() == unhex("ddaf35a193617abacc417349ae20413112e6fa4e89a97ea20a9eeee64b55d39a"
                                      "2192992a274fc1a836ba3c23a3feebbd454d4423643ce80e2a9ac94fa54ca49f");
    // in turns: the 56-byte message to h256, 64 x 'm' to other, a block each at a time
    constexpr char msg[] = "abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq";
    static const std::array<char, 64> m = [] {
        std::array<char, 64> r{};
        r.fill('m');
        return r;
    }();
    h256.update(text(msg));
    other.update(std::as_bytes(std::span(m)));
    ok = ok && h256.finish() == unhex("248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1");
    other.update(std::as_bytes(std::span(m)));  // 128 x 'm'
    const auto d_other = other.finish();
    static s3::Sha256 ref;
    ref.update(std::as_bytes(std::span(m)));
    ref.update(std::as_bytes(std::span(m)));
    ok = ok && d_other == ref.finish();
    selftest::report("SHA accelerator: SHA-1/256/384/512, two streams in turns", ok);
}

// RNG: 64 words, no two in a row equal, the ones among the 2048 bits within 5 standard deviations
// of 1024 (sigma = 22.6).
[[gnu::noinline]] void test_rng() {
    using Rng = rtos::port::esp32s3::Rng<target::clocks>;
    Rng::enable();
    std::uint32_t prev = Rng::next(), ones = 0;
    bool repeats = false;
    for (int i = 0; i < 64; ++i) {
        const std::uint32_t w = Rng::next();
        repeats = repeats || w == prev;
        ones += static_cast<std::uint32_t>(__builtin_popcount(w));
        prev = w;
    }
    selftest::report("RNG: 64 words, no repeats, bit balance", !repeats && ones > 1024 - 113 && ones < 1024 + 113);
}

// Timer group, against SYSTIMER over the same windows (other threads may run in between):
// TIMG1 T0 at 1 MHz counts within 3 % of SYSTIMER; an alarm at 500 does not come early and the
// count is at least 500 when it has come; with auto-reload the count restarts (below 500 after
// the alarm); the TIMG1 watchdog (interrupt action, 10 ms) fed every 1 ms stays quiet, then
// expires no earlier than its timeout.
[[gnu::noinline]] void test_timer_group() {
    namespace s3 = rtos::port::esp32s3;
    namespace st = s3::systimer;
    using T = s3::GpTimer<s3::TimgId::Timg1, 0, {.source_hz = target::clocks.apb_hz(), .tick_hz = 1'000'000}>;
    using Wdt = s3::Watchdog<s3::TimgId::Timg1, {.apb_hz = target::clocks.apb_hz(), .timeout_ms = 10,
                                                 .action = s3::WatchdogAction::Interrupt, .prescaler = 8'000}>;
    constexpr std::uint32_t st_per_us = st::hz / 1'000'000;
    const auto wait_us = [](std::uint32_t us) {
        const std::uint32_t t0 = st::now32();
        while (st::now32() - t0 < us * st_per_us) {
        }
    };
    T::init();
    T::start();
    const std::uint64_t c0 = T::now();
    const std::uint32_t z0 = st::now32();
    wait_us(2000);
    const std::uint64_t c1 = T::now();
    const std::uint32_t z1 = st::now32();
    const std::uint32_t counted = static_cast<std::uint32_t>(c1 - c0), window_us = (z1 - z0) / st_per_us;
    const bool rate = counted * 100 >= window_us * 97 && counted * 100 <= window_us * 103;
    // one-shot alarm
    T::stop();
    T::reload_to(0);
    T::set_alarm(500, false, false);
    const std::uint32_t a0 = st::now32();
    T::start();
    bool alarm = !T::alarmed();
    while (!T::alarmed() && st::now32() - a0 < 20'000 * st_per_us) {
    }
    const std::uint32_t alarm_us = (st::now32() - a0) / st_per_us;
    const std::uint64_t at_alarm = T::now();
    alarm = alarm && T::alarmed() && alarm_us >= 485 && at_alarm >= 500;
    T::acknowledge();
    // auto-reload
    T::stop();
    T::reload_to(0);
    T::set_alarm(500, true, false);
    T::start();
    const std::uint32_t r0 = st::now32();
    while (!T::alarmed() && st::now32() - r0 < 20'000 * st_per_us) {
    }
    const std::uint64_t after_reload = T::now();
    const bool reload = T::alarmed() && after_reload < 500;
    T::acknowledge();
    T::stop();
    // watchdog
    Wdt::start();
    bool quiet = true;
    for (int i = 0; i < 20; ++i) {
        wait_us(1000);
        quiet = quiet && !Wdt::expired();
        Wdt::feed();
    }
    const std::uint32_t e0 = st::now32();
    while (!Wdt::expired() && st::now32() - e0 < 50'000 * st_per_us) {
    }
    const std::uint32_t expired_us = (st::now32() - e0) / st_per_us;
    const bool wdt = quiet && Wdt::expired() && expired_us >= 9'700;
    Wdt::stop();
    Wdt::acknowledge();
    if (!rate || !alarm || !reload || !wdt) {
        namespace con = s3::console;
        con::write("[selftest] timer group: counted ");
        con::write_dec(counted);
        con::write(" in ");
        con::write_dec(window_us);
        con::write(" us, alarm after ");
        con::write_dec(alarm_us);
        con::write(" us at ");
        con::write_dec(static_cast<std::uint32_t>(at_alarm));
        con::write(", after reload ");
        con::write_dec(static_cast<std::uint32_t>(after_reload));
        con::write(", watchdog quiet ");
        con::write_dec(quiet ? 1u : 0u);
        con::write(", expired after ");
        con::write_dec(expired_us);
        con::write(" us\n");
    }
    selftest::report("Timer group: 1 MHz count, alarm, auto-reload, watchdog stage 0", rate && alarm && reload && wdt);
}

// TWAI (CAN) in self test mode, TX and RX on GPIO6 (no transceiver, no other node): a standard
// and an extended frame come back through the pad, received by interrupt; five extended 8-byte
// frames (65 bytes) overflow the 64-byte receive FIFO, four of them are read back.
constexpr unsigned twai_cpu_int = 3;
static_assert(xt::int_level[twai_cpu_int] == 1);
using TwaiSelf = s3::Twai<{.apb_hz = target::clocks.apb_hz(), .bitrate = 500'000, .tx = {6}, .rx = {6}, .self_test = true}>;
volatile std::uint32_t twai_irqs = 0;
std::array<rtos::devices::CanFrame, 2> twai_irq_frames{};

[[gnu::noinline]] void test_twai() {
    namespace st = s3::systimer;
    static_assert(rtos::devices::CanController<TwaiSelf>);
    const auto wait_idle = [] {
        const std::uint32_t t0 = st::now32();
        while (!TwaiSelf::tx_idle()) {
            if (st::now32() - t0 > st::hz / 100) {
                return false;
            }
        }
        return true;
    };
    bool ok = TwaiSelf::init();
    const bool came_up = ok;
    s3::intmatrix::map(TwaiSelf::source) = twai_cpu_int;
    TwaiSelf::enable_rx_irq();
    xt::enable_interrupt(twai_cpu_int);
    const rtos::devices::CanFrame a{.id = 0x5A5, .length = 3, .data = {0x11, 0x22, 0x33}};
    const rtos::devices::CanFrame b{.id = 0x1234'5678, .extended = true, .length = 8, .data = {1, 2, 3, 4, 5, 6, 7, 8}};
    ok = ok && TwaiSelf::send(a) && wait_idle();
    ok = ok && TwaiSelf::send(b) && wait_idle();
    const std::uint32_t t0 = st::now32();
    while (twai_irqs < 2 && st::now32() - t0 < st::hz / 100) {
    }
    xt::disable_interrupt(twai_cpu_int);
    const std::uint32_t irqs = twai_irqs;
    const bool echoed = irqs == 2 && twai_irq_frames[0] == a && twai_irq_frames[1] == b;
    // overflow
    bool sent = true;
    for (std::uint32_t i = 0; i < 5; ++i) {
        rtos::devices::CanFrame f = b;
        f.id = 0x100 + i;
        sent = sent && TwaiSelf::send(f) && wait_idle();
    }
    const bool overflowed = TwaiSelf::rx_overflowed();
    std::uint32_t got = 0;
    bool in_order = true;
    rtos::devices::CanFrame f;
    while (TwaiSelf::receive(f)) {
        in_order = in_order && f.id == 0x100 + got && f.extended && f.length == 8;
        ++got;
    }
    const rtos::devices::CanStatus status = TwaiSelf::status();
    const bool clean = status.tx_errors == 0 && status.rx_errors == 0 && !status.bus_off && !TwaiSelf::rx_overflowed();
    TwaiSelf::stop();
    const bool pass = came_up && ok && echoed && sent && overflowed && got == 4 && in_order && clean;
    if (!pass) {
        namespace con = s3::console;
        con::write("[selftest] twai: up ");
        con::write_dec(came_up ? 1u : 0u);
        con::write(" sent ");
        con::write_dec(ok ? 1u : 0u);
        con::write(" irqs ");
        con::write_dec(irqs);
        con::write(" echoed ");
        con::write_dec(echoed ? 1u : 0u);
        con::write(" overflow ");
        con::write_dec(overflowed ? 1u : 0u);
        con::write(" got ");
        con::write_dec(got);
        con::write(" tec ");
        con::write_dec(status.tx_errors);
        con::write(" rec ");
        con::write_dec(status.rx_errors);
        con::write("\n");
    }
    selftest::report("TWAI: self test over GPIO6, RX interrupt, FIFO overflow", pass);
}

// LEDC: a 1 kHz PWM with 10 bits on GPIO6, measured by sampling the pad (its input reads the level
// the matrix drives) against SYSTIMER for 20 periods: duty 25 %, then 75 % from the next period,
// 20 rising edges; stop() leaves the pad at the idle level (low); the counter runs at 1.024 MHz.
// In QEMU this also checks that the APP CPU stays held until started (SYSTEM_CORE_1_CONTROL_0):
// running the ROM on its own it took 88 % of the virtual time in bursts, and the sampled duty
// came out the same for 25 % and 75 %.
using PwmTimer = s3::ledc::Timer<{.source_hz = target::clocks.apb_hz(), .frequency_hz = 1'000, .resolution_bits = 10}, 0>;
using PwmOut = s3::ledc::Channel<PwmTimer, {.channel = 0, .pin = {6}}>;

struct PwmSample {
    std::uint32_t high_permille, rising;
};
PwmSample sample_pwm(std::uint32_t us, s3::gpio::Pin pin = {6}) {
    namespace st = s3::systimer;
    std::uint32_t high = 0, total = 0, rising = 0;
    bool last = s3::gpio::read(pin);
    const std::uint32_t t0 = st::now32();
    while (st::now32() - t0 < us * (st::hz / 1'000'000)) {
        const bool l = s3::gpio::read(pin);
        high += l ? 1u : 0u;
        rising += (l && !last) ? 1u : 0u;
        last = l;
        ++total;
    }
    return {total == 0 ? 0u : high * 1000 / total, rising};
}

[[gnu::noinline]] void test_ledc() {
    namespace st = s3::systimer;
    PwmTimer::init();
    PwmOut::init(256);
    const PwmSample quarter = sample_pwm(20'000);
    PwmOut::set_duty(768);
    const std::uint32_t w = st::now32();
    while (st::now32() - w < 2'000 * (st::hz / 1'000'000)) {
    }
    const std::uint32_t duty_r = PwmOut::duty();
    const PwmSample three_quarters = sample_pwm(20'000);
    PwmOut::stop();
    while (st::now32() - w < 24'000 * (st::hz / 1'000'000)) {
    }
    const PwmSample stopped = sample_pwm(3'000);
    const std::uint32_t c0 = PwmTimer::count();  // the timer runs on after stop()
    const std::uint32_t w1 = st::now32();
    while (st::now32() - w1 < 100 * (st::hz / 1'000'000)) {  // 100 us: about 102 timer ticks
    }
    const std::uint32_t c1 = PwmTimer::count();
    const std::uint32_t advanced = (c1 - c0) & (PwmTimer::period_ticks - 1);
    const bool counts = c0 < PwmTimer::period_ticks && advanced >= 90 && advanced <= 115;
    const bool q = quarter.high_permille >= 220 && quarter.high_permille <= 280 && quarter.rising >= 19 && quarter.rising <= 21;
    const bool t = three_quarters.high_permille >= 720 && three_quarters.high_permille <= 780 &&
                   three_quarters.rising >= 19 && three_quarters.rising <= 21;
    const bool idle = stopped.high_permille == 0 && stopped.rising == 0;
    namespace con = s3::console;
    con::write("[selftest] ledc: 25 % -> ");
    con::write_dec(quarter.high_permille);
    con::write(" permille, ");
    con::write_dec(quarter.rising);
    con::write(" periods; 75 % -> ");
    con::write_dec(three_quarters.high_permille);
    con::write(" permille, ");
    con::write_dec(three_quarters.rising);
    con::write(" periods; duty_r ");
    con::write_dec(duty_r);
    con::write("; stopped ");
    con::write_dec(stopped.high_permille);
    con::write("\n");
    selftest::report("LEDC: 1 kHz PWM on GPIO6, duty 25 % / 75 %, stop to idle", q && t && idle && duty_r == 768 && counts);
}

// SPI master (GPSPI2) at 10 MHz, MOSI and MISO on one pad (GPIO6, the master reads what it
// drives), SCK on GPIO7: 100 bytes full duplex (two chunks of the 64-byte buffer) come back as
// sent; read() sends the fill byte and gets it back; 100 bytes take about 80 us of SCK. Then
// MISO from GPIO15 (open, pulled up): the bytes received are 0xFF, so the buffer does hold what
// came in, not what was written.
using OpenSpi = s3::SpiMaster<{.apb_hz = target::clocks.apb_hz(), .max_bus_hz = 10'000'000, .sck = {7}, .mosi = {6}, .miso = {15}}>;
using LoopSpi = s3::SpiMaster<{.apb_hz = target::clocks.apb_hz(), .max_bus_hz = 10'000'000, .sck = {7}, .mosi = {6}, .miso = {6}}>;
static_assert(LoopSpi::bus_hz == 10'000'000);

// The same over GDMA channel 0: 1000 bytes in one transfer (descriptors and buffers in internal
// RAM), at 10 MHz 800 us of SCK without a gap; a transmit buffer in flash takes the chunked path.
using LoopSpiDma = s3::SpiMaster<{.apb_hz = target::clocks.apb_hz(), .max_bus_hz = 10'000'000, .sck = {7}, .mosi = {6},
                                  .miso = {6}, .dma_channel = 0, .dma_max_bytes = 1024}>;
alignas(4) std::array<std::byte, 1000> spi_dma_tx{}, spi_dma_rx{};
constexpr std::array<std::byte, 100> spi_flash_tx = [] {
    std::array<std::byte, 100> a{};
    for (std::size_t i = 0; i < a.size(); ++i) {
        a[i] = static_cast<std::byte>(255 - i);
    }
    return a;
}();

[[gnu::noinline]] bool test_spi_dma(std::uint32_t& us) {
    namespace st = s3::systimer;
    LoopSpiDma::init();
    for (std::size_t i = 0; i < spi_dma_tx.size(); ++i) {
        spi_dma_tx[i] = static_cast<std::byte>(i * 13 + 1);
    }
    spi_dma_rx.fill(std::byte{0});
    const std::uint32_t t0 = st::now32();
    const bool ok = LoopSpiDma::transfer(spi_dma_tx, spi_dma_rx);
    us = (st::now32() - t0) / (st::hz / 1'000'000);
    std::array<std::byte, 100> back{};
    const bool from_flash = LoopSpiDma::transfer(spi_flash_tx, back) && back == spi_flash_tx;
    return ok && spi_dma_rx == spi_dma_tx && from_flash && us >= 800 && us < 1'000;
}

[[gnu::noinline]] void test_spi() {
    namespace st = s3::systimer;
    LoopSpi::init();
    std::array<std::byte, 100> tx{}, rx{};
    for (std::size_t i = 0; i < tx.size(); ++i) {
        tx[i] = static_cast<std::byte>(i * 7 + 3);
    }
    const std::uint32_t t0 = st::now32();
    const bool ok = LoopSpi::transfer(tx, rx);
    const std::uint32_t us = (st::now32() - t0) / (st::hz / 1'000'000);
    const bool same = ok && rx == tx;
    std::array<std::byte, 5> fill{};
    const bool read = LoopSpi::read(fill, std::byte{0x5A}) &&
                      std::ranges::all_of(fill, [](std::byte b) { return b == std::byte{0x5A}; });
    OpenSpi::init();
    std::array<std::byte, 8> open{};
    const bool high = OpenSpi::transfer(std::span(tx).first(8), open) &&
                      std::ranges::all_of(open, [](std::byte b) { return b == std::byte{0xFF}; });
    namespace con = s3::console;
    con::write("[selftest] spi: 100 bytes at 10 MHz in ");
    con::write_dec(us);
    con::write(" us");
    if (!same) {
        con::write(", rx[0..3] ");
        for (std::size_t i = 0; i < 4; ++i) {
            con::write_dec(static_cast<unsigned>(rx[i]));
            con::write(" ");
        }
    }
    con::write("\n");
    std::uint32_t dma_us = 0;
    const bool dma = test_spi_dma(dma_us);
    con::write("[selftest] spi: 1000 bytes by GDMA in ");
    con::write_dec(dma_us);
    con::write(" us\n");
    if (!high) {
        con::write("[selftest] spi: open MISO read ");
        con::write_dec(static_cast<unsigned>(open[0]));
        con::write("\n");
    }
    selftest::report("SPI master: 100 bytes full duplex over a looped pad (GPIO6), 10 MHz", same && read && high && us >= 80);
    selftest::report("SPI master with GDMA: 1000 bytes in one transfer, 10 MHz", dma);
}

// SPI flash for data, 64 KB at the 7 MB mark (inside the 8 MB of the smallest module): erase,
// program across a 256-byte page from a constant in flash (through the bounce buffer, the caches
// are suspended meanwhile), unaligned reads; a region over the firmware itself is refused; then
// FlashFs on it: format, a file written, remounted, read back.
using DataFlash = s3::spi_flash::Region<0x70'0000, 64 * 1024>;
static_assert(rtos::storage::FlashMemory<DataFlash>);
constexpr std::array<std::uint8_t, 300> flash_pattern = [] {
    std::array<std::uint8_t, 300> p{};
    for (std::size_t i = 0; i < p.size(); ++i) {
        p[i] = static_cast<std::uint8_t>(i * 13 + 7);
    }
    return p;
}();
DataFlash data_flash;
rtos::fs::FlashFs<DataFlash> data_fs{data_flash};
std::array<std::byte, 300> flash_back{}, flash_file{};
// its own thread: the ROM's flash functions and FlashFs need more than the runner's 1 KB stack
selftest::Kernel::Thread flash_tcb;
alignas(16) std::array<std::byte, 4096> flash_stack;

void spi_flash_thread(void*) {
    namespace st = s3::systimer;
    bool erased = data_flash.erase(1);
    auto& back = flash_back;
    erased = erased && data_flash.read(1, 0, back);
    for (auto b : back) {
        erased = erased && b == std::byte{0xFF};
    }
    // 300 bytes from offset 200: crosses the page boundary at 256
    const std::uint32_t t0 = st::now32();
    bool programmed = data_flash.program(1, 200, std::as_bytes(std::span(flash_pattern)));
    const std::uint32_t program_us = (st::now32() - t0) / (st::hz / 1'000'000);
    programmed = programmed && data_flash.read(1, 200, back);
    for (std::size_t i = 0; i < back.size(); ++i) {
        programmed = programmed && back[i] == static_cast<std::byte>(flash_pattern[i]);
    }
    std::array<std::byte, 5> odd{};
    const bool unaligned = data_flash.read(1, 203, odd) && odd[0] == static_cast<std::byte>(flash_pattern[3]) &&
                           odd[4] == static_cast<std::byte>(flash_pattern[7]);
    const bool unaligned_program_refused = !data_flash.program(1, 2, std::as_bytes(std::span(flash_pattern).first(4)));
    s3::spi_flash::Region<0, 4096> own_image;
    const bool own_refused = !own_image.usable() && !own_image.erase(0);
    const std::uint32_t e0 = st::now32();
    const bool erased_again = data_flash.erase(1) && data_flash.read(1, 200, back) && back[0] == std::byte{0xFF};
    const std::uint32_t erase_us = (st::now32() - e0) / (st::hz / 1'000'000);
    // FlashFs on the region
    bool fs_ok = static_cast<bool>(data_fs.format()) && static_cast<bool>(data_fs.mount());
    if (fs_ok) {
        auto f = data_fs.open("/hello.txt", rtos::fs::replace);
        fs_ok = f && f->write(std::as_bytes(std::span(flash_pattern))).value_or(0) == flash_pattern.size() &&
                static_cast<bool>(f->close());
    }
    fs_ok = fs_ok && static_cast<bool>(data_fs.unmount()) && static_cast<bool>(data_fs.mount());
    auto& file = flash_file;
    if (fs_ok) {
        auto f = data_fs.open("/hello.txt", rtos::fs::OpenMode::read);
        fs_ok = f && f->read(std::span(file)).value_or(0) == file.size();
        for (std::size_t i = 0; i < file.size(); ++i) {
            fs_ok = fs_ok && file[i] == static_cast<std::byte>(flash_pattern[i]);
        }
    }
    const bool pass = erased && programmed && unaligned && unaligned_program_refused && own_refused && erased_again && fs_ok;
    namespace con = s3::console;
    con::write("[selftest] spi flash: program 300 B ");
    con::write_dec(program_us);
    con::write(" us, erase 4 KB ");
    con::write_dec(erase_us);
    con::write(" us");
    if (!pass) {
        con::write(" | erased ");
        con::write_dec(erased ? 1u : 0u);
        con::write(" programmed ");
        con::write_dec(programmed ? 1u : 0u);
        con::write(" unaligned ");
        con::write_dec(unaligned ? 1u : 0u);
        con::write(" refused ");
        con::write_dec(unaligned_program_refused ? 1u : 0u);
        con::write_dec(own_refused ? 1u : 0u);
        con::write(" again ");
        con::write_dec(erased_again ? 1u : 0u);
        con::write(" fs ");
        con::write_dec(fs_ok ? 1u : 0u);
    }
    con::write("\n");
    selftest::report("SPI flash: erase, program, read; FlashFs on it", pass);
    selftest::signal_done();
}

[[gnu::noinline]] void test_spi_flash() {
    kernel.create_thread(flash_tcb, {.name = "flash", .entry = &spi_flash_thread, .stack = flash_stack, .priority = 10});
    selftest::wait_done();
}

// AES accelerator: FIPS-197 appendix C.1 and C.3 (AES-128, AES-256), decryption back, and CTR
// (NIST SP 800-38A F.5.1, two blocks: the counter carries into the next byte).
[[gnu::noinline]] void test_aes() {
    namespace s3 = rtos::port::esp32s3;
    s3::aes::enable();
    constexpr auto pt = unhex("00112233445566778899aabbccddeeff");
    const s3::Aes<16> a128{std::span<const std::byte, 16>(unhex("000102030405060708090a0b0c0d0e0f"))};
    const s3::Aes<32> a256{std::span<const std::byte, 32>(
        unhex("000102030405060708090a0b0c0d0e0f101112131415161718191a1b1c1d1e1f"))};
    s3::aes::Block c{}, back{};
    a128.encrypt_block(pt, c);
    bool ok = c == unhex("69c4e0d86a7b0430d8cdb78070b4c55a");
    a128.decrypt_block(c, back);
    ok = ok && back == pt;
    a256.encrypt_block(pt, c);
    ok = ok && c == unhex("8ea2b7ca516745bfeafc49904b496089");
    a256.decrypt_block(c, back);
    ok = ok && back == pt;
    const s3::Aes<16> k{std::span<const std::byte, 16>(unhex("2b7e151628aed2a6abf7158809cf4f3c"))};
    constexpr auto counter = unhex("f0f1f2f3f4f5f6f7f8f9fafbfcfdfeff");
    constexpr auto plain = unhex("6bc1bee22e409f96e93d7e117393172aae2d8a571e03ac9c9eb76fac45af8e51");
    std::array<std::byte, 32> ct{};
    s3::AesCtr ctr{k, counter};
    ctr.apply(std::span(plain).first(5), std::span(ct).first(5));  // in uneven pieces
    ctr.apply(std::span(plain).subspan(5), std::span(ct).subspan(5));
    ok = ok && ct == unhex("874d6191b620e3261bef6864990db6ce9806f66b7970fdff8617187bb9fffdff");
    selftest::report("AES accelerator: AES-128/256 blocks, CTR", ok);
}
}  // namespace

// The tests stay out of line: inlined, their locals (UART buffers) would all sit in this frame,
// below the register window test's deep call chain on the runner's 1 KB stack (the kernel's stack
// check caught exactly that).
namespace {
// RMT: channel 0 sends 24 WS2812-style bits (10 MHz ticks: 1 = 0.8 us high + 0.4 us low, 0 = 0.4 + 0.8)
// on GPIO6, channel 4 records the same pad (its input path) until 10 us of idle: 24 symbols with
// the same levels and durations (+-1 tick: the receiver samples), the last one ended by duration 0.
namespace rmt = rtos::port::esp32s3::rmt;
using RmtOut = rmt::Tx<{.channel = 0, .pin = {6}, .source_hz = target::clocks.apb_hz(), .resolution_hz = 10'000'000}>;
using RmtIn = rmt::Rx<{.channel = 4, .pin = {6}, .source_hz = target::clocks.apb_hz(), .resolution_hz = 10'000'000,
                       .idle_ticks = 100}>;

[[gnu::noinline]] void test_rmt() {
    namespace st = s3::systimer;
    constexpr std::uint32_t data = 0xA5C30F;
    std::array<rmt::Symbol, 24> sent{};
    for (std::size_t i = 0; i < sent.size(); ++i) {
        const bool one = (data >> (23 - i) & 1) != 0;
        sent[i] = rmt::symbol(true, one ? 8 : 4, false, one ? 4 : 8);
    }
    rmt::enable();
    RmtIn::init();
    RmtOut::init();
    gpio_settle();
    RmtIn::start();
    RmtOut::send(sent);
    const std::uint32_t t0 = st::now32();
    while (!(RmtOut::done() && RmtIn::done()) && st::now32() - t0 < st::hz / 1000) {
    }
    const bool tx_done = RmtOut::done(), rx_done = RmtIn::done();
    std::array<rmt::Symbol, rmt::block_words> got{};
    const std::size_t n = RmtIn::read(got);
    auto near = [](std::uint32_t a, std::uint32_t b) { return a + 1 >= b && a <= b + 1; };
    bool same = n == sent.size();
    for (std::size_t i = 0; same && i < n; ++i) {
        const bool last = i + 1 == n;
        same = rmt::level0(got[i]) && near(rmt::duration0(got[i]), rmt::duration0(sent[i])) && !rmt::level1(got[i]) &&
               (last ? rmt::duration1(got[i]) == 0 : near(rmt::duration1(got[i]), rmt::duration1(sent[i])));
    }
    if (!same) {
        namespace con = s3::console;
        con::write("[selftest] rmt: tx_done ");
        con::write_dec(tx_done ? 1u : 0u);
        con::write(" rx_done ");
        con::write_dec(rx_done ? 1u : 0u);
        con::write(" symbols ");
        con::write_dec(static_cast<std::uint32_t>(n));
        for (std::size_t i = 0; i < n && i < 4; ++i) {
            con::write(" ");
            con::write_hex(got[i]);
        }
        con::write("\n");
    }
    selftest::report("RMT: 24 WS2812-style bits out on GPIO6 and recorded back, 10 MHz ticks", tx_done && rx_done && same);
}
}  // namespace

namespace {
// PCNT: unit 1, channel 0 counts rising edges on GPIO10 up while GPIO11 (control) is high and down
// while it is low (Level::inverse); both pads are GPIO outputs the test toggles (the input path
// of the same pad). 8 up, 3 down = 5, the threshold0 event latched at 5; paused, 2 edges change
// nothing; cleared to 0; then 12 up with high_limit 10: the counter went back to 0 at 10, so 2.
namespace pcnt = rtos::port::esp32s3::pcnt;
using Counter = s3::Pcnt<{.unit = 1,
                          .ch0 = {.pulse = 10, .control = 11, .rising = pcnt::Edge::increase,
                                  .low = pcnt::Level::inverse},
                          .high_limit = 10, .low_limit = -10, .threshold0 = 5, .events = pcnt::event_threshold0,
                          .apb_hz = target::clocks.apb_hz()}>;
constexpr gpio::Pin pcnt_pulse{10}, pcnt_control{11};

void pcnt_pulses(unsigned n) {
    for (unsigned i = 0; i < n; ++i) {
        gpio::write(pcnt_pulse, true);
        gpio_settle();
        gpio::write(pcnt_pulse, false);
        gpio_settle();
    }
}

[[gnu::noinline]] void test_pcnt() {
    pcnt::enable();
    Counter::init();
    constexpr auto pins = std::array{gpio::output(pcnt_pulse), gpio::output(pcnt_control)};
    gpio::configure<pins>();
    gpio::write(pcnt_control, true);
    gpio_settle();
    Counter::start();
    pcnt_pulses(8);
    gpio::write(pcnt_control, false);
    gpio_settle();
    pcnt_pulses(3);
    const std::int16_t updown = Counter::count();
    const bool event = Counter::event() && (Counter::status() & pcnt::status_threshold0) != 0;
    Counter::clear_event();
    Counter::stop();
    pcnt_pulses(2);
    const std::int16_t paused = Counter::count();
    Counter::clear();
    const std::int16_t cleared = Counter::count();
    gpio::write(pcnt_control, true);
    gpio_settle();
    Counter::start();
    pcnt_pulses(12);
    const std::int16_t wrapped = Counter::count();
    Counter::stop();
    const bool ok = updown == 5 && event && paused == 5 && cleared == 0 && wrapped == 2;
    if (!ok) {
        namespace con = s3::console;
        con::write("[selftest] pcnt: up/down ");
        con::write_dec(static_cast<std::uint32_t>(updown));
        con::write(" event ");
        con::write_dec(event ? 1u : 0u);
        con::write(" paused ");
        con::write_dec(static_cast<std::uint32_t>(paused));
        con::write(" cleared ");
        con::write_dec(static_cast<std::uint32_t>(cleared));
        con::write(" wrapped ");
        con::write_dec(static_cast<std::uint32_t>(wrapped));
        con::write("\n");
    }
    selftest::report("PCNT: edges up and down by the control level, threshold event, pause, clear, high limit", ok);
}
}  // namespace

namespace {
// Temperature sensor: the range -10..80 C (DAC offset 0, within 1 C), a reading in it, and a
// second one within 3 C of the first (QEMU's model reports 25 C).
using Die = s3::TemperatureSensor<{.min_c = -10, .max_c = 80}>;
static_assert(Die::range.offset == 0 && Die::range.dac == 15);

[[gnu::noinline]] void test_temperature() {
    Die::enable();
    const auto a = Die::tenths_c();
    const auto b = Die::tenths_c();
    const bool ok = a && b && *a > -100 && *a < 800 && *b - *a < 30 && *a - *b < 30;
    namespace con = s3::console;
    con::write("[selftest] die temperature (tenths of a degree C): ");
    con::write_dec(a ? static_cast<std::uint32_t>(*a) : 0xFFFF'FFFFu);
    con::write("\n");
    selftest::report("Temperature sensor: a reading in -10..80 C, stable", ok);
}
}  // namespace

namespace {
// ADC1: channel 1 (GPIO2) at 12 dB after self-calibration; the test drives the pad itself as a
// GPIO output: high reads near full scale, low near 0 (QEMU's model: the pad level, 4095 or 0).
using AdcPad = s3::Adc1<{.channel = 1, .atten = s3::adc::Atten::db12}>;

[[gnu::noinline]] void test_adc() {
    s3::adc::enable();
    AdcPad::init();
    constexpr auto pins = std::array{gpio::output(AdcPad::pin)};
    gpio::configure<pins>();
    gpio::write(AdcPad::pin, true);
    gpio_settle();
    const std::uint16_t high = AdcPad::read();
    gpio::write(AdcPad::pin, false);
    gpio_settle();
    const std::uint16_t low = AdcPad::read();
    constexpr auto off = std::array{gpio::input(AdcPad::pin)};
    gpio::configure<off>();
    namespace con = s3::console;
    con::write("[selftest] adc: calibration ");
    con::write_dec(AdcPad::calibration());
    con::write(" high ");
    con::write_dec(high);
    con::write(" low ");
    con::write_dec(low);
    con::write("\n");
    selftest::report("ADC1: self-calibration, GPIO2 driven high and low reads near 4095 and 0",
                     AdcPad::calibration() > 0 && AdcPad::calibration() < 4096 && high > 3500 && low < 300);
}

// ADC2 through its arbiter (no Wi-Fi: every conversion is ours): channel 4 = GPIO15 driven high
// and low, as ADC1 above.
using AdcPad2 = s3::Adc2<{.channel = 4, .atten = s3::adc::Atten::db12}>;
static_assert(AdcPad2::pin.number == 15);

[[gnu::noinline]] void test_adc2() {
    AdcPad2::init();
    constexpr auto pins = std::array{gpio::output(AdcPad2::pin)};
    gpio::configure<pins>();
    gpio::write(AdcPad2::pin, true);
    gpio_settle();
    const auto high = AdcPad2::read();
    gpio::write(AdcPad2::pin, false);
    gpio_settle();
    const auto low = AdcPad2::read();
    constexpr auto off = std::array{gpio::input(AdcPad2::pin)};
    gpio::configure<off>();
    namespace con = s3::console;
    con::write("[selftest] adc2: calibration ");
    con::write_dec(AdcPad2::calibration());
    con::write(" high ");
    con::write_dec(high ? *high : 99999u);
    con::write(" low ");
    con::write_dec(low ? *low : 99999u);
    con::write("\n");
    selftest::report("ADC2: self-calibration, GPIO15 driven high and low reads near 4095 and 0",
                     AdcPad2::calibration() > 0 && AdcPad2::calibration() < 4096 && high && low && *high > 3500 &&
                         *low < 300);
}
}  // namespace

namespace {
// MCPWM: group 0, timer/operator 1, 1 kHz at 1 MHz ticks; A on GPIO6 at 25 % and B on GPIO7 at
// 75 % (sampled from the pads' input paths), then A at 75 % from the next period on.
using Motor = s3::Mcpwm<{.group = 0, .timer = 1, .pin_a = {6}, .pin_b = {7}, .resolution_hz = 1'000'000,
                         .frequency_hz = 1'000}>;
static_assert(Motor::period_ticks == 1000 && Motor::prescales.group == 1 && Motor::prescales.timer == 160);

[[gnu::noinline]] void test_mcpwm() {
    namespace st = s3::systimer;
    Motor::init();
    Motor::set_duty_a(250);
    Motor::set_duty_b(750);
    Motor::start();
    const PwmSample a = sample_pwm(20'000, {6});
    const PwmSample b = sample_pwm(20'000, {7});
    Motor::set_duty_a(750);
    const std::uint32_t w = st::now32();
    while (st::now32() - w < 2'000 * (st::hz / 1'000'000)) {
    }
    const PwmSample a2 = sample_pwm(20'000, {6});
    Motor::stop();
    auto near = [](const PwmSample& p, std::uint32_t permille) {
        return p.high_permille + 30 >= permille && p.high_permille <= permille + 30 && p.rising >= 19 && p.rising <= 21;
    };
    const bool ok = near(a, 250) && near(b, 750) && near(a2, 750);
    namespace con = s3::console;
    con::write("[selftest] mcpwm: A ");
    con::write_dec(a.high_permille);
    con::write(" permille / ");
    con::write_dec(a.rising);
    con::write(" periods, B ");
    con::write_dec(b.high_permille);
    con::write(" / ");
    con::write_dec(b.rising);
    con::write(", A after the change ");
    con::write_dec(a2.high_permille);
    con::write("\n");
    selftest::report("MCPWM: 1 kHz on GPIO6/GPIO7, duty 25 % and 75 %, a new duty", ok);
}

// MCPWM dead time: the same timer as a half bridge, A at 50 % with 50 ticks rising and 80 ticks
// falling delay, B its complement. A is high 450 permille, B 420, they are never high together,
// and both are low 50 + 80 of 1000 ticks (sampled from both pads in one GPIO_IN read).
using Bridge = s3::Mcpwm<{.group = 0, .timer = 1, .pin_a = {6}, .pin_b = {7}, .resolution_hz = 1'000'000,
                          .frequency_hz = 1'000, .dead_time = {.rising_ticks = 50, .falling_ticks = 80}}>;

[[gnu::noinline]] void test_mcpwm_dead_time() {
    namespace st = s3::systimer;
    Bridge::init();
    Bridge::set_duty_a(500);
    Bridge::start();
    std::uint32_t a = 0, b = 0, both = 0, none = 0, total = 0;
    const std::uint32_t t0 = st::now32();
    while (st::now32() - t0 < 20'000 * (st::hz / 1'000'000)) {
        const std::uint32_t in = *reinterpret_cast<volatile std::uint32_t*>(0x6000'403C);  // GPIO_IN
        const bool la = (in >> 6) & 1, lb = (in >> 7) & 1;
        a += la;
        b += lb;
        both += la && lb;
        none += !la && !lb;
        ++total;
    }
    Bridge::stop();
    const auto pm = [&](std::uint32_t n) { return total == 0 ? 0u : n * 1000 / total; };
    const auto near = [](std::uint32_t v, std::uint32_t want) { return v + 20 >= want && v <= want + 20; };
    namespace con = s3::console;
    con::write("[selftest] mcpwm dead time: A ");
    con::write_dec(pm(a));
    con::write(" permille, B ");
    con::write_dec(pm(b));
    con::write(", both low ");
    con::write_dec(pm(none));
    con::write(", both high ");
    con::write_dec(both);
    con::write(" samples\n");
    selftest::report("MCPWM dead time: complementary outputs, never high together",
                     total > 1000 && both == 0 && near(pm(a), 450) && near(pm(b), 420) && near(pm(none), 130));
}
}  // namespace

namespace {
// I2S0: 48 kHz, 16-bit stereo, master; BCK GPIO12, WS GPIO13, data out and back in on GPIO14
// (the receiver shares the transmitter's clocks). The transmitter sends 64 frames of a pattern
// and zeros after them; the receiver's 512 bytes must hold the pattern in order.
using Audio = s3::I2s<{.port = 0, .sample_rate_hz = 48'000, .bits = 16, .bck = {12}, .ws = {13}, .dout = {14},
                       .din = {14}, .tx_dma = 3, .rx_dma = 4, .dma_max_bytes = 1024}>;
static_assert(Audio::bck_divider == 8 && Audio::mclk_division.integer == 13);

alignas(4) std::array<std::uint16_t, 512> i2s_tx{};
alignas(4) std::array<std::uint16_t, 256> i2s_rx{};

[[gnu::noinline]] void test_i2s() {
    namespace st = s3::systimer;
    for (std::size_t i = 0; i < 128; ++i) {
        i2s_tx[i] = static_cast<std::uint16_t>(0x8001u + i * 0x0203u);
    }
    i2s_rx.fill(0xEEEE);
    Audio::init();
    Audio::start(std::as_bytes(std::span(i2s_tx)), std::as_writable_bytes(std::span(i2s_rx)));
    const std::uint32_t t0 = st::now32();
    bool done = false;
    while (!(done = Audio::rx_done()) && st::now32() - t0 < 50'000 * (st::hz / 1'000'000)) {
    }
    const std::uint32_t us = (st::now32() - t0) / (st::hz / 1'000'000);
    Audio::stop();
    std::size_t at = 0;
    while (at < i2s_rx.size() && i2s_rx[at] != i2s_tx[0]) {
        ++at;
    }
    bool match = at + 128 <= i2s_rx.size();
    for (std::size_t i = 0; match && i < 128; ++i) {
        match = i2s_rx[at + i] == i2s_tx[i];
    }
    namespace con = s3::console;
    con::write("[selftest] i2s: rx done ");
    con::write_dec(done ? 1 : 0);
    con::write(" after ");
    con::write_dec(us);
    con::write(" us, pattern at sample ");
    con::write_dec(at);
    con::write(", rx[0..3] ");
    for (std::size_t i = 0; i < 4; ++i) {
        con::write_hex(i2s_rx[i]);
        con::write(" ");
    }
    con::write("\n");
    // 512 bytes: 128 stereo frames at 48 kHz, 2.67 ms
    selftest::report("I2S0: 48 kHz 16-bit stereo, data looped back on GPIO14, 128 samples in order",
                     done && match && us > 2'400 && us < 4'000);
}

// I2S TDM and slave: I2S1 as master sends 4-slot TDM frames (48 kHz, 16-bit slots, BCK 3.072 MHz)
// on GPIO12 (BCK), 13 (WS), 14 (data); I2S0 as slave takes BCK, WS and data from the same pads
// (configured first: the master's pins then drive them, the matrix inputs stay). The slave's
// 256 bytes must be 128 consecutive samples of the master's 256, starting at a frame (slot 0).
using TdmMaster = s3::I2s<{.port = 1, .sample_rate_hz = 48'000, .bits = 16, .bck = {12}, .ws = {13}, .dout = {14},
                           .tx_dma = 4, .rx_dma = 1, .dma_max_bytes = 1024, .slots = 4}>;
using TdmSlave = s3::I2s<{.port = 0, .sample_rate_hz = 48'000, .bits = 16, .bck = {12}, .ws = {13}, .din = {14},
                          .tx_dma = 2, .rx_dma = 3, .dma_max_bytes = 1024, .slots = 4, .slave = true}>;
static_assert(TdmMaster::bck_divider == 4);
alignas(4) std::array<std::uint16_t, 256> tdm_tx{};
alignas(4) std::array<std::uint16_t, 128> tdm_rx{};

[[gnu::noinline]] void test_i2s_tdm_slave() {
    namespace st = s3::systimer;
    for (std::size_t i = 0; i < tdm_tx.size(); ++i) {
        tdm_tx[i] = static_cast<std::uint16_t>(0x1000u * (i % 4) + i);  // slot number in the top nibble
    }
    tdm_rx.fill(0xEEEE);
    TdmSlave::init();
    TdmMaster::init();
    TdmSlave::start({}, std::as_writable_bytes(std::span(tdm_rx)));
    TdmMaster::start(std::as_bytes(std::span(tdm_tx)), {});
    const std::uint32_t t0 = st::now32();
    bool done = false;
    while (!(done = TdmSlave::rx_done()) && st::now32() - t0 < 50'000 * (st::hz / 1'000'000)) {
    }
    TdmSlave::stop();
    TdmMaster::stop();
    std::size_t at = 0;
    while (at + tdm_rx.size() <= tdm_tx.size() && tdm_tx[at] != tdm_rx[0]) {
        ++at;
    }
    bool match = at + tdm_rx.size() <= tdm_tx.size() && at % 4 == 0;
    for (std::size_t i = 0; match && i < tdm_rx.size(); ++i) {
        match = tdm_rx[i] == tdm_tx[at + i];
    }
    namespace con = s3::console;
    con::write("[selftest] i2s tdm slave: rx done ");
    con::write_dec(done ? 1 : 0);
    con::write(", from master sample ");
    con::write_dec(at);
    con::write(", rx[0..4] ");
    for (std::size_t i = 0; i < 5; ++i) {
        con::write_hex(tdm_rx[i]);
        con::write(" ");
    }
    con::write("\n");
    selftest::report("I2S TDM: 4 slots from I2S1 master to I2S0 slave over GPIO12-14, in order from slot 0",
                     done && match);
}

// I2S PDM: I2S0 sends a 1 kHz sine (amplitude 8000, 48 kHz stereo PCM) through its PCM-to-PDM
// converter on GPIO14 (PDM clock 6.144 MHz on GPIO12) and receives it back through its
// PDM-to-PCM filter (its own clock on GPIO13, the same rate). The left channel of the last 384
// received frames (8 periods, after the filters settled) is fitted with a 1 kHz sine: the fit must
// carry at least 80 % of the signal's energy and its amplitude be 2000..32000 (the converters'
// gain is not unity: high-pass and scaling).
using Pdm = s3::I2sPdm<{.sample_rate_hz = 48'000, .tx_clk = {12}, .dout = {14}, .rx_clk = {13}, .din = {14},
                        .tx_dma = 3, .rx_dma = 4, .dma_max_bytes = 4092}>;
static_assert(Pdm::pdm_clock == 6'144'000);

// sin(2 pi k / 48) * 2^14, k = 0..47, from a Taylor series at compile time
constexpr std::array<std::int32_t, 48> sine48 = [] {
    std::array<std::int32_t, 48> t{};
    for (int k = 0; k < 48; ++k) {
        double x = 2 * 3.14159265358979323846 * k / 48;
        while (x > 3.14159265358979323846) {
            x -= 2 * 3.14159265358979323846;
        }
        double term = x, sum = x;
        for (int n = 1; n < 12; ++n) {
            term *= -x * x / ((2 * n) * (2 * n + 1));
            sum += term;
        }
        t[k] = static_cast<std::int32_t>(sum * 16384 + (sum >= 0 ? 0.5 : -0.5));
    }
    return t;
}();
alignas(4) std::array<std::int16_t, 2 * 960> pdm_tx{};
alignas(4) std::array<std::int16_t, 2 * 960> pdm_rx{};

[[gnu::noinline]] void test_i2s_pdm() {
    namespace st = s3::systimer;
    for (std::size_t f = 0; f < 960; ++f) {
        const auto v = static_cast<std::int16_t>(sine48[f % 48] * 8000 / 16384);
        pdm_tx[2 * f] = v;
        pdm_tx[2 * f + 1] = v;
    }
    pdm_rx.fill(0);
    Pdm::init();
    constexpr std::size_t rx_frames = 900;  // the receiver needs a little less than is sent
    Pdm::start(std::as_bytes(std::span(pdm_tx)), std::as_writable_bytes(std::span(pdm_rx).first(2 * rx_frames)));
    const std::uint32_t t0 = st::now32();
    bool done = false;
    while (!(done = Pdm::rx_done()) && st::now32() - t0 < 60'000 * (st::hz / 1'000'000)) {
    }
    Pdm::stop();
    // fit a sin + b cos over the last 384 frames (whole periods: the cross terms vanish)
    std::int64_t a = 0, b = 0, energy = 0;
    for (std::size_t f = rx_frames - 384; f < rx_frames; ++f) {
        const std::int64_t x = pdm_rx[2 * f];
        a += x * sine48[f % 48];
        b += x * sine48[(f + 12) % 48];  // cos
        energy += x * x;
    }
    // amplitude^2 = (2 a / (384 * 2^14))^2 + (2 b / ...)^2; fitted energy = amplitude^2 * 384 / 2
    const double ka = 2.0 * static_cast<double>(a) / (384.0 * 16384.0), kb = 2.0 * static_cast<double>(b) / (384.0 * 16384.0);
    const double amp2 = ka * ka + kb * kb;
    const double fitted = amp2 * 384.0 / 2.0;
    std::uint32_t amp = 0;  // integer square root of amp2
    while (static_cast<double>(amp + 1) * (amp + 1) <= amp2) {
        amp = amp + 1 + (static_cast<double>(amp * 2 + 2) * (amp * 2 + 2) <= amp2 ? amp + 1 : 0);
    }
    const auto share = energy == 0 ? 0u : static_cast<std::uint32_t>(fitted * 100.0 / static_cast<double>(energy));
    namespace con = s3::console;
    con::write("[selftest] i2s pdm: rx done ");
    con::write_dec(done ? 1 : 0);
    con::write(", 1 kHz amplitude ");
    con::write_dec(amp);
    con::write(", ");
    con::write_dec(share);
    con::write(" % of the energy\n");
    selftest::report("I2S PDM: a 1 kHz sine through PCM-to-PDM and PDM-to-PCM on GPIO14 comes back",
                     done && amp >= 2000 && amp <= 32000 && share >= 80);
}
}  // namespace

namespace {
// Touch sensor on T9 (GPIO9, nothing connected): a free pad measures within the timeout, the
// same pad held low by its digital output driver cannot charge and times out.
using Touch = s3::TouchSensor<{.channels = 1u << 9}>;

[[gnu::noinline]] void test_touch() {
    Touch::init();
    std::array<std::uint32_t, 3> free{};
    bool all = true;
    for (auto& v : free) {
        const auto r = Touch::read(9);
        all = all && r.has_value();
        v = r.value_or(0);
    }
    constexpr auto low = std::array{gpio::output({9})};
    gpio::configure<low>();
    const auto driven = Touch::read(9);
    gpio::analog({9});
    const auto again = Touch::read(9);
    namespace con = s3::console;
    con::write("[selftest] touch: T9 free ");
    for (const auto v : free) {
        con::write_dec(v);
        con::write(" ");
    }
    con::write(driven ? "driven " : "driven timeout");
    if (driven) {
        con::write_dec(*driven);
    }
    con::write(", free again ");
    con::write_dec(again.value_or(0));
    con::write("\n");
    selftest::report("Touch: T9 measures when free, times out when its pad is driven low",
                     all && free[0] > 0 && !driven && again.has_value());
}

// Touch FSM timer: T8 and T9 scanned continuously, one channel every 150 RTC_SLOW cycles (about
// 1.1 ms); in 30 ms several rounds finish and both channels hold a count near the software
// measurement's.
using TouchScan = s3::TouchSensor<{.channels = 1u << 8 | 1u << 9, .interval_cycles = 150}>;

[[gnu::noinline]] void test_touch_scan() {
    namespace st = s3::systimer;
    TouchScan::init();
    const auto ref = TouchScan::read(9);
    TouchScan::start_scanning();
    unsigned rounds = 0;
    const std::uint32_t t0 = st::now32();
    while (st::now32() - t0 < 30'000 * (st::hz / 1'000'000)) {
        rounds += TouchScan::scan_done() ? 1u : 0u;
    }
    const std::uint32_t t8 = TouchScan::last(8), t9 = TouchScan::last(9);
    TouchScan::stop_scanning();
    const auto after = TouchScan::read(9);
    namespace con = s3::console;
    con::write("[selftest] touch scan: ");
    con::write_dec(rounds);
    con::write(" rounds, T8 ");
    con::write_dec(t8);
    con::write(" T9 ");
    con::write_dec(t9);
    con::write(" (software ");
    con::write_dec(ref.value_or(0));
    con::write("), software again ");
    con::write_dec(after.value_or(0));
    con::write("\n");
    const auto near = [&](std::uint32_t v) { return ref && v * 4 >= *ref * 3 && v * 3 <= *ref * 4; };
    selftest::report("Touch FSM timer: T8 and T9 scanned in the background, software start again after",
                     rounds >= 3 && near(t8) && near(t9) && after.has_value());
}
}  // namespace

namespace {
// RTC watchdog, stage 0 with the interrupt action and 20 ms (RC_SLOW nominal 136 kHz): fed every
// 2 ms for 40 ms it stays quiet, starved it expires after about 20 ms (the uncalibrated RC_SLOW:
// 10..40 ms accepted).
using Rwdt = s3::RtcWatchdog<{.timeout_ms = 20, .action = s3::RtcWatchdogAction::Interrupt}>;

[[gnu::noinline]] void test_rtc_wdt() {
    namespace st = s3::systimer;
    constexpr std::uint32_t per_us = st::hz / 1'000'000;
    Rwdt::start();
    bool quiet = true;
    for (int i = 0; i < 20; ++i) {
        const std::uint32_t w = st::now32();
        while (st::now32() - w < 2'000 * per_us) {
        }
        quiet = quiet && !Rwdt::expired();
        Rwdt::feed();
    }
    const std::uint32_t e0 = st::now32();
    while (!Rwdt::expired() && st::now32() - e0 < 100'000 * per_us) {
    }
    const std::uint32_t us = (st::now32() - e0) / per_us;
    const bool expired = Rwdt::expired();
    Rwdt::stop();
    Rwdt::acknowledge();
    namespace con = s3::console;
    con::write("[selftest] rtc wdt: quiet ");
    con::write_dec(quiet ? 1 : 0);
    con::write(", expired after ");
    con::write_dec(us);
    con::write(" us\n");
    selftest::report("RTC watchdog: fed stays quiet, starved expires after ~20 ms",
                     quiet && expired && us >= 10'000 && us <= 40'000 && !Rwdt::expired());
}
}  // namespace

namespace {
// LCD i80 bus, 2 MHz WR: WR on GPIO10, DC on GPIO11, D0 on GPIO12 (D1..D7 unconnected); PCNT
// units count the rising edges on the same pads (their input path): a command with 16 data bytes
// 0x01, 0x00, ... gives 17 WR strobes, 8 D0 edges and one DC edge (low for the command, high for
// the data); a command alone one more WR strobe and no DC edge.
using Lcd = s3::LcdI80<{.pclk_hz = 2'000'000, .wr = {10}, .dc = {11},
                        .data = {{{12}, {0xFF}, {0xFF}, {0xFF}, {0xFF}, {0xFF}, {0xFF}, {0xFF}}},
                        .dma = 2, .dma_max_bytes = 64}>;
template <std::uint8_t Unit, int Pin>
using EdgeCounter = s3::Pcnt<{.unit = Unit, .ch0 = {.pulse = Pin, .rising = rtos::port::esp32s3::pcnt::Edge::increase},
                              .apb_hz = target::clocks.apb_hz()}>;
using WrEdges = EdgeCounter<0, 10>;
using DcEdges = EdgeCounter<2, 11>;
using D0Edges = EdgeCounter<3, 12>;

[[gnu::noinline]] void test_lcd_i80() {
    rtos::port::esp32s3::pcnt::enable();
    WrEdges::init();
    DcEdges::init();
    D0Edges::init();
    Lcd::init();   // after the counters: the pads become outputs, their input path stays
    WrEdges::start();
    DcEdges::start();
    D0Edges::start();
    alignas(4) static std::array<std::byte, 16> data{};
    for (std::size_t i = 0; i < data.size(); i += 2) {
        data[i] = std::byte{1};
    }
    Lcd::write(0x5A, data);
    const auto wr = WrEdges::count(), dc = DcEdges::count(), d0 = D0Edges::count();
    Lcd::command(0x2A);
    const auto wr2 = WrEdges::count(), dc2 = DcEdges::count();
    Lcd::release();
    namespace con = s3::console;
    con::write("[selftest] lcd i80: wr ");
    con::write_dec(static_cast<std::uint32_t>(wr));
    con::write(" dc ");
    con::write_dec(static_cast<std::uint32_t>(dc));
    con::write(" d0 ");
    con::write_dec(static_cast<std::uint32_t>(d0));
    con::write(", after the command wr ");
    con::write_dec(static_cast<std::uint32_t>(wr2));
    con::write(" dc ");
    con::write_dec(static_cast<std::uint32_t>(dc2));
    con::write("\n");
    selftest::report("LCD i80: command and 16 data bytes by GDMA, WR/DC/D0 edges counted",
                     wr == 17 && dc == 1 && d0 == 8 && wr2 == 18 && dc2 == 1);
}
}  // namespace

namespace {
// PSRAM: brought up and mapped (2 MB at the top of the data bus); every word written with a value
// of its address and read back after the whole 2 MB went through the 32 KB data cache (the lines
// were written back to the chip and read again), then a second pattern (the complement).
using Ram = s3::Psram<{.size_bytes = 2 * 1024 * 1024}>;

// Static objects in the PSRAM (RTOS_EXT_RAM): a 256 KB array and a word, placed by the linker in
// the PSRAM window and zeroed by init() (filled with garbage first: the chip keeps its contents
// over a reset, so zero after init() means init() zeroed it).
RTOS_EXT_RAM std::array<std::uint32_t, 64 * 1024> ext_big;
RTOS_EXT_RAM std::uint32_t ext_word;

[[gnu::noinline]] void test_psram() {
    namespace st = s3::systimer;
    const bool up = Ram::init();
    const auto in_window = [](const void* p, std::size_t n) {
        const auto a = reinterpret_cast<std::uintptr_t>(p);
        return a >= Ram::base && a + n <= Ram::base + Ram::size;
    };
    bool ext_ok = false;
    if (up) {
        bool zero = ext_word == 0;
        for (const std::uint32_t v : ext_big) {
            zero = zero && v == 0;
        }
        for (std::uint32_t i = 0; i < ext_big.size(); ++i) {
            ext_big[i] = i * 2654435761u;
        }
        ext_word = 0xC0FFEE;
        bool kept = ext_word == 0xC0FFEE;
        for (std::uint32_t i = 0; i < ext_big.size(); ++i) {
            kept = kept && ext_big[i] == i * 2654435761u;
        }
        ext_ok = zero && kept && in_window(&ext_big, sizeof(ext_big)) && in_window(&ext_word, sizeof(ext_word));
    }
    std::uint32_t bad = 0, first_bad = 0;
    std::uint32_t write_us = 0, read_us = 0;
    if (up) {
        auto* w = reinterpret_cast<volatile std::uint32_t*>(Ram::base);
        constexpr std::uint32_t n = Ram::size / 4;
        for (std::uint32_t pass = 0; pass < 2; ++pass) {
            const std::uint32_t mask = pass == 0 ? 0u : ~0u;
            const std::uint32_t t0 = st::now32();
            for (std::uint32_t i = 0; i < n; ++i) {
                w[i] = (Ram::base + 4 * i) ^ mask;
            }
            const std::uint32_t t1 = st::now32();
            for (std::uint32_t i = 0; i < n; ++i) {
                if (w[i] != ((Ram::base + 4 * i) ^ mask)) {
                    if (bad++ == 0) {
                        first_bad = Ram::base + 4 * i;
                    }
                }
            }
            write_us = (t1 - t0) / (st::hz / 1'000'000);
            read_us = (st::now32() - t1) / (st::hz / 1'000'000);
        }
    }
    namespace con = s3::console;
    con::write("[selftest] psram: id ");
    con::write_hex(Ram::id());
    con::write(", 2 MB written in ");
    con::write_dec(write_us);
    con::write(" us, read in ");
    con::write_dec(read_us);
    con::write(" us, bad words ");
    con::write_dec(bad);
    if (bad != 0) {
        con::write(" from ");
        con::write_hex(first_bad);
    }
    con::write("\n");
    con::write("[selftest] psram: RTOS_EXT_RAM objects at ");
    con::write_hex(static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(&ext_big)));
    con::write(ext_ok ? ", zeroed by init, kept\n" : ", WRONG\n");
    selftest::report("PSRAM: quad SPI chip up, 2 MB mapped, address patterns through the data cache, RTOS_EXT_RAM objects",
                     up && bad == 0 && ext_ok);
}
}  // namespace

namespace {
// UHCI: UART1 at 1 Mbaud in loopback, 200 bytes out by GDMA and back in by GDMA; the receive ends
// after rx_packet = 200 bytes (LEN_EOF), took about the line time (2 ms at 10 bits per byte).
using Link = s3::Uhci<{.uart = 1, .line = {.baud = 1'000'000, .loopback = true}, .tx_dma = 0, .rx_dma = 1,
                       .dma_max_bytes = 256, .rx_packet = 200}>;

[[gnu::noinline]] void test_uhci() {
    namespace st = s3::systimer;
    alignas(4) static std::array<std::byte, 200> out{};
    alignas(4) static std::array<std::byte, 256> in{};
    for (std::size_t i = 0; i < out.size(); ++i) {
        out[i] = static_cast<std::byte>(i * 13 + 5);
    }
    // Regression: UART1's RX input still routed from a pad that an earlier test left low (here
    // made deterministic: GPIO7 output low feeding U1RXD) - the UART, reset by init(), saw a start
    // bit there before loopback took over and delivered a garbage byte (0xF8) ahead of the data.
    // Combination: the matrix routing kept from earlier use + a low pad + loopback set after the
    // reset. init() now ties the RX signal high in loopback.
    gpio::configure<std::array{gpio::PinConfig{.pin = {7}, .mode = gpio::Mode::Output, .has_in_signal = true,
                                               .in_signal = gpio::InSignal::U1RXD}}>();
    gpio::write({7}, false);
    Link::init();
    Link::receive(in);
    const std::uint32_t t0 = st::now32();
    Link::transmit(out);
    while (!Link::rx_done() && st::now32() - t0 < 50'000 * (st::hz / 1'000'000)) {
    }
    const std::uint32_t us = (st::now32() - t0) / (st::hz / 1'000'000);
    const bool done = Link::rx_done() && Link::tx_done();
    const std::size_t n = Link::received();
    bool same = n == out.size();
    for (std::size_t i = 0; same && i < n; ++i) {
        same = in[i] == out[i];
    }
    Link::release();
    namespace con = s3::console;
    con::write("[selftest] uhci: ");
    con::write_dec(static_cast<std::uint32_t>(n));
    con::write(" bytes back after ");
    con::write_dec(us);
    con::write(" us, done ");
    con::write_dec(done ? 1 : 0);
    con::write(same ? ", same\n" : ", DIFFERENT");
    if (!same) {
        std::size_t k = 0;
        while (k < n && in[k] == out[k]) {
            ++k;
        }
        con::write(" at ");
        con::write_dec(static_cast<std::uint32_t>(k));
        for (std::size_t j = k; j < k + 6 && j < n; ++j) {
            con::write(" ");
            con::write_hex(static_cast<std::uint32_t>(in[j]));
            con::write("/");
            con::write_hex(static_cast<std::uint32_t>(out[j]));
        }
        con::write("\n");
    }
    selftest::report("UHCI: UART1 1 Mbaud loopback, 200 bytes out and in by GDMA, LEN_EOF",
                     done && same && us >= 1'500 && us <= 10'000);
}
}  // namespace

namespace {
// Sigma-delta: channel 0 on GPIO10 at 1 MHz samples; the CPU reads the pad (GPIO_IN) for 1 ms,
// asynchronously to the modulator, and counts how often it is high: density 0 high half the
// time, -64 a quarter, +64 three quarters (in permille, +-30).
using Dac = s3::SigmaDelta<{.channel = 0, .pin = {10}, .sample_hz = 1'000'000}>;

std::uint32_t sdm_high_permille() {
    namespace st = s3::systimer;
    const auto& in = *reinterpret_cast<const volatile std::uint32_t*>(rtos::port::esp32s3::gpio::reg::in);
    std::uint32_t high = 0, total = 0;
    const std::uint32_t t0 = st::now32();
    while (st::now32() - t0 < 1'000 * (st::hz / 1'000'000)) {
        for (int i = 0; i < 16; ++i) {
            high += (in >> 10) & 1u;
        }
        total += 16;
    }
    return high * 1000 / total;
}

[[gnu::noinline]] void test_sdm() {
    Dac::start(0);
    const std::uint32_t half = sdm_high_permille();
    Dac::set_density(-64);
    const std::uint32_t quarter = sdm_high_permille();
    Dac::set_density(64);
    const std::uint32_t three = sdm_high_permille();
    Dac::stop();
    namespace con = s3::console;
    con::write("[selftest] sdm: high permille at density 0: ");
    con::write_dec(half);
    con::write(", -64: ");
    con::write_dec(quarter);
    con::write(", +64: ");
    con::write_dec(three);
    con::write("\n");
    const auto near = [](std::uint32_t v, std::uint32_t want) { return v + 30 >= want && v <= want + 30; };
    selftest::report("SDM: 1 MHz modulator on GPIO10, density 0 / -64 / +64 as the pad's high time",
                     near(half, 500) && near(quarter, 250) && near(three, 750));
}
}  // namespace

namespace {
// Camera (DVP): the CPU plays the sensor on plain GPIO outputs, PCLK on GPIO10, D0..D7 on
// GPIO11..18, VSYNC on GPIO21 (DE held high); the camera side reads the same pads. After the
// start three PCLK edges with VSYNC low (the controller needs them, measured: with two it misses
// the frame), VSYNC rises, two edges with filler (no data on them, measured), then 20 bytes: they
// come back in order by GDMA. (The LCD i80 bus as the source captured nothing on the board.)
using Cam = s3::Camera<{.pclk = {10}, .data = {{{11}, {12}, {13}, {14}, {15}, {16}, {17}, {18}}}, .vsync = {21},
                        .dma = 3, .dma_max_bytes = 64}>;

void cam_clock_byte(std::uint32_t byte) {
    namespace g = rtos::port::esp32s3::gpio;
    auto& w1ts = *reinterpret_cast<volatile std::uint32_t*>(g::reg::out_w1ts);
    auto& w1tc = *reinterpret_cast<volatile std::uint32_t*>(g::reg::out_w1tc);
    w1tc = 0x1FFu << 10;
    w1ts = (byte & 0xFF) << 11;
    for (int k = 0; k < 20; ++k) {
        [[maybe_unused]] const std::uint32_t x = w1ts;   // a few hundred ns over the APB
    }
    w1ts = 1u << 10;
    for (int k = 0; k < 20; ++k) {
        [[maybe_unused]] const std::uint32_t x = w1ts;
    }
}

[[gnu::noinline]] void test_camera() {
    namespace g = rtos::port::esp32s3::gpio;
    namespace st = s3::systimer;
    static constexpr std::array outs{g::output({10}), g::output({11}), g::output({12}), g::output({13}),
                                     g::output({14}), g::output({15}), g::output({16}), g::output({17}),
                                     g::output({18}), g::output({21})};
    alignas(4) static std::array<std::byte, 20> in{};
    Cam::init();
    g::configure<outs>();   // after the camera: the pads drive, their input path stays
    Cam::capture(in);
    for (int k = 0; k < 3; ++k) {
        cam_clock_byte(0x11);
    }
    g::write({21}, true);   // frame start
    cam_clock_byte(0xEE);
    cam_clock_byte(0xEE);
    for (std::uint32_t i = 0; i < in.size(); ++i) {
        cam_clock_byte(i * 37 + 1);
    }
    g::write({21}, false);
    cam_clock_byte(0x33);
    const std::uint32_t t0 = st::now32();
    while (!Cam::done() && st::now32() - t0 < 1'000 * (st::hz / 1'000'000)) {
    }
    const bool done = Cam::done();
    std::size_t bad = 0;
    for (std::uint32_t i = 0; i < in.size(); ++i) {
        bad += in[i] != static_cast<std::byte>(i * 37 + 1) ? 1 : 0;
    }
    Cam::stop();
    namespace con = s3::console;
    con::write("[selftest] camera: ");
    con::write(done ? "done, " : "not done, ");
    con::write_dec(static_cast<std::uint32_t>(bad));
    con::write(" of 20 bytes wrong\n");
    selftest::report("Camera: 20 bytes of a frame (CPU as the sensor) captured by GDMA", done && bad == 0);
}
}  // namespace

namespace {
// eFuse: the factory MAC address (unicast, not all zero; the board's is universal, QEMU's locally
// administered by design: emulation/run.py) and the chip's identity, as esptool reports them
// (board: 48:27:e2:d2:5d:64, v0.2, QFN56; QEMU's eFuse file: v0.2 too).
[[gnu::noinline]] void test_efuse() {
    namespace e = rtos::port::esp32s3::efuse;
    const auto mac = e::mac();
    const auto rev = e::chip_version();
    const auto blk = e::block_version();
    namespace con = s3::console;
    con::write("[selftest] efuse: mac ");
    for (std::size_t i = 0; i < mac.size(); ++i) {
        constexpr char digits[] = "0123456789abcdef";
        const char pair[3] = {digits[mac[i] >> 4], digits[mac[i] & 15], 0};
        con::write(pair);
        con::write(i + 1 < mac.size() ? ":" : "");
    }
    con::write(", chip v");
    con::write_dec(rev.major);
    con::write(".");
    con::write_dec(rev.minor);
    con::write(", package ");
    con::write_dec(e::package());
    con::write(", block2 v");
    con::write_dec(blk.major);
    con::write(".");
    con::write_dec(blk.minor);
    con::write("\n");
    const bool unicast = (mac[0] & 1u) == 0;
    const bool nonzero = (mac[0] | mac[1] | mac[2] | mac[3] | mac[4] | mac[5]) != 0;
    selftest::report("eFuse: factory MAC (unicast) and chip version v0.2 read",
                     unicast && nonzero && rev == e::ChipVersion{0, 2});
}
}  // namespace

namespace {
// SD/MMC host, no card on the board: the 400 kHz identification clock on GPIO10 (the CPU samples
// the pad for 1 ms and counts rising edges: 400 +- 20), CMD0 with the 80 init clocks goes out
// (no response expected), CMD8 (SEND_IF_COND) gets no answer: response timeout. CMD on GPIO11,
// D0 on GPIO12.
using Sd = s3::SdmmcHost<{.slot = 0, .clk = {10}, .cmd = {11}, .d0 = {12}, .clock_hz = 400'000}>;

[[gnu::noinline]] void test_sdmmc() {
    namespace st = s3::systimer;
    const bool up = Sd::init();
    const auto& in = *reinterpret_cast<const volatile std::uint32_t*>(rtos::port::esp32s3::gpio::reg::in);
    std::uint32_t edges = 0;
    bool last = ((in >> 10) & 1u) != 0;
    const std::uint32_t t0 = st::now32();
    while (st::now32() - t0 < 1'000 * (st::hz / 1'000'000)) {
        const bool now = ((in >> 10) & 1u) != 0;
        edges += (now && !last) ? 1 : 0;
        last = now;
    }
    const auto r0 = Sd::command(0, 0, rtos::port::esp32s3::sdmmc::Response::none, true);
    const auto r8 = Sd::command(8, 0x1AA, rtos::port::esp32s3::sdmmc::Response::short_crc);
    namespace con = s3::console;
    con::write("[selftest] sdmmc: ");
    con::write(up ? "up, " : "init failed, ");
    con::write_dec(edges);
    con::write(" clock edges per ms, CMD0 status ");
    con::write_dec(static_cast<std::uint32_t>(r0.status));
    con::write(", CMD8 status ");
    con::write_dec(static_cast<std::uint32_t>(r8.status));
    con::write("\n");
    selftest::report("SDMMC: 400 kHz card clock on the pad, CMD0 sent, CMD8 without a card times out",
                     up && edges >= 380 && edges <= 420 && r0.status == rtos::port::esp32s3::sdmmc::Status::ok &&
                         r8.status == rtos::port::esp32s3::sdmmc::Status::timeout);
}
}  // namespace

namespace {
// Dedicated GPIO: output channels 0/1 on GPIO10/11, input channels 0/1 read the same pads back
// through the matrix. All four patterns with wur.gpio_out, a masked write that keeps channel 1,
// and the time of 1000 output writes (a single instruction each).
using Dedic = s3::DedicatedGpio<{.outputs = 2, .out = {{{10}, {11}}}, .inputs = 2, .in = {{{10}, {11}}}}>;

[[gnu::noinline]] void test_dedic_gpio() {
    namespace st = s3::systimer;
    Dedic::init();
    bool ok = true;
    for (std::uint32_t v = 0; v < 4; ++v) {
        Dedic::write_all(v);
        asm volatile("nop; nop; nop; nop; nop; nop; nop; nop");   // the matrix's input sync
        ok = ok && Dedic::read_out() == v && Dedic::read_in() == v;
    }
    Dedic::write(0b01, 0);   // from 0b11: channel 0 low, channel 1 stays high
    asm volatile("nop; nop; nop; nop; nop; nop; nop; nop");
    ok = ok && Dedic::read_out() == 0b10 && Dedic::read_in() == 0b10;
    const std::uint32_t t0 = st::now32();
    for (std::uint32_t i = 0; i < 1000; ++i) {
        Dedic::write_all(i & 1);
    }
    const std::uint32_t ticks = st::now32() - t0;
    Dedic::write_all(0);
    namespace con = s3::console;
    con::write("[selftest] dedicated gpio: ");
    con::write_dec(ticks * 1000 / (st::hz / 1000));   // us for 1000 writes = ns per write
    con::write(" ns per write (loop included)\n");
    selftest::report("Dedicated GPIO: CPU instructions drive and read GPIO10/11 through the matrix", ok);
}
}  // namespace

namespace {
// Debug assistant: the stack pointer monitor with a lower bound 128 bytes below the current SP
// (three nested calls with 64-byte frames, about 300 bytes in the runner's 1 KB stack, cross it: SP_SPILL_MIN with its PC, nothing before), and
// a DRAM0 write area over a static buffer (a read leaves it alone, a write sets it).
[[gnu::noinline]] std::uint32_t stack_depth(unsigned n) {
    volatile std::uint8_t frame[64];
    frame[0] = static_cast<std::uint8_t>(n);
    return n == 0 ? frame[0] : stack_depth(n - 1) + frame[0];
}
volatile std::uint32_t watched[8];

[[gnu::noinline]] void test_assist_debug() {
    namespace ad = s3::assist_debug;
    std::uint32_t sp;
    asm volatile("mov %0, a1" : "=r"(sp));
    ad::enable();
    const std::uint32_t version = ad::version();
    ad::watch_stack(sp - 128, sp + 0x1'0000);
    ad::clear(~0u);
    const std::uint32_t before = ad::raw();
    (void)stack_depth(2);
    const std::uint32_t after = ad::raw();
    const std::uint32_t pc = ad::stack_pc();
    ad::disable(ad::sp_below | ad::sp_above);
    ad::clear(~0u);

    const auto lo = static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(&watched[0]));
    ad::watch_area(ad::Area::dram0_0, lo, lo + sizeof(watched) - 1, false, true);
    ad::clear(~0u);
    const std::uint32_t r0 = watched[3];
    const std::uint32_t on_read = ad::raw();
    watched[3] = r0 + 1;
    const std::uint32_t on_write = ad::raw();
    const std::uint32_t apc = ad::area_pc();
    ad::disable(~0u);
    ad::clear(~0u);

    namespace con = s3::console;
    con::write("[selftest] assist debug: version ");
    con::write_hex(version);
    con::write(", stack raw ");
    con::write_hex(before);
    con::write(" -> ");
    con::write_hex(after);
    con::write(" at pc ");
    con::write_hex(pc);
    con::write(", area raw read ");
    con::write_hex(on_read);
    con::write(" write ");
    con::write_hex(on_write);
    con::write(" at pc ");
    con::write_hex(apc);
    con::write("\n");
    const auto in_flash = [](std::uint32_t a) { return a >= 0x4200'0000u && a < 0x4400'0000u; };
    selftest::report("Debug assistant: SP below its bound and a write to a watched area are caught",
                     version == 0x2003040 && (before & ad::sp_below) == 0 && (after & ad::sp_below) != 0 &&
                         in_flash(pc) && (on_read & ad::dram0_0_write) == 0 &&
                         (on_write & ad::dram0_0_write) != 0 && in_flash(apc));
}

// Light sleep: 2000 RTC_SLOW ticks (about 15 ms) with the RTC timer as the wake-up source; the RTC
// time has moved on by them (less than twice), the cause is the timer, and the CPU runs at its
// configured clock again afterwards (CCOUNT against the systimer's 16 MHz).
[[gnu::noinline]] void test_light_sleep() {
    namespace sl = s3::sleep;
    namespace con = s3::console;
    constexpr std::uint32_t ticks = 2000;
    con::flush();
    const std::uint64_t rtc0 = sl::rtc_time();
    const std::uint32_t sys0 = s3::systimer::now32();
    const sl::Result r = sl::light_sleep<target::clocks>(ticks);
    const std::uint32_t sys1 = s3::systimer::now32();
    const std::uint64_t rtc1 = sl::rtc_time();
    const auto slept = static_cast<std::uint32_t>(rtc1 - rtc0);
    // CCOUNT over at least 1 ms of the systimer (16 MHz), divided by the ticks that really passed
    const std::uint32_t c0 = xt::read_ccount(), t0 = s3::systimer::now32();
    std::uint32_t t1 = t0;
    while (t1 - t0 < 16'000) {
        t1 = s3::systimer::now32();
    }
    const std::uint32_t c1 = xt::read_ccount();
    const auto mhz = static_cast<std::uint32_t>((static_cast<std::uint64_t>(c1 - c0) * 16 + (t1 - t0) / 2) / (t1 - t0));
    con::write("[selftest] light sleep: ");
    con::write_dec(slept);
    con::write(" RTC ticks, systimer ");
    con::write_dec((sys1 - sys0) / 16);
    con::write(" us, cause ");
    con::write_hex(r.cause);
    con::write(r.rejected ? ", rejected" : "");
    con::write(", CPU ");
    con::write_dec(mhz);
    con::write(" MHz after\n");
    selftest::report("Light sleep: the RTC timer wakes the CPU, the clock tree comes back",
                     !r.rejected && (r.cause & sl::rtc_timer_trig_en) != 0 && slept >= ticks && slept < 2 * ticks &&
                         mhz + 2 >= target::clocks.cpu_mhz && mhz <= target::clocks.cpu_mhz + 2);
}
// ---- AMP: the APP CPU with a kernel of its own (app_cpu.hpp) ----
// Core 1 publishes a process image every tick (Seqlock, core 1 -> core 0) and answers requests
// that core 0 publishes (Seqlock, core 0 -> core 1) and signals with the software source
// FROM_CPU_INTR3, routed to CPU interrupt 19 in core 1's interrupt matrix only.
struct AmpImage {
    std::uint32_t count;
    std::uint32_t check;  // count * 3 + 1: a torn snapshot breaks it
    std::uint32_t core;
    std::uint32_t tick;  // kernel1.now()
};
struct AmpAnswer {
    std::uint32_t request;
    std::uint32_t square;
    std::uint32_t core;
};
constinit rtos::Seqlock<AmpImage> amp_image;
constinit rtos::Seqlock<std::uint32_t> amp_request;
constinit rtos::Seqlock<AmpAnswer> amp_answer;
constexpr unsigned amp_ipi_index = 3;  // FROM_CPU_INTR3 = spare_irqs[3]
selftest::Kernel::Thread amp_worker_tcb, amp_beat_tcb;
alignas(16) std::array<std::byte, 1024> amp_worker_stack, amp_beat_stack;
alignas(16) std::array<std::byte, 2048> core1_boot_stack;

void amp_beat(void*) noexcept {  // core 1, priority 5: the image every tick
    AmpImage img{};
    for (;;) {
        ++img.count;
        img.check = img.count * 3 + 1;
        img.core = xt::core_id();
        img.tick = kernel1.now();
        amp_image.write(img);
        kernel1.sleep(1);
    }
}

void amp_worker(void*) noexcept {  // core 1, priority 10: answers each interrupt
    for (;;) {
        (void)kernel1.notify_wait(selftest::slot_notify);
        const std::uint32_t r = amp_request.read();
        amp_answer.write({r, r * r, xt::core_id()});
    }
}

void amp_ipi() noexcept {  // core 1, CPU interrupt 19
    s3::cpu_intr_from_cpu(amp_ipi_index) = 0;
    kernel1.notify_from_isr<target::Port::kernel_priority>(amp_worker_tcb, selftest::slot_notify, 1);
}

void core1_main() noexcept {
    s3::intmatrix::map(target::spare_irqs[amp_ipi_index], 1) = target::kernel_aware_int;
    xt::enable_interrupt(target::kernel_aware_int);
    kernel1.create_thread(amp_worker_tcb, {.name = "amp_worker", .entry = &amp_worker, .stack = amp_worker_stack, .priority = 10});
    kernel1.create_thread(amp_beat_tcb, {.name = "amp_beat", .entry = &amp_beat, .stack = amp_beat_stack, .priority = 5});
    target::Port::configure(target::sysclk_hz, 1000);
    kernel1.start();
}

// Deep sleep (deep_sleep_stage, before the kernel tests): this boot is the wake-up from it - reset
// cause DEEPSLEEP_RESET, wake-up cause RTC timer, the RTC fast memory kept the mark, and the RTC
// time is past the alarm (by the ROM's boot, less than a second).
[[gnu::noinline]] void test_deep_sleep() {
    namespace con = s3::console;
    const auto& d = deep_result;
    const std::uint64_t late = d.now - d.alarm;
    con::write("[selftest] deep sleep: ");
    con::write(d.woke ? "woke" : (d.rejected ? "rejected" : "no wake-up seen"));
    con::write(", cause ");
    con::write_hex(d.cause);
    con::write(", RTC time ");
    con::write_dec(static_cast<std::uint32_t>(late));
    con::write(" ticks past the alarm\n");
    selftest::report("Deep sleep: the RTC timer wakes the chip, RTC memory and time are kept",
                     d.woke && (d.cause & s3::sleep::rtc_timer_trig_en) != 0 && d.now >= d.alarm &&
                         late < s3::sleep::rc_slow_hz);
}

// ULP-RISC-V: the program (ulp_selftest.c) runs every 1000 RTC_SLOW ticks (about 7 ms), counts its
// runs and computes input * runs + input / 3 + input % 7 (RV32M) in the RTC slow memory.
[[gnu::noinline]] void test_ulp() {
    namespace u = s3::ulp;
    namespace prog = rtos_ulp::ulp_selftest;
    namespace con = s3::console;
    constexpr std::uint32_t input = 1'000'003;
    u::load(prog::image);
    u::var<std::uint32_t>(prog::address::ulp_input) = input;
    u::run(1000);
    ::kernel.sleep(50);
    u::stop();
    ::kernel.sleep(10);  // a run that had started ends
    const std::uint32_t runs = u::var<std::uint32_t>(prog::address::ulp_runs);
    const std::uint32_t value = u::var<std::uint32_t>(prog::address::ulp_value);
    const bool trapped = u::trapped();
    con::write("[selftest] ULP-RISC-V: ");
    con::write_dec(static_cast<std::uint32_t>(prog::image.size()));
    con::write(" bytes, ");
    con::write_dec(runs);
    con::write(" runs in 50 ms, value ");
    con::write_dec(value);
    con::write(trapped ? ", trapped\n" : "\n");
    selftest::report("ULP-RISC-V: the timer runs the coprocessor's program, it shares the RTC slow memory",
                     !trapped && runs >= 3 && runs <= 12 && value == input * runs + input / 3 + input % 7);
}

[[gnu::noinline]] void test_amp() {
    namespace con = s3::console;
    s3::intmatrix::map(target::spare_irqs[amp_ipi_index]) = s3::intmatrix::disabled;  // core 0 stays out
    s3::cpu_intr_from_cpu(amp_ipi_index) = 0;
    // Regression: an unused core 1 must wait, not sit in reset. Two causes together kept the CPU
    // clock running in core 0's `waiti` although the clock gate was set up as in ESP-IDF
    // (power.hpp cpu_waiti_clock_gate): the gate closes only when both cores wait, and a core in
    // reset, its state after a ROM-direct boot, does not. The emulator has no current; the state is
    // what can be checked.
    namespace ac = s3::app_cpu::reg;
    const std::uint32_t core1_control = *reinterpret_cast<volatile std::uint32_t*>(ac::core_1_control_0);
    selftest::report("Core 1 is parked while unused: clock on, out of reset, not stalled",
                     (core1_control & (ac::clkgate_en | ac::reseting | ac::runstall)) == ac::clkgate_en);
    s3::app_cpu::start(&core1_main, core1_boot_stack);
    // the image: core 1's kernel ticks; core 0 reads while core 1 writes, never a torn snapshot
    std::uint32_t reads = 0, torn = 0, last = 0, backwards = 0;
    const rtos::Tick t0 = ::kernel.now();
    while (::kernel.now() - t0 < 50) {
        const AmpImage img = amp_image.read();
        ++reads;
        torn += (img.count != 0 && (img.check != img.count * 3 + 1 || img.core != 1)) ? 1u : 0u;
        backwards += img.count < last ? 1u : 0u;
        last = img.count;
    }
    const AmpImage img = amp_image.read();
    // requests: published by core 0, signalled through core 1's interrupt matrix
    unsigned answered = 0;
    for (std::uint32_t r = 2; r <= 6; ++r) {
        amp_request.write(r);
        s3::cpu_intr_from_cpu(amp_ipi_index) = 1;
        const rtos::Tick t1 = ::kernel.now();
        while (amp_answer.read().request != r && ::kernel.now() - t1 < 10) {
        }
        const AmpAnswer a = amp_answer.read();
        answered += (a.request == r && a.square == r * r && a.core == 1) ? 1u : 0u;
    }
    con::write("[selftest] AMP: core 1 ");
    con::write(s3::app_cpu::running() ? "runs" : "does not run");
    con::write(", image count ");
    con::write_dec(img.count);
    con::write(" tick ");
    con::write_dec(img.tick);
    con::write(", ");
    con::write_dec(reads);
    con::write(" reads, torn ");
    con::write_dec(torn);
    con::write(", backwards ");
    con::write_dec(backwards);
    con::write(", answered ");
    con::write_dec(answered);
    con::write("/5\n");
    selftest::report("AMP: the APP CPU runs its own kernel, shares a process image, takes interrupts",
                     s3::app_cpu::running() && img.count >= 30 && img.tick >= 30 && torn == 0 && backwards == 0 &&
                         answered == 5);
}

// Light sleep wake-up sources (sleep::WakeSources): GPIO7 driven high with "high wakes" ends a
// sleep of about 150 ms at once (the chip rejects it: the source is active when it starts), and
// UART1 RX rising edges (UART1 TX looped through pad GPIO6, 16 x 0x55 at 9600 baud, about 17 ms)
// end it long before its alarm. Cause or reject cause names the source.
rtos::port::esp32s3::BufferedUart<rtos::port::esp32s3::uart1_hw, rtos::port::esp32s3::UartConfig{.baud = 9600}>
    uart1_wake;

[[gnu::noinline]] void test_sleep_wakeup() {
    namespace sl = s3::sleep;
    namespace con = s3::console;
    namespace gpio = rtos::port::esp32s3::gpio;
    constexpr std::uint32_t alarm = 20'000;  // RTC_SLOW ticks, about 150 ms
    constexpr sl::WakeSources by_gpio{.gpio_high = 1ull << 7};
    constexpr sl::WakeSources by_uart{.uart1 = true, .uart_edges = 3};
    gpio::configure<std::array{
        gpio::PinConfig{.pin = {6}, .mode = gpio::Mode::Output, .pull = gpio::Pull::Up, .has_out_signal = true,
                        .out_signal = gpio::OutSignal::U1TXD, .has_in_signal = true,
                        .in_signal = gpio::InSignal::U1RXD},
        gpio::PinConfig{.pin = {7}, .mode = gpio::Mode::Output, .initial_high = true},
    }>();
    con::flush();
    const auto sleep_for = [](auto do_sleep, sl::Result& r) {
        const std::uint32_t t0 = s3::systimer::now32();
        r = do_sleep();
        return (s3::systimer::now32() - t0) / 16;  // us
    };
    sl::configure_wake<by_gpio>();
    sl::Result rg{};
    const std::uint32_t us_gpio = sleep_for([] { return sl::light_sleep<target::clocks, by_gpio>(alarm); }, rg);
    sl::clear_wake<by_gpio>();

    uart1_wake.start();
    sl::configure_wake<by_uart>();
    for (int i = 0; i < 16; ++i) {
        *reinterpret_cast<volatile std::uint32_t*>(rtos::port::esp32s3::uart1_hw.base) = 0x55;  // UART_FIFO
    }
    sl::Result ru{};
    const std::uint32_t us_uart = sleep_for([] { return sl::light_sleep<target::clocks, by_uart>(alarm); }, ru);
    const auto source = [](const sl::Result& r) { return r.rejected ? r.reject_cause : r.cause; };
    con::write("[selftest] wake-up: GPIO after ");
    con::write_dec(us_gpio);
    con::write(rg.rejected ? " us (rejected), UART after " : " us, UART after ");
    con::write_dec(us_uart);
    con::write(ru.rejected ? " us (rejected)\n" : " us\n");
    sl::clear_wake<by_uart>();
    selftest::report("Light sleep wake-up: a GPIO level and UART1 RX edges end the sleep early",
                     (source(rg) & sl::gpio_trig_en) != 0 && us_gpio < 20'000 &&
                         (source(ru) & sl::uart1_trig_en) != 0 && us_uart < 60'000);
}

// Tickless idle (IdleSleep): with the hook installed, a 100 ms kernel.sleep() of the only busy
// thread becomes light sleep; the kernel clock and the systimer agree on the time asleep (within
// a tick), and the sleep ended in time for the timeout.
[[gnu::noinline]] void test_idle_sleep() {
    namespace con = s3::console;
    using Idle = s3::IdleSleep<std::remove_cvref_t<decltype(::kernel)>, target::clocks, 1000>;
    con::flush();
    Idle::install(::kernel);
    ::kernel.sleep(1);  // on a tick
    const auto k0 = ::kernel.now();
    const std::uint32_t s0 = s3::systimer::now32();
    ::kernel.sleep(100);
    const auto k1 = ::kernel.now();
    const std::uint32_t s1 = s3::systimer::now32();
    ::kernel.set_idle_hook(nullptr, nullptr);
    const std::uint32_t ms_sys = (s1 - s0) / 16'000;
    const auto ms_kernel = static_cast<std::uint32_t>(k1 - k0);
    const auto& st = Idle::stats();
    con::write("[selftest] idle sleep: kernel ");
    con::write_dec(ms_kernel);
    con::write(" ms, systimer ");
    con::write_dec(ms_sys);
    con::write(" ms, ");
    con::write_dec(st.sleeps);
    con::write(" sleeps, ");
    con::write_dec(static_cast<std::uint32_t>(st.slept_us / 1000));
    con::write(" ms asleep, RC_SLOW ");
    con::write_dec(Idle::rtc_slow_hz());
    con::write(" Hz\n");
    selftest::report("Tickless idle: light sleep in the idle thread, the kernel clock keeps time",
                     st.sleeps >= 1 && st.slept_us >= 50'000 && ms_kernel >= 100 && ms_kernel <= 101 &&
                         ms_sys + 1 >= ms_kernel && ms_sys <= ms_kernel + 1);
}
}  // namespace

void selftest::target_tests() {
    test_xip();
    test_register_windows();
    test_clock_tree();
    test_clock_switch();
    test_gpio();
    test_uart();
    test_uart_pins();
    test_mpi();
    test_sha();
    test_aes();
    test_rng();
    test_timer_group();
    test_twai();
    test_psram();      // before the flash test: SPI1 must work for the flash after the bring-up
    test_spi_flash();
    test_ledc();
    test_spi();
    test_rmt();
    test_pcnt();
    test_temperature();
    test_adc();
    test_adc2();
    test_mcpwm();
    test_mcpwm_dead_time();
    test_i2s();
    test_i2s_tdm_slave();
    test_i2s_pdm();
    test_touch();
    test_touch_scan();
    test_rtc_wdt();
    test_lcd_i80();
    test_uhci();
    test_sdm();
    test_camera();
    test_efuse();
    test_sdmmc();
    test_dedic_gpio();
    test_assist_debug();
    test_light_sleep();
    test_deep_sleep();
    test_ulp();
    test_amp();
    test_sleep_wakeup();
    test_idle_sleep();
}

extern "C" {
void rtos_xtensa_irq_19() noexcept {
    if (xt::core_id() == 1) {
        amp_ipi();
    } else {
        spare_sources(target::kernel_aware_int);
    }
}
void rtos_xtensa_irq_23() noexcept { spare_sources(target::zero_latency_int); }
void rtos_xtensa_irq_2() noexcept {
    if (uart_pads_active) {
        uart1_pads.on_irq();
        uart2_pads.on_irq();
    } else {
        uart1.on_irq();
    }
}
void rtos_xtensa_irq_3() noexcept {
    if ((TwaiSelf::on_interrupt() & 1u) == 0) {
        return;
    }
    rtos::devices::CanFrame f;
    while (TwaiSelf::receive(f)) {
        if (twai_irqs < twai_irq_frames.size()) {
            twai_irq_frames[twai_irqs] = f;
        }
        twai_irqs = twai_irqs + 1;
    }
}
void rtos_xtensa_irq_1() noexcept {
    const std::uint64_t pads = gpio::pending();
    gpio::clear(pads);
    if ((pads >> gpio_out.number) & 1u) {
        gpio_edges = gpio_edges + 1;
    }
}
}
