// SPDX-License-Identifier: MIT
//
// Self-test, the Factory Control Unit's part: kernel binding, interrupt vectors and the test of
// what only the STM32H563 has - the DTS temperature sensor (driver against the behaviour measured
// on the FCU). The stack limit registers of the Cortex-M33: ../cortex_m_faults.cpp.
#include <cstdint>

#include "rtos/port/cm33/port.hpp"
#include "rtos/port/stm32h5/dts.hpp"
#include "selftest.hpp"

RTOS_CM33_BIND_KERNEL(kernel)

namespace {

namespace h5 = rtos::port::stm32h5;
using namespace selftest;

// ---------------------------------------------------------------------------
// DTS temperature sensor. Regression: TS1_RDY reads 0 while the sensor
//     measures continuously (TS1_START = 1); the driver once read DR only with
//     TS1_RDY set and never delivered a temperature after start(). The emulators
//     model the FCU's behaviour (DR of about 28.6 degC with its factory values).
// ---------------------------------------------------------------------------

void test_cpu_temperature() {
    using Temperature = h5::Dts<{.pclk_hz = board::clocks.pclk1_hz()}>;
    Temperature::init();
    for (int i = 0; i < 10 && !Temperature::ready(); ++i) {
        kernel.sleep(1);
    }
    const bool was_ready = Temperature::ready();
    Temperature::start();
    kernel.sleep(5);
    const bool busy = !Temperature::ready();
    const auto t = Temperature::centi_celsius();
    board::print("[selftest]   CPU temperature ");
    board::print_dec(t ? static_cast<std::uint32_t>(*t) : 0u);
    board::print(" 1/100 degC\n");
    report("DTS temperature while measuring continuously (20..40 degC)",
           was_ready && busy && t && *t > 2000 && *t < 4000);
}

}  // namespace

void selftest::target_tests() {
    test_cpu_temperature();
    fault_tests();
}

extern "C" {
void TIM2_IRQHandler() noexcept {
    if (!fault_test_interrupt()) {
        spare_irq(0);
    }
}
void TIM3_IRQHandler() noexcept { spare_irq(1); }
void TIM4_IRQHandler() noexcept { spare_irq(2); }
void TIM5_IRQHandler() noexcept { spare_irq(3); }
}
