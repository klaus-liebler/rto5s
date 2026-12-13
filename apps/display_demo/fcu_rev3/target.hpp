// SPDX-License-Identifier: EUPL-1.2
//
// Display demo, Factory Control Unit revision 3 (STM32H743VI, boards/fcu_rev3): no SSD1306, I2C4 stays
// off. The ST7789 TFT (240 x 240, no CS pin) on the UEXT jack J15, SPI4:
//   J15 1 3V3 -> VCC, 2 GND -> GND, 9 PE12 SPI4_SCK -> SCL, 8 PE14 SPI4_MOSI -> SDA,
//   7 PE13 (UEXT_MISO) -> DC, 10 PE0 (UEXT_CS) -> RES, 6 PD13 (I2C4_SDA, 5k1 pull-up R4) -> BLK.
// The button: on the isolated input jack J31 ("Gpio2") between pin 2 (INA of the ISO6720BD U6) and pin 1
// (GND1), not debounced in hardware (rtos::ui::Button debounces). U6's side 1 needs power: JP1/JP2
// closed (VCC1 = 3V3, GND1 = GND) or VCC1/GND1 on J31 pins 3/1. The ISO6720B's open input reads high,
// pressed = low; its OUTA drives PE3 push-pull, so the MCU pin needs no pull.
// IJ1 pins 1/2 are J15 pins 5/6 (I2C4): no ToF sensor on IJ1 while the display is on J15.
#pragma once

#include <array>

#include "board/fcu.hpp"
#include "rtos/port/stm32h7/dma.hpp"
#include "rtos/port/stm32h7/gpio.hpp"
#include "rtos/port/stm32h7/spi.hpp"

#define DISPLAY_DEMO_OLED 0
#define DISPLAY_DEMO_LCD_SPI_IRQ_HANDLER SPI4_IRQHandler

namespace target {

namespace gpio = rtos::port::stm32h7::gpio;

inline constexpr gpio::Pin button_pin{gpio::GpioPort::E, 3};  ///< Gpio2 (U6 OUTA)
inline constexpr gpio::Pin lcd_dc_pin{gpio::GpioPort::E, 13};
inline constexpr gpio::Pin lcd_reset_pin{gpio::GpioPort::E, 0};
inline constexpr gpio::Pin lcd_backlight_pin{gpio::GpioPort::D, 13};
inline constexpr std::array pins{
    gpio::input(button_pin, gpio::Pull::None),
    gpio::alternate({gpio::GpioPort::E, 12}, gpio::Signal::SPI4_SCK, gpio::Speed::High),
    gpio::alternate({gpio::GpioPort::E, 14}, gpio::Signal::SPI4_MOSI, gpio::Speed::High),
    gpio::output(lcd_dc_pin, false, gpio::Speed::High),
    gpio::output(lcd_reset_pin, true),
    gpio::output(lcd_backlight_pin, true),  // backlight on (BLK high); TIM4_CH2 could dim it
};

/// ST7789 without CSX: SPI mode 3 (st7789.hpp); SCL cycle >= 66 ns: PCLK2 100 MHz / 8 = 12.5 MHz.
using LcdSpi = rtos::port::stm32h7::SpiMaster<rtos::port::stm32h7::SpiId::Spi4, {.kernel_hz = board::clocks.pclk2_hz(),
                                                                         .max_bus_hz = 15'000'000,
                                                                         .cpu_hz = board::sysclk_hz,
                                                                         .mode = 3}>;
/// Feeds LcdSpi's TX FIFO with the pixel rows (the SPI's EOT interrupt ends a transfer).
using LcdDma = rtos::port::stm32h7::DmaChannel<{.controller = 1, .stream = 0, .request = rtos::port::stm32h7::DmaRequest::Spi4Tx,
                                                       .direction = rtos::port::stm32h7::DmaDirection::MemoryToPeripheral}>;

inline void configure_pins() noexcept { gpio::configure<pins>(); }
[[nodiscard]] inline bool button_level() noexcept { return rtos::port::stm32::gpio::read<gpio::hw>(button_pin); }

inline void lcd_dc(bool data) noexcept { gpio::write(lcd_dc_pin, data); }
inline void lcd_reset(bool active) noexcept { gpio::write(lcd_reset_pin, !active); }

}  // namespace target
