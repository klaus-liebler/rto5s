// SPDX-License-Identifier: MIT
//
// ESP32-S3 USB OTG check on the board: a CDC-ACM device on the native USB port (GPIO19/20) that
// echoes every byte the host sends - the same device as the FCU's h743_usb (apps/stm32h743), on
// the shared DWC2 driver. The internal PHY moves from the USB-Serial-JTAG to the OTG core, so the
// JTAG/serial device leaves the bus until the next chip reset.
// RAM-only image: tools/esp32s3_ramrun.py COM11 esp32s3_usb_echo.img, then on the PC
//   python tools/usb_echo_check.py          (finds the device by VID:PID 1209:0001, echo test)
// The console (UART0) reports "usb: configured" and the bytes echoed.
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "rtos/port/esp32s3/chip.hpp"
#include "rtos/port/esp32s3/clock.hpp"
#include "rtos/port/esp32s3/clock_init.hpp"
#include "rtos/port/esp32s3/registers.hpp"
#include "rtos/port/esp32s3/usb_otg.hpp"
#include "rtos/port/xtensa/port.hpp"
#include "rtos/rtos.hpp"
#include "rtos/usb/cdc_acm.hpp"
#include "rtos/usb/descriptors.hpp"
#include "rtos/usb/device.hpp"

namespace con = rtos::port::esp32s3::console;
namespace s3 = rtos::port::esp32s3;
namespace xt = rtos::port::xtensa;
namespace usb = rtos::usb;

namespace {

struct Config : rtos::DefaultConfig {
    static constexpr std::size_t max_threads = 2;
    static constexpr std::size_t notify_slots = 1;
};
using Kernel = rtos::Kernel<xt::XtensaPort, Config>;

constexpr s3::clock::ClockTree clocks{};
constexpr unsigned usb_cpu_int = 3;
static_assert(xt::int_level[usb_cpu_int] == 1);

constexpr usb::CdcAcmInfo acm_info{.interface = 0, .notify_ep = 0x81, .out_ep = 0x02, .in_ep = 0x82, .string = 4};
constexpr auto device_descriptor = usb::device_descriptor({.vendor = 0x1209, .product = 0x0001});
constexpr auto configuration = usb::configuration_descriptor({.max_power_ma = 100}, usb::cdc_acm_function(acm_info));
constexpr std::array<std::string_view, 4> strings{"rto5s", "ESP32-S3 USB check", "0001", "rto5s echo"};

}  // namespace

Kernel kernel;
RTOS_XTENSA_BIND_KERNEL(kernel)

namespace {

s3::UsbOtg controller;
usb::CdcAcm<> acm{acm_info};
std::array<usb::Function*, 1> functions{&acm};
usb::Device<s3::UsbOtg> device{controller, {device_descriptor, configuration, strings}, functions};
static_assert(usb::DeviceController<s3::UsbOtg>);

Kernel::Thread usb_tcb;
alignas(16) std::array<std::byte, 4096> usb_stack;

void usb_main(void*) {
    s3::UsbOtgHardware::enable();
    controller.start();
    con::write("usb: started, GSNPSID ");
    con::write_hex(controller.registers().read(0x40));
    con::write("\n");
    con::flush();
    s3::intmatrix::map(s3::UsbOtg::irq) = usb_cpu_int;
    xt::enable_interrupt(usb_cpu_int);
    device.connect();
    con::write("usb: connected, CDC-ACM echo\n");
    bool configured = false;
    std::uint32_t echoed = 0, reported = 0;
    std::array<std::byte, 128> buffer{};
    for (;;) {
        (void)kernel.notify_wait(0, 10);
        device.service();
        if (device.configured() != configured) {
            configured = device.configured();
            con::write(configured ? "usb: configured\n" : "usb: not configured\n");
        }
        if (const std::size_t n = acm.read(buffer); n > 0) {
            (void)acm.write(std::span(buffer).first(n));
            device.service();  // start sending now
            echoed += static_cast<std::uint32_t>(n);
        }
        if (echoed - reported >= 1024) {
            reported = echoed;
            con::write("usb: echoed ");
            con::write_dec(echoed);
            con::write(" bytes\n");
        }
    }
}

}  // namespace

extern "C" void rtos_xtensa_irq_3() noexcept {
    controller.on_irq();
    kernel.notify_from_isr(usb_tcb, 0, 1, rtos::NotifyAction::SetBits);
}

int main() {
    s3::clock::configure<clocks>();
    s3::systimer::enable();
    con::write("\nrto5s USB OTG (CDC-ACM echo) - ESP32-S3\n");
    xt::XtensaPort::configure(clocks.cpu_hz(), 1000);
    kernel.create_thread(usb_tcb, {.name = "usb", .entry = &usb_main, .stack = usb_stack, .priority = 8});
    kernel.start();
}
