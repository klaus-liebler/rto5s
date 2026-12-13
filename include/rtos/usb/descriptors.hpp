// SPDX-License-Identifier: EUPL-1.2
//
// Descriptors built at compile time (constexpr std::array<std::uint8_t, N>):
//
//   constexpr auto device = usb::device_descriptor({.vendor = 0x1209, .product = 0x0001, ...});
//   constexpr auto config = usb::configuration_descriptor(
//       {.max_power_ma = 100},
//       usb::cdc_ncm_function({.interface = 0, .notify_ep = 0x81, ...}),
//       usb::cdc_acm_function({.interface = 2, ...}));
//
// configuration_descriptor() fills in wTotalLength and bNumInterfaces. Composite
// devices use IADs (bDeviceClass 0xEF/2/1).
//
// A WebUSB device adds a BOS and a Microsoft OS 2.0 descriptor set (DeviceDescriptors):
//
//   constexpr auto device = usb::device_descriptor({.usb_version = 0x0210, ...});
//   constexpr auto config = usb::configuration_descriptor({}, usb::webusb_function({.interface = 0}));
//   constexpr auto winusb = usb::ms_os_20_winusb("{6B1E0561-3C7A-4E2B-9B31-5A7C02DE4F1A}");
//   constexpr auto bos = usb::webusb_bos(winusb);
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

#include "rtos/usb/usb.hpp"

namespace rtos::usb {

template <std::size_t N>
using Descriptor = std::array<std::uint8_t, N>;

namespace detail {
template <std::size_t... Ns>
constexpr auto join(const Descriptor<Ns>&... parts) noexcept {
    Descriptor<(Ns + ... + 0)> out{};
    std::size_t at = 0;
    ((std::copy(parts.begin(), parts.end(), out.begin() + static_cast<std::ptrdiff_t>(at)), at += Ns), ...);
    return out;
}
constexpr std::uint8_t lo(std::uint16_t v) noexcept { return static_cast<std::uint8_t>(v & 0xFF); }
constexpr std::uint8_t hi(std::uint16_t v) noexcept { return static_cast<std::uint8_t>(v >> 8); }

constexpr Descriptor<7> endpoint(std::uint8_t address, TransferType type, std::uint16_t max_packet,
                                 std::uint8_t interval) noexcept {
    return {7, descriptor::endpoint, address, static_cast<std::uint8_t>(type), lo(max_packet), hi(max_packet), interval};
}
constexpr Descriptor<9> interface(std::uint8_t number, std::uint8_t alternate, std::uint8_t endpoints, std::uint8_t cls,
                                  std::uint8_t subclass, std::uint8_t protocol, std::uint8_t string) noexcept {
    return {9, descriptor::interface, number, alternate, endpoints, cls, subclass, protocol, string};
}
constexpr Descriptor<8> iad(std::uint8_t first, std::uint8_t count, std::uint8_t cls, std::uint8_t subclass,
                            std::uint8_t protocol, std::uint8_t string) noexcept {
    return {8, descriptor::iad, first, count, cls, subclass, protocol, string};
}
}  // namespace detail

struct DeviceInfo {
    std::uint16_t vendor = 0x1209;   ///< pid.codes
    std::uint16_t product = 0x0001;  ///< pid.codes test PID: replace for a product
    std::uint16_t release = 0x0100;  ///< bcdDevice
    std::uint8_t manufacturer = 1;   ///< string indices (0: none)
    std::uint8_t product_name = 2;
    std::uint8_t serial = 3;
    std::uint8_t ep0_size = 64;
    std::uint16_t usb_version = 0x0200;  ///< bcdUSB: 0x0210 for a device with a BOS (webusb_bos())
};

/// Device descriptor of a composite device with IADs (USB 2.0, full speed).
constexpr Descriptor<18> device_descriptor(const DeviceInfo& d) noexcept {
    using detail::hi, detail::lo;
    return {18,
            descriptor::device,
            lo(d.usb_version), hi(d.usb_version),
            0xEF, 0x02, 0x01,        // miscellaneous / common class / IAD
            d.ep0_size,
            lo(d.vendor), hi(d.vendor),
            lo(d.product), hi(d.product),
            lo(d.release), hi(d.release),
            d.manufacturer, d.product_name, d.serial,
            1};  // one configuration
}

struct ConfigurationInfo {
    std::uint16_t max_power_ma = 100;
    bool self_powered = false;
};

/// Configuration 1: header + the functions' descriptors.
template <std::size_t... Ns>
constexpr auto configuration_descriptor(const ConfigurationInfo& c, const Descriptor<Ns>&... functions) noexcept {
    auto all = detail::join(Descriptor<9>{}, functions...);
    std::uint8_t interfaces = 0;
    for (std::size_t i = 9; i < all.size(); i += all[i]) {
        if (all[i + 1] == descriptor::interface && all[i + 3] == 0) {  // alternate 0 counts once
            ++interfaces;
        }
    }
    const auto total = static_cast<std::uint16_t>(all.size());
    const Descriptor<9> header{9,
                               descriptor::configuration,
                               detail::lo(total), detail::hi(total),
                               interfaces,
                               1,  // bConfigurationValue
                               0,
                               static_cast<std::uint8_t>(0x80 | (c.self_powered ? 0x40 : 0)),
                               static_cast<std::uint8_t>(c.max_power_ma / 2)};
    std::copy(header.begin(), header.end(), all.begin());
    return all;
}

// ---- CDC (CDC 1.2, PSTN 1.2, NCM 1.0) ----------------------------------------------------

namespace cdc {
inline constexpr std::uint8_t communication = 0x02, data = 0x0A;
inline constexpr std::uint8_t subclass_acm = 0x02, subclass_ncm = 0x0D;
inline constexpr std::uint8_t protocol_ntb = 0x01;  ///< data interface of NCM
inline constexpr std::uint8_t header = 0x00, call_management = 0x01, acm = 0x02, union_ = 0x06,
                              ethernet_networking = 0x0F, ncm = 0x1A;  ///< functional descriptor subtypes
}  // namespace cdc

struct CdcAcmInfo {
    std::uint8_t interface = 0;      ///< communication interface; data = interface + 1
    std::uint8_t notify_ep = 0x81;   ///< interrupt IN
    std::uint8_t out_ep = 0x02;      ///< bulk OUT
    std::uint8_t in_ep = 0x82;       ///< bulk IN
    std::uint8_t string = 0;         ///< function name
    std::uint16_t packet = 64;
};

/// CDC-ACM function (IAD + 2 interfaces, 3 endpoints): 66 bytes.
constexpr Descriptor<66> cdc_acm_function(const CdcAcmInfo& a) noexcept {
    using namespace detail;
    const std::uint8_t c = a.interface, d = static_cast<std::uint8_t>(a.interface + 1);
    return join(iad(c, 2, cdc::communication, cdc::subclass_acm, 0, a.string),
                interface(c, 0, 1, cdc::communication, cdc::subclass_acm, 0, a.string),
                Descriptor<5>{5, descriptor::cs_interface, cdc::header, lo(0x0120), hi(0x0120)},
                Descriptor<5>{5, descriptor::cs_interface, cdc::call_management, 0x00, d},
                Descriptor<4>{4, descriptor::cs_interface, cdc::acm, 0x02},  // SET/GET_LINE_CODING, SET_CONTROL_LINE_STATE
                Descriptor<5>{5, descriptor::cs_interface, cdc::union_, c, d},
                endpoint(a.notify_ep, TransferType::Interrupt, 8, 16),
                interface(d, 0, 2, cdc::data, 0, 0, 0),
                endpoint(a.out_ep, TransferType::Bulk, a.packet, 0),
                endpoint(a.in_ep, TransferType::Bulk, a.packet, 0));
}

struct CdcNcmInfo {
    std::uint8_t interface = 0;     ///< communication interface; data = interface + 1
    std::uint8_t notify_ep = 0x81;  ///< interrupt IN (16 bytes: speed change notification)
    std::uint8_t out_ep = 0x02;
    std::uint8_t in_ep = 0x82;
    std::uint8_t string = 0;
    std::uint8_t mac_string = 0;    ///< iMACAddress: the HOST's MAC, 12 hex digits
    std::uint16_t packet = 64;
    std::uint16_t max_segment = 1514;
};

/// CDC-NCM function (IAD, communication interface, data interface with alternates
/// 0 (no endpoints) and 1 (bulk IN/OUT)): 85 bytes.
constexpr Descriptor<85> cdc_ncm_function(const CdcNcmInfo& n) noexcept {
    using namespace detail;
    const std::uint8_t c = n.interface, d = static_cast<std::uint8_t>(n.interface + 1);
    return join(iad(c, 2, cdc::communication, cdc::subclass_ncm, 0, n.string),
                interface(c, 0, 1, cdc::communication, cdc::subclass_ncm, 0, n.string),
                Descriptor<5>{5, descriptor::cs_interface, cdc::header, lo(0x0120), hi(0x0120)},
                Descriptor<5>{5, descriptor::cs_interface, cdc::union_, c, d},
                Descriptor<13>{13, descriptor::cs_interface, cdc::ethernet_networking, n.mac_string, 0, 0, 0, 0,
                               lo(n.max_segment), hi(n.max_segment), 0, 0, 0},
                Descriptor<6>{6, descriptor::cs_interface, cdc::ncm, lo(0x0100), hi(0x0100), 0x00},
                endpoint(n.notify_ep, TransferType::Interrupt, 16, 16),
                interface(d, 0, 0, cdc::data, 0, cdc::protocol_ntb, 0),
                interface(d, 1, 2, cdc::data, 0, cdc::protocol_ntb, 0),
                endpoint(n.in_ep, TransferType::Bulk, n.packet, 0),
                endpoint(n.out_ep, TransferType::Bulk, n.packet, 0));
}

// ---- WebUSB (WebUSB 1.0, Microsoft OS 2.0) ------------------------------------------------

struct WebUsbInfo {
    std::uint8_t interface = 0;
    std::uint8_t out_ep = 0x01;  ///< bulk OUT
    std::uint8_t in_ep = 0x81;   ///< bulk IN
    std::uint8_t string = 0;     ///< interface name
    /// Optional second bulk pair for a data stream (webusb_stream_function): blocks of several
    /// packets, apart from the packet-per-message endpoints above. 0: none.
    std::uint8_t stream_out_ep = 0;
    std::uint8_t stream_in_ep = 0;
};

/// Vendor interface (class 0xFF) with a bulk OUT and a bulk IN endpoint of 64 bytes: 23 bytes.
/// No IAD: a single interface needs none, also in a composite device.
constexpr Descriptor<23> webusb_function(const WebUsbInfo& w) noexcept {
    using namespace detail;
    return join(interface(w.interface, 0, 2, 0xFF, 0, 0, w.string), endpoint(w.out_ep, TransferType::Bulk, 64, 0),
                endpoint(w.in_ep, TransferType::Bulk, 64, 0));
}

/// The same vendor interface with a second bulk pair for a data stream (WebUsbInfo::stream_out_ep,
/// stream_in_ep): 37 bytes. One interface, so WinUSB and the browser's claimInterface cover all four.
constexpr Descriptor<37> webusb_stream_function(const WebUsbInfo& w) noexcept {
    contract_assert(w.stream_out_ep != 0 && w.stream_in_ep != 0);
    using namespace detail;
    return join(interface(w.interface, 0, 4, 0xFF, 0, 0, w.string), endpoint(w.out_ep, TransferType::Bulk, 64, 0),
                endpoint(w.in_ep, TransferType::Bulk, 64, 0), endpoint(w.stream_out_ep, TransferType::Bulk, 64, 0),
                endpoint(w.stream_in_ep, TransferType::Bulk, 64, 0));
}

namespace ms_os_20 {
inline constexpr std::uint8_t set_header = 0, subset_configuration = 1, subset_function = 2, compatible_id = 3,
                              registry_property = 4;  ///< wDescriptorType
}

namespace detail {
/// Compatible ID "WINUSB" and the registry property DeviceInterfaceGUIDs (REG_MULTI_SZ) = `guid`: 152 bytes.
constexpr Descriptor<152> winusb_features(const char (&guid)[39]) noexcept {
    contract_assert(guid[0] == '{' && guid[37] == '}');
    Descriptor<152> d{};
    std::size_t at = 0;
    const auto u16 = [&](std::uint16_t v) {
        d[at++] = lo(v);
        d[at++] = hi(v);
    };
    const auto utf16z = [&](const char* s, std::size_t n) {  // n characters and a NUL, UTF-16LE
        for (std::size_t i = 0; i < n; ++i) {
            u16(static_cast<std::uint8_t>(s[i]));
        }
        u16(0);
    };
    u16(20);
    u16(ms_os_20::compatible_id);
    for (const char c : "WINUSB\0") {  // CompatibleID: 8 bytes
        d[at++] = static_cast<std::uint8_t>(c);
    }
    at += 8;  // SubCompatibleID: zero
    u16(132);
    u16(ms_os_20::registry_property);
    u16(7);  // REG_MULTI_SZ
    u16(42);
    utf16z("DeviceInterfaceGUIDs", 20);
    u16(80);
    utf16z(guid, 38);
    u16(0);  // the list ends with a second NUL
    return d;
}
constexpr Descriptor<10> ms_os_20_set_header(std::uint16_t total) noexcept {
    return {10, 0, ms_os_20::set_header, 0, 0x00, 0x00, 0x03, 0x06, lo(total), hi(total)};  // Windows 8.1 and later
}
}  // namespace detail

/// Microsoft OS 2.0 descriptor set that binds WinUSB to a device with one interface: Windows
/// needs no driver or INF, and browsers can claim the interface. `guid` ("{xxxxxxxx-xxxx-xxxx-
/// xxxx-xxxxxxxxxxxx}") is the DeviceInterfaceGUID by which WinUSB and libusb applications
/// find the device: 162 bytes.
constexpr Descriptor<162> ms_os_20_winusb(const char (&guid)[39]) noexcept {
    return detail::join(detail::ms_os_20_set_header(162), detail::winusb_features(guid));
}

/// The same for the WebUSB interface `interface` of a composite device (more than one
/// interface: Windows loads usbccgp and binds WinUSB to that function only): 178 bytes.
constexpr Descriptor<178> ms_os_20_winusb(const char (&guid)[39], std::uint8_t interface) noexcept {
    using detail::hi, detail::lo;
    return detail::join(detail::ms_os_20_set_header(178),
                        Descriptor<8>{8, 0, ms_os_20::subset_configuration, 0, 0, 0, lo(168), hi(168)},  // configuration index 0
                        Descriptor<8>{8, 0, ms_os_20::subset_function, 0, interface, 0, lo(160), hi(160)},
                        detail::winusb_features(guid));
}

/// BOS with the WebUSB and the Microsoft OS 2.0 platform capabilities (the device descriptor
/// needs usb_version 0x0210): browsers list the device for navigator.usb, and Windows fetches
/// `ms_os_20` with vendor_request::ms_os_20 (wIndex 7), which usb::Device answers. No landing
/// page (iLandingPage 0). 57 bytes.
template <std::size_t M>
constexpr Descriptor<57> webusb_bos(const Descriptor<M>& ms_os_20) noexcept {
    using detail::hi, detail::lo;
    const auto set = static_cast<std::uint16_t>(ms_os_20.size());
    return detail::join(
        Descriptor<5>{5, descriptor::bos, 57, 0, 2},
        Descriptor<24>{24, descriptor::device_capability, 5, 0,  // platform: {3408B638-09A9-47A0-8BFD-A0768815B665}
                       0x38, 0xB6, 0x08, 0x34, 0xA9, 0x09, 0xA0, 0x47, 0x8B, 0xFD, 0xA0, 0x76, 0x88, 0x15, 0xB6, 0x65,
                       lo(0x0100), hi(0x0100), vendor_request::webusb, 0},
        Descriptor<28>{28, descriptor::device_capability, 5, 0,  // platform: {D8DD60DF-4589-4CC7-9CD2-659D9E648A9F}
                       0xDF, 0x60, 0xDD, 0xD8, 0x89, 0x45, 0xC7, 0x4C, 0x9C, 0xD2, 0x65, 0x9D, 0x9E, 0x64, 0x8A, 0x9F,
                       0x00, 0x00, 0x03, 0x06, lo(set), hi(set), vendor_request::ms_os_20, 0});
}

}  // namespace rtos::usb
