// SPDX-License-Identifier: EUPL-1.2
//
// Board support: Factory Control Unit revision 3 (factory_in_a_box/pcb_factory_control_unit,
// MCU U17), the same interface as the revision 1/2 package (boards/fcu, STM32H563).
//
//   MCU      STM32H743VIT6 (LQFP100, 2 MB flash, 1 MB RAM), HSE crystal Y3 25 MHz
//   Clock    HSE 25 MHz -> PLL1 -> CPU 400 MHz (VOS1), HCLK 200 MHz, PCLK1-4 100 MHz,
//            timers 200 MHz, PLL1 Q 100 MHz (SPI1-3, SDMMC, FDCAN); HSI48 for USB and RNG
//   Console  USART3, PD8 = TX, PD9 = RX -> STDC14 connector J2, ST-LINK VCP
//   LED      LED_INFO (D1), active low (cathode on the pin): PE1
//   USB-PD   a CH224Q (U1) negotiates; the H743 has no UCPD
//   Ethernet LAN8742A (U3), RMII, PHY address 0, REFCLKO mode (50 MHz on PA1):
//              PA1 REF_CLK  PA2 MDIO  PC1 MDC  PA7 CRS_DV  PC4 RXD0  PC5 RXD1
//              PB11 TX_EN   PB12 TXD0 PB13 TXD1           PA0 ETH_RST (GPIO, low active)
//   SD card  SDMMC1 1-bit: D0 PC8, CK PC12, CMD PD2 (10 k pull-ups on the board), DET PC15
//   EtherCAT LAN9253 (U13) on the QUADSPI lines, driven as plain SPI by GPIO (EthercatBus):
//              PC11 SCS#  PB2 SCK  PE7 SI (SIO0)  PE8 SO (SIO1)  PE9/PE10 SIO2/SIO3 (held high)
//              PC14 IRQ (open drain, active low)  PB0/PB1 SYNC0/SYNC1 (unused)  PA6 RST#
// Pins from the revision 3 netlist (kicad-cli, 2026-11-08), functions checked against ST's pin
// database (stm32h7/pin_functions.hpp).
#pragma once

#include <array>
#include <cstdint>
#include <string_view>

#include "rtos/net/address.hpp"
#include "rtos/port/stm32h7/clocks.hpp"
#include "rtos/port/stm32h7/gpio.hpp"
#include "rtos/port/stm32h7/usart.hpp"

namespace board {

/// HSE 25 MHz / 5 = 5 MHz reference, x 160 = 800 MHz VCO; P / 2 = 400 MHz CPU, Q / 8 = 100 MHz;
/// HCLK = CPU / 2, every APB / 2 (the clocks.hpp defaults). Checked at compile time.
/// RTOS_FCU_REV3_ON_NUCLEO (CMake option): the same clocks from HSI 64 MHz / 4 x 50 on a
/// NUCLEO-H743ZI(2), whose HSE is the ST-LINK's MCO. Its console (USART3 PD8/PD9 on the ST-LINK
/// VCP), LED PE1 (LD2), the other RMII pins and the PHY (LAN8742A, address 0, REFCLKO) are the
/// revision 3 ones; Ethernet TX_EN/TXD0 are PG11/PG13 (needs RTOS_STM32H743_PACKAGE=LQFP144).
/// For measurements on that board only.
#if RTOS_FCU_REV3_ON_NUCLEO
inline constexpr rtos::port::stm32h7::rcc::ClockTree clocks{
    .pll1 = {.source = rtos::port::stm32h7::rcc::PllSource::Hsi, .input_hz = 64'000'000, .m = 4, .n = 50, .p = 2,
             .q = 8},
    .hsi48 = true};
#else
inline constexpr rtos::port::stm32h7::rcc::ClockTree clocks{
    .pll1 = {.source = rtos::port::stm32h7::rcc::PllSource::Hse, .input_hz = 25'000'000, .m = 5, .n = 160, .p = 2,
             .q = 8},
    .hsi48 = true};
#endif
inline constexpr std::uint32_t sysclk_hz = clocks.cpu_hz();  ///< the core clock (SysTick, DWT)
inline constexpr std::uint32_t pll1_q_hz = clocks.pll1_q_hz();
static_assert(sysclk_hz == 400'000'000 && pll1_q_hz == 100'000'000 && clocks.hclk_hz() == 200'000'000);
inline constexpr std::uint32_t console_baud = 115'200;

/// Hardware revision: this package is revision 3 only (RTOS_FCU_REVISION).
inline constexpr unsigned revision = RTOS_FCU_REVISION;
static_assert(revision == 3, "boards/fcu_rev3 is the revision 3 board (STM32H743); revisions 1/2: boards/fcu");
/// The MCU's own USB-PD sink: none on the H743.
inline constexpr bool has_ucpd = false;

namespace gpio = rtos::port::stm32h7::gpio;
inline constexpr gpio::Pin led_info_pin{gpio::GpioPort::E, 1};
inline constexpr gpio::Pin console_tx_pin{gpio::GpioPort::D, 8};
inline constexpr gpio::Pin console_rx_pin{gpio::GpioPort::D, 9};
/// SD card detect switch (J3 DET, no external pull-up); init_sdcard() pulls it up.
inline constexpr gpio::Pin sdcard_detect_pin{gpio::GpioPort::C, 15};
/// The operating button: an external push button on the ToF jack IJ1 between pin 3 (TOF2_IRQ, PE15,
/// free since the ToF sensors no longer use it) and pin 4 (GND). PE15 has no external pull: the
/// input's pull-up holds it high, pressed = low. (BOOT0/SW2 cannot serve: the H743 samples BOOT0 only
/// at reset, no register shows the pin later.)
inline constexpr gpio::Pin ui_button_pin{gpio::GpioPort::E, 15};
inline constexpr bool ui_button_active_high = false;
inline constexpr gpio::Pull ui_button_pull = gpio::Pull::Up;

/// The board package's pins, public for the product's compile-time resource checks
/// (gpio::pins_distinct, rtos/distinct.hpp): every pin it configures, by function.
namespace pins {
/// LED off (active low), USART3 console: init()
inline constexpr std::array base{
    gpio::output(led_info_pin, /*initial_high*/ true),
    gpio::alternate(console_tx_pin, gpio::Signal::USART3_TX),
    gpio::alternate(console_rx_pin, gpio::Signal::USART3_RX, gpio::Speed::Low, gpio::Pull::Up),
};
/// RMII and the PHY reset, held low: init_ethernet()
inline constexpr gpio::Pin phy_reset{gpio::GpioPort::A, 0};
inline constexpr std::array ethernet{
    gpio::alternate({gpio::GpioPort::A, 1}, gpio::Signal::ETH_REF_CLK, gpio::Speed::VeryHigh),
    gpio::alternate({gpio::GpioPort::A, 2}, gpio::Signal::ETH_MDIO, gpio::Speed::VeryHigh),
    gpio::alternate({gpio::GpioPort::C, 1}, gpio::Signal::ETH_MDC, gpio::Speed::VeryHigh),
    gpio::alternate({gpio::GpioPort::A, 7}, gpio::Signal::ETH_CRS_DV, gpio::Speed::VeryHigh),
    gpio::alternate({gpio::GpioPort::C, 4}, gpio::Signal::ETH_RXD0, gpio::Speed::VeryHigh),
    gpio::alternate({gpio::GpioPort::C, 5}, gpio::Signal::ETH_RXD1, gpio::Speed::VeryHigh),
#if RTOS_FCU_REV3_ON_NUCLEO  // NUCLEO-H743ZI(2), UM2407: TX_EN PG11, TXD0 PG13 (LQFP144)
    gpio::alternate({gpio::GpioPort::G, 11}, gpio::Signal::ETH_TX_EN, gpio::Speed::VeryHigh),
    gpio::alternate({gpio::GpioPort::G, 13}, gpio::Signal::ETH_TXD0, gpio::Speed::VeryHigh),
#else
    gpio::alternate({gpio::GpioPort::B, 11}, gpio::Signal::ETH_TX_EN, gpio::Speed::VeryHigh),
    gpio::alternate({gpio::GpioPort::B, 12}, gpio::Signal::ETH_TXD0, gpio::Speed::VeryHigh),
#endif
    gpio::alternate({gpio::GpioPort::B, 13}, gpio::Signal::ETH_TXD1, gpio::Speed::VeryHigh),
    gpio::output(phy_reset, /*initial_high*/ false),
};
/// SD card: SDMMC1, 1-bit bus (the board pulls D0, CK, CMD up); the card detect switch has no
/// external pull-up. init_sdcard()
inline constexpr std::array sdcard{
    gpio::alternate({gpio::GpioPort::C, 8}, gpio::Signal::SDMMC1_D0, gpio::Speed::High),
    gpio::alternate({gpio::GpioPort::C, 12}, gpio::Signal::SDMMC1_CK, gpio::Speed::High),
    gpio::alternate({gpio::GpioPort::D, 2}, gpio::Signal::SDMMC1_CMD, gpio::Speed::High),
    gpio::input(sdcard_detect_pin, gpio::Pull::Up),
};
/// EtherCAT: the LAN9253's QUADSPI lines as plain SPI mode 0 by GPIO, as the FCU firmware drives them;
/// RST# held low until init_ethercat(). init_ethercat()
inline constexpr gpio::Pin ethercat_cs{gpio::GpioPort::C, 11}, ethercat_sck{gpio::GpioPort::B, 2},
    ethercat_si{gpio::GpioPort::E, 7}, ethercat_so{gpio::GpioPort::E, 8}, ethercat_irq{gpio::GpioPort::C, 14},
    ethercat_reset{gpio::GpioPort::A, 6};
inline constexpr std::array ethercat{
    gpio::output(ethercat_cs, /*high = deselected*/ true, gpio::Speed::High),
    gpio::output(ethercat_sck, false, gpio::Speed::High),
    gpio::output(ethercat_si, false, gpio::Speed::High),
    gpio::input(ethercat_so, gpio::Pull::Up),
    gpio::output({gpio::GpioPort::E, 9}, true),   // SIO2: not used in single SPI
    gpio::output({gpio::GpioPort::E, 10}, true),  // SIO3
    gpio::input(ethercat_irq, gpio::Pull::Up),
    gpio::input({gpio::GpioPort::B, 0}, gpio::Pull::Down),  // SYNC0
    gpio::input({gpio::GpioPort::B, 1}, gpio::Pull::Down),  // SYNC1
    gpio::output(ethercat_reset, /*high = out of reset*/ false),
};
/// USB: USB2_OTG_FS with its embedded full-speed PHY (ST pin data: PA11 OTG_FS_DM, PA12 OTG_FS_DP,
/// AF10). init_usb()
inline constexpr std::array usb{
    gpio::alternate({gpio::GpioPort::A, 11}, gpio::Signal::USB_OTG_FS_DM, gpio::Speed::VeryHigh),
    gpio::alternate({gpio::GpioPort::A, 12}, gpio::Signal::USB_OTG_FS_DP, gpio::Speed::VeryHigh),
};
static_assert(gpio::pins_distinct(base, ethernet, sdcard, ethercat, usb));
}  // namespace pins

/// The console UART (USART3): a product that lists its U(S)ARTs includes it.
using Console = rtos::port::stm32h7::Usart<rtos::port::stm32h7::UsartId::Usart3>;

/// MPU (DMA region non-cacheable), caches, clock tree, LED and console. Call first in main().
void init() noexcept;

/// RMII pins and a PHY reset pulse. Call before Ethernet::init().
void init_ethernet() noexcept;

/// SD card slot: SDMMC1 1-bit bus and the card detect input (pulled up).
void init_sdcard() noexcept;

/// EtherCAT: the LAN9253's pins and a reset pulse (RST# low >= 1 ms); the ESC answers on SPI some
/// milliseconds later (Lan9253::probe() repeated).
void init_ethercat() noexcept;

/// The LAN9253's SPI by GPIO (rtos::devices::Lan9253Bus): mode 0, MSB first.
struct EthercatBus {
    static void select(bool on) noexcept {
        gpio::write(pins::ethercat_cs, !on);
        pause();
    }
    static std::uint8_t transfer(std::uint8_t out) noexcept {
        std::uint8_t in = 0;
        for (int bit = 7; bit >= 0; --bit) {
            gpio::write(pins::ethercat_si, ((out >> bit) & 1u) != 0);
            pause();
            gpio::write(pins::ethercat_sck, true);
            in = static_cast<std::uint8_t>((in << 1) | (gpio::read(pins::ethercat_so) ? 1u : 0u));
            pause();
            gpio::write(pins::ethercat_sck, false);
        }
        return in;
    }
    /// At least `ns` nanoseconds (the DWT cycle counter: CycleCounter::enable() first).
    static void wait_ns(std::uint32_t ns) noexcept;

private:
    static void pause() noexcept {
        for (int i = 0; i < 6; ++i) __asm volatile("nop");
    }
};

/// USB device (USB-C): USB2_OTG_FS on PA11 (DM) / PA12 (DP), AF10; its supply detector,
/// HSI48 + CRS and clock (board::UsbDevice). Call before UsbDevice::start().
void init_usb() noexcept;

/// Unique, locally administered MAC address derived from the 96-bit device UID.
[[nodiscard]] rtos::net::MacAddress mac_address() noexcept;

inline constexpr unsigned phy_address = 0;

void led_info(bool on) noexcept;
void led_info_toggle() noexcept;

/// Polled console output (safe from any context, including fault handlers).
void print(std::string_view text) noexcept;
void print_dec(std::uint32_t value) noexcept;
void print_hex(std::uint32_t value) noexcept;
void flush() noexcept;

}  // namespace board
