// SPDX-License-Identifier: MIT
//
// ESP32-S3 USB-Serial-JTAG: the chip's fixed USB device on the native USB port (GPIO19/20, VID:PID
// 303A:1001), a CDC-ACM serial port next to the JTAG interface, without any USB stack in the
// firmware. The serial side is two 64-byte FIFOs: IN (to the host) and OUT (from the host).
//
//   namespace usj = rtos::port::esp32s3::usb_serial_jtag;
//   usj::enable();
//   usj::write(bytes); usj::flush();       // a packet to the host
//   const auto n = usj::read(buffer);      // what the host sent (0 if nothing)
//
// write() and read() never wait: write() takes what fits into the IN FIFO (it holds one packet
// until the host fetched it; without a host reading, it stays full). flush() ends the packet
// (WR_DONE) so the host gets it before the FIFO is full. host_active(): the host sent a start of
// frame since the last call (it does every millisecond while the port is enumerated).
// After reset the internal PHY belongs to this device (unless the USB OTG driver took it: then
// it is gone from the bus until the next chip reset).
//
// Sources: ESP-IDF v6.0 components/soc/esp32s3/register/soc/usb_serial_jtag_reg.h (base
// 0x60038000: EP1 0x00 RDWR_BYTE, EP1_CONF 0x04 WR_DONE 0 / SERIAL_IN_EP_DATA_FREE 1 /
// SERIAL_OUT_EP_DATA_AVAIL 2, INT_RAW 0x08 / INT_ENA 0x10 / INT_CLR 0x14: SOF 1,
// SERIAL_OUT_RECV_PKT 2, SERIAL_IN_EMPTY 3; DATE 0x80 = 0x2101200), esp_hal_usb/esp32s3/include/
// hal/usb_serial_jtag_ll.h (the FIFO loops, bus clock SYSTEM_PERIP_CLK_EN1 USB_DEVICE bit 10, on
// after reset), interrupt_core0_reg.h (USB_DEVICE_INT_MAP 0x180: source 96).
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>

namespace rtos::port::esp32s3::usb_serial_jtag {

inline constexpr unsigned irq_source = 96;
inline constexpr std::uint32_t int_sof = 1u << 1, int_out_recv_pkt = 1u << 2, int_in_empty = 1u << 3;
inline constexpr std::size_t packet_bytes = 64;

namespace detail {
inline constexpr std::uintptr_t base = 0x6003'8000;
inline constexpr std::uintptr_t ep1 = base + 0x00, ep1_conf = base + 0x04, int_raw = base + 0x08,
                                int_ena = base + 0x10, int_clr = base + 0x14, date = base + 0x80;
inline constexpr std::uintptr_t perip_clk_en1 = 0x600C'001C, perip_rst_en1 = 0x600C'0024;
inline constexpr std::uint32_t gate = 1u << 10;
inline constexpr std::uint32_t wr_done = 1u << 0, in_free = 1u << 1, out_avail = 1u << 2;
inline volatile std::uint32_t& at(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }
}  // namespace detail

/// Bus clock on and out of reset (both are after a chip reset; a reset here would drop the host's
/// connection), no interrupts.
inline void enable() noexcept {
    using namespace detail;
    at(perip_clk_en1) = at(perip_clk_en1) | gate;
    at(perip_rst_en1) = at(perip_rst_en1) & ~gate;
    at(int_ena) = 0;
}

[[nodiscard]] inline std::uint32_t version() noexcept { return detail::at(detail::date); }

/// Bytes into the IN FIFO, as many as fit now; returns how many.
inline std::size_t write(std::span<const std::byte> data) noexcept {
    using namespace detail;
    std::size_t n = 0;
    while (n < data.size() && (at(ep1_conf) & in_free) != 0) {
        at(ep1) = static_cast<std::uint32_t>(data[n++]);
    }
    return n;
}

/// End the packet: the host fetches what the IN FIFO holds.
inline void flush() noexcept { detail::at(detail::ep1_conf) = detail::wr_done; }

/// True while the IN FIFO takes bytes (the host fetched the last packet).
[[nodiscard]] inline bool writable() noexcept { return (detail::at(detail::ep1_conf) & detail::in_free) != 0; }

/// Bytes the host sent, as many as `buffer` holds and the OUT FIFO has; returns how many.
inline std::size_t read(std::span<std::byte> buffer) noexcept {
    using namespace detail;
    std::size_t n = 0;
    while (n < buffer.size() && (at(ep1_conf) & out_avail) != 0) {
        buffer[n++] = static_cast<std::byte>(at(ep1) & 0xFF);
    }
    return n;
}

/// The host sent a start of frame since the last call (enumerated and not suspended).
[[nodiscard]] inline bool host_active() noexcept {
    using namespace detail;
    const bool sof = (at(int_raw) & int_sof) != 0;
    at(int_clr) = int_sof;
    return sof;
}

/// Interrupt events (int_out_recv_pkt, int_in_empty, ...) for source 96; the handler reads
/// raw() and clears with clear().
inline void enable_interrupts(std::uint32_t events) noexcept { detail::at(detail::int_ena) = events; }
[[nodiscard]] inline std::uint32_t raw() noexcept { return detail::at(detail::int_raw); }
inline void clear(std::uint32_t events) noexcept { detail::at(detail::int_clr) = events; }

}  // namespace rtos::port::esp32s3::usb_serial_jtag
