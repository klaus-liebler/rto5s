// SPDX-License-Identifier: EUPL-1.2
//
// Self-test, the STM32G431's part: kernel binding, clock and console, interrupt vectors, fault
// handlers, and the sampling chain TIM6 TRGO -> ADC1/ADC2 (dual) -> DMAMUX -> DMA1 ring, the
// peripherals of three drivers working together (adc_dual.hpp, dma.hpp, timer.hpp). The other chip
// drivers are covered by the host tests and drivers_check. The emulators' analog inputs read
// ADC1 channel c = 1000 + c, ADC2 channel c = 2000 + c (STM32G4_ADC12.cs, stm32g4_daq.c).
#include <array>
#include <cstddef>
#include <cstdint>

#include "rtos/port/cm4/port.hpp"
#include "rtos/port/cortex_m/cycle_counter.hpp"
#include "rtos/port/stm32g4/adc_dual.hpp"
#include "rtos/port/stm32g4/dma.hpp"
#include "rtos/port/stm32g4/timer.hpp"
#include "rtos/port/stm32g4/gpio.hpp"
#include "rtos/port/stm32g4/usart.hpp"
#include "selftest.hpp"

RTOS_CM4_BIND_KERNEL(kernel)

namespace {
namespace g4 = rtos::port::stm32g4;
using Console = g4::Usart<g4::UsartId::Usart1>;
using g4::gpio::GpioPort, g4::gpio::Signal;

constexpr std::array console_pins{
    g4::gpio::alternate({GpioPort::C, 4}, Signal::USART1_TX),
    g4::gpio::alternate({GpioPort::B, 7}, Signal::USART1_RX, g4::gpio::Speed::Low, g4::gpio::Pull::Up),
};
}  // namespace

namespace target {

void init() noexcept {
    g4::rcc::configure_clocks<clocks>();
    g4::gpio::configure<console_pins>();
    Console::configure<g4::UartConfig{.kernel_hz = clocks.pclk2_hz(), .baud = 115'200, .fifo = false}>();
}

void print(std::string_view text) noexcept { Console::write(text); }

void print_dec(std::uint32_t value) noexcept {
    std::array<char, 10> digits{};
    std::size_t n = 0;
    do {
        digits[n++] = static_cast<char>('0' + value % 10);
        value /= 10;
    } while (value != 0);
    while (n != 0) {
        Console::put(digits[--n]);
    }
}

void print_hex(std::uint32_t value) noexcept {
    Console::write("0x");
    for (int shift = 28; shift >= 0; shift -= 4) {
        Console::put("0123456789ABCDEF"[(value >> shift) & 0xFu]);
    }
}

void flush() noexcept { Console::flush(); }

}  // namespace target

namespace {
// 100 kHz pairs of PA1 (ADC1 IN2) and PB2 (ADC2 IN12), as MatPerfekt's measurement card samples them
using Sampler = g4::Timer<g4::TimerId::Tim6, {.kernel_hz = target::clocks.timer1_hz(), .update_hz = 100'000}>;
using Pair = g4::AdcDual<{.kernel_hz = target::clocks.sysclk_hz(), .cpu_hz = target::sysclk_hz,
                          .master_channel = 2, .slave_channel = 12}>;
using Ring = g4::DmaChannel<{.channel = 1, .request = g4::DmaRequest::Adc1,
                             .direction = g4::DmaDirection::PeripheralToMemory, .memory_bytes = 4,
                             .peripheral_bytes = 4, .circular = true}>;
constexpr std::uint32_t expected_pair = (2000u + 12u) << 16 | (1000u + 2u);
std::array<std::uint32_t, 256> ring{};

void spin_us(std::uint32_t us) noexcept {
    const std::uint32_t start = rtos::port::cortex_m::CycleCounter::now();
    while (rtos::port::cortex_m::CycleCounter::now() - start < us * (target::sysclk_hz / 1'000'000)) {
    }
}

/// Runs the chain for `us` microseconds into the first `items` words of the ring; the number of
/// pairs moved, or -1 if the chain did not start.
int sample(std::size_t items, std::uint32_t us) noexcept {
    ring.fill(0);
    if (!Pair::init()) {
        return -1;
    }
    Ring::init();
    if (!Ring::start(Pair::data_address, ring.data(), items)) {
        return -1;
    }
    Pair::start();
    Sampler::init();
    Sampler::enable_trigger_on_update();
    Sampler::start();
    spin_us(us);
    Sampler::stop();
    const auto left = Ring::remaining();
    const bool wrapped = Ring::done();
    Ring::stop();
    Pair::release();
    return static_cast<int>(items - left) + (wrapped ? static_cast<int>(items) : 0);
}

void test_sampling_chain() {
    // 2 ms at 100 kHz: about 200 pairs into a ring of 256, no wrap
    const int n = sample(ring.size(), 2'000);
    bool values = n > 0;
    for (int i = 0; i < n && i < static_cast<int>(ring.size()); ++i) {
        values = values && ring[static_cast<std::size_t>(i)] == expected_pair;
    }
    selftest::report("ADC dual: TIM6 paces the pairs (190..210 in 2 ms)", n >= 190 && n <= 210);
    selftest::report("ADC dual: each DMA word is ADC2 << 16 | ADC1", values);

    // A ring of 16: the DMA wraps (circular) and keeps filling every slot
    const int m = sample(16, 1'000);
    bool all = true;
    for (std::size_t i = 0; i < 16; ++i) {
        all = all && ring[i] == expected_pair;
    }
    selftest::report("ADC dual: circular DMA wraps the ring", m >= 16 && all && ring[16] == 0);
}
}  // namespace

void selftest::target_tests() { test_sampling_chain(); }

extern "C" {
void TIM2_IRQHandler() noexcept { selftest::spare_irq(0); }
void TIM3_IRQHandler() noexcept { selftest::spare_irq(1); }
void TIM4_IRQHandler() noexcept { selftest::spare_irq(2); }
void TIM7_IRQHandler() noexcept { selftest::spare_irq(3); }

void UsageFault_Handler() noexcept { selftest::fatal("UsageFault"); }
void HardFault_Handler() noexcept { selftest::fatal("HardFault"); }
void MemManage_Handler() noexcept { selftest::fatal("MemManage"); }
void BusFault_Handler() noexcept { selftest::fatal("BusFault"); }
}
