// SPDX-License-Identifier: MIT
//
// ESP32-S3 USB OTG (Synopsys DWC2, full speed, internal PHY on GPIO19 D- / GPIO20 D+) in device
// mode: the shared DWC2 driver (dwc2/usb_device.hpp) on the ESP32-S3's registers.
//
//   UsbOtgHardware::enable();          // clock, the internal PHY to the OTG core, device-mode lines
//   s3::UsbOtg usb;  usb.start();      // then rtos::usb::Device on it, connect()
//   intmatrix::map(UsbOtg::irq) = <a level-1 CPU interrupt>;  its handler calls usb.on_irq()
//
// The internal PHY serves either the USB-Serial-JTAG or the OTG core (RTC_CNTL_USB_CONF
// SW_HW_USB_PHY_SEL + SW_USB_PHY_SEL): enable() hands it to the OTG core, so the JTAG/serial
// device leaves the bus until the next chip reset. The OTG core's ID, A/B-valid and VBUS-valid
// inputs come through the GPIO matrix; for a device they are constants (ESP-IDF usb_phy.c
// usb_phy_otg_set_mode DEVICE: IDDIG 1, BVALID 1, VBUSVALID 1, AVALID 0) - the board does not
// sense VBUS. D-/D+ get drive strength 3 (usb_phy.c).
//
// Core facts (TinyUSB dwc2_esp32.h, ESP-IDF soc/esp32s3 usb_dwc_cfg.h): 7 endpoint numbers, 5 of
// them IN with a TX FIFO (endpoints 0..4 here), 256 words of FIFO RAM; GUSBCFG.TRDT 5 (TinyUSB
// phy_fs_init). Interrupt source ETS_USB_INTR_SOURCE (interrupt_core0_reg.h USB_INTR_MAP at 0x98:
// 38). Registers at 0x60080000 (esp32s3.peripherals.ld USB0), the FIFOs at +0x1000 (n + 1) as on
// every DWC2. USB_WRAP (usb_wrap_reg.h, DR_REG_USB_WRAP_BASE 0x60039000): OTG_CONF PHY_SEL 0
// (internal), USB_PAD_ENABLE; the clock gate SYSTEM_PERIP_CLK_EN0/RST_EN0 bit 23 (USB). Sequence:
// ESP-IDF usb_wrap_hal.c / usb_wrap_ll.h, usb_phy.c usb_new_phy.
#pragma once

#include <cstdint>

#include "rtos/port/dwc2/usb_device.hpp"
#include "rtos/port/esp32s3/gpio.hpp"
#include "rtos/port/esp32s3/registers.hpp"
#include "rtos/port/xtensa/port.hpp"

namespace rtos::port::esp32s3 {

struct UsbOtgHardware {
    static constexpr unsigned irq = 38;                 ///< interrupt matrix source (ETS_USB_INTR_SOURCE)
    static constexpr std::uint32_t trdt = 5;
    static constexpr unsigned endpoints = 5;            ///< IN endpoints with a TX FIFO: 0..4
    static constexpr std::uint32_t tx_fifo_words = 16;  ///< one 64-byte packet per IN endpoint
    static constexpr std::uint32_t fifo_words = 256;
    static constexpr bool st_gccfg = false;             ///< 0x38 is the core's GGPIO here, not ST's GCCFG
    static constexpr std::uintptr_t base = 0x6008'0000;

    static constexpr std::uintptr_t perip_clk_en0 = 0x600C'0018, perip_rst_en0 = 0x600C'0020;
    static constexpr std::uint32_t usb_gate = 1u << 23;
    static constexpr std::uintptr_t rtc_usb_conf = 0x6000'8000 + 0x120;
    static constexpr std::uint32_t sw_hw_usb_phy_sel = 1u << 20, sw_usb_phy_sel = 1u << 19;
    static constexpr std::uintptr_t wrap_otg_conf = 0x6003'9000;
    static constexpr std::uint32_t wrap_phy_sel = 1u << 2, wrap_pad_enable = 1u << 18;
    static constexpr gpio::Pin d_minus{19}, d_plus{20};

    static volatile std::uint32_t& at(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }

    /// The USB clock out of reset, the internal PHY to the OTG core, the device-mode lines.
    static void enable() noexcept {
        at(perip_clk_en0) = at(perip_clk_en0) | usb_gate;
        at(perip_rst_en0) = at(perip_rst_en0) | usb_gate;
        at(perip_rst_en0) = at(perip_rst_en0) & ~usb_gate;
        at(wrap_otg_conf) = (at(wrap_otg_conf) & ~wrap_phy_sel) | wrap_pad_enable;
        at(rtc_usb_conf) = at(rtc_usb_conf) | sw_hw_usb_phy_sel | sw_usb_phy_sel;
        gpio::set_drive(d_minus, gpio::Drive::mA40);
        gpio::set_drive(d_plus, gpio::Drive::mA40);
        gpio::constant_input(gpio::InSignal::USB_OTG_IDDIG, true);
        gpio::constant_input(gpio::InSignal::USB_SRP_BVALID, true);
        gpio::constant_input(gpio::InSignal::USB_OTG_VBUSVALID, true);
        gpio::constant_input(gpio::InSignal::USB_OTG_AVALID, false);
    }

    /// Interrupts up to the kernel's level off while the thread changes a register the ISR writes.
    struct Masked {
        xtensa::XtensaPort::LockState state;
        Masked() noexcept : state(xtensa::XtensaPort::lock()) {}
        ~Masked() { xtensa::XtensaPort::unlock(state); }
    };

    static volatile std::uint32_t& reg(std::uint32_t offset) noexcept { return at(base + offset); }
    std::uint32_t read(std::uint32_t offset) noexcept { return reg(offset); }
    void write(std::uint32_t offset, std::uint32_t v) noexcept { reg(offset) = v; }
    std::uint32_t rx_pop() noexcept { return reg(0x1000); }
    void tx_push(unsigned n, std::uint32_t w) noexcept { reg(0x1000 * (n + 1)) = w; }
    void delay_ms(std::uint32_t ms) noexcept {
        const std::uint32_t t0 = systimer::now32();
        while (systimer::now32() - t0 < ms * (systimer::hz / 1000)) {
        }
    }
};

using UsbOtg = dwc2::UsbDevice<UsbOtgHardware>;

}  // namespace rtos::port::esp32s3
