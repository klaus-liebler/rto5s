// SPDX-License-Identifier: MIT
//
// ESP32-S3 USB-Serial-JTAG check: echoes every byte the host sends to the chip's fixed USB serial
// port (native USB, VID:PID 303A:1001), polled, no USB stack.
// On the board (RAM-only image): tools/esp32s3_ramrun.py COM11 esp32s3_usj_echo.img, then on the PC
//   python tools/usb_echo_check.py 20 303a:1001
// In QEMU (esp32s3_usj_qemu): the model's serial port is a socket that emulation/run.py
// (--usj-echo) drives with the same steps. The console (UART0) reports the bytes echoed.
#include <array>
#include <cstddef>
#include <cstdint>
#include <span>

#include "rtos/port/esp32s3/chip.hpp"
#include "rtos/port/esp32s3/clock.hpp"
#include "rtos/port/esp32s3/clock_init.hpp"
#include "rtos/port/esp32s3/usb_serial_jtag.hpp"

namespace con = rtos::port::esp32s3::console;
namespace s3 = rtos::port::esp32s3;
namespace usj = rtos::port::esp32s3::usb_serial_jtag;

namespace {
constexpr s3::clock::ClockTree clocks{};
}  // namespace

int main() {
    s3::clock::configure<clocks>();
    s3::systimer::enable();
    usj::enable();
    con::write("\nrto5s USB-Serial-JTAG echo - ESP32-S3, version ");
    con::write_hex(usj::version());
    con::write("\n");
    // Echo in packets: read what the OUT FIFO has, write it back as the IN FIFO takes it, and end
    // the IN packet (WR_DONE) once all of it is in, as ESP-IDF's driver does after every write.
    std::array<std::byte, usj::packet_bytes> buffer{};
    std::size_t have = 0, sent = 0;
    std::uint32_t echoed = 0, reported = 0;
    bool pending = false;
    for (;;) {
        if (sent == have) {
            have = usj::read(buffer);
            sent = 0;
        }
        if (sent < have) {
            const std::size_t n = usj::write(std::span(buffer).subspan(sent, have - sent));
            sent += n;
            echoed += static_cast<std::uint32_t>(n);
            pending = pending || n > 0;
        }
        if (pending && sent == have) {
            usj::flush();
            pending = false;
        }
        if (echoed - reported >= 1024) {
            reported = echoed;
            con::write("usj: echoed ");
            con::write_dec(echoed);
            con::write(" bytes\n");
        }
    }
}
