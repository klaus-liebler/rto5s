// SPDX-License-Identifier: MIT
//
// Wi-Fi role-switch test firmware for the ESP32-S3 (the own upper MAC, rtos::wifi::Dual): the PC
// (tools/wifi_cycle.py) switches it between access point and station over the console and joins
// it from the PC side, again and again, to find out why joins take long. The firmware reports
// what it sees with millisecond timestamps:
//
//   EV  state changes: the station (control, link, station, supplicant), the access point's
//       peers (authenticated, handshake, up) and their DHCP leases, scans
//   F   frames to or from the device (management, EAPOL in full, data headers), received and
//       sent: wifi_cycle.py writes them into a pcap for Wireshark
//   ST  counters every second while something changes: the MAC's receive ring, transmit
//       results, the roles' queues
//   RX  the receive ring's descriptors once nothing arrived for 3 s (a stalled receiver)
//
// Commands (one per line): ap [channel] | sta <ssid> <passphrase> | apsta <ssid> <passphrase> |
// off | tap <0|1|2> | stat. The access point is "rto5s-cycle" (passphrase "rto5s-setup") at
// 192.168.4.1; the station takes its address by DHCP; both answer ping.
//
// The console runs at 921600 baud once the firmware is up (the ROM's lines come at 115200); the
// network thread never waits for it: lines go into a ring that a low-priority thread sends (a
// full ring drops lines and says how many).
#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

#include "rtos/net/dhcp_server.hpp"
#include "rtos/net/service.hpp"
#include "rtos/net/stack.hpp"
#include "rtos/port/esp32s3/chip.hpp"
#include "rtos/port/esp32s3/clock.hpp"
#include "rtos/port/esp32s3/clock_init.hpp"
#include "rtos/port/esp32s3/rng.hpp"
#include "rtos/port/esp32s3/uart.hpp"
#include "rtos/port/esp32s3/wifi/adapter.hpp"
#include "rtos/port/esp32s3/wifi/datapath.hpp"
#include "rtos/port/esp32s3/wifi/mac_init.hpp"
#include "rtos/port/xtensa/port.hpp"
#include "rtos/rtos.hpp"
#include "rtos/sync/spsc_ring.hpp"
#include "rtos/web/wifi_dual_control.hpp"
#include "rtos/wifi/dual.hpp"

namespace con = rtos::port::esp32s3::console;
namespace s3 = rtos::port::esp32s3;
namespace wifi = rtos::port::esp32s3::wifi;
namespace net = rtos::net;
namespace web = rtos::web;
namespace w = rtos::wifi;

namespace {

struct Config : rtos::DefaultConfig {
    static constexpr std::size_t max_threads = 12;
};
using Kernel = rtos::Kernel<rtos::port::xtensa::XtensaPort, Config>;

struct WifiConfig {
    static constexpr std::size_t heap_bytes = 0;
    static constexpr std::uint8_t base_priority = 4;
    static constexpr std::uint8_t lowest_priority = 15;
    static constexpr unsigned log_level = 2;
    static constexpr unsigned max_tx_power_dbm = 20;
};

constexpr s3::clock::ClockTree clocks{};
using Rng = s3::Rng<clocks>;

constexpr std::string_view hostname = "esp32s3-cycle";
constexpr std::string_view ap_ssid = "rto5s-cycle";
constexpr std::string_view ap_passphrase = "rto5s-setup";

}  // namespace

Kernel kernel;
RTOS_XTENSA_BIND_KERNEL(kernel)
RTOS_ESP32S3_WIFI_BIND(kernel, WifiConfig)

namespace {

using Adapter = rtos_esp32s3_wifi_adapter;
constexpr std::size_t notify_slot = 0;

// ---- the console: a ring the network thread fills, a low-priority thread sends ----------------
constexpr s3::UartConfig console_config{.baud = 921'600};
rtos::ByteRing<32 * 1024> out_ring;
std::uint32_t lines_dropped = 0;  // the network thread's count; reported with the next line that fits

/// One line, built in place and queued whole (or dropped whole).
class Line {
public:
    Line& operator<<(std::string_view s) noexcept {
        for (const char c : s) {
            put(c);
        }
        return *this;
    }
    Line& operator<<(std::uint32_t v) noexcept {
        std::array<char, 10> d{};
        std::size_t n = 0;
        do {
            d[n++] = static_cast<char>('0' + v % 10);
            v /= 10;
        } while (v != 0);
        while (n != 0) {
            put(d[--n]);
        }
        return *this;
    }
    Line& operator<<(std::int32_t v) noexcept {
        if (v < 0) {
            put('-');
            return *this << static_cast<std::uint32_t>(-static_cast<std::int64_t>(v));
        }
        return *this << static_cast<std::uint32_t>(v);
    }
    Line& hex(std::span<const std::uint8_t> bytes) noexcept {
        constexpr char digits[] = "0123456789abcdef";
        for (const std::uint8_t b : bytes) {
            put(digits[b >> 4]);
            put(digits[b & 15]);
        }
        return *this;
    }
    Line& mac(const w::MacAddress& m) noexcept {
        constexpr char digits[] = "0123456789abcdef";
        for (std::size_t i = 0; i < m.size(); ++i) {
            if (i != 0) {
                put(':');
            }
            put(digits[m[i] >> 4]);
            put(digits[m[i] & 15]);
        }
        return *this;
    }
    Line& ip(net::Ipv4Address a) noexcept {
        const std::uint32_t v = a.value;
        return *this << (v >> 24) << "." << ((v >> 16) & 255) << "." << ((v >> 8) & 255) << "." << (v & 255);
    }
    /// Queues the line (with its newline).
    void end() noexcept {
        put('\n');
        if (overflow_ || out_ring.space() < n_ + 40) {
            ++lines_dropped;
            return;
        }
        if (lines_dropped != 0) {
            Line note;
            note << "DROPPED " << lines_dropped;
            lines_dropped = 0;
            note.put('\n');
            (void)out_ring.write(std::as_bytes(std::span(note.buf_.data(), note.n_)));
        }
        (void)out_ring.write(std::as_bytes(std::span(buf_.data(), n_)));
    }

private:
    void put(char c) noexcept {
        if (n_ < buf_.size()) {
            buf_[n_++] = c;
        } else {
            overflow_ = true;
        }
    }
    std::array<char, 1100> buf_{};
    std::size_t n_ = 0;
    bool overflow_ = false;
};

Line line(std::string_view tag) noexcept {
    Line l;
    l << kernel.now() << " " << tag;
    return l;
}

// commands: the console thread collects a line, the network thread takes it
std::array<char, 160> command{};
std::atomic<bool> command_ready{false};

/// UART0 at console_config's rate (the ROM's 115200 until then): the same divider arithmetic as
/// BufferedUart, the FIFOs and the ROM's pins kept.
void console_baud() noexcept {
    constexpr s3::UartRegisters r = s3::checked_uart_registers<console_config>();
    con::flush();  // the FIFO is empty: the last character is still in the shift register
    for (const std::uint32_t t0 = s3::systimer::now32(); s3::systimer::now32() - t0 < s3::systimer::hz / 2000;) {
    }
    const auto at = [](std::uintptr_t offset) -> volatile std::uint32_t& {
        return *reinterpret_cast<volatile std::uint32_t*>(s3::uart0_hw.base + offset);
    };
    at(s3::uart_detail::clk_conf) = r.clk_conf;
    at(s3::uart_detail::clkdiv) = r.clkdiv;
}

Kernel::Thread console_thread;
alignas(16) std::array<std::byte, 4096> console_stack;

void console_main(void*) {
    using U = s3::Uart0Fifo;
    std::size_t length = 0;
    for (;;) {
        bool busy = false;
        // send: as much as the FIFO takes
        while (((U::STATUS::read() >> U::txfifo_cnt_shift) & U::txfifo_cnt_mask) < U::txfifo_size - 8) {
            std::byte b{};
            if (out_ring.read(std::span(&b, 1)) == 0) {
                break;
            }
            U::FIFO::write(static_cast<std::uint8_t>(b));
            busy = true;
        }
        // receive: a command line; while the network thread has not taken the last one, the
        // next waits in the UART's RX FIFO (128 bytes) instead of being dropped
        while (!command_ready.load(std::memory_order_acquire) && ((U::STATUS::read() >> s3::uart_detail::rxfifo_cnt_shift) & s3::uart_detail::fifo_cnt_mask) != 0) {
            const char c = static_cast<char>(U::FIFO::read() & 0xFF);
            if (c == '\r' || c == '\n') {
                if (length != 0 && !command_ready.load(std::memory_order_acquire)) {
                    command[length] = '\0';
                    command_ready.store(true, std::memory_order_release);
                }
                length = 0;
            } else if (length + 1 < command.size() && !command_ready.load(std::memory_order_acquire)) {
                command[length++] = c;
            }
        }
        if (!busy) {
            kernel.sleep(1);
        }
    }
}

// ---- Wi-Fi: the own data path, tapped ----------------------------------------------------------
wifi::Datapath<Kernel, wifi::DatapathConfig{.rx_buffers = 12}> datapath;

w::MacAddress sta_mac{};
w::MacAddress ap_mac{};
unsigned tap_level = 1;  // 0 none, 1 frames of the device, 2 also every beacon and probe response
std::uint8_t tuned = 0;

bool is(std::span<const std::uint8_t> f, std::size_t offset, const w::MacAddress& m) {
    return f.size() >= offset + 6 && std::equal(m.begin(), m.end(), f.begin() + static_cast<std::ptrdiff_t>(offset));
}

/// The frame line: in full for management and unprotected EAPOL, the header of other data.
void tap(char direction, std::span<const std::uint8_t> f, std::int8_t rssi) noexcept {
    if (tap_level == 0 || f.size() < 10) {
        return;
    }
    const std::uint8_t type = f[0] & 0x0C;
    if (type == 0x04) {
        return;  // control frames (ACK, RTS ...): the MAC answers them, they say little here
    }
    const bool management = type == 0x00;
    const bool beacon = management && f[0] == w::subtype::beacon;
    const bool probe_response = management && f[0] == w::subtype::probe_response;
    const bool probe_request = management && f[0] == w::subtype::probe_request;
    const bool ours = is(f, 4, sta_mac) || is(f, 4, ap_mac) || is(f, 10, sta_mac) || is(f, 10, ap_mac) ||
                      (f.size() >= 22 && (is(f, 16, ap_mac)));
    if (tap_level < 2) {
        if (beacon || (probe_response && !is(f, 4, sta_mac))) {
            return;
        }
        if (probe_request && direction == 'R') {
            // a station looking for the device's network: directed at its SSID
            if (f.size() < 26 || f[24] != 0 || f[25] != ap_ssid.size() ||
                !std::equal(ap_ssid.begin(), ap_ssid.end(), reinterpret_cast<const char*>(f.data()) + 26)) {
                return;
            }
        } else if (!ours) {
            return;
        }
    }
    std::size_t keep = f.size();
    if (!management) {
        const bool qos = (f[0] & 0x80) != 0;
        const std::size_t header = qos ? 26 : 24;
        const bool eapol = (f[1] & 0x40) == 0 && f.size() >= header + 8 && f[header] == 0xAA && f[header + 6] == 0x88 &&
                           f[header + 7] == 0x8E;
        if (!eapol) {
            keep = std::min<std::size_t>(f.size(), header + 8);
        }
    } else if (probe_response || beacon) {
        keep = std::min<std::size_t>(f.size(), 80);
    }
    keep = std::min<std::size_t>(keep, 500);
    Line l = line("F ");
    char d[2] = {direction, 0};
    l << std::string_view(d, 1) << " " << static_cast<std::uint32_t>(tuned) << " " << static_cast<std::int32_t>(rssi) << " "
      << static_cast<std::uint32_t>(f.size()) << " ";
    l.hex(f.first(keep));
    l.end();
}

struct Radio {
    bool transmit(std::span<const std::uint8_t> frame) {
        for (unsigned waited = 0; waited < 20 && datapath.tx_busy(); ++waited) {
            (void)datapath.wait(1);
        }
        const bool ok = datapath.transmit(frame);
        tap(ok ? 'T' : 'X', frame, 0);
        return ok;
    }
    template <class F>
    std::size_t receive(F&& f) {
        return datapath.receive([&](const wifi::RxInfo& info, std::span<const std::uint8_t> frame) {
            tap('R', frame, info.rssi_dbm);
            f(frame, info.rssi_dbm);
        });
    }
    bool set_channel(std::uint8_t ch) {
        const bool ok = datapath.set_channel(ch);
        if (ok) {
            tuned = ch;
        }
        return ok;
    }
};
static_assert(w::DualRadio<Radio>);
Radio radio;

std::uint32_t clock_ms() noexcept { return kernel.now(); }
void random_fill(std::span<std::uint8_t> out) noexcept { Rng::fill(std::as_writable_bytes(out)); }

using Pool = net::PacketPool<32>;
using Stack = net::Stack<Pool>;
using Roles = w::Dual<Radio, Pool>;
Pool packet_pool;
Stack stack{packet_pool};
std::optional<Roles> roles;

constexpr auto ap_ip = net::Ipv4Address::from(192, 168, 4, 1);
constexpr auto ap_mask = net::Ipv4Address::from(255, 255, 255, 0);
constexpr net::InterfaceId sta_if = 0;
constexpr net::InterfaceId ap_if = 1;
using Control = web::DualWifiControl<Roles, Stack>;
std::optional<Control> control;
net::DhcpServer<Stack, 4> dhcp_server{stack, ap_if, {.first = net::Ipv4Address::from(192, 168, 4, 2), .count = 4}};

Kernel::Thread net_thread;
alignas(16) std::array<std::byte, 16 * 1024> net_stack;

// ---- what changed: the event lines ---------------------------------------------------------------
struct Seen {
    web::StaState control = web::StaState::idle;
    Roles::Sta::State link = Roles::Sta::State::idle;
    std::uint8_t station = 0;
    std::uint8_t supplicant = 0;
    bool ap = false;
    bool scanning = false;
    std::array<Roles::Ap::StationInfo, 4> peers{};
    std::array<net::Ipv4Address, 4> leases{};
};
Seen seen;

constexpr std::array<std::string_view, 4> control_names{"idle", "connecting", "connected", "failed"};
constexpr std::array<std::string_view, 5> link_names{"idle", "joining", "handshake", "up", "failed"};
constexpr std::array<std::string_view, 5> station_names{"idle", "authenticating", "associating", "associated", "failed"};
constexpr std::array<std::string_view, 5> supplicant_names{"idle", "waiting_message1", "waiting_message3", "complete", "failed"};
constexpr std::array<std::string_view, 4> peer_names{"free", "authenticated", "handshake", "up"};
constexpr std::array<std::string_view, 7> failure_names{"-", "credentials", "not_found", "join_refused", "join_failed",
                                                        "link_lost", "dhcp"};

template <std::size_t N>
std::string_view name(const std::array<std::string_view, N>& names, std::size_t i) {
    return i < N ? names[i] : std::string_view("?");
}

net::MacAddress net_mac(const w::MacAddress& m) noexcept {
    net::MacAddress n{};
    std::ranges::transform(m, n.octets.begin(), [](std::uint8_t b) { return std::byte{b}; });
    return n;
}

void report_changes() noexcept {
    const auto& link = roles->station();
    if (const auto c = control->sta_state(); c != seen.control) {
        seen.control = c;
        Line l = line("EV sta ");
        l << name(control_names, static_cast<std::size_t>(c));
        if (c == web::StaState::failed) {
            l << " why=" << name(failure_names, static_cast<std::size_t>(control->failure()));
        }
        if (c == web::StaState::connected) {
            l << " ip=";
            l.ip(control->lease().config.address);
            l << " channel=" << static_cast<std::uint32_t>(roles->channel());
        }
        l.end();
    }
    if (link.state() != seen.link) {
        seen.link = link.state();
        Line l = line("EV link ");
        l << name(link_names, static_cast<std::size_t>(seen.link)) << " handshake_failures=" << link.stats().handshake_failures;
        l.end();
    }
    if (const auto s = static_cast<std::uint8_t>(link.station().state()); s != seen.station) {
        seen.station = s;
        Line l = line("EV station ");
        l << name(station_names, s) << " status=" << static_cast<std::uint32_t>(link.station().status());
        l.end();
    }
    if (const auto s = static_cast<std::uint8_t>(link.supplicant().state()); s != seen.supplicant) {
        seen.supplicant = s;
        Line l = line("EV supplicant ");
        l << name(supplicant_names, s);
        l.end();
    }
    if (control->ap_active() != seen.ap) {
        seen.ap = control->ap_active();
        Line l = line("EV ap ");
        l << (seen.ap ? "up" : "down") << " channel=" << static_cast<std::uint32_t>(roles->channel());
        l.end();
    }
    if (roles->scan_busy() != seen.scanning) {
        seen.scanning = roles->scan_busy();
        Line l = line("EV scan ");
        l << (seen.scanning ? "start" : "done");
        if (!seen.scanning) {
            l << " networks=" << static_cast<std::uint32_t>(roles->scan_results().size());
            for (const w::Bss& b : roles->scan_results()) {
                l << " " << b.ssid_view() << "/" << static_cast<std::uint32_t>(b.channel) << "/"
                  << static_cast<std::int32_t>(b.rssi_dbm);
            }
        }
        l.end();
    }
    const auto peers = roles->access_point().stations();
    for (std::size_t i = 0; i < peers.size() && i < seen.peers.size(); ++i) {
        const auto& p = peers[i];
        if (p.state != seen.peers[i].state || p.mac != seen.peers[i].mac) {
            seen.peers[i] = p;
            Line l = line("EV peer ");
            l.mac(p.mac) << " " << name(peer_names, static_cast<std::size_t>(p.state)) << " aid=" << static_cast<std::uint32_t>(p.aid);
            l.end();
        }
        const net::Ipv4Address lease = p.state == Roles::Ap::Peer::free ? net::Ipv4Address{} : dhcp_server.address_of(net_mac(p.mac));
        if (lease.value != seen.leases[i].value) {
            seen.leases[i] = lease;
            if (lease.value != 0) {
                Line l = line("EV lease ");
                l.mac(p.mac) << " ";
                l.ip(lease);
                l.end();
            }
        }
    }
}

// ---- counters: once a second while they move; the receive ring when it stalls -------------------
struct Counters {
    std::uint32_t rx_delivered = 0, rx_dropped = 0, irq = 0, tx_ack = 0, tx_retries = 0, tx_lost = 0, tx_errors = 0;
    std::uint32_t queue_full = 0, foreign = 0, to_sta = 0, to_ap = 0;
};
Counters last{};
std::uint32_t next_stats = 0;
std::uint32_t last_printed = 0;     // the counters' deltas are since then
std::uint32_t rate_at = 0;          // start of the current one-second window
std::uint32_t rate_from = 0;        // rx_delivered at its start
std::uint32_t busy_seconds = 0;     // windows in a row with at least 20 frames
bool stall_reported = false;

std::uint32_t mac_reg(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }

/// The receive side as the MAC and the ring see it: RX control, the next descriptor, the
/// descriptors' word 0 and next, the RX states counted so far.
void dump_rx(std::string_view why) noexcept {
    const auto& rx = datapath.rx_stats();
    Line l = line("RX ");
    l << why << " control=" ;
    const auto word = [&](std::uint32_t v) {
        const std::array<std::uint8_t, 4> b{static_cast<std::uint8_t>(v >> 24), static_cast<std::uint8_t>(v >> 16),
                                            static_cast<std::uint8_t>(v >> 8), static_cast<std::uint8_t>(v)};
        l.hex(b);
    };
    word(mac_reg(wifi::mac_hw::rx_control));
    l << " next=";
    word(mac_reg(wifi::mac_hw::rx_descriptor));
    l << " irq=" << datapath.interrupts() << " delivered=" << rx.delivered << " dropped=" << rx.dropped << " desc";
    for (std::size_t i = 0; i < 12; ++i) {
        l << " ";
        word(static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(datapath.rx_descriptor_address(i))) & 0xFFFFF);
        l << ":";
        word(datapath.rx_descriptor_word(i, 0));
        l << ">";
        word(datapath.rx_descriptor_word(i, 2) & 0xFFFFF);
    }
    l << " states";
    for (std::size_t i = 0; i < rx.by_state.size(); ++i) {
        if (rx.by_state[i] != 0) {
            l << " " << static_cast<std::uint32_t>(i) << ":" << rx.by_state[i];
        }
    }
    l.end();
}

void report_counters(bool force) noexcept {
    const std::uint32_t now = kernel.now();
    const auto& rx = datapath.rx_stats();
    // a receiver that stops: a second with (almost) nothing after busy ones
    if (now - rate_at >= 1000) {
        const std::uint32_t frames = rx.delivered - rate_from;
        if (frames >= 20) {
            ++busy_seconds;
            stall_reported = false;
        } else if (frames < 3 && busy_seconds >= 2 && !stall_reported) {
            stall_reported = true;
            dump_rx("stalled");
        }
        if (frames < 20) {
            busy_seconds = 0;
        }
        rate_at = now;
        rate_from = rx.delivered;
    }
    if (!force && static_cast<std::int32_t>(now - next_stats) < 0) {
        return;
    }
    next_stats = now + 1000;
    const auto tx = datapath.tx_stats();
    const auto& d = roles->stats();
    const Counters c{rx.delivered, rx.dropped, datapath.interrupts(), tx.acknowledged, tx.retries, tx.lost, tx.errors,
                     d.queue_full, d.foreign, d.to_station, d.to_access_point};
    if (!force && c.rx_dropped == last.rx_dropped && c.tx_lost == last.tx_lost && c.tx_errors == last.tx_errors &&
        c.queue_full == last.queue_full && c.tx_retries == last.tx_retries && c.to_sta == last.to_sta && c.to_ap == last.to_ap) {
        return;  // only beacons and foreign frames moved: they count into the next line
    }
    Line l = line("ST");
    l << " ms=" << now - last_printed << " rx=" << c.rx_delivered - last.rx_delivered << " rx_dropped=" << c.rx_dropped - last.rx_dropped
      << " irq=" << c.irq - last.irq << " tx_ack=" << c.tx_ack - last.tx_ack << " tx_retries=" << c.tx_retries - last.tx_retries
      << " tx_lost=" << c.tx_lost - last.tx_lost << " tx_errors=" << c.tx_errors - last.tx_errors
      << " queue_full=" << c.queue_full - last.queue_full << " to_sta=" << c.to_sta - last.to_sta << " to_ap=" << c.to_ap - last.to_ap
      << " foreign=" << c.foreign - last.foreign << " channel=" << static_cast<std::uint32_t>(roles->channel())
      << " pool_free=" << static_cast<std::uint32_t>(packet_pool.available());
    l.end();
    last = c;
    last_printed = now;
}

// ---- commands ------------------------------------------------------------------------------------
std::array<char, 33> sta_ssid{};
std::array<char, 64> sta_pass{};

std::string_view word(std::string_view& rest) noexcept {
    while (!rest.empty() && rest.front() == ' ') {
        rest.remove_prefix(1);
    }
    const std::size_t end = std::min(rest.find(' '), rest.size());
    const std::string_view w = rest.substr(0, end);
    rest.remove_prefix(end);
    return w;
}

bool remember(std::string_view ssid, std::string_view pass) noexcept {
    if (ssid.empty() || ssid.size() >= sta_ssid.size() || pass.size() >= sta_pass.size()) {
        return false;
    }
    std::ranges::fill(sta_ssid, '\0');
    std::ranges::fill(sta_pass, '\0');
    std::ranges::copy(ssid, sta_ssid.begin());
    std::ranges::copy(pass, sta_pass.begin());
    return true;
}

void run_command(std::string_view text) noexcept {
    std::string_view rest = text;
    const std::string_view verb = word(rest);
    {
        Line l = line("CMD ");
        l << verb;  // never the passphrase
        l.end();
    }
    bool ok = true;
    if (verb == "ap") {
        const std::string_view ch = word(rest);
        const std::uint8_t channel = ch.empty() ? 1 : static_cast<std::uint8_t>(std::clamp(ch.front() - '0', 1, 9) * (ch.size() > 1 ? 10 : 1) +
                                                                                   (ch.size() > 1 ? ch[1] - '0' : 0));
        control->sta_disconnect();
        ok = control->ap_start({.ssid = ap_ssid, .passphrase = ap_passphrase, .channel = channel});
    } else if (verb == "sta" || verb == "apsta") {
        const std::string_view ssid = word(rest);
        while (!rest.empty() && rest.front() == ' ') {
            rest.remove_prefix(1);
        }
        ok = remember(ssid, rest);  // the passphrase may contain spaces: the rest of the line
        if (ok) {
            if (verb == "sta") {
                control->ap_stop();
            } else if (!control->ap_active()) {
                (void)control->ap_start({.ssid = ap_ssid, .passphrase = ap_passphrase, .channel = 1});
            }
            ok = control->sta_connect(std::string_view(sta_ssid.data()), std::string_view(sta_pass.data()));
        }
    } else if (verb == "off") {
        control->sta_disconnect();
        control->ap_stop();
    } else if (verb == "tap") {
        const std::string_view v = word(rest);
        tap_level = v.empty() ? 1 : static_cast<unsigned>(std::clamp(v.front() - '0', 0, 2));
    } else if (verb == "stat") {
        report_counters(true);
        dump_rx("now");
    } else {
        ok = false;
    }
    Line l = line(ok ? "OK " : "ERR ");
    l << verb;
    l.end();
}

void net_main(void*) {
    Adapter::start(kernel);
    Adapter::start_radio();
    sta_mac = Adapter::mac_address(0);
    ap_mac = Adapter::mac_address(1);
    if (!wifi::mac_init::start(sta_mac, ap_mac)) {
        con::write("[cycle] MAC set-up failed\n");
        return;
    }
    wifi::mac_init::softap_address_filter(true);
    datapath.take_over<Adapter>(kernel, net_thread, notify_slot);
    Rng::enable();

    roles.emplace(radio, packet_pool, packet_pool, sta_mac, ap_mac, clock_ms, random_fill);
    stack.set_random([](void*) noexcept { return Rng::next(); }, nullptr);
    const net::InterfaceId sta_attached = stack.attach(roles->station());
    const net::InterfaceId ap_attached = stack.attach(roles->access_point(), {ap_ip, ap_mask, {}});
    contract_assert(sta_attached == sta_if && ap_attached == ap_if);
    control.emplace(*roles, stack, sta_if, hostname, ap_ip);
    net::NetRuntime runtime{stack,  // here: the parts in std::optional exist now
                            net::service<"wifi">(*roles), net::service<"wifi-control">(*control),
                            net::service<"dhcpd">(dhcp_server)};
    runtime.start<"wifi-control">();
    if (!runtime.start<"dhcpd">()) {
        con::write("[cycle] DHCP server failed\n");
        return;
    }

    con::write("[cycle] console now at 921600 baud\n");
    console_baud();
    kernel.create_thread(console_thread, {.name = "console", .entry = &console_main, .stack = console_stack, .priority = 2});
    {
        Line l = line("READY sta=");
        l.mac(sta_mac) << " ap=";
        l.mac(ap_mac) << " ssid=" << ap_ssid;
        l.end();
    }
    for (;;) {
        if (command_ready.load(std::memory_order_acquire)) {
            run_command(std::string_view(command.data()));
            command_ready.store(false, std::memory_order_release);
        }
        const std::uint32_t wake = runtime.run_once(kernel.now());
        report_changes();
        report_counters(false);
        const std::uint32_t sleep = runtime.sleep_ms(wake, kernel.now());
        (void)datapath.wait(sleep > 50 ? 50 : sleep);  // the console's commands at least every 50 ms
    }
}

}  // namespace

int main() {
    s3::clock::configure<clocks>();
    s3::systimer::enable();
    con::write("\nrto5s Wi-Fi cycle test - ESP32-S3: access point and station on command (tools/wifi_cycle.py)\n");
    rtos::port::xtensa::XtensaPort::configure(clocks.cpu_hz(), 1000);
    kernel.create_thread(net_thread, {.name = "net", .entry = &net_main, .stack = net_stack, .priority = 20});
    kernel.start();
}
