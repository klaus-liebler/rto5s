// SPDX-License-Identifier: MIT
//
// Display demo, STM32H563 part: NUCLEO-H563ZI (UM3115, FCU revision 0): I2C1 on PB8 (SCL, Arduino D15)
// and PB9 (SDA, D14), the user button B1 on PC13, as on the NUCLEO-H743ZI.
#pragma once

#include <array>

#include "board/fcu.hpp"
#include "rtos/port/stm32h5/gpio.hpp"
#include "rtos/port/stm32h5/i2c.hpp"

namespace target {

namespace gpio = rtos::port::stm32h5::gpio;

inline constexpr gpio::Pin button_pin{gpio::GpioPort::C, 13};
inline constexpr std::array pins{
    gpio::alternate({gpio::GpioPort::B, 8}, gpio::Signal::I2C1_SCL, gpio::Speed::Low, gpio::Pull::Up, true),
    gpio::alternate({gpio::GpioPort::B, 9}, gpio::Signal::I2C1_SDA, gpio::Speed::Low, gpio::Pull::Up, true),
    gpio::input(button_pin, gpio::Pull::None),
};

using Bus = rtos::port::stm32h5::I2cMaster<rtos::port::stm32h5::I2cId::I2c1, {.kernel_hz = board::clocks.pclk1_hz(),
                                                                              .cpu_hz = board::sysclk_hz,
                                                                              .bus_hz = 400'000}>;

inline void configure_pins() noexcept { gpio::configure<pins>(); }
[[nodiscard]] inline bool button_level() noexcept { return gpio::read(button_pin); }

}  // namespace target
