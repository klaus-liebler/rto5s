// SPDX-License-Identifier: MIT
//
// Ethernet with a W5500 module on SPI (rtos/devices/w5500.hpp, docs/w5500.md): DHCP, ping, and an
// HTTP server on port 80 with three resources:
//   /        a page with the link, the address and the driver's counters
//   /stats   the same as JSON
//   /data    100 KB of a known pattern: throughput, and that no byte is wrong
// The chip's part - pins, SPI, interrupt, console - is target.hpp in stm32h563/ and esp32s3/, the pin
// numbers are in the rto5s_config.hpp next to it.
//
// Plain HTTP and no login: a demonstration of the driver, not a pattern for a product (there:
// HttpsServer, apps/net).
#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <span>
#include <string_view>

#include "rtos/devices/w5500.hpp"
#include "rtos/net/dhcp.hpp"
#include "rtos/net/service.hpp"
#include "rtos/net/stack.hpp"
#include "rtos/net/tcp_server.hpp"
#include "rtos/rtos.hpp"
#include "target.hpp"

namespace {
using Kernel = rtos::Kernel<target::Port>;
}

Kernel kernel;
W5500_DEMO_BIND_KERNEL(kernel)

namespace {

namespace net = rtos::net;
namespace dev = rtos::devices;

constexpr std::size_t slot_wake = 0;
constexpr std::uint32_t link_poll_ms = 250;

/// The board's pins; only the wait is the kernel's.
struct Pins : target::Pins {
    static void delay_ms(std::uint32_t ms) noexcept { kernel.sleep(ms + 1); }  // + 1: a tick may be nearly over
};

/// The network thread sleeps while the SPI moves a frame by DMA.
rtos::Semaphore<Kernel> spi_done{kernel, 0, 1};
struct SpiWait {
    static void reset() noexcept {
        while (spi_done.take(rtos::no_wait)) {
        }
    }
    static bool wait(std::uint32_t timeout_us) noexcept { return spi_done.take(timeout_us / 1000 + 2); }
    static void signal() noexcept { (void)spi_done.give_from_isr(); }
};
using Spi = target::Spi<SpiWait>;

// The frame buffers are memory the DMA reaches: on both chips any variable in the internal RAM is.
using Pool = net::PacketPool<32>;
using Stack = net::Stack<Pool>;
using Ethernet = dev::W5500<Spi, Pins, Pool>;
static_assert(net::NetDriver<Ethernet>);

Pool pool;
Stack stack{pool};
net::DhcpLease lease{};

// ---- HTTP ---------------------------------------------------------------------------------

constexpr std::size_t data_bytes = 100 * 1024;
/// Byte `i` of /data: no period that a ring of 2^n bytes could hide an error in.
constexpr char data_byte(std::size_t i) noexcept { return static_cast<char>('!' + (i * 7 + i / 251) % 94); }

/// Writes the JSON of /stats; returns its length.
std::size_t stats_json(std::span<char> out) noexcept;

struct HttpSession {
    std::array<char, 1024> request{};
    std::size_t received = 0;
    std::array<char, 1400> text{};  // head and text resources; then blocks of /data
    std::size_t text_size = 0, text_sent = 0;
    std::size_t data_left = 0;
    std::uint32_t opened = 0;
    bool answered = false, done = false;

    static constexpr std::uint32_t idle_timeout_ms = 10'000;

    bool open(Stack::TcpConnection&, std::uint32_t now) noexcept {
        received = text_size = text_sent = data_left = 0;
        opened = now;
        answered = done = false;
        return true;
    }

    void pump(Stack::TcpConnection& c, std::uint32_t now, bool) noexcept {
        if (done) {
            return;
        }
        if (!answered) {
            received += c.read(std::as_writable_bytes(std::span(request)).subspan(received));
            const std::string_view head(request.data(), received);
            if (head.find("\r\n\r\n") != std::string_view::npos) {
                answer(head);
            } else if (c.eof() || received == request.size() || rtos::reached(now, opened + idle_timeout_ms)) {
                c.close();
                done = true;
                return;
            }
        }
        while (answered) {
            if (text_sent == text_size) {
                if (data_left == 0) {
                    c.close();
                    done = true;
                    return;
                }
                text_size = std::min(data_left, text.size());
                text_sent = 0;
                const std::size_t first = data_bytes - data_left;
                for (std::size_t i = 0; i < text_size; ++i) {
                    text[i] = data_byte(first + i);
                }
                data_left -= text_size;
            }
            const std::size_t n = c.write(std::as_bytes(std::span(text)).subspan(text_sent, text_size - text_sent));
            if (n == 0) {
                return;  // the window or the segments are full: the next event goes on
            }
            text_sent += n;
        }
    }

    void answer(std::string_view head) noexcept {
        answered = true;
        std::array<char, 900> body [[indeterminate]];
        std::size_t body_size = 0;
        std::string_view type = "text/html; charset=utf-8", status = "200 OK";
        if (head.starts_with("GET / ")) {
            constexpr std::string_view page = R"html(<!doctype html><meta charset="utf-8"><title>rto5s W5500</title>
<body style="font-family:system-ui;margin:2em"><h1>rto5s with a W5500</h1><pre id="s"></pre>
<p><a href="/data">/data</a>: 100 KB</p>
<script>const f=async()=>{s.textContent=JSON.stringify(await (await fetch("/stats")).json(),null,2)};f();setInterval(f,2000)</script>
)html";
            body_size = page.copy(body.data(), body.size());
        } else if (head.starts_with("GET /stats ")) {
            type = "application/json";
            body_size = stats_json(body);
        } else if (head.starts_with("GET /data ")) {
            type = "text/plain";
            data_left = data_bytes;
        } else {
            status = "404 Not Found";
        }
        const int n = std::snprintf(text.data(), text.size(),
                                    "HTTP/1.1 %.*s\r\nContent-Type: %.*s\r\nContent-Length: %lu\r\n"
                                    "Cache-Control: no-store\r\nConnection: close\r\n\r\n",
                                    static_cast<int>(status.size()), status.data(), static_cast<int>(type.size()), type.data(),
                                    static_cast<unsigned long>(data_left != 0 ? data_left : body_size));
        text_size = static_cast<std::size_t>(n);
        std::copy_n(body.begin(), body_size, text.begin() + n);
        text_size += body_size;
    }

    void closed() noexcept { done = false; }
    [[nodiscard]] bool finished() const noexcept { return done; }
    [[nodiscard]] bool evictable() const noexcept { return !answered; }
    [[nodiscard]] std::uint32_t deadline() const noexcept { return done || answered ? 0 : opened + idle_timeout_ms; }
};

// ---- the driver and the services ------------------------------------------------------------

Ethernet& ethernet() noexcept {
    static Ethernet e{pool, target::mac_address()};  // the MAC address is read at run time
    return e;
}

void print(const char* format, auto... args) noexcept {
    std::array<char, 160> line;
    const int n = std::snprintf(line.data(), line.size(), format, args...);
    target::print({line.data(), std::min(static_cast<std::size_t>(std::max(n, 0)), line.size() - 1)});
}

struct IpBytes {
    unsigned a, b, c, d;
    explicit IpBytes(net::Ipv4Address ip) noexcept {
        std::array<std::byte, 4> o{};
        ip.store(o.data());
        a = std::to_integer<unsigned>(o[0]);
        b = std::to_integer<unsigned>(o[1]);
        c = std::to_integer<unsigned>(o[2]);
        d = std::to_integer<unsigned>(o[3]);
    }
};

std::size_t stats_json(std::span<char> out) noexcept {
    const Ethernet& e = ethernet();
    const dev::W5500Stats& s = e.stats();
    const IpBytes ip{lease.config.address};
    const auto u = [](std::uint32_t v) { return static_cast<unsigned long>(v); };
    const int n = std::snprintf(
        out.data(), out.size(),
        "{\"uptime_ms\":%lu,\"ip\":\"%u.%u.%u.%u\",\"link_mbps\":%lu,\"full_duplex\":%s,\"spi_hz\":%lu,"
        "\"rx_frames\":%lu,\"tx_frames\":%lu,\"tx_busy\":%lu,\"rx_no_buffer\":%lu,\"rx_errors\":%lu,"
        "\"tx_stuck\":%lu,\"recoveries\":%lu,\"spi_errors\":%lu,\"pool_min\":%lu}\n",
        u(kernel.now()), ip.a, ip.b, ip.c, ip.d, u(e.link_up() ? e.speed_mbps() : 0), e.full_duplex() ? "true" : "false",
        u(Spi::bus_hz), u(s.rx_frames), u(s.tx_frames), u(s.tx_busy), u(s.rx_no_buffer), u(s.rx_errors),
        u(s.tx_stuck), u(s.recoveries), u(s.spi_errors), u(static_cast<std::uint32_t>(pool.min_available())));
    return n > 0 ? std::min(static_cast<std::size_t>(n), out.size() - 1) : 0;
}

/// The link, every 250 ms.
struct LinkService {
    std::uint32_t next = 0;
    bool link = false;
    void service() noexcept {
        const std::uint32_t now = stack.now_ms();
        if (next != 0 && !rtos::reached(now, next)) {
            return;
        }
        next = (now + link_poll_ms) | 1u;  // 0 is "no deadline"
        Ethernet& e = ethernet();
        if (e.poll_link() != link) {
            link = !link;
            if (link) {
                print("w5500: link up, %lu Mbit/s %s duplex\n", static_cast<unsigned long>(e.speed_mbps()),
                      e.full_duplex() ? "full" : "half");
            } else {
                print("w5500: link down\n");
            }
        }
    }
    [[nodiscard]] std::uint32_t next_deadline() const noexcept { return next; }
};

constexpr net::InterfaceId eth_if = 0;
net::DhcpClient<Stack> dhcp{stack, eth_if, "w5500",
                            {.bound = [](void*, const net::DhcpLease& l, bool renewed) noexcept {
                                 lease = l;
                                 const IpBytes ip{l.config.address};
                                 print("dhcp: %s %u.%u.%u.%u\n", renewed ? "renewed" : "bound", ip.a, ip.b, ip.c, ip.d);
                             },
                             .lost = [](void*) noexcept {
                                 lease = {};
                                 print("dhcp: lost\n");
                             }}};
net::TcpServer<Stack, HttpSession, 3> http{stack};
LinkService link_service;
net::NetRuntime runtime{stack, net::service<"link">(link_service), net::service<"dhcp">(dhcp), net::service<"http">(http)};

Kernel::Thread net_thread;
alignas(16) std::array<std::byte, 8 * 1024> net_stack;

void net_main(void*) {
    Spi::init();
    target::start_interrupts();
    Ethernet& e = ethernet();
    if (!e.init()) {
        print("w5500: no answer (SPI wiring, supply?), trying again\n");  // poll_link() does
    } else {
        print("w5500: found, SPI at %lu Hz\n", static_cast<unsigned long>(Spi::bus_hz));
    }
    (void)stack.attach(e);
    stack.set_random([](void*) noexcept { return target::random(); }, nullptr);
    if (!runtime.start<"dhcp">() || !runtime.start<"http">(80)) {
        print("net: a service did not start\n");
    }
    for (;;) {
        const std::uint32_t wake = runtime.run_once(kernel.now());
        (void)kernel.notify_wait(slot_wake, runtime.sleep_ms(wake, kernel.now()));
    }
}

}  // namespace

/// INTn fell: from the target's interrupt handler.
void target::on_w5500_interrupt() noexcept { kernel.notify_from_isr(net_thread, slot_wake, 1, rtos::NotifyAction::SetBits); }

/// From the target's SPI interrupt handler.
void target::on_spi_interrupt() noexcept { ::Spi::on_irq(); }

int main() {
    target::init();
    target::print("\nrto5s w5500 - Ethernet on SPI\n");
    kernel.create_thread(net_thread, {.name = "net", .entry = &net_main, .stack = net_stack, .priority = 8});
    kernel.start();
}
