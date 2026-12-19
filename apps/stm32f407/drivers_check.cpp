// SPDX-License-Identifier: MIT
//
// Compile check of the STM32F407 chip drivers: instantiates every driver template with a 168 MHz
// clock tree (HSE 8 MHz crystal, as on the sensact HS08 board), so the compile-time configuration
// checks and the register code are built even before a board uses them. Not linked into any
// firmware.
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "rtos/port/stm32f4/onewire.hpp"
#include "rtos/devices/ds18b20.hpp"
#include "rtos/devices/can.hpp"
#include "rtos/port/stm32f4/bxcan.hpp"
#include "rtos/port/stm32f4/clocks.hpp"
#include "rtos/port/stm32f4/gpio.hpp"
#include "rtos/port/stm32f4/i2c.hpp"
#include "rtos/port/stm32f4/iwdg.hpp"
#include "rtos/port/stm32f4/timer.hpp"
#include "rtos/port/stm32f4/usart.hpp"

namespace f4 = rtos::port::stm32f4;

namespace {
using f4::gpio::GpioPort, f4::gpio::Signal, f4::gpio::Pull, f4::gpio::Speed;

// HSE 8 MHz / 4 = 2 MHz x 168 = 336 MHz VCO, / 2 = 168 MHz, / 7 = 48 MHz; APB1 42, APB2 84 MHz
constexpr f4::rcc::ClockTree clocks{.pll_source = f4::rcc::PllSource::Hse, .hse_hz = 8'000'000, .pll_m = 4,
                                    .pll_n = 168, .pll_p = 2, .pll_q = 7};
static_assert(clocks.sysclk_hz() == 168'000'000 && clocks.pclk1_hz() == 42'000'000 && clocks.pclk2_hz() == 84'000'000);
static_assert(clocks.pll48_hz() == 48'000'000 && clocks.timer1_hz() == 84'000'000 && clocks.wait_states() == 5);
constexpr std::uint32_t cpu_hz = clocks.sysclk_hz();

constexpr std::array pins{
    f4::gpio::output({GpioPort::A, 6}, true),
    f4::gpio::input({GpioPort::E, 13}, Pull::Up),
    f4::gpio::alternate({GpioPort::A, 9}, Signal::USART1_TX),
    f4::gpio::alternate({GpioPort::A, 10}, Signal::USART1_RX, Speed::Low, Pull::Up),
    f4::gpio::alternate({GpioPort::B, 8}, Signal::I2C1_SCL, Speed::Low, Pull::None, true),
    f4::gpio::alternate({GpioPort::B, 9}, Signal::I2C1_SDA, Speed::Low, Pull::None, true),
    f4::gpio::alternate({GpioPort::A, 8}, Signal::I2C3_SCL, Speed::Low, Pull::None, true),
    f4::gpio::alternate({GpioPort::C, 9}, Signal::I2C3_SDA, Speed::Low, Pull::None, true),
    f4::gpio::alternate({GpioPort::D, 1}, Signal::CAN1_TX),
    f4::gpio::alternate({GpioPort::D, 0}, Signal::CAN1_RX, Speed::Low, Pull::Up),
};
static_assert(f4::gpio::pins_distinct(pins));

f4::BufferedUart<f4::UsartId::Usart1, {.kernel_hz = clocks.pclk2_hz(), .baud = 115'200}> console;
using Console = f4::Usart<f4::UsartId::Usart1>;
using I2c1 = f4::I2cMaster<f4::I2cId::I2c1, {.pclk1_hz = clocks.pclk1_hz(), .cpu_hz = cpu_hz, .bus_hz = 50'000,
                                             .scl = {GpioPort::B, 8}, .sda = {GpioPort::B, 9}}>;
using I2c3Fast = f4::I2cMaster<f4::I2cId::I2c3, {.pclk1_hz = clocks.pclk1_hz(), .cpu_hz = cpu_hz, .bus_hz = 400'000,
                                                 .scl = {GpioPort::A, 8}, .sda = {GpioPort::C, 9}}>;
using Can = f4::BxCan<{.kernel_hz = clocks.pclk1_hz(), .cpu_hz = cpu_hz, .bitrate = 125'000}>;
static_assert(rtos::devices::CanController<Can>);
static_assert(Can::bit_timing.valid && Can::bit_timing.prescaler * Can::bit_timing.quanta() == 336);
using Tick = f4::Timer<f4::TimerId::Tim2, {.kernel_hz = clocks.timer1_hz(), .update_hz = 1'000}>;
using Watchdog = f4::Iwdg<{.pclk1_hz = clocks.pclk1_hz(), .timeout_ms = 2'000}>;
static_assert(Watchdog::registers.earliest_ms() >= 2'000 && Watchdog::registers.latest_ms() <= 5'600);

// 1-Wire on USART6: search, DS18B20s with a supply and parasite-powered
struct OneWireWait {
    static void reset() noexcept {}
    static bool wait(std::uint32_t) noexcept { return true; }
    static void signal() noexcept {}
};
f4::OneWireBuffer onewire_buffer;
using OneWireTxDma = f4::DmaChannel<{.controller = 2, .stream = 6, .request = f4::DmaRequest::Usart6Tx, .direction = f4::DmaDirection::MemoryToPeripheral}>;
using OneWireRxDma = f4::DmaChannel<{.controller = 2, .stream = 1, .request = f4::DmaRequest::Usart6Rx, .direction = f4::DmaDirection::PeripheralToMemory}>;
using OneWire = f4::OneWireUart<f4::UsartId::Usart6, {.kernel_hz = clocks.pclk2_hz(), .pin = {f4::gpio::GpioPort::C, 6}},
                                OneWireTxDma, OneWireRxDma, onewire_buffer, OneWireWait>;
static_assert(rtos::devices::onewire::OneWireMaster<OneWire>);
rtos::devices::Ds18b20Bus<OneWire, 4, {.parasite_power = true}> onewire_sensors;
}  // namespace

void drivers_check() noexcept {
    if (!f4::rcc::configure_clocks<clocks>()) {
        return;
    }
    f4::gpio::configure<pins>();
    f4::gpio::toggle({GpioPort::A, 6});
    Console::configure<{.kernel_hz = clocks.pclk2_hz()}>();
    Console::write("x\n");
    Console::flush();
    console.start();
    std::byte b{0x55};
    (void)console.write(std::span(&b, 1));
    console.on_irq();
    I2c1::init();
    std::array<std::byte, 3> rx{};
    (void)I2c1::read_register(0x40, 0x00, rx);
    (void)I2c1::read_register(0x40, 0x00, std::span(rx.data(), 1));
    (void)I2c1::read_register(0x40, 0x00, std::span(rx.data(), 2));
    (void)I2c1::write_register(0x40, 0x06, rx);
    (void)I2c1::probe(0x41);
    I2c1::recover();
    I2c3Fast::init();
    (void)Can::init();
    Can::enable_rx_irq();
    (void)Can::send({.id = 0x1234, .extended = true, .length = 2, .data = {1, 2}});
    f4::CanFrame frame;
    (void)Can::receive(frame);
    (void)Can::status();
    (void)Can::rx_overflowed();
    Tick::init();
    Tick::start();
    Watchdog::start();
    Watchdog::kick();
    OneWire::init();
    (void)onewire_sensors.discover();
    (void)onewire_sensors.poll(0);
    OneWire::on_usart_irq();
    OneWire::on_dma_irq();
}
