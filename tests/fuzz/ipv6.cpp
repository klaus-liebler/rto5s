// SPDX-License-Identifier: MIT
// AFL++ harness: the IPv6 input path (rtos/net/ipv6.hpp) of a dual-stack Stack with the services
// that read IPv6 packets (TCP listener, UDP socket, mDNS, stateless DHCPv6, DNS resolver). The
// stack is brought up first (link-local address after DAD). Input: frames, each
//   control (1 byte)  bit 0: destination := our link-local address
//                     bit 1: fix the upper-layer checksum (ICMPv6, UDP, TCP behind the
//                            extension headers; AFL++ cannot compute checksums)
//                     bits 2..7: advance the clock by n * 250 ms first
//   length (2 bytes, big endian), then that many bytes of IPv6 packet (header included).
// The Ethernet header is added: to the multicast MAC of a multicast destination, else to ours.
#include <algorithm>
#include <array>
#include <cstring>
#include <deque>
#include <vector>

#include "net_grant.hpp"
#include "fuzz_main.hpp"
#include "rtos/net/checksum.hpp"
#include "rtos/net/dhcpv6.hpp"
#include "rtos/net/dns_resolver.hpp"
#include "rtos/net/mdns.hpp"
#include "rtos/net/stack.hpp"

namespace net = rtos::net;

namespace {

constexpr net::MacAddress device_mac = net::MacAddress::from(0x02, 0, 0, 0, 0, 0x02);
constexpr net::MacAddress peer_mac = net::MacAddress::from(0x02, 0, 0, 0, 0, 0x01);

struct Cfg : net::DefaultStackConfig {
    static constexpr bool ipv6 = true;
};
using Pool = net::PacketPool<32>;
using Stack = net::Stack<Pool, Cfg>;

struct Driver {
    std::deque<net::PacketRef> rx;
    net::MacAddress mac() const noexcept { return device_mac; }
    bool link_up() const noexcept { return true; }
    bool transmit(net::PacketRef) noexcept { return true; }  // sent and done at once
    net::PacketRef receive() noexcept {
        if (rx.empty()) {
            return {};
        }
        net::PacketRef f = std::move(rx.front());
        rx.pop_front();
        return f;
    }
};

/// The upper-layer header behind the extension headers: its offset and protocol (0: none).
std::pair<std::size_t, std::uint8_t> upper_layer(std::span<const std::byte> p) {
    std::uint8_t next = std::to_integer<std::uint8_t>(p[6]);
    std::size_t at = 40;
    for (int n = 0; n < 8 && at + 8 <= p.size(); ++n) {
        switch (next) {
            case net::ip6::hop_by_hop:
            case net::ip6::destination_options:
            case net::ip6::routing:
                next = std::to_integer<std::uint8_t>(p[at]);
                at += (std::to_integer<std::size_t>(p[at + 1]) + 1) * 8;
                continue;
            case net::ip6::fragment:
                if ((net::load_be16(p.data() + at + 2) & 0xFFF8) != 0) {
                    return {0, 0};
                }
                next = std::to_integer<std::uint8_t>(p[at]);
                at += 8;
                continue;
            default: break;
        }
        break;
    }
    if (at > p.size() || (next != net::ip6::icmp && next != net::ip6::udp && next != net::ip6::tcp)) {
        return {0, 0};
    }
    return {at, next};
}

void fix_checksum(std::span<std::byte> p) {
    const auto [at, protocol] = upper_layer(p);
    const std::size_t field = protocol == net::ip6::icmp ? 2 : protocol == net::ip6::udp ? 6 : 16;
    if (protocol == 0 || at + field + 2 > p.size()) {
        return;
    }
    const auto l4 = p.subspan(at);
    net::store_be16(l4.data() + field, 0);
    const auto src = net::Ipv6Address::load(p.data() + 8), dst = net::Ipv6Address::load(p.data() + 24);
    const std::uint16_t sum = net::checksum_finish(
        net::checksum_add(l4, net::pseudo_header_sum(net::IpAddress{src}, net::IpAddress{dst}, protocol, l4.size())));
    net::store_be16(l4.data() + field, sum);
}

}  // namespace

void fuzz_one(std::span<const std::uint8_t> input) {
    Pool pool;
    Driver driver;
    Stack stack{pool};
    const net::InterfaceId eth =
        stack.attach(driver, net::Ipv4Config{net::Ipv4Address::from(192, 168, 77, 2),
                                             net::Ipv4Address::from(255, 255, 255, 0), {}});
    std::uint32_t seed = 1;
    stack.set_random([](void* s) noexcept -> std::uint32_t {
        auto& x = *static_cast<std::uint32_t*>(s);
        x = x * 1664525u + 1013904223u;
        return x;
    }, &seed);

    net::TcpHandler tcp_handler{nullptr, nullptr, [](void*, net::TcpConnectionBase& c) noexcept {
                                    std::array<std::byte, 256> b{};
                                    while (c.read(b) != 0) {
                                    }
                                }, nullptr, nullptr};
    bool ok = stack.tcp().listen(granted(net::TcpListenerSlot{}), 80, tcp_handler);
    net::UdpHandler udp_handler{nullptr, [](void*, const net::UdpDatagram&) noexcept {}};
    ok &= stack.udp_bind(granted(net::UdpSocketSlot{}), 5000, udp_handler);
    net::MdnsResponder<Stack> mdns{stack, "fcu"};
    ok &= mdns.start(granted(mdns));
    net::Dhcpv6Client<Stack> dhcpv6{stack};
    ok &= dhcpv6.start(granted(dhcpv6), nullptr, nullptr);
    contract_assert(ok);
    net::DnsResolver<Stack> dns{stack};
    dns.start(granted(dns));
    const std::array<net::IpAddress, 1> servers{net::IpAddress{net::Ipv6Address::from(0xfe80, 0, 0, 0, 0, 0, 0, 1)}};
    dns.set_servers(servers);

    std::uint32_t now = 1000;
    const auto poll = [&](std::uint32_t advance) {
        now += advance;
        stack.poll(now);
        mdns.service();
        dhcpv6.service();
        dns.service();
    };
    for (int i = 0; i < 12; ++i) {
        poll(1000);
    }
    const net::Ipv6Address ll = stack.ipv6().link_local(eth);
    (void)dns.resolve("host.example", [](void*, std::string_view, std::optional<net::IpAddress>) noexcept {}, nullptr);

    std::size_t pos = 0;
    while (pos + 3 <= input.size()) {
        const std::uint8_t control = input[pos];
        const std::size_t length = (std::size_t{input[pos + 1]} << 8) | input[pos + 2];
        pos += 3;
        if (length < 40 || length > net::PacketBuffer::capacity - 14 || pos + length > input.size()) {
            break;
        }
        std::vector<std::byte> packet(length);
        std::memcpy(packet.data(), input.data() + pos, length);
        pos += length;
        if ((control & 1) != 0) {
            ll.store(packet.data() + 24);
        }
        if ((control & 2) != 0) {
            fix_checksum(packet);
        }
        poll((control >> 2) * 250u);
        net::PacketRef f = pool.allocate(0);
        if (!f) {
            break;
        }
        std::byte* h = f->append(14);
        const auto dst = net::Ipv6Address::load(packet.data() + 24);
        (dst.is_multicast() ? dst.multicast_mac() : device_mac).store(h);
        peer_mac.store(h + 6);
        net::store_be16(h + 12, net::ethertype_ipv6);
        f->append(packet);
        driver.rx.push_back(std::move(f));
        poll(0);
    }
    poll(61'000);  // reassembly timeouts, retransmissions
}
