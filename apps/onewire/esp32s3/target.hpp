// SPDX-License-Identifier: MIT
//
// 1-Wire test, ESP32-S3: RMT channels 0 (transmit) and 4 (receive) on GPIO4, console UART0. In QEMU
// emulation/run.py --onewire 4 puts the modelled bus on the pad.
#pragma once

#include <cstdint>
#include <string_view>

#include "rtos/port/esp32s3/chip.hpp"
#include "rtos/port/esp32s3/clock.hpp"
#include "rtos/port/esp32s3/clock_init.hpp"
#include "rtos/port/esp32s3/onewire_rmt.hpp"
#include "rtos/port/esp32s3/registers.hpp"
#include "rtos/port/xtensa/port.hpp"

#define ONEWIRE_BIND_KERNEL(kernel_object) RTOS_XTENSA_BIND_KERNEL(kernel_object)
#define ONEWIRE_INTERRUPTS(Bus) \
    extern "C" void rtos_xtensa_irq_3() noexcept { Bus::on_interrupt(); }

namespace target {

namespace s3 = rtos::port::esp32s3;
namespace xt = rtos::port::xtensa;
using Port = xt::XtensaPort;

inline constexpr s3::clock::ClockTree clocks{};
inline constexpr unsigned cpu_int = 3;  // ONEWIRE_INTERRUPTS: rtos_xtensa_irq_3
static_assert(xt::int_level[cpu_int] == 1);

template <class Wait>
using Bus = s3::OneWireRmt<{.tx_channel = 0, .rx_channel = 4, .pin = {4}, .source_hz = clocks.apb_hz()}, Wait>;

inline void print(std::string_view text) noexcept { s3::console::write(text); }
inline void flush() noexcept { s3::console::flush(); }
inline void init() noexcept {
    s3::clock::configure<clocks>();
    s3::systimer::enable();
    Port::configure(clocks.cpu_hz(), 1000);
}

template <class Bus>
void start_interrupts() noexcept {
    s3::intmatrix::map(Bus::source) = cpu_int;
    xt::enable_interrupt(cpu_int);
}

}  // namespace target
