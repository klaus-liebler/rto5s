// SPDX-License-Identifier: MIT
//
// ESP32-S3 USB device on the native USB port (GPIO19/20, the OTG core, port/dwc2): one composite
// device with two functions, both served by one network thread:
//
//   CDC-ACM  a serial console (COMx on Windows, /dev/ttyACMx on Linux): help, uptime, temp, exit
//   CDC-NCM  an Ethernet link to the PC (Windows 11, Linux, macOS drivers built in). The device is
//            192.168.7.1, its DHCP server gives the PC 192.168.7.2 (no router, no DNS: the link
//            never becomes the PC's default route), mDNS answers esp32s3.local. Over it:
//              HTTPS  https://192.168.7.1/ (or https://esp32s3.local/): a status page, /api/status
//                     (TLS 1.3, ECDSA P-256 certificate of the project CA, for 192.168.7.1 and
//                     esp32s3.local)
//              SSH    ssh -i <build>/certs-esp32s3-usb/ssh_client.key.pem shell@192.168.7.1 - the
//                     console's commands (rtos/net/ssh_shell.hpp)
//
// The internal PHY moves from the USB-Serial-JTAG to the OTG core, so the JTAG/serial device leaves
// the bus until the next chip reset; UART0 (GPIO43/44) keeps the boot log.
// Flash it like the self-test (esptool write-flash 0x0 esp32s3_usb_net.flash.bin). In QEMU the
// model's scripted USB host runs the console and an ARP exchange over NCM (esp32s3_usb_net_qemu).
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <string_view>

#include "rtos/net/dhcp_server.hpp"
#include "rtos/net/https_server.hpp"
#include "rtos/net/mdns.hpp"
#include "rtos/net/service.hpp"
#include "rtos/net/ssh.hpp"
#include "rtos/net/ssh_shell.hpp"
#include "rtos/net/stack.hpp"
#include "rtos/net/tls.hpp"
#include "rtos/net/tls_memory.hpp"
#include "rtos/port/esp32s3/chip.hpp"
#include "rtos/port/esp32s3/clock.hpp"
#include "rtos/port/esp32s3/clock_init.hpp"
#include "rtos/port/esp32s3/efuse.hpp"
#include "rtos/port/esp32s3/registers.hpp"
#include "rtos/port/esp32s3/rng.hpp"
#include "rtos/port/esp32s3/wolfcrypt_accel.hpp"
#include "rtos/port/esp32s3/temperature.hpp"
#include "rtos/port/esp32s3/usb_otg.hpp"
#include "rtos/port/xtensa/port.hpp"
#include "rtos/rtos.hpp"
#include "rtos/terminal/console.hpp"
#include "rtos/terminal/terminal.hpp"
#include "rtos/usb/cdc_acm.hpp"
#include "rtos/usb/cdc_ncm.hpp"
#include "rtos/usb/descriptors.hpp"
#include "rtos/usb/device.hpp"

namespace con = rtos::port::esp32s3::console;
namespace s3 = rtos::port::esp32s3;
namespace xt = rtos::port::xtensa;
namespace net = rtos::net;
namespace usb = rtos::usb;
namespace term = rtos::terminal;

namespace {

struct Config : rtos::DefaultConfig {
    static constexpr std::size_t max_threads = 2;
    static constexpr std::size_t notify_slots = 1;
};
using Kernel = rtos::Kernel<xt::XtensaPort, Config>;

constexpr s3::clock::ClockTree clocks{};
constexpr unsigned usb_cpu_int = 3;
static_assert(xt::int_level[usb_cpu_int] == 1);

using Temperature = s3::TemperatureSensor<s3::TemperatureConfig{.min_c = -10, .max_c = 80}>;

// ---- USB: CDC-ACM (interfaces 0, 1) and CDC-NCM (interfaces 2, 3) -------------------------
// IN endpoints 1..4: the OTG core of the ESP32-S3 has TX FIFOs for IN endpoints 0..4 only.
constexpr usb::CdcAcmInfo acm_info{.interface = 0, .notify_ep = 0x81, .out_ep = 0x02, .in_ep = 0x82, .string = 4};
constexpr usb::CdcNcmInfo ncm_info{.interface = 2, .notify_ep = 0x83, .out_ep = 0x03, .in_ep = 0x84, .string = 5,
                                   .mac_string = 6};
constexpr auto device_descriptor = usb::device_descriptor({.vendor = 0x1209, .product = 0x0001});
constexpr auto configuration =
    usb::configuration_descriptor({.max_power_ma = 100}, usb::cdc_acm_function(acm_info), usb::cdc_ncm_function(ncm_info));
constexpr std::array<std::string_view, 6> strings{"rto5s", "ESP32-S3 USB console and network", "0001",
                                                   "rto5s console", "rto5s network", "02E5F3000002"};
/// The device's own MAC (the host's, 02:E5:F3:00:00:02, is the iMACAddress string above).
constexpr net::MacAddress device_mac = net::MacAddress::from(0x02, 0xE5, 0xF3, 0x00, 0x00, 0x01);

constexpr auto device_ip = net::Ipv4Address::from(192, 168, 7, 1);
constexpr auto host_ip = net::Ipv4Address::from(192, 168, 7, 2);
constexpr auto netmask = net::Ipv4Address::from(255, 255, 255, 0);

// ---- compiled-in keys (C++26 #embed, generated in the build tree) --------------------------
constexpr unsigned char server_certificate[] = {
#embed "server.der"
};
constexpr unsigned char server_private_key[] = {
#embed "server.key.der"
};
constexpr unsigned char ssh_host_key[] = {
#embed "ssh_host.key.der"
};
constexpr char ssh_client_pub[] = {
#embed "ssh_client.pub"
    , '\0'};

template <std::size_t N>
std::span<const std::byte> as_span(const unsigned char (&a)[N]) {
    return {reinterpret_cast<const std::byte*>(a), N};
}
template <std::size_t N>
constexpr std::span<const std::byte> text_span(const char (&s)[N]) {
    return {reinterpret_cast<const std::byte*>(s), N - 1};
}

constexpr char index_html[] = R"html(<!doctype html>
<html lang="de"><head><meta charset="utf-8"><meta name="viewport" content="width=device-width">
<title>rto5s ESP32-S3 USB</title>
<style>body{font-family:system-ui,sans-serif;margin:2em;max-width:36em}
td{padding:.2em 1em .2em 0}td:first-child{color:#666}code{background:#eee;padding:0 .3em}</style></head>
<body><h1>rto5s auf dem ESP32-S3</h1>
<p>USB-Netz (CDC-NCM) &uuml;ber den nativen USB-Anschluss, daneben eine serielle Konsole (CDC-ACM).
SSH: <code>ssh shell@192.168.7.1</code>, Befehle <code>help</code>, <code>uptime</code>, <code>temp</code>.</p>
<table id="t"></table>
<script>
const names={uptime_s:"Laufzeit (s)",temp_c:"Chiptemperatur (&deg;C)",ncm_rx:"NCM-Rahmen empfangen",
ncm_tx:"NCM-Rahmen gesendet",ssh_sessions:"SSH-Sitzungen",ssh_commands:"SSH-Befehle",
console_commands:"Konsolenbefehle"};
async function update(){try{const s=await (await fetch("/api/status")).json();
document.getElementById("t").innerHTML=Object.keys(names).map(k=>
"<tr><td>"+names[k]+"</td><td>"+s[k]+"</td></tr>").join("");}catch(e){}}
update();setInterval(update,2000);
</script></body></html>
)html";

}  // namespace

Kernel kernel;
RTOS_XTENSA_BIND_KERNEL(kernel)

namespace {

// ---- network ---------------------------------------------------------------------------
using Pool = net::PacketPool<24>;
struct NetConfig : net::DefaultStackConfig {
    static constexpr std::size_t interfaces = 1;
    static constexpr std::size_t tcp_listeners = 3;  // HTTPS and its redirect from HTTP, SSH
};
using Stack = net::Stack<Pool, NetConfig>;
using Ncm = usb::CdcNcm<Pool>;
static_assert(net::NetDriver<Ncm>);
constexpr std::size_t max_https_sessions = 2;
using Server = net::HttpsServer<Stack, max_https_sessions>;
using Shell = net::SshShell<Stack, 2>;
using Console = term::Console<>;

s3::UsbOtg controller;
Pool packet_pool;
usb::CdcAcm<> acm{acm_info};
Ncm ncm{ncm_info, packet_pool, device_mac};
std::array<usb::Function*, 2> functions{&acm, &ncm};
usb::Device<s3::UsbOtg> device{controller, {device_descriptor, configuration, strings}, functions};
static_assert(usb::DeviceController<s3::UsbOtg>);

Stack stack{packet_pool};
net::InterfaceId usb_if = 0;
net::DhcpServer<Stack, 1> dhcp_server{stack, 0, {.first = host_ip, .count = 1}};
net::MdnsResponder<Stack> mdns{stack, "esp32s3"};

// wolfSSL's static pool for TLS (apps/esp32s3/wifi_web's bucket sizes, counts for 2 sessions).
constexpr std::array<std::uint32_t, 8> tls_bucket_sizes{64, 128, 256, 512, 1024, 2176, 5632, 16704};
constexpr std::array<std::uint32_t, 8> tls_bucket_counts{24, 10, 14, 4, 3, 6, 2, 1};
alignas(16) std::array<std::byte, 56 * 1024> tls_memory;
net::TlsServerContext tls_context;
// ... and for SSH (apps/net's: two sessions)
constexpr std::array<std::uint32_t, 8> ssh_bucket_sizes{64, 128, 256, 512, 1024, 2560, 4352, 8192};
constexpr std::array<std::uint32_t, 8> ssh_bucket_counts{48, 16, 16, 8, 4, 4, 2, 4};
alignas(16) std::array<std::byte, 80 * 1024> ssh_memory;
net::SshServerContext ssh_context;
const std::array<std::string_view, 1> ssh_authorized{
    std::string_view(ssh_client_pub).substr(0, std::string_view(ssh_client_pub).find('\n'))};

const std::array<net::HttpResource, 1> resources{{
    {"/", "text/html; charset=utf-8", "", text_span(index_html)},
}};
const Server::WebSocketHandler no_websocket{};
Server server{stack, tls_context, resources, "/ws", no_websocket};

std::uint32_t console_commands = 0;

// ---- the commands (serial console and SSH) --------------------------------------------
namespace catalog {
enum class Command : std::uint8_t { help, uptime, temp };
struct CommandInfo {
    Command id;
    std::string_view name, usage;
};
inline constexpr std::array<CommandInfo, 3> commands{{
    {Command::help, "help", "help"},
    {Command::uptime, "uptime", "uptime"},
    {Command::temp, "temp", "temp"},
}};
}  // namespace catalog

using Out = Console::Out;
static_assert(std::is_same_v<Out, Shell::Console::Out>, "the console and the SSH shell share the commands");

bool cmd_help(term::Args args, Out& out) {
    if (!args.empty()) {
        return false;
    }
    out.line("help     this list");
    out.line("uptime   time since the reset");
    out.line("temp     the chip's temperature (internal sensor)");
    out.line("exit     end the session (Ctrl-D too)");
    return true;
}

bool cmd_uptime(term::Args args, Out& out) {
    if (!args.empty()) {
        return false;
    }
    const std::uint32_t ms = kernel.now();
    const std::uint32_t s = ms / 1000;
    out.line("up %lu d %02lu:%02lu:%02lu.%03lu", static_cast<unsigned long>(s / 86400),
             static_cast<unsigned long>(s / 3600 % 24), static_cast<unsigned long>(s / 60 % 60),
             static_cast<unsigned long>(s % 60), static_cast<unsigned long>(ms % 1000));
    return true;
}

bool cmd_temp(term::Args args, Out& out) {
    if (!args.empty()) {
        return false;
    }
    const auto t = Temperature::tenths_c();
    if (!t) {
        out.line("temperature sensor not ready");
        return true;
    }
    const std::int32_t v = *t;
    out.line("%s%ld.%ld C (chip, +-%d C)", v < 0 ? "-" : "", static_cast<long>((v < 0 ? -v : v) / 10),
             static_cast<long>((v < 0 ? -v : v) % 10), Temperature::range.error_c);
    return true;
}

constexpr std::array handlers{
    term::Handler<catalog::Command, Out>{catalog::Command::help, &cmd_help},
    term::Handler<catalog::Command, Out>{catalog::Command::uptime, &cmd_uptime},
    term::Handler<catalog::Command, Out>{catalog::Command::temp, &cmd_temp},
};
static_assert(term::complete(catalog::commands, handlers));

void run_command(std::string_view line, Out& out, void*) noexcept {
    (void)term::execute(line, catalog::commands, handlers, out);
}

constexpr std::string_view banner = "rto5s on the ESP32-S3 - type help";
Shell shell{stack, ssh_context, &run_command, nullptr, "esp32s3> ", banner};

// ---- the serial console on CDC-ACM ------------------------------------------------------
/// A service of the network thread: keys from the ACM port through the console, its output back.
/// A terminal program opening the port (DTR) starts a session.
class SerialConsole {
public:
    void service() noexcept {
        const bool open = acm.connected();
        if (open && !open_) {
            console_.start(banner);
        }
        open_ = open;
        if (!open) {
            std::array<std::byte, 64> drop;
            while (acm.read(drop) != 0) {
            }
            return;
        }
        for (int round = 0; round < 4; ++round) {
            const auto p = console_.pending();
            if (!p.empty()) {
                console_.consumed(acm.write(std::as_bytes(p)));
                if (!console_.pending().empty()) {
                    return;  // the host has not taken enough yet
                }
            }
            if (console_.closed()) {
                console_.start(banner);  // exit on a serial port: a new session
                continue;
            }
            if (used_ == size_) {
                used_ = 0;
                size_ = acm.read(keys_);
                if (size_ == 0) {
                    return;
                }
            }
            used_ += console_.input(std::span<const std::byte>(keys_).subspan(used_, size_ - used_));
        }
        again_ = true;
    }
    [[nodiscard]] std::uint32_t next_deadline() const noexcept { return 0; }
    /// Output or keys left: the network thread runs the next pass at once.
    [[nodiscard]] bool busy() noexcept {
        const bool b = again_ || !console_.pending().empty();
        again_ = false;
        return b;
    }

private:
    static void counted(std::string_view line, Out& out, void* context) noexcept {
        ++console_commands;
        run_command(line, out, context);
    }
    Console console_{&counted, nullptr, "esp32s3> "};
    std::array<std::byte, 64> keys_{};
    std::size_t size_ = 0, used_ = 0;
    bool open_ = false;
    bool again_ = false;
};
SerialConsole serial_console;

// ---- /api/status ---------------------------------------------------------------------
Server::ApiResult api_begin(void*, const Server::ApiRequest& request, Server::ApiResponse& response) noexcept {
    if (request.method != "GET" || request.path != "/api/status") {
        response.status = "404 Not Found";
        response.write("{}");
        return Server::ApiResult::Done;
    }
    const auto t = Temperature::tenths_c();
    const std::int32_t tenths = t.value_or(0);
    std::array<char, 256> text;
    const int n = std::snprintf(
        text.data(), text.size(),
        "{\"uptime_s\":%lu,\"temp_c\":%s%ld.%ld,\"ncm_rx\":%lu,\"ncm_tx\":%lu,\"ssh_sessions\":%lu,"
        "\"ssh_commands\":%lu,\"console_commands\":%lu}",
        static_cast<unsigned long>(kernel.now() / 1000), tenths < 0 ? "-" : "",
        static_cast<long>((tenths < 0 ? -tenths : tenths) / 10), static_cast<long>((tenths < 0 ? -tenths : tenths) % 10),
        static_cast<unsigned long>(ncm.stats().rx_datagrams), static_cast<unsigned long>(ncm.stats().tx_datagrams),
        static_cast<unsigned long>(shell.stats().sessions), static_cast<unsigned long>(shell.stats().commands),
        static_cast<unsigned long>(console_commands));
    response.write(std::string_view(text.data(), n > 0 ? static_cast<std::size_t>(n) : 0));
    return Server::ApiResult::Done;
}
const Server::ApiHandler api_handler{.context = nullptr, .prefix = "/api/", .begin = &api_begin};

bool rng_fill(std::span<std::byte> out) noexcept {
    s3::Rng<clocks>::fill(out);
    return true;
}

// ---- the network thread: USB device, stack, services --------------------------------------
net::NetRuntime<Stack> runtime{stack};
Kernel::Thread net_thread;
alignas(16) std::array<std::byte, 24 * 1024> net_stack;
constexpr std::size_t slot_wake = 0;

bool start_services() {
    if (!net::TlsServerContext::initialize_library(
            &rng_fill, []() noexcept -> std::uint32_t { return kernel.now() / 1000; },
            []() noexcept { return s3::systimer::now32(); })) {
        con::write("[tls] library init failed\n");
        return false;
    }
    if (!s3::wolfcrypt::enable_accelerators()) {  // SHA and AES-GCM on the units
        con::write("[tls] accelerators not registered\n");
    }
    if (const auto r = tls_context.init(tls_memory, {as_span(server_certificate), as_span(server_private_key)},
                                        static_cast<int>(max_https_sessions), {tls_bucket_sizes, tls_bucket_counts},
                                        net::TlsKeyExchange::P256Only);
        r != net::TlsInitResult::Ok) {
        con::write("[tls] context init failed\n");
        return false;
    }
    if (const auto r = ssh_context.init(ssh_memory, {as_span(ssh_host_key), ssh_authorized}, 2,
                                        {ssh_bucket_sizes, ssh_bucket_counts});
        r != net::SshInitResult::Ok) {
        con::write("[ssh] context init failed\n");
        return false;
    }
    stack.set_random(
        [](void*) noexcept {
            std::uint32_t v = 0;
            s3::Rng<clocks>::fill(std::as_writable_bytes(std::span(&v, 1)));
            return v;
        },
        nullptr);
    usb_if = stack.attach(ncm, {device_ip, netmask, net::Ipv4Address::any()});
    contract_assert(usb_if == 0);
    server.set_api(api_handler);
    if (!dhcp_server.start() || !mdns.start() || !server.start(443) || !shell.start(22)) {
        con::write("[net] a service did not start\n");
        return false;
    }
    runtime.add(dhcp_server, "dhcpd");
    runtime.add(mdns, "mdns");
    runtime.add(server, "https");
    runtime.add(shell, "ssh");
    runtime.add(serial_console, "console");
    return true;
}

void net_main(void*) {
    Temperature::enable();
    if (!start_services()) {
        return;
    }
    s3::UsbOtgHardware::enable();
    controller.start();
    s3::intmatrix::map(s3::UsbOtg::irq) = usb_cpu_int;
    xt::enable_interrupt(usb_cpu_int);
    device.connect();
    con::write("[usb] connected: CDC-ACM console, CDC-NCM 192.168.7.1 (DHCP: 192.168.7.2), https, ssh\n");
    bool configured = false;
    bool link = false;
    for (;;) {
        device.service();
        if (device.configured() != configured) {
            configured = device.configured();
            con::write(configured ? "[usb] configured\n" : "[usb] not configured\n");
        }
        if (ncm.link_up() != link) {
            link = ncm.link_up();
            con::write(link ? "[usb] network up\n" : "[usb] network down\n");
        }
        const std::uint32_t wake = runtime.run_once(kernel.now());
        device.service();  // send what the services wrote
        const bool busy = serial_console.busy();
        (void)kernel.notify_wait(slot_wake, busy ? 0 : std::min<std::uint32_t>(runtime.sleep_ms(wake, kernel.now()), 10));
    }
}

}  // namespace

extern "C" void rtos_xtensa_irq_3() noexcept {
    controller.on_irq();
    kernel.notify_from_isr(net_thread, slot_wake, 1, rtos::NotifyAction::SetBits);
}

int main() {
    s3::clock::configure<clocks>();
    s3::Rng<clocks>::enable();
    s3::systimer::enable();
    con::write("\nrto5s USB console and network - ESP32-S3\n");
    xt::XtensaPort::configure(clocks.cpu_hz(), 1000);
    kernel.create_thread(net_thread, {.name = "net", .entry = &net_main, .stack = net_stack, .priority = 8});
    kernel.start();
}
