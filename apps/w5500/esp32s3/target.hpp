// SPDX-License-Identifier: MIT
//
// W5500 demo, ESP32-S3 part: GPSPI2 with GDMA channel 0 through the GPIO matrix, INTn as a pad interrupt, console UART0.
// The pins: config/rto5s_config.hpp.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "rtos/app_config.hpp"
#include "rtos/net/address.hpp"
#include "rtos/port/esp32s3/chip.hpp"
#include "rtos/port/esp32s3/clock.hpp"
#include "rtos/port/esp32s3/clock_init.hpp"
#include "rtos/port/esp32s3/efuse.hpp"
#include "rtos/port/esp32s3/gpio.hpp"
#include "rtos/port/esp32s3/registers.hpp"
#include "rtos/port/esp32s3/rng.hpp"
#include "rtos/port/esp32s3/spi.hpp"
#include "rtos/port/xtensa/port.hpp"

#define W5500_DEMO_BIND_KERNEL(kernel_object) RTOS_XTENSA_BIND_KERNEL(kernel_object)

namespace target {

namespace s3 = rtos::port::esp32s3;
namespace xt = rtos::port::xtensa;
namespace gpio = s3::gpio;
using Port = xt::XtensaPort;

inline constexpr s3::clock::ClockTree clocks{};
inline constexpr unsigned cpu_int = 3, spi_cpu_int = 4;  // target.cpp: rtos_xtensa_irq_3, _4
static_assert(xt::int_level[cpu_int] == 1 && xt::int_level[spi_cpu_int] == 1);

inline constexpr gpio::Pin select_pin{w5500_demo::chip_select}, reset_pin{w5500_demo::reset},
    interrupt_pin{w5500_demo::interrupt};
inline constexpr std::array pins{
    gpio::output(select_pin, true),
    gpio::output(reset_pin, true),
    gpio::PinConfig{.pin = interrupt_pin, .mode = gpio::Mode::Input, .pull = gpio::Pull::Up,
                    .interrupt = gpio::Interrupt::Falling},
};

/// Register accesses go through the SPI's buffer, polled; frames by DMA.
template <class Wait>
using Spi = s3::SpiMaster<{.apb_hz = clocks.apb_hz(), .max_bus_hz = w5500_demo::spi_max_hz, .sck = {w5500_demo::sck},
                           .mosi = {w5500_demo::mosi}, .miso = {w5500_demo::miso},
                           .dma_channel = 0, .dma_min_bytes = rtos::config::spi::dma_min_bytes}, Wait>;

struct Pins {
    static void select(bool active) noexcept { gpio::write(select_pin, !active); }
    static void reset(bool active) noexcept { gpio::write(reset_pin, !active); }
    static bool interrupt() noexcept { return !gpio::read(interrupt_pin); }
};

// main.cpp
void on_w5500_interrupt() noexcept;
void on_spi_interrupt() noexcept;

inline void print(std::string_view text) noexcept { s3::console::write(text); }
inline std::uint32_t random() noexcept {
    std::uint32_t v = 0;
    s3::Rng<clocks>::fill(std::as_writable_bytes(std::span(&v, 1)));
    return v;
}
/// The factory address from the eFuses.
inline rtos::net::MacAddress mac_address() noexcept {
    const auto m = s3::efuse::mac();
    return rtos::net::MacAddress::from(m[0], m[1], m[2], m[3], m[4], m[5]);
}

inline void init() noexcept {
    s3::clock::configure<clocks>();
    s3::Rng<clocks>::enable();
    s3::systimer::enable();
    Port::configure(clocks.cpu_hz(), 1000);
    gpio::configure<pins>();
}

/// In the network thread, before the driver is used.
inline void start_interrupts() noexcept {
    s3::intmatrix::map(s3::source::gpio) = cpu_int;
    xt::enable_interrupt(cpu_int);
    s3::intmatrix::map(s3::source::spi2) = spi_cpu_int;
    xt::enable_interrupt(spi_cpu_int);
}

}  // namespace target
