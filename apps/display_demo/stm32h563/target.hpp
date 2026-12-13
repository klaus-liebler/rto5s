// SPDX-License-Identifier: EUPL-1.2
//
// Display demo, STM32H563 part: NUCLEO-H563ZI (UM3115, FCU revision 0): I2C1 on PB8 (SCL, Arduino D15)
// and PB9 (SDA, D14), the user button B1 on PC13; an ST7789 TFT on SPI1: SCK PA5 (D13), MOSI PB5 (D11),
// D/CX PD15 (D9), RESX PD14 (D10) - the same pins as on the NUCLEO-H743ZI.
#pragma once

#include <array>

#include "board/fcu.hpp"
#include "rtos/port/stm32h5/gpdma.hpp"
#include "rtos/port/stm32h5/gpio.hpp"
#include "rtos/port/stm32h5/i2c.hpp"
#include "rtos/port/stm32h5/spi.hpp"

namespace target {

namespace gpio = rtos::port::stm32h5::gpio;

inline constexpr gpio::Pin button_pin{gpio::GpioPort::C, 13};
inline constexpr gpio::Pin lcd_dc_pin{gpio::GpioPort::D, 15};
inline constexpr gpio::Pin lcd_reset_pin{gpio::GpioPort::D, 14};
inline constexpr std::array pins{
    gpio::alternate({gpio::GpioPort::B, 8}, gpio::Signal::I2C1_SCL, gpio::Speed::Low, gpio::Pull::Up, true),
    gpio::alternate({gpio::GpioPort::B, 9}, gpio::Signal::I2C1_SDA, gpio::Speed::Low, gpio::Pull::Up, true),
    gpio::input(button_pin, gpio::Pull::None),
    gpio::alternate({gpio::GpioPort::A, 5}, gpio::Signal::SPI1_SCK, gpio::Speed::High),
    gpio::alternate({gpio::GpioPort::B, 5}, gpio::Signal::SPI1_MOSI, gpio::Speed::High),
    gpio::output(lcd_dc_pin, false, gpio::Speed::High),
    gpio::output(lcd_reset_pin, true),
};

using Bus = rtos::port::stm32h5::I2cMaster<rtos::port::stm32h5::I2cId::I2c1, {.kernel_hz = board::clocks.pclk1_hz(),
                                                                              .cpu_hz = board::sysclk_hz,
                                                                              .bus_hz = 400'000}>;

/// ST7789 without CSX: SPI mode 3 (st7789.hpp); SCL cycle >= 66 ns: 100 MHz / 8 = 12.5 MHz.
using LcdSpi = rtos::port::stm32h5::SpiMaster<rtos::port::stm32h5::SpiId::Spi1, {.kernel_hz = board::pll1_q_hz,
                                                                         .max_bus_hz = 15'000'000,
                                                                         .cpu_hz = board::sysclk_hz,
                                                                         .mode = 3}>;
/// Feeds LcdSpi's TX FIFO with the pixel rows (the SPI's EOT interrupt ends a transfer).
using LcdDma = rtos::port::stm32h5::DmaChannel<{.channel = 0, .request = rtos::port::stm32h5::DmaRequest::Spi1Tx,
                                                       .direction = rtos::port::stm32h5::DmaDirection::MemoryToPeripheral}>;

inline void configure_pins() noexcept { gpio::configure<pins>(); }
[[nodiscard]] inline bool button_level() noexcept { return gpio::read(button_pin); }

inline void lcd_dc(bool data) noexcept { gpio::write(lcd_dc_pin, data); }
inline void lcd_reset(bool active) noexcept { gpio::write(lcd_reset_pin, !active); }

}  // namespace target
