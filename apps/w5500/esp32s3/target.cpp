// SPDX-License-Identifier: MIT
//
// W5500 demo, ESP32-S3 part: the pad interrupt.
#include "target.hpp"

extern "C" void rtos_xtensa_irq_3() noexcept {
    const std::uint64_t pads = target::gpio::pending();
    target::gpio::clear(pads);
    if ((pads >> w5500_demo::interrupt & 1) != 0) {
        target::on_w5500_interrupt();
    }
}
