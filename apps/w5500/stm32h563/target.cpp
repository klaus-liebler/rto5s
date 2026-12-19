// SPDX-License-Identifier: MIT
//
// W5500 demo, STM32H563 part: the interrupt handler of the line in config/rto5s_config.hpp.
#include "target.hpp"

static_assert(target::Interrupt::line == 9, "another interrupt pin: rename the handler below to its EXTI line");

extern "C" void EXTI9_IRQHandler() noexcept {
    if (target::Interrupt::take()) {
        target::on_w5500_interrupt();
    }
}
