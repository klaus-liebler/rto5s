// SPDX-License-Identifier: MIT
//
// The rto5s network stack on a Linux TAP device: the target of the conformance and robustness
// suites of docs/ipv6.md (emulation/conformance/ipv6 with scapy, TAHI v6eval, ipv6toolkit,
// THC-IPv6). One process, one interface, the same Stack and services as the firmware:
//
//   ICMP/ICMPv6 echo, TCP and UDP echo on port 7, a TCP discard server on port 9, the mDNS
//   responder ("rto5s-tap.local"), the stateless DHCPv6 client
//
//   net_tap <tap name> [ipv4 address/prefix length]
//
// The TAP device must exist and be up (ip tuntap add <name> mode tap; ip link set <name> up);
// the host side of the TAP is the peer. Our MAC is 02:00:00:00:00:02. Events go to stdout, one
// line each ("ipv6: fe80::... added", "dhcpv6: ...") for the test scripts to wait on.
// net_tap_conformance is the build with Cfg::nd_trust_unsolicited (RFC 4861 learning from every
// NS and unsolicited NA): the configuration the IPv6 Ready tests expect (docs/ipv6.md, decision 1).
#include <fcntl.h>
#include <linux/if_tun.h>
#include <net/if.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#include <array>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string_view>

#include "rtos/net/dhcpv6.hpp"
#include "rtos/net/mdns.hpp"
#include "rtos/net/service.hpp"
#include "rtos/net/stack.hpp"

namespace net = rtos::net;

namespace {

constexpr net::MacAddress our_mac = net::MacAddress::from(0x02, 0, 0, 0, 0, 0x02);

using TapCfg = net::DefaultStackConfig;  // config/<variant>/rto5s_config.hpp
using Pool = net::PacketPool<64>;
using Stack = net::Stack<Pool>;

class TapDriver {
public:
    TapDriver(Pool& pool, const char* name) noexcept : pool_(pool) {
        fd_ = open("/dev/net/tun", O_RDWR | O_NONBLOCK);
        ifreq ifr{};
        ifr.ifr_flags = IFF_TAP | IFF_NO_PI;
        std::strncpy(ifr.ifr_name, name, IFNAMSIZ - 1);
        if (fd_ < 0 || ioctl(fd_, TUNSETIFF, &ifr) < 0) {
            std::perror("net_tap: /dev/net/tun");
            std::exit(1);
        }
        std::memcpy(name_.data(), ifr.ifr_name, IFNAMSIZ);
        control_ = socket(AF_INET, SOCK_DGRAM, 0);
    }

    [[nodiscard]] int fd() const noexcept { return fd_; }
    net::MacAddress mac() const noexcept { return our_mac; }
    /// The interface is up on the host side (ip link set ... up/down: a link change for the stack).
    bool link_up() const noexcept {
        ifreq ifr{};
        std::memcpy(ifr.ifr_name, name_.data(), IFNAMSIZ);
        return ioctl(control_, SIOCGIFFLAGS, &ifr) == 0 && (ifr.ifr_flags & IFF_UP) != 0;
    }
    bool transmit(net::PacketRef frame) noexcept {
        return write(fd_, frame->data(), frame->size()) == static_cast<ssize_t>(frame->size());
    }
    net::PacketRef receive() noexcept {
        net::PacketRef p = pool_.allocate(0);
        if (!p) {
            return {};
        }
        const ssize_t n = read(fd_, p->append(1514), 1514);
        if (n <= 0) {
            return {};
        }
        p->truncate(static_cast<std::size_t>(n));
        return p;
    }

private:
    Pool& pool_;
    int fd_ = -1;
    int control_ = -1;
    std::array<char, IFNAMSIZ> name_{};
};
static_assert(net::NetDriver<TapDriver>);

std::uint32_t now_ms() noexcept {
    timespec t{};
    clock_gettime(CLOCK_MONOTONIC, &t);
    return static_cast<std::uint32_t>(t.tv_sec * 1000 + t.tv_nsec / 1'000'000);
}

std::uint32_t random32(void*) noexcept {
    std::uint32_t r = 0;
    if (getentropy(&r, sizeof r) != 0) {
        std::abort();
    }
    return r;
}

Pool pool;
Stack stack{pool};
net::MdnsResponder<Stack> mdns{stack, "rto5s-tap"};
net::Dhcpv6Client<Stack> dhcpv6{stack};

void echo(void*, net::TcpConnectionBase& base) noexcept {
    auto& c = static_cast<Stack::TcpConnection&>(base);
    std::array<std::byte, 1460> b{};
    while (c.readable() != 0 && c.writable() != 0) {
        const std::size_t n = c.read(std::span(b).first(std::min({b.size(), c.readable(), c.writable()})));
        c.write(std::span(b).first(n));
    }
    if (c.eof()) {
        c.close();
    }
}
void discard(void*, net::TcpConnectionBase& base) noexcept {
    auto& c = static_cast<Stack::TcpConnection&>(base);
    std::array<std::byte, 1460> b{};
    while (c.read(b) != 0) {
    }
    if (c.eof()) {
        c.close();
    }
}
const net::TcpHandler tcp_echo{nullptr, nullptr, &echo, nullptr, nullptr};
const net::TcpHandler tcp_discard{nullptr, nullptr, &discard, nullptr, nullptr};
const net::UdpHandler udp_echo{nullptr, [](void*, const net::UdpDatagram& d) noexcept {
                                   net::PacketRef p = stack.allocate();
                                   if (p && p->tailroom() >= d.payload.size()) {
                                       p->append(d.payload);
                                       stack.udp_send_on(d.interface, std::move(p), d.source, d.source_port, 7);
                                   }
                               }};

void print_ip(const net::IpAddress& a) {
    const auto t = net::to_text(a);
    std::fwrite(t.chars.data(), 1, t.size, stdout);
}

const net::NetEventHandler events{
    nullptr,
    [](void*, net::InterfaceId, bool up) noexcept { std::printf("link: %s\n", up ? "up" : "down"); },
    nullptr,
    nullptr,
    [](void*, net::InterfaceId, const net::Ipv6Address& a, net::ip6::AddressEvent e) noexcept {
        std::printf("ipv6: ");
        print_ip(net::IpAddress{a});
        std::printf(" %s\n", e == net::ip6::AddressEvent::Added     ? "added"
                             : e == net::ip6::AddressEvent::Removed ? "removed"
                                                                    : "duplicate");
    }};

/// TCP and UDP echo on port 7, TCP discard on port 9, the events on stdout.
struct Echo {
    using NetParts = net::NetPartList<net::TcpListenerSlot, net::TcpListenerSlot, net::UdpSocketSlot, net::EventHandlerSlot>;
    [[nodiscard]] bool start(net::NetGrant<Echo> grant) noexcept {
        const auto listener = grant.part(net::TcpListenerSlot{});
        return stack.subscribe(grant.part(net::EventHandlerSlot{}), events) && stack.tcp().listen(listener, 7, tcp_echo) &&
               stack.tcp().listen(listener, 9, tcp_discard) &&
               stack.udp_bind(grant.part(net::UdpSocketSlot{}), 7, udp_echo);
    }
    void service() noexcept {}
    [[nodiscard]] std::uint32_t next_deadline() const noexcept { return 0; }
} echo_service;

net::NetRuntime runtime{stack, net::service<"echo">(echo_service), net::service<"mdns">(mdns),
                        net::service<"dhcpv6">(dhcpv6)};

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::fprintf(stderr, "usage: net_tap <tap name> [ipv4 address/prefix length]\n");
        return 2;
    }
    std::setvbuf(stdout, nullptr, _IOLBF, 0);
    net::Ipv4Config v4{};
    if (argc > 2) {
        const std::string_view arg = argv[2];
        const auto slash = arg.find('/');
        const auto address = net::parse_ipv4(arg.substr(0, slash));
        const int bits = slash == std::string_view::npos ? 24 : std::atoi(argv[2] + slash + 1);
        if (!address || bits < 1 || bits > 30) {
            std::fprintf(stderr, "net_tap: bad IPv4 address %s\n", argv[2]);
            return 2;
        }
        v4.address = *address;
        v4.netmask = net::Ipv4Address{~std::uint32_t{0} << (32 - bits)};
    }
    static TapDriver driver{pool, argv[1]};
    const net::InterfaceId tap = stack.attach(driver, v4);
    stack.set_random(&random32, nullptr);
    bool started = runtime.start<"echo">() && runtime.start<"mdns">();
    started = started && runtime.start<"dhcpv6">(
        [](void*, net::InterfaceId, const net::Dhcpv6Info& info) noexcept {
            std::printf("dhcpv6: dns ");
            print_ip(net::IpAddress{info.dns[0]});
            std::printf(" sntp ");
            print_ip(net::IpAddress{info.sntp[0]});
            std::printf("\n");
        },
        nullptr);
    if (!started) {
        std::fprintf(stderr, "net_tap: a service did not start\n");
        return 1;
    }
    std::printf("net_tap: %s, nd_trust_unsolicited %d\n", argv[1], TapCfg::nd_trust_unsolicited ? 1 : 0);
    static_cast<void>(tap);
    for (;;) {
        (void)runtime.run_once(now_ms());
        pollfd p{driver.fd(), POLLIN, 0};
        ::poll(&p, 1, 10);  // the services' timers are coarser than 10 ms
    }
}
