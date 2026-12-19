// SPDX-License-Identifier: MIT
//
// SPI DMA test, ESP32-S3: GPSPI2 with GDMA channel 0, console UART0. MOSI and MISO are one pad (GPIO6):
// the loop needs no wire, in QEMU and on a board.
#pragma once

#include <cstdint>
#include <string_view>

#include "rtos/app_config.hpp"
#include "rtos/port/esp32s3/chip.hpp"
#include "rtos/port/esp32s3/clock.hpp"
#include "rtos/port/esp32s3/clock_init.hpp"
#include "rtos/port/esp32s3/registers.hpp"
#include "rtos/port/esp32s3/spi.hpp"
#include "rtos/port/xtensa/port.hpp"

#define SPI_DMA_BIND_KERNEL(kernel_object) RTOS_XTENSA_BIND_KERNEL(kernel_object)
#define SPI_DMA_INTERRUPT(Spi) \
    extern "C" void rtos_xtensa_irq_3() noexcept { Spi::on_irq(); }
#define SPI_DMA_BUFFER alignas(4)  // .bss is internal RAM

namespace target {

namespace s3 = rtos::port::esp32s3;
namespace xt = rtos::port::xtensa;
using Port = xt::XtensaPort;

inline constexpr s3::clock::ClockTree clocks{};
inline constexpr unsigned cpu_int = 3;  // SPI_DMA_INTERRUPT: rtos_xtensa_irq_3
static_assert(xt::int_level[cpu_int] == 1);

using PolledSpi = s3::SpiMaster<{.apb_hz = clocks.apb_hz(), .max_bus_hz = 10'000'000, .sck = {7}, .mosi = {6}, .miso = {6}}>;
/// The QEMU model moves the data of a transfer at once and then lets its time pass.
inline constexpr bool bytes_arrive_one_by_one = false;
template <class Wait>
using Spi = s3::SpiMaster<{.apb_hz = clocks.apb_hz(), .max_bus_hz = 10'000'000, .sck = {7}, .mosi = {6}, .miso = {6},
                           .dma_channel = 0, .dma_min_bytes = rtos::config::spi::dma_min_bytes}, Wait>;

inline void print(std::string_view text) noexcept { s3::console::write(text); }
inline void flush() noexcept { s3::console::flush(); }
inline void init() noexcept {
    s3::clock::configure<clocks>();
    s3::systimer::enable();
    Port::configure(clocks.cpu_hz(), 1000);
}

template <class Spi>
void start_interrupt() noexcept {
    s3::intmatrix::map(Spi::source) = cpu_int;
    xt::enable_interrupt(cpu_int);
}

}  // namespace target
