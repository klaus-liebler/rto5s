// SPDX-License-Identifier: MIT
//
// IPv6 (docs/ipv6.md). The address tests follow RFC 4291 2.2 (text input) and RFC 5952
// (canonical text output, with its examples).
#include <gtest/gtest.h>

#include <algorithm>
#include <cstring>
#include <optional>
#include <string_view>
#include <vector>

#include "net_grant.hpp"
#include "rtos/net/address.hpp"
#include "rtos/net/checksum.hpp"
#include "rtos/net/dhcpv6.hpp"
#include "rtos/net/dns_resolver.hpp"
#include "rtos/net/mdns.hpp"
#include "net_fixture.hpp"

namespace {

using namespace rtos::net;
using namespace std::string_view_literals;

std::string_view text(const Ipv6Address& a) {
    static IpText t;
    t = to_text(a);
    return t.view();
}

// The canonical form in, the same form out (RFC 5952 section 4 and its examples).
TEST(Ipv6Address, RoundTripsCanonicalText) {
    for (const auto s : {"::"sv, "::1"sv, "1::"sv, "2001:db8::1"sv, "2001:db8::2:1"sv, "2001:db8:0:1:1:1:1:1"sv,
                         "2001:0:0:1::1"sv, "2001:db8::1:0:0:1"sv, "fe80::1:2:3:4"sv, "ff02::1:ff00:1"sv,
                         "1:2:3:4:5:6:7:8"sv, "::ffff:192.0.2.1"sv}) {
        const auto a = parse_ipv6(s);
        ASSERT_TRUE(a) << s;
        EXPECT_EQ(text(*a), s);
    }
}

TEST(Ipv6Address, CanonicalizesRfc5952Examples) {
    const auto canon = [](std::string_view s) {
        const auto a = parse_ipv6(s);
        return a ? std::string(text(*a)) : std::string("invalid");
    };
    EXPECT_EQ(canon("2001:0db8:0000:0000:0000:0000:0000:0001"), "2001:db8::1");  // 4.1 leading zeros
    EXPECT_EQ(canon("2001:db8:0:0:0:0:2:1"), "2001:db8::2:1");                  // 4.2.1 as much as possible
    EXPECT_EQ(canon("2001:db8:0000:1:1:1:1:1"), "2001:db8:0:1:1:1:1:1");           // 4.2.2 not one group
    EXPECT_EQ(canon("2001:0:0:1:0:0:0:1"), "2001:0:0:1::1");                    // 4.2.3 the longest run
    EXPECT_EQ(canon("2001:db8:0:0:1:0:0:1"), "2001:db8::1:0:0:1");              // 4.2.3 the first of equal
    EXPECT_EQ(canon("2001:DB8::AbCd"), "2001:db8::abcd");                       // 4.3 lower case
    EXPECT_EQ(canon("0:0:0:0:0:ffff:c000:0201"), "::ffff:192.0.2.1");           // 5 v4-mapped
    EXPECT_EQ(canon("::192.0.2.1"), "::c000:201");                               // deprecated compatible form
    EXPECT_EQ(canon("1:2:3:4:5:6:7::"), "1:2:3:4:5:6:7:0");                     // 4.2.2: "::" never for one group
    EXPECT_EQ(canon("::2:3:4:5:6:7:8"), "0:2:3:4:5:6:7:8");
}

TEST(Ipv6Address, RejectsMalformedText) {
    for (const auto s : {""sv, ":"sv, ":::"sv, ":1"sv, "1:"sv, "1::2::3"sv, "1:::2"sv, "12345::"sv, "g::"sv,
                         "1:2:3:4:5:6:7:8:9"sv, "1:2:3:4:5:6:7"sv, "1:2:3:4:5:6:7:8::"sv, "2001:db8::0:1:1:1:1:1"sv, "::1.2.3"sv,
                         "::1.2.3.4.5"sv, "1.2.3.4"sv, "::1.2.3.4:5"sv, "1:2:3:4:5:6:7:1.2.3.4"sv, "fe80::1%1"sv,
                         " ::1"sv}) {
        EXPECT_FALSE(parse_ipv6(s)) << s;
    }
}

TEST(Ipv6Address, ClassifiesScopes) {
    EXPECT_TRUE(parse_ipv6("fe80::1")->is_link_local());
    EXPECT_TRUE(parse_ipv6("febf::1")->is_link_local());
    EXPECT_FALSE(parse_ipv6("fec0::1")->is_link_local());
    EXPECT_TRUE(parse_ipv6("fd12::1")->is_unique_local());
    EXPECT_FALSE(parse_ipv6("2001:db8::1")->is_unique_local());
    EXPECT_TRUE(Ipv6Address::all_nodes().is_multicast());
    EXPECT_EQ(Ipv6Address::all_nodes().multicast_scope(), 2);
    EXPECT_EQ(parse_ipv6("ff05::2")->multicast_scope(), 5);
    EXPECT_TRUE(Ipv6Address::any().is_unspecified());
    EXPECT_TRUE(Ipv6Address::loopback().is_loopback());
}

// RFC 4291 2.7.1 and RFC 2464 7.
TEST(Ipv6Address, SolicitedNodeGroupAndMulticastMac) {
    const auto a = *parse_ipv6("2001:db8::abcd:1234:5678");
    EXPECT_EQ(text(a.solicited_node()), "ff02::1:ff34:5678");
    EXPECT_EQ(a.solicited_node().multicast_mac(), MacAddress::from(0x33, 0x33, 0xFF, 0x34, 0x56, 0x78));
}

TEST(Ipv6Address, ComparesPrefixes) {
    const auto a = *parse_ipv6("2001:db8:aaaa:bbbb::1");
    const auto b = *parse_ipv6("2001:db8:aaaa:bbbf::2");
    EXPECT_TRUE(a.same_prefix(b, 48));
    EXPECT_TRUE(a.same_prefix(b, 61));
    EXPECT_FALSE(a.same_prefix(b, 62));
    EXPECT_TRUE(a.same_prefix(b, 0));
    EXPECT_TRUE(a.same_prefix(a, 128));
    EXPECT_FALSE(a.same_prefix(b, 128));
}

// IPv4 as v4-mapped IPv6: one type for both families, and the text of each family.
TEST(IpAddress, HoldsBothFamilies) {
    const IpAddress v4 = Ipv4Address::from(192, 168, 1, 2);
    EXPECT_TRUE(v4.is_v4());
    EXPECT_EQ(v4.v4(), Ipv4Address::from(192, 168, 1, 2));
    EXPECT_EQ(to_text(v4).view(), "192.168.1.2");
    EXPECT_EQ(to_text(v4.v6()).view(), "::ffff:192.168.1.2");

    const IpAddress v6 = *parse_ipv6("fe80::1");
    EXPECT_TRUE(v6.is_v6());
    EXPECT_EQ(v6.v4(), Ipv4Address::any());
    EXPECT_EQ(to_text(v6).view(), "fe80::1");
    EXPECT_NE(v4, v6);

    EXPECT_TRUE(IpAddress{}.is_unspecified());
    EXPECT_TRUE(IpAddress{Ipv4Address::any()}.is_unspecified());
    EXPECT_TRUE(IpAddress{Ipv4Address::from(224, 0, 0, 251)}.is_multicast());
    EXPECT_TRUE(IpAddress{Ipv6Address::all_nodes()}.is_multicast());

    EXPECT_EQ(parse_ip("10.0.0.1"), IpAddress{Ipv4Address::from(10, 0, 0, 1)});
    EXPECT_EQ(parse_ip("::1"), IpAddress{Ipv6Address::loopback()});
    EXPECT_FALSE(parse_ip("fcu.local"));
}

TEST(IpAddress, ParsesAndFormatsAtCompileTime) {
    static_assert(parse_ipv6("2001:db8::1") == Ipv6Address::from(0x2001, 0xdb8, 0, 0, 0, 0, 0, 1));
    static_assert(to_text(Ipv6Address::from(0x2001, 0xdb8, 0, 0, 1, 0, 0, 1)).view() == "2001:db8::1:0:0:1");
    static_assert(IpAddress{Ipv4Address::from(1, 2, 3, 4)}.is_v4());
}

// The pseudo header: the IPv4 form (RFC 793) for IPv4, the IPv6 form (RFC 8200 8.1) else.
TEST(PseudoHeader, SumsTheFamilysForm) {
    const Ipv4Address s4 = Ipv4Address::from(192, 168, 1, 2), d4 = Ipv4Address::from(10, 0, 0, 1);
    EXPECT_EQ(pseudo_header_sum(s4, d4, 6, 40),
              (s4.value >> 16) + (s4.value & 0xFFFF) + (d4.value >> 16) + (d4.value & 0xFFFF) + 6u + 40u);
    // A UDP datagram from scapy: IPv6(src="fe80::1", dst="fe80::2")/UDP(sport=1234, dport=5678)/b"abc",
    // checksum 0x2371 as scapy 2.x computes it.
    const Ipv6Address s6 = *parse_ipv6("fe80::1"), d6 = *parse_ipv6("fe80::2");
    const std::byte udp[] = {std::byte{0x04}, std::byte{0xd2}, std::byte{0x16}, std::byte{0x2e}, std::byte{0x00},
                             std::byte{0x0b}, std::byte{0x00}, std::byte{0x00}, std::byte{'a'},  std::byte{'b'},
                             std::byte{'c'}};
    EXPECT_EQ(checksum_finish(checksum_add(udp, pseudo_header_sum(s6, d6, 17, sizeof udp))), 0x2371);
}

// ---- the IPv6 layer ------------------------------------------------------------------------

struct Ipv6Cfg : DefaultStackConfig {
    static constexpr bool ipv6 = true;
};
struct TrustingCfg : Ipv6Cfg {
    static constexpr bool nd_trust_unsolicited = true;
};

const Ipv6Address peer_ll = *parse_ipv6("fe80::1");

/// A frame the stack sent, parsed as IPv6 (a Hop-by-Hop header is skipped).
struct Frame6 {
    std::vector<std::byte> bytes;
    MacAddress dst_mac() const { return MacAddress::load(bytes.data()); }
    std::uint16_t ethertype() const { return load_be16(bytes.data() + 12); }
    const std::byte* ip() const { return bytes.data() + 14; }
    Ipv6Address src() const { return Ipv6Address::load(ip() + 8); }
    Ipv6Address dst() const { return Ipv6Address::load(ip() + 24); }
    std::uint8_t hop_limit() const { return std::to_integer<std::uint8_t>(ip()[7]); }
    std::uint8_t first_header() const { return std::to_integer<std::uint8_t>(ip()[6]); }
    std::size_t ext() const { return first_header() == ip6::hop_by_hop ? 8 : 0; }
    std::uint8_t next_header() const {
        return ext() != 0 ? std::to_integer<std::uint8_t>(ip()[40]) : first_header();
    }
    const std::byte* l4() const { return ip() + 40 + ext(); }
    std::size_t l4_size() const { return load_be16(ip() + 4) - ext(); }
    std::uint8_t icmp_type() const { return std::to_integer<std::uint8_t>(l4()[0]); }
    std::uint8_t icmp_code() const { return std::to_integer<std::uint8_t>(l4()[1]); }
    bool icmp(std::uint8_t type) const {
        return ethertype() == ethertype_ipv6 && next_header() == ip6::icmp && icmp_type() == type;
    }
    bool checksum_ok() const {
        return checksum_finish(checksum_add({l4(), l4_size()}, pseudo_header_sum(src(), dst(), next_header(), l4_size()))) == 0;
    }
};

template <class Cfg>
class Ipv6StackTest : public ::testing::Test {
protected:
    using S = Stack<test::TestPool, Cfg>;
    test::TestPool pool;
    test::MockDriver driver;
    S stack{pool};
    InterfaceId eth = stack.attach(driver, Ipv4Config{test::device_ip, Ipv4Address::from(255, 255, 255, 0), {}});
    std::uint32_t now = 1000;
    std::vector<std::pair<Ipv6Address, ip6::AddressEvent>> events;
    NetEventHandler handler{this, nullptr, nullptr, nullptr,
                            [](void* self, InterfaceId, const Ipv6Address& a, ip6::AddressEvent e) noexcept {
                                static_cast<Ipv6StackTest*>(self)->events.emplace_back(a, e);
                            }};
    Ipv6Address ll{};  ///< our link-local address after bring_up()

    void SetUp() override {
        stack.set_random([](void*) noexcept -> std::uint32_t { return 100000; }, nullptr);  // delays: 900 ms
        ASSERT_TRUE(stack.subscribe(granted(EventHandlerSlot{}), handler));
    }

    void poll(std::uint32_t advance_ms = 0) {
        now += advance_ms;
        stack.poll(now);
    }

    /// The frames sent since the last call, without ARP (the gratuitous ARP for the IPv4 address at
    /// link-up is not the subject here).
    std::vector<Frame6> sent() {
        std::vector<Frame6> out;
        for (auto& p : driver.tx) {
            if (p->size() >= 14 && load_be16(p->data() + 12) == ethertype_arp) {
                continue;
            }
            out.push_back({std::vector<std::byte>(p->data(), p->data() + p->size())});
        }
        driver.complete_tx();
        return out;
    }

    /// Link up, DAD of the link-local address passed, the unsolicited MLD reports and the
    /// router solicitations sent (no router answers).
    void bring_up() {
        poll();
        for (int i = 0; i < 12; ++i) {
            poll(1000);
        }
        ll = stack.ipv6().link_local(eth);
        ASSERT_FALSE(ll.is_unspecified());
        (void)sent();
    }

    void deliver(PacketRef f) {
        driver.rx.push_back(std::move(f));
        poll();
    }

    /// An IPv6 packet from the peer: `headers` are extension headers (their next header
    /// bytes already set), `next` names the first header after the IPv6 header.
    PacketRef ipv6(std::uint8_t next, std::span<const std::byte> payload, Ipv6Address dst, Ipv6Address src = peer_ll,
                   std::uint8_t hop_limit = 64, MacAddress from = test::peer_mac) {
        std::vector<std::byte> ip(40 + payload.size());
        store_be32(ip.data(), 0x6000'0000u);
        store_be16(ip.data() + 4, static_cast<std::uint16_t>(payload.size()));
        ip[6] = std::byte{next};
        ip[7] = std::byte{hop_limit};
        src.store(ip.data() + 8);
        dst.store(ip.data() + 24);
        std::memcpy(ip.data() + 40, payload.data(), payload.size());
        PacketRef p = pool.allocate(0);
        std::byte* h = p->append(14);
        (dst.is_multicast() ? dst.multicast_mac() : test::device_mac).store(h);
        from.store(h + 6);
        store_be16(h + 12, ethertype_ipv6);
        p->append(ip);
        return p;
    }

    /// ICMPv6 message (type, code, body after the 4-byte header) with its checksum.
    static std::vector<std::byte> icmp(std::uint8_t type, std::uint8_t code, std::span<const std::byte> body,
                                       const Ipv6Address& src, const Ipv6Address& dst) {
        std::vector<std::byte> m(4 + body.size());
        m[0] = std::byte{type};
        m[1] = std::byte{code};
        std::memcpy(m.data() + 4, body.data(), body.size());
        store_be16(m.data() + 2, checksum_finish(checksum_add(m, pseudo_header_sum(src, dst, ip6::icmp, m.size()))));
        return m;
    }

    PacketRef echo_request(Ipv6Address dst, std::string_view data = "ping", Ipv6Address src = peer_ll) {
        std::vector<std::byte> body(4 + data.size());
        store_be16(body.data(), 0x1234);
        store_be16(body.data() + 2, 7);
        std::memcpy(body.data() + 4, data.data(), data.size());
        return ipv6(ip6::icmp, icmp(ip6::echo_request, 0, body, src, dst), dst, src);
    }

    /// NS for `target` (src :: = DAD probe, no option).
    PacketRef ns(const Ipv6Address& target, Ipv6Address src = peer_ll, std::optional<Ipv6Address> dst = std::nullopt,
                 MacAddress lladdr = test::peer_mac) {
        const Ipv6Address to = dst.value_or(target.solicited_node());
        std::vector<std::byte> body(src.is_unspecified() ? 20 : 28);
        target.store(body.data() + 4);
        if (!src.is_unspecified()) {
            body[20] = std::byte{ip6::opt_source_lladdr};
            body[21] = std::byte{1};
            lladdr.store(body.data() + 22);
        }
        return ipv6(ip6::icmp, icmp(ip6::neighbor_solicitation, 0, body, src, to), to, src, 255, lladdr);
    }

    PacketRef na(const Ipv6Address& target, std::uint8_t flags, Ipv6Address dst, MacAddress lladdr = test::peer_mac,
                 Ipv6Address src = peer_ll) {
        std::vector<std::byte> body(28);
        body[0] = std::byte{flags};
        target.store(body.data() + 4);
        body[20] = std::byte{ip6::opt_target_lladdr};
        body[21] = std::byte{1};
        lladdr.store(body.data() + 22);
        return ipv6(ip6::icmp, icmp(ip6::neighbor_advertisement, 0, body, src, dst), dst, src, 255, lladdr);
    }

    /// Let the stack resolve the peer: it sends an NS, the peer answers (solicited).
    void answer_ns(const std::vector<Frame6>& frames, const Ipv6Address& who = peer_ll,
                   MacAddress mac = test::peer_mac) {
        for (const auto& f : frames) {
            if (f.icmp(ip6::neighbor_solicitation) && Ipv6Address::load(f.l4() + 8) == who) {
                deliver(na(who, ip6::na_solicited | ip6::na_override, f.src(), mac, who));
                return;
            }
        }
        ADD_FAILURE() << "no NS for the peer";
    }

    static std::optional<Frame6> find(const std::vector<Frame6>& frames, std::uint8_t icmp_type) {
        for (const auto& f : frames) {
            if (f.icmp(icmp_type)) {
                return f;
            }
        }
        return std::nullopt;
    }
};

using Ipv6Stack = Ipv6StackTest<Ipv6Cfg>;
using Ipv6Trusting = Ipv6StackTest<TrustingCfg>;
struct NoDadCfg : Ipv6Cfg {
    static constexpr std::uint8_t ipv6_dad_transmits = 0;  // rto5s_config::net::ipv6_dad_transmits
};
using Ipv6NoDad = Ipv6StackTest<NoDadCfg>;

// DupAddrDetectTransmits 0 (RFC 4862 5.4: no DAD): the link-local address is usable at the first
// pass after link-up, without a neighbor solicitation and without the random delay.
TEST_F(Ipv6NoDad, LinkLocalAddressWithoutDad) {
    poll();
    poll();
    EXPECT_FALSE(stack.ipv6().link_local(eth).is_unspecified());
    for (const auto& f : sent()) {
        EXPECT_FALSE(f.icmp(ip6::neighbor_solicitation) && f.src().is_unspecified()) << "no DAD probe";
    }
}


// RFC 4862 5.3/5.4, RFC 7217, RFC 3810: at link-up a link-local address with a stable opaque
// identifier is made, its solicited-node group reported, and it is used once DAD has passed.
TEST_F(Ipv6Stack, LinkLocalAddressAfterDad) {
    poll();
    std::array<Ipv6Stack::S::Ipv6Layer::AddressInfo, 4> addrs{};
    ASSERT_EQ(stack.ipv6().addresses(eth, addrs), 1u);
    const Ipv6Address tentative = addrs[0].address;
    EXPECT_TRUE(tentative.is_link_local());
    EXPECT_EQ(addrs[0].state, Ipv6Stack::S::Ipv6Layer::AddressState::Tentative);
    EXPECT_TRUE(stack.ipv6().link_local(eth).is_unspecified());
    // Not EUI-64 (RFC 8064): no ff:fe in the middle of the identifier.
    EXPECT_FALSE(tentative.octets[11] == 0xFF && tentative.octets[12] == 0xFE);
    EXPECT_TRUE(sent().empty()) << "DAD waits a random delay first";

    poll(1000);
    const auto frames = sent();
    const auto probe = find(frames, ip6::neighbor_solicitation);
    ASSERT_TRUE(probe);
    EXPECT_TRUE(probe->src().is_unspecified());
    EXPECT_EQ(probe->dst(), tentative.solicited_node());
    EXPECT_EQ(probe->dst_mac(), tentative.solicited_node().multicast_mac());
    EXPECT_EQ(probe->hop_limit(), 255);
    EXPECT_EQ(Ipv6Address::load(probe->l4() + 8), tentative);
    EXPECT_EQ(probe->l4_size(), 24u) << "a DAD probe has no source link-layer option";
    EXPECT_TRUE(probe->checksum_ok());
    const auto report = find(frames, ip6::mld_report_v2);
    ASSERT_TRUE(report);
    EXPECT_EQ(report->first_header(), ip6::hop_by_hop) << "Router Alert";
    EXPECT_EQ(report->hop_limit(), 1);
    EXPECT_EQ(report->dst(), ip6::all_mldv2_routers);
    EXPECT_EQ(Ipv6Address::load(report->l4() + 12), tentative.solicited_node());
    EXPECT_TRUE(report->checksum_ok());

    poll(1000);
    EXPECT_EQ(stack.ipv6().link_local(eth), tentative);
    ASSERT_EQ(events.size(), 1u);
    EXPECT_EQ(events[0].second, ip6::AddressEvent::Added);

    // Stable: the same interface and secret give the same identifier again.
    test::TestPool pool2;
    test::MockDriver driver2;
    S other{pool2};
    other.attach(driver2);
    other.set_random([](void*) noexcept -> std::uint32_t { return 100000; }, nullptr);
    other.poll(1000);
    std::array<Ipv6Stack::S::Ipv6Layer::AddressInfo, 4> again{};
    ASSERT_EQ(other.ipv6().addresses(0, again), 1u);
    EXPECT_EQ(again[0].address, tentative);
}

// RFC 4862 5.4.5, RFC 7217 5: a duplicate link-local address is given up and made again
// with the next DAD counter - from an NA for it or a concurrent probe (NS from ::).
TEST_F(Ipv6Stack, DuplicateLinkLocalIsRegenerated) {
    poll();
    std::array<Ipv6Stack::S::Ipv6Layer::AddressInfo, 4> addrs{};
    ASSERT_EQ(stack.ipv6().addresses(eth, addrs), 1u);
    const Ipv6Address first = addrs[0].address;
    deliver(na(first, ip6::na_override, Ipv6Address::all_nodes(), MacAddress::from(2, 9, 9, 9, 9, 9)));
    ASSERT_EQ(events.size(), 1u);
    EXPECT_EQ(events[0], std::pair(first, ip6::AddressEvent::Duplicate));
    ASSERT_EQ(stack.ipv6().addresses(eth, addrs), 1u);
    const Ipv6Address second = addrs[0].address;
    EXPECT_NE(second, first);
    EXPECT_TRUE(second.is_link_local());

    deliver(ns(second, Ipv6Address::any()));
    ASSERT_EQ(stack.ipv6().addresses(eth, addrs), 1u);
    EXPECT_NE(addrs[0].address, second);
    EXPECT_EQ(stack.ipv6().stats().dad_failures, 2u);
    poll(1000);
    poll(1000);
    EXPECT_EQ(stack.ipv6().link_local(eth), addrs[0].address);
}

// A DAD probe for an address we use is answered to all nodes (RFC 4861 7.2.4, RFC 4862 5.4.3).
TEST_F(Ipv6Stack, DefendsAddressAgainstDadProbe) {
    bring_up();
    deliver(ns(ll, Ipv6Address::any()));
    const auto frames = sent();
    const auto adv = find(frames, ip6::neighbor_advertisement);
    ASSERT_TRUE(adv);
    EXPECT_EQ(adv->dst(), Ipv6Address::all_nodes());
    EXPECT_EQ(std::to_integer<std::uint8_t>(adv->l4()[4]), ip6::na_override) << "not solicited";
    EXPECT_EQ(stack.ipv6().link_local(eth), ll);
}

// RFC 4861 7.2.4: a solicitation is answered with a solicited NA carrying our link-layer
// address, straight to the solicitor's; the hardened cache keeps no entry for the solicitor.
TEST_F(Ipv6Stack, AnswersNeighborSolicitation) {
    bring_up();
    deliver(ns(ll));
    const auto frames = sent();
    ASSERT_EQ(frames.size(), 1u);
    const Frame6& f = frames[0];
    ASSERT_TRUE(f.icmp(ip6::neighbor_advertisement));
    EXPECT_EQ(f.dst_mac(), test::peer_mac);
    EXPECT_EQ(f.src(), ll);
    EXPECT_EQ(f.dst(), peer_ll);
    EXPECT_EQ(f.hop_limit(), 255);
    EXPECT_EQ(std::to_integer<std::uint8_t>(f.l4()[4]), ip6::na_solicited | ip6::na_override);
    EXPECT_EQ(Ipv6Address::load(f.l4() + 8), ll);
    EXPECT_EQ(f.l4()[24], std::byte{ip6::opt_target_lladdr});
    EXPECT_EQ(MacAddress::load(f.l4() + 26), test::device_mac);
    EXPECT_TRUE(f.checksum_ok());
    EXPECT_EQ(stack.ipv6().neighbor_state(eth, peer_ll), Ipv6Stack::S::Ipv6Layer::NeighborState::Free);
}

TEST_F(Ipv6Trusting, SolicitationCreatesStaleEntry) {
    bring_up();
    deliver(ns(ll));
    EXPECT_EQ(stack.ipv6().neighbor_state(eth, peer_ll), Ipv6Trusting::S::Ipv6Layer::NeighborState::Stale);
}

// RFC 4861 7.1.1: an NS with a hop limit below 255 may come from off-link: ignored.
TEST_F(Ipv6Stack, IgnoresNeighborSolicitationFromOffLink) {
    bring_up();
    PacketRef p = ns(ll);
    p->data()[14 + 7] = std::byte{254};
    deliver(std::move(p));
    EXPECT_TRUE(sent().empty());
}

// RFC 4443 4.2 and RFC 4861 7.2.2: a ping is answered once the peer is resolved (the reply
// waits in the INCOMPLETE entry).
TEST_F(Ipv6Stack, AnswersEchoAfterResolvingThePeer) {
    bring_up();
    deliver(echo_request(ll, "hello"));
    auto frames = sent();
    ASSERT_EQ(frames.size(), 1u);
    EXPECT_TRUE(frames[0].icmp(ip6::neighbor_solicitation));
    EXPECT_EQ(frames[0].dst(), peer_ll.solicited_node());
    EXPECT_EQ(frames[0].l4_size(), 32u) << "with source link-layer option";
    EXPECT_EQ(stack.ipv6().neighbor_state(eth, peer_ll), Ipv6Stack::S::Ipv6Layer::NeighborState::Incomplete);
    answer_ns(frames);
    frames = sent();
    ASSERT_EQ(frames.size(), 1u);
    const Frame6& reply = frames[0];
    ASSERT_TRUE(reply.icmp(ip6::echo_reply));
    EXPECT_EQ(reply.dst_mac(), test::peer_mac);
    EXPECT_EQ(reply.src(), ll);
    EXPECT_EQ(reply.dst(), peer_ll);
    EXPECT_EQ(load_be16(reply.l4() + 4), 0x1234);
    EXPECT_EQ(std::string_view(reinterpret_cast<const char*>(reply.l4() + 8), 5), "hello");
    EXPECT_TRUE(reply.checksum_ok());
    EXPECT_EQ(stack.ipv6().neighbor_state(eth, peer_ll), Ipv6Stack::S::Ipv6Layer::NeighborState::Reachable);

    // A ping to all nodes is answered from our unicast address.
    deliver(echo_request(Ipv6Address::all_nodes()));
    frames = sent();
    ASSERT_EQ(frames.size(), 1u);
    EXPECT_TRUE(frames[0].icmp(ip6::echo_reply));
    EXPECT_EQ(frames[0].src(), ll);
}

// A full neighbor cache gives up its oldest unconfirmed entry, not always the same slot.
// Combination: a flood from random sources (ipv6toolkit tcp6 SYN flood: every SYN-ACK needs a
// resolution) keeps the cache full of INCOMPLETE entries, eviction always took the first
// entry, and a real peer's fresh INCOMPLETE entry sat in it - the next flood packet evicted it
// with its parked reply before the peer's advertisement came.
TEST_F(Ipv6Stack, NeighborCacheEvictsOldestUnconfirmed) {
    bring_up();
    const auto peer = [](std::uint16_t n) { return Ipv6Address::from(0xfe80, 0, 0, 0, 0, 0, 0x100, n); };
    for (std::uint16_t n = 0; n < 8; ++n) {  // the default cache: 8 entries
        deliver(echo_request(ll, "flood", peer(n)));
        poll(10);
    }
    const Ipv6Address real = peer(100);
    deliver(echo_request(ll, "real", real));
    poll(10);
    deliver(echo_request(ll, "flood", peer(8)));  // one more from the flood
    (void)sent();
    EXPECT_EQ(stack.ipv6().neighbor_state(eth, real), Ipv6Stack::S::Ipv6Layer::NeighborState::Incomplete);
    deliver(na(real, ip6::na_solicited | ip6::na_override, ll, test::peer_mac, real));
    const auto reply = find(sent(), ip6::echo_reply);
    ASSERT_TRUE(reply) << "the parked reply goes out";
    EXPECT_EQ(reply->dst(), real);
}

// RFC 4861 7.3.3, Appendix C: REACHABLE -> STALE after ReachableTime, DELAY on the next
// packet, PROBE (unicast NS) after DELAY_FIRST_PROBE_TIME, gone after MAX_UNICAST_SOLICIT.
TEST_F(Ipv6Stack, NeighborUnreachabilityDetection) {
    using St = Ipv6Stack::S::Ipv6Layer::NeighborState;
    bring_up();
    deliver(echo_request(ll));
    answer_ns(sent());
    (void)sent();
    poll(30'001);
    EXPECT_EQ(stack.ipv6().neighbor_state(eth, peer_ll), St::Stale);
    deliver(echo_request(ll));
    ASSERT_EQ(sent().size(), 1u) << "sent at once to the STALE address";
    EXPECT_EQ(stack.ipv6().neighbor_state(eth, peer_ll), St::Delay);
    poll(5000);
    auto frames = sent();
    ASSERT_EQ(frames.size(), 1u);
    EXPECT_TRUE(frames[0].icmp(ip6::neighbor_solicitation));
    EXPECT_EQ(frames[0].dst(), peer_ll) << "unicast probe";
    EXPECT_EQ(frames[0].dst_mac(), test::peer_mac);
    EXPECT_EQ(stack.ipv6().neighbor_state(eth, peer_ll), St::Probe);
    poll(1000);
    poll(1000);
    EXPECT_EQ(sent().size(), 2u);
    poll(1000);
    EXPECT_EQ(stack.ipv6().neighbor_state(eth, peer_ll), St::Free);
}

// Hardened cache: an unsolicited NA with the override flag does not redirect the peer's
// traffic (with nd_trust_unsolicited it does, as RFC 4861 7.2.5 says).
TEST_F(Ipv6Stack, UnsolicitedAdvertisementDoesNotOverride) {
    bring_up();
    deliver(echo_request(ll));
    answer_ns(sent());
    (void)sent();
    const MacAddress attacker = MacAddress::from(0x02, 0xBA, 0xD0, 0, 0, 1);
    deliver(na(peer_ll, ip6::na_override, Ipv6Address::all_nodes(), attacker));
    EXPECT_EQ(stack.ipv6().stats().nd_ignored, 1u);
    deliver(echo_request(ll));
    const auto frames = sent();
    ASSERT_EQ(frames.size(), 1u);
    EXPECT_EQ(frames[0].dst_mac(), test::peer_mac);
}

TEST_F(Ipv6Trusting, UnsolicitedAdvertisementOverrides) {
    bring_up();
    deliver(echo_request(ll));
    answer_ns(sent());
    (void)sent();
    const MacAddress moved = MacAddress::from(0x02, 0x11, 0x22, 0, 0, 1);
    deliver(na(peer_ll, ip6::na_override, Ipv6Address::all_nodes(), moved));
    deliver(echo_request(ll));
    const auto frames = sent();
    ASSERT_EQ(frames.size(), 1u);
    EXPECT_EQ(frames[0].dst_mac(), moved);
}

// RFC 8200 4: an unknown next header is answered with Parameter Problem code 1 pointing at
// the field that named it; the error quotes the packet.
TEST_F(Ipv6Stack, UnknownNextHeaderIsParameterProblem) {
    bring_up();
    deliver(echo_request(ll));
    answer_ns(sent());
    (void)sent();
    const std::byte body[8]{};
    deliver(ipv6(253, body, ll));
    auto frames = sent();
    ASSERT_EQ(frames.size(), 1u);
    ASSERT_TRUE(frames[0].icmp(ip6::parameter_problem));
    EXPECT_EQ(frames[0].icmp_code(), 1);
    EXPECT_EQ(load_be32(frames[0].l4() + 4), 6u);
    EXPECT_EQ(frames[0].l4_size(), 8u + 40u + 8u);
    EXPECT_EQ(Ipv6Address::load(frames[0].l4() + 8 + 8), peer_ll) << "the invoking packet";
    EXPECT_TRUE(frames[0].checksum_ok());

    // Behind a Destination Options header: the pointer is that header's next header field.
    const std::byte opts[8] = {std::byte{253}, std::byte{0}, std::byte{1}, std::byte{4}};
    deliver(ipv6(ip6::destination_options, opts, ll));
    frames = sent();
    ASSERT_EQ(frames.size(), 1u);
    EXPECT_EQ(load_be32(frames[0].l4() + 4), 40u);
}

// RFC 8200 4.2: the two high bits of an unknown option type say what to do.
TEST_F(Ipv6Stack, UnknownOptionActions) {
    bring_up();
    deliver(echo_request(ll));
    answer_ns(sent());
    (void)sent();
    const auto with_option = [&](std::uint8_t type, Ipv6Address dst) {
        std::vector<std::byte> p(8 + 8);
        p[0] = std::byte{ip6::no_next};
        p[2] = std::byte{type};
        p[3] = std::byte{4};
        deliver(ipv6(ip6::destination_options, p, dst));
        return sent();
    };
    EXPECT_TRUE(with_option(0x1E, ll).empty()) << "00: skipped, then No Next Header";
    EXPECT_TRUE(with_option(0x5E, ll).empty()) << "01: discarded silently";
    auto frames = with_option(0x9E, Ipv6Address::all_nodes());
    ASSERT_EQ(frames.size(), 1u) << "10: Parameter Problem even to multicast";
    EXPECT_TRUE(frames[0].icmp(ip6::parameter_problem));
    EXPECT_EQ(frames[0].icmp_code(), 2);
    EXPECT_EQ(load_be32(frames[0].l4() + 4), 42u);
    EXPECT_EQ(frames[0].src(), ll);
    EXPECT_TRUE(with_option(0xDE, Ipv6Address::all_nodes()).empty()) << "11: no error to multicast";
    frames = with_option(0xDE, ll);
    ASSERT_EQ(frames.size(), 1u) << "11: error to unicast";
    EXPECT_EQ(frames[0].icmp_code(), 2);
}

// RFC 8200 4.3 (Hop-by-Hop only first), 4.4 / RFC 5095 (routing type 0 with segments left).
TEST_F(Ipv6Stack, ExtensionHeaderOrderAndRoutingType0) {
    bring_up();
    deliver(echo_request(ll));
    answer_ns(sent());
    (void)sent();
    std::vector<std::byte> two(16);
    two[0] = std::byte{ip6::hop_by_hop};  // a destination options header, then hop-by-hop
    two[2] = std::byte{1};
    two[3] = std::byte{4};
    two[8] = std::byte{ip6::no_next};
    two[10] = std::byte{1};
    two[11] = std::byte{4};
    deliver(ipv6(ip6::destination_options, two, ll));
    auto frames = sent();
    ASSERT_EQ(frames.size(), 1u);
    EXPECT_EQ(frames[0].icmp_code(), 1);
    EXPECT_EQ(load_be32(frames[0].l4() + 4), 40u);

    std::vector<std::byte> rh0(24);
    rh0[0] = std::byte{ip6::no_next};
    rh0[1] = std::byte{2};
    rh0[2] = std::byte{0};  // type 0
    rh0[3] = std::byte{1};  // segments left
    deliver(ipv6(ip6::routing, rh0, ll));
    frames = sent();
    ASSERT_EQ(frames.size(), 1u);
    EXPECT_TRUE(frames[0].icmp(ip6::parameter_problem));
    EXPECT_EQ(frames[0].icmp_code(), 0);
    EXPECT_EQ(load_be32(frames[0].l4() + 4), 42u);
    rh0[3] = std::byte{0};  // no segments left: ignored, processing goes on
    deliver(ipv6(ip6::routing, rh0, ll));
    EXPECT_TRUE(sent().empty());
}

// RFC 4443 2.4 (e): no error about an ICMPv6 error message, and a rate limit (f).
TEST_F(Ipv6Stack, ErrorRulesAndRateLimit) {
    bring_up();
    deliver(echo_request(ll));
    answer_ns(sent());
    (void)sent();
    std::vector<std::byte> p(8 + 8);
    p[0] = std::byte{ip6::icmp};
    p[2] = std::byte{0x9E};  // "send Parameter Problem"
    p[3] = std::byte{4};
    p[8] = std::byte{ip6::destination_unreachable};
    deliver(ipv6(ip6::destination_options, p, ll));
    EXPECT_TRUE(sent().empty()) << "the invoking packet is an ICMPv6 error";

    const std::byte body[8]{};
    for (int n = 0; n < 30; ++n) {
        deliver(ipv6(253, body, ll));
    }
    EXPECT_EQ(sent().size(), Ipv6Stack::S::Ipv6Layer::icmp_error_burst);
    EXPECT_EQ(stack.ipv6().stats().icmp_errors_limited, 20u);
    poll(1000);
    deliver(ipv6(253, body, ll));
    EXPECT_EQ(sent().size(), 1u) << "tokens come back";
}

// RFC 6946: an atomic fragment is processed as a whole packet.
TEST_F(Ipv6Stack, AtomicFragment) {
    bring_up();
    deliver(echo_request(ll));
    answer_ns(sent());
    (void)sent();
    std::vector<std::byte> body(4 + 4);
    store_be16(body.data(), 1);
    const auto echo = Ipv6Stack::icmp(ip6::echo_request, 0, body, peer_ll, ll);
    std::vector<std::byte> frag(8 + echo.size());
    frag[0] = std::byte{ip6::icmp};
    store_be32(frag.data() + 4, 0xABCD);
    std::memcpy(frag.data() + 8, echo.data(), echo.size());
    deliver(ipv6(ip6::fragment, frag, ll));
    EXPECT_TRUE(find(sent(), ip6::echo_reply));
}

class Ipv6Fragments : public Ipv6Stack {
protected:
    std::vector<std::byte> message;  ///< an echo request of 1008 bytes, peer_ll -> ll

    void SetUp() override {
        Ipv6Stack::SetUp();
        bring_up();
        deliver(echo_request(ll));
        answer_ns(sent());
        (void)sent();
        std::vector<std::byte> body(4 + 1000);
        store_be16(body.data(), 0x1234);
        for (std::size_t i = 4; i < body.size(); ++i) {
            body[i] = std::byte(i * 7);
        }
        message = icmp(ip6::echo_request, 0, body, peer_ll, ll);
    }

    /// A fragment of `message`: `length` bytes from `offset`.
    PacketRef fragment(std::size_t offset, std::size_t length, bool more, std::uint32_t id = 0x77) {
        std::vector<std::byte> f(8 + length);
        f[0] = std::byte{ip6::icmp};
        store_be16(f.data() + 2, static_cast<std::uint16_t>(offset | (more ? 1 : 0)));
        store_be32(f.data() + 4, id);
        std::memcpy(f.data() + 8, message.data() + offset, std::min(length, message.size() - std::min(offset, message.size())));
        return ipv6(ip6::fragment, f, ll);
    }
};

// RFC 8200 4.5: fragments in any order make the datagram; the reply to it is as large.
TEST_F(Ipv6Fragments, Reassembly) {
    deliver(fragment(512, message.size() - 512, false));
    EXPECT_TRUE(sent().empty());
    deliver(fragment(0, 512, true));
    const auto frames = sent();
    ASSERT_EQ(frames.size(), 1u);
    ASSERT_TRUE(frames[0].icmp(ip6::echo_reply));
    ASSERT_EQ(frames[0].l4_size(), message.size());
    EXPECT_TRUE(frames[0].checksum_ok());
    EXPECT_EQ(std::memcmp(frames[0].l4() + 4, message.data() + 4, message.size() - 4), 0);
}

// RFC 8200 4.5: Parameter Problem for a non-final fragment that is not a multiple of 8 bytes
// (pointer: Payload Length) and for one past 65535 bytes (pointer: Fragment Offset);
// RFC 5722: overlapping fragments discard the datagram; after 60 s an incomplete datagram is
// dropped, with Time Exceeded (code 1) only if its first fragment came.
TEST_F(Ipv6Fragments, ReassemblyErrors) {
    deliver(fragment(0, 12, true));
    auto frames = sent();
    ASSERT_EQ(frames.size(), 1u);
    ASSERT_TRUE(frames[0].icmp(ip6::parameter_problem));
    EXPECT_EQ(frames[0].icmp_code(), 0);
    EXPECT_EQ(load_be32(frames[0].l4() + 4), 4u);

    deliver(fragment(65528, 16, false));
    frames = sent();
    ASSERT_EQ(frames.size(), 1u);
    ASSERT_TRUE(frames[0].icmp(ip6::parameter_problem));
    EXPECT_EQ(load_be32(frames[0].l4() + 4), 42u);

    deliver(fragment(0, 512, true, 1));
    deliver(fragment(256, 512, true, 1));  // overlaps
    deliver(fragment(512, message.size() - 512, false, 1));
    EXPECT_TRUE(sent().empty()) << "the datagram is discarded";
    poll(60'000);
    EXPECT_TRUE(sent().empty()) << "no Time Exceeded without the first fragment";

    deliver(fragment(0, 512, true, 2));
    poll(59'000);
    EXPECT_TRUE(sent().empty());
    poll(1'000);
    frames = sent();
    ASSERT_EQ(frames.size(), 1u);
    ASSERT_TRUE(frames[0].icmp(ip6::time_exceeded));
    EXPECT_EQ(frames[0].icmp_code(), 1);
    EXPECT_EQ(frames[0].l4()[8 + 6], std::byte{ip6::fragment}) << "quotes the first fragment";
    EXPECT_TRUE(frames[0].checksum_ok());

    deliver(fragment(512, message.size() - 512, false, 3));  // the slot is free again
    deliver(fragment(0, 512, true, 3));
    EXPECT_TRUE(find(sent(), ip6::echo_reply));
}

// A lone fragment does not block reassembly for 60 s: with every slot busy (the default is one)
// the oldest datagram gives way. Combination: one reassembly slot, a first fragment whose rest
// never comes (lost, or THC-IPv6 implementation6's overlap tests), and the 60 s timeout - every
// fragmented datagram after it was dropped until the timeout.
TEST_F(Ipv6Fragments, StaleFragmentGivesWay) {
    deliver(fragment(0, 512, true, 10));  // the rest never comes
    poll(1'000);
    deliver(fragment(0, 512, true, 11));
    deliver(fragment(512, message.size() - 512, false, 11));
    EXPECT_TRUE(find(sent(), ip6::echo_reply)) << "the newer datagram is reassembled";
    poll(60'000);
    EXPECT_TRUE(sent().empty()) << "the evicted datagram sends no Time Exceeded";
}

// RFC 8200 4.3: a Hop-by-Hop header that follows a Fragment header is a Parameter Problem
// (code 1, pointing at the first fragment's Fragment header). Combination: reassembly puts the
// fragmentable part right behind a new IPv6 header, so the header walk found the Hop-by-Hop
// header at offset 40 and took it for a first one (THC-IPv6 implementation6, test 26).
TEST_F(Ipv6Fragments, HopByHopAfterFragmentHeader) {
    std::vector<std::byte> inner(8 + message.size());
    inner[0] = std::byte{ip6::icmp};  // Hop-by-Hop: next ICMPv6, length 0, PadN 4
    inner[2] = std::byte{1};
    inner[3] = std::byte{4};
    std::memcpy(inner.data() + 8, message.data(), message.size());
    const auto frag = [&](std::size_t offset, std::size_t length, bool more) {
        std::vector<std::byte> f(8 + length);
        f[0] = std::byte{ip6::hop_by_hop};
        store_be16(f.data() + 2, static_cast<std::uint16_t>(offset | (more ? 1 : 0)));
        store_be32(f.data() + 4, 0x99);
        std::memcpy(f.data() + 8, inner.data() + offset, length);
        return ipv6(ip6::fragment, f, ll);
    };
    deliver(frag(0, 512, true));
    deliver(frag(512, inner.size() - 512, false));
    const auto frames = sent();
    EXPECT_FALSE(find(frames, ip6::echo_reply));
    const auto pp = find(frames, ip6::parameter_problem);
    ASSERT_TRUE(pp);
    EXPECT_EQ(pp->icmp_code(), 1);
    EXPECT_EQ(load_be32(pp->l4() + 4), 40u) << "the first fragment's Fragment header";
    EXPECT_EQ(pp->l4()[8 + 6], std::byte{ip6::fragment}) << "quotes the first fragment";
}

// RFC 8201: Packet Too Big lowers the path MTU (never below 1280, never raised by a Packet Too
// Big), larger packets then go out in fragments (RFC 8200 4.5); after 10 minutes the link MTU
// is tried again.
TEST_F(Ipv6Stack, PathMtuAndFragmentation) {
    bring_up();
    deliver(echo_request(ll));
    answer_ns(sent());
    (void)sent();
    const std::string data(1300, 'p');
    deliver(echo_request(ll, data));
    auto frames = sent();
    ASSERT_EQ(frames.size(), 1u);
    const Frame6 reply = frames[0];
    ASSERT_TRUE(reply.icmp(ip6::echo_reply));
    const auto ptb = [&](std::uint32_t mtu) {
        std::vector<std::byte> body(4 + 1232 - 8);
        store_be32(body.data(), mtu);
        std::memcpy(body.data() + 4, reply.ip(), body.size() - 4);
        return ipv6(ip6::icmp, icmp(ip6::packet_too_big, 0, body, peer_ll, ll), ll);
    };
    EXPECT_EQ(stack.ipv6().path_mtu(eth, peer_ll), 1500u);
    deliver(ptb(1000));
    EXPECT_EQ(stack.ipv6().path_mtu(eth, peer_ll), 1280u) << "the IPv6 minimum";
    EXPECT_TRUE(sent().empty());

    deliver(echo_request(ll, data));
    frames = sent();
    ASSERT_EQ(frames.size(), 2u);
    std::vector<std::byte> whole;
    for (std::size_t n = 0; n < 2; ++n) {
        const Frame6& f = frames[n];
        ASSERT_EQ(f.first_header(), ip6::fragment);
        EXPECT_LE(40u + load_be16(f.ip() + 4), 1280u);
        const std::uint16_t field = load_be16(f.ip() + 42);
        EXPECT_EQ(field & 0xFFF8u, whole.size());
        EXPECT_EQ(field & 1u, n == 0 ? 1u : 0u);
        EXPECT_EQ(f.ip()[40], std::byte{ip6::icmp});
        EXPECT_EQ(load_be32(f.ip() + 44), load_be32(frames[0].ip() + 44)) << "one identification";
        whole.insert(whole.end(), f.ip() + 48, f.ip() + 40 + load_be16(f.ip() + 4));
    }
    ASSERT_EQ(whole.size(), reply.l4_size());
    EXPECT_EQ(std::memcmp(whole.data(), reply.l4(), whole.size()), 0);

    deliver(ptb(1400));
    EXPECT_EQ(stack.ipv6().path_mtu(eth, peer_ll), 1280u) << "a Packet Too Big never raises it";
    poll(600'000);
    EXPECT_EQ(stack.ipv6().path_mtu(eth, peer_ll), 1500u);
}

// RFC 8201 5.4: TCP lowers the MSS of its connections to the peer.
TEST_F(Ipv6Stack, PathMtuLowersTcpMss) {
    bring_up();
    deliver(echo_request(ll));
    answer_ns(sent());
    (void)sent();
    auto& tcp = stack.tcp();
    static const TcpHandler h{};
    auto* c = tcp.connect(IpAddress{peer_ll}, 80, h);
    ASSERT_NE(c, nullptr);
    ASSERT_EQ(c->mss(), 1440u);
    tcp.path_mtu(IpAddress{peer_ll}, 400);
    EXPECT_EQ(c->mss(), 340u);
    tcp.path_mtu(IpAddress{peer_ll}, 1280);
    EXPECT_EQ(c->mss(), 340u) << "never raised";
    c->abort();
}

struct Received {
    IpAddress source;
    std::uint16_t source_port = 0;
    InterfaceId interface = any_interface;
    std::string payload;
};

// UDP over IPv6: delivery with the IPv6 source, a zero checksum refused (RFC 8200 8.1), Port
// Unreachable for a closed port (RFC 4443 3.1), and sending to a link-local address.
TEST_F(Ipv6Stack, Udp) {
    bring_up();
    std::vector<Received> got;
    UdpHandler h{&got, [](void* g, const UdpDatagram& d) noexcept {
                     static_cast<std::vector<Received>*>(g)->push_back(
                         {d.source, d.source_port, d.interface,
                          std::string(reinterpret_cast<const char*>(d.payload.data()), d.payload.size())});
                 }};
    ASSERT_TRUE(stack.udp_bind(granted(UdpSocketSlot{}), 5000, h));
    const auto datagram = [&](std::uint16_t port, bool zero_checksum) {
        std::vector<std::byte> u(8 + 3);
        store_be16(u.data(), 4000);
        store_be16(u.data() + 2, port);
        store_be16(u.data() + 4, 11);
        std::memcpy(u.data() + 8, "abc", 3);
        if (!zero_checksum) {
            store_be16(u.data() + 6, checksum_finish(checksum_add(u, pseudo_header_sum(peer_ll, ll, ip6::udp, 11))));
        }
        return ipv6(ip6::udp, u, ll);
    };
    deliver(datagram(5000, false));
    ASSERT_EQ(got.size(), 1u);
    EXPECT_EQ(got[0].source, IpAddress{peer_ll});
    EXPECT_EQ(got[0].source_port, 4000);
    EXPECT_EQ(got[0].payload, "abc");
    deliver(datagram(5000, true));
    EXPECT_EQ(got.size(), 1u);

    deliver(datagram(5001, false));
    auto frames = sent();
    answer_ns(frames);
    frames = sent();
    ASSERT_EQ(frames.size(), 1u);
    ASSERT_TRUE(frames[0].icmp(ip6::destination_unreachable));
    EXPECT_EQ(frames[0].icmp_code(), 4);

    PacketRef out = stack.allocate();
    std::memcpy(out->append(2), "hi", 2);
    ASSERT_TRUE(stack.udp_send(std::move(out), peer_ll, 4000, 5000));
    frames = sent();
    ASSERT_EQ(frames.size(), 1u);
    EXPECT_EQ(frames[0].next_header(), ip6::udp);
    EXPECT_EQ(frames[0].src(), ll);
    EXPECT_EQ(frames[0].dst(), peer_ll);
    EXPECT_TRUE(frames[0].checksum_ok());
}

// TCP over IPv6: the listener answers a SYN with an MSS of 1440 (1500 - 40 - 20) and the IPv6
// pseudo header checksum; the connection's addresses are the IPv6 ones.
TEST_F(Ipv6Stack, TcpHandshake) {
    bring_up();
    deliver(echo_request(ll));
    answer_ns(sent());
    (void)sent();
    TcpHandler h{};
    ASSERT_TRUE(stack.tcp().listen(granted(TcpListenerSlot{}), 80, h));
    std::vector<std::byte> syn(24);
    store_be16(syn.data(), 40000);
    store_be16(syn.data() + 2, 80);
    store_be32(syn.data() + 4, 1000);
    syn[12] = std::byte{6 << 4};
    syn[13] = std::byte{tcp_flag::syn};
    store_be16(syn.data() + 14, 8192);
    syn[20] = std::byte{2};
    syn[21] = std::byte{4};
    store_be16(syn.data() + 22, 1440);
    store_be16(syn.data() + 16, checksum_finish(checksum_add(syn, pseudo_header_sum(peer_ll, ll, ip6::tcp, 24))));
    deliver(ipv6(ip6::tcp, syn, ll));
    const auto frames = sent();
    ASSERT_EQ(frames.size(), 1u);
    const Frame6& f = frames[0];
    EXPECT_EQ(f.next_header(), ip6::tcp);
    EXPECT_EQ(std::to_integer<std::uint8_t>(f.l4()[13]), tcp_flag::syn | tcp_flag::ack);
    EXPECT_EQ(load_be16(f.l4() + 22), 1440);
    EXPECT_TRUE(f.checksum_ok());
    bool seen = false;
    stack.tcp().for_each_connection([&](const auto& c) {
        seen = true;
        EXPECT_EQ(c.remote_address(), IpAddress{peer_ll});
        EXPECT_EQ(c.local_address(), IpAddress{ll});
        EXPECT_EQ(c.mss(), 1440);
    });
    EXPECT_TRUE(seen);
}

// RFC 3810 5.1 / 6.2: a general query is answered after a random delay with a current-state
// record per group; an MLDv1 query switches to MLDv1 reports (8.2).
TEST_F(Ipv6Stack, AnswersMldQueries) {
    bring_up();
    const Ipv6Address router = *parse_ipv6("fe80::99");
    const auto query = [&](bool v1) {
        std::vector<std::byte> body(v1 ? 20 : 24);
        store_be16(body.data(), 1000);  // max response delay
        std::vector<std::byte> hbh = {std::byte{ip6::icmp}, std::byte{0}, std::byte{5}, std::byte{2},
                                      std::byte{0}, std::byte{0}, std::byte{1}, std::byte{0}};
        const auto m = Ipv6Stack::icmp(ip6::mld_query, 0, body, router, Ipv6Address::all_nodes());
        hbh.insert(hbh.end(), m.begin(), m.end());
        return ipv6(ip6::hop_by_hop, hbh, Ipv6Address::all_nodes(), router, 1);
    };
    deliver(query(false));
    EXPECT_TRUE(sent().empty());
    poll(1001);
    auto frames = sent();
    ASSERT_EQ(frames.size(), 1u);
    ASSERT_TRUE(frames[0].icmp(ip6::mld_report_v2));
    EXPECT_EQ(frames[0].src(), ll);
    EXPECT_EQ(std::to_integer<std::uint8_t>(frames[0].l4()[8]), 2) << "MODE_IS_EXCLUDE";
    EXPECT_EQ(Ipv6Address::load(frames[0].l4() + 12), ll.solicited_node());

    deliver(query(true));
    poll(1001);
    frames = sent();
    ASSERT_EQ(frames.size(), 1u);
    ASSERT_TRUE(frames[0].icmp(ip6::mld_report_v1));
    EXPECT_EQ(frames[0].dst(), ll.solicited_node());
}

// A static address: DAD, then reachable; its prefix is on-link, other destinations need a
// router; the source address follows the destination's scope.
TEST_F(Ipv6Stack, StaticAddressAndRouting) {
    bring_up();
    const Ipv6Address global = *parse_ipv6("2001:db8:1::10");
    ASSERT_TRUE(stack.ipv6().add_address(eth, global, 64));
    EXPECT_TRUE(stack.source_address(eth, *parse_ipv6("2001:db8:1::20")).is_unspecified()) << "tentative";
    poll(1000);
    poll(1000);
    poll(1000);
    poll(1000);
    (void)sent();
    EXPECT_EQ(stack.route(IpAddress{*parse_ipv6("2001:db8:1::20")}), eth);
    EXPECT_EQ(stack.route(IpAddress{*parse_ipv6("2001:db8:2::1")}), any_interface) << "no router";
    EXPECT_EQ(stack.source_address(eth, *parse_ipv6("2001:db8:1::20")), IpAddress{global});
    EXPECT_EQ(stack.source_address(eth, peer_ll), IpAddress{ll});
    ASSERT_TRUE(stack.ipv6().add_router(eth, *parse_ipv6("fe80::fe")));
    EXPECT_EQ(stack.route(IpAddress{*parse_ipv6("2001:db8:2::1")}), eth);
    deliver(echo_request(global, "x", *parse_ipv6("2001:db8:2::1")));
    const auto frames = sent();
    ASSERT_EQ(frames.size(), 1u);
    EXPECT_TRUE(frames[0].icmp(ip6::neighbor_solicitation));
    EXPECT_EQ(Ipv6Address::load(frames[0].l4() + 8), *parse_ipv6("fe80::fe")) << "the router is resolved";
}

// ---- router discovery and SLAAC -------------------------------------------------------------

const Ipv6Address router_ll = *parse_ipv6("fe80::fe");
const MacAddress router_mac = MacAddress::from(0x02, 0, 0, 0, 0, 0xFE);

/// Router Advertisement options.
std::vector<std::byte> prefix_option(const Ipv6Address& prefix, std::uint8_t length, std::uint8_t flags,
                                     std::uint32_t valid, std::uint32_t preferred) {
    std::vector<std::byte> o(32);
    o[0] = std::byte{ip6::opt_prefix_information};
    o[1] = std::byte{4};
    o[2] = std::byte{length};
    o[3] = std::byte{flags};
    store_be32(o.data() + 4, valid);
    store_be32(o.data() + 8, preferred);
    prefix.store(o.data() + 16);
    return o;
}

class Ipv6Router : public Ipv6Stack {
protected:
    /// RA from router_ll: header fields, then options (the source link-layer option first).
    PacketRef ra(std::uint16_t lifetime, std::vector<std::vector<std::byte>> options, std::uint32_t reachable = 0,
                 std::uint8_t hop_limit = 255, Ipv6Address src = router_ll, std::uint8_t flags = 0) {
        std::vector<std::byte> body(12 + 8);
        body[0] = std::byte{64};  // cur hop limit
        body[1] = std::byte{flags};
        store_be16(body.data() + 2, lifetime);
        store_be32(body.data() + 4, reachable);
        body[12] = std::byte{ip6::opt_source_lladdr};
        body[13] = std::byte{1};
        router_mac.store(body.data() + 14);
        for (const auto& o : options) {
            body.insert(body.end(), o.begin(), o.end());
        }
        return ipv6(ip6::icmp, icmp(ip6::router_advertisement, 0, body, src, Ipv6Address::all_nodes()),
                    Ipv6Address::all_nodes(), src, hop_limit, router_mac);
    }

    using AddressState = S::Ipv6Layer::AddressState;

    /// The autoconfigured address with `prefix` (:: if none).
    Ipv6Address slaac(const Ipv6Address& prefix, AddressState* state = nullptr) {
        std::array<S::Ipv6Layer::AddressInfo, 4> addrs{};
        const std::size_t n = stack.ipv6().addresses(eth, addrs);
        for (std::size_t i = 0; i < n; ++i) {
            if (addrs[i].address.same_prefix(prefix, 64) && !addrs[i].address.is_link_local()) {
                if (state != nullptr) {
                    *state = addrs[i].state;
                }
                return addrs[i].address;
            }
        }
        return {};
    }
};

// RFC 4861 6.3.7: Router Solicitations from the link-local address once it is usable, with our
// link-layer address, at most MAX_RTR_SOLICITATIONS, RTR_SOLICITATION_INTERVAL apart; an RA ends them.
TEST_F(Ipv6Router, SolicitsRouters) {
    poll();
    std::size_t rs = 0;
    Ipv6Address first_src;
    for (int t = 0; t < 20; ++t) {
        poll(1000);
        for (const auto& f : sent()) {
            if (f.icmp(ip6::router_solicitation)) {
                if (rs++ == 0) {
                    first_src = f.src();
                    EXPECT_EQ(f.dst(), Ipv6Address::all_routers());
                    EXPECT_EQ(f.hop_limit(), 255);
                    EXPECT_EQ(f.l4()[8], std::byte{ip6::opt_source_lladdr});
                    EXPECT_EQ(MacAddress::load(f.l4() + 10), test::device_mac);
                    EXPECT_TRUE(f.checksum_ok());
                }
            }
        }
    }
    EXPECT_EQ(rs, 3u);
    EXPECT_TRUE(first_src.is_link_local());

    driver.link = false;
    poll();
    driver.link = true;
    poll();
    poll(3000);
    deliver(ra(1800, {}));
    rs = 0;
    for (int t = 0; t < 20; ++t) {
        poll(1000);
        for (const auto& f : sent()) {
            rs += f.icmp(ip6::router_solicitation);
        }
    }
    EXPECT_LE(rs, 1u) << "the advertisement ends the solicitations";
}

// RFC 4861 6.3.4, RFC 4862 5.5.3: a router advertisement makes its sender a default router and
// its prefix on-link, and SLAAC forms an address with a stable identifier, used after DAD.
TEST_F(Ipv6Router, AutoconfiguresFromAdvertisement) {
    bring_up();
    const Ipv6Address prefix = *parse_ipv6("2001:db8:5::");
    deliver(ra(1800, {prefix_option(prefix, 64, ip6::prefix_on_link | ip6::prefix_autonomous, 86400, 14400)},
               40'000));
    AddressState state{};
    const Ipv6Address a = slaac(prefix, &state);
    ASSERT_FALSE(a.is_unspecified());
    EXPECT_EQ(state, AddressState::Tentative);
    EXPECT_NE(a.octets[8] | a.octets[9], 0) << "an opaque identifier, not the link-local one's";
    EXPECT_NE(std::memcmp(a.octets.data() + 8, ll.octets.data() + 8, 8), 0) << "RFC 7217: per prefix";
    std::array<Ipv6Address, 2> routers{};
    ASSERT_EQ(stack.ipv6().routers(eth, routers), 1u);
    EXPECT_EQ(routers[0], router_ll);
    EXPECT_EQ(stack.ipv6().neighbor_state(eth, router_ll), S::Ipv6Layer::NeighborState::Stale)
        << "the router's link-layer address from the advertisement";
    EXPECT_EQ(stack.ipv6().link(eth).base_reachable_ms, 40'000u);
    EXPECT_GE(stack.ipv6().reachable_ms(eth), 20'000u);
    EXPECT_LE(stack.ipv6().reachable_ms(eth), 60'000u);

    poll(1000);
    poll(1000);
    EXPECT_EQ(slaac(prefix, &state), a);
    EXPECT_EQ(state, AddressState::Preferred);
    EXPECT_TRUE(std::ranges::any_of(events, [&](const auto& e) {
        return e == std::pair(a, ip6::AddressEvent::Added);
    }));
    (void)sent();

    // Off-link destinations go to the router, from the global address.
    const Ipv6Address remote = *parse_ipv6("2001:db8:99::1");
    EXPECT_EQ(stack.route(IpAddress{remote}), eth);
    EXPECT_EQ(stack.source_address(eth, remote), IpAddress{a});
    deliver(echo_request(a, "far", remote));
    const auto frames = sent();
    ASSERT_EQ(frames.size(), 1u);
    EXPECT_TRUE(frames[0].icmp(ip6::echo_reply));
    EXPECT_EQ(frames[0].dst_mac(), router_mac);
    EXPECT_EQ(frames[0].src(), a);
}

// RFC 4862 5.5.3 d), 6.1.2: what an advertisement may not configure.
TEST_F(Ipv6Router, IgnoresInvalidAdvertisementsAndPrefixes) {
    bring_up();
    const Ipv6Address prefix = *parse_ipv6("2001:db8:5::");
    const auto opt = prefix_option(prefix, 64, ip6::prefix_on_link | ip6::prefix_autonomous, 86400, 14400);
    deliver(ra(1800, {opt}, 0, 254));
    deliver(ra(1800, {opt}, 0, 255, *parse_ipv6("2001:db8::1")));
    EXPECT_EQ(stack.ipv6().stats().ra_received, 0u) << "hop limit 254, global source";
    deliver(ra(1800, {prefix_option(prefix, 64, ip6::prefix_autonomous, 100, 200)}));  // preferred > valid
    deliver(ra(1800, {prefix_option(*parse_ipv6("2001:db8:6::"), 48, ip6::prefix_autonomous, 100, 50)}));
    deliver(ra(1800, {prefix_option(*parse_ipv6("fe80::"), 64, ip6::prefix_autonomous, 100, 50)}));
    std::array<S::Ipv6Layer::AddressInfo, 4> addrs{};
    EXPECT_EQ(stack.ipv6().addresses(eth, addrs), 1u) << "only the link-local address";
    EXPECT_EQ(stack.ipv6().stats().ra_received, 3u);
}

// RFC 4862 5.5.3 e): the two-hour rule; 5.5.4: preferred -> deprecated -> removed.
TEST_F(Ipv6Router, AddressLifetimes) {
    bring_up();
    const Ipv6Address prefix = *parse_ipv6("2001:db8:7::");
    const std::uint8_t af = ip6::prefix_on_link | ip6::prefix_autonomous;
    deliver(ra(1800, {prefix_option(prefix, 64, af, 10'000, 100)}));
    poll(1000);
    poll(1000);
    std::array<S::Ipv6Layer::AddressInfo, 4> addrs{};
    const auto valid_left = [&] {
        const std::size_t n = stack.ipv6().addresses(eth, addrs);
        for (std::size_t i = 0; i < n; ++i) {
            if (!addrs[i].address.is_link_local()) {
                return addrs[i].valid_s;
            }
        }
        return 0u;
    };
    EXPECT_NEAR(valid_left(), 10'000u, 3u);
    deliver(ra(1800, {prefix_option(prefix, 64, af, 60, 30)}));
    EXPECT_NEAR(valid_left(), 7200u, 3u) << "a short valid lifetime is cut to two hours only";
    deliver(ra(1800, {prefix_option(prefix, 64, af, 60, 30)}));
    EXPECT_NEAR(valid_left(), 7200u, 3u) << "remaining <= 2 h: ignored";
    deliver(ra(1800, {prefix_option(prefix, 64, af, 9000, 30)}));
    EXPECT_NEAR(valid_left(), 9000u, 3u) << "longer than two hours: taken";

    AddressState state{};
    const Ipv6Address a = slaac(prefix, &state);
    EXPECT_EQ(state, AddressState::Preferred);
    for (int i = 0; i < 31; ++i) {
        poll(1000);
    }
    EXPECT_EQ(slaac(prefix, &state), a);
    EXPECT_EQ(state, AddressState::Deprecated) << "after the preferred lifetime";
    deliver(echo_request(a));  // still answered
    EXPECT_FALSE(sent().empty());
    for (int i = 0; i < 9000; i += 1000) {
        poll(1'000'000);
    }
    EXPECT_TRUE(slaac(prefix).is_unspecified()) << "after the valid lifetime";
    EXPECT_TRUE(std::ranges::any_of(events, [&](const auto& e) {
        return e == std::pair(a, ip6::AddressEvent::Removed);
    }));
    std::array<Ipv6Address, 2> routers{};
    EXPECT_EQ(stack.ipv6().routers(eth, routers), 0u) << "router lifetime 1800 s over";
}

// RFC 4861 6.3.4: lifetime 0 removes the router; MTU option; RFC 8106: DNS servers.
TEST_F(Ipv6Router, RouterLifetimeMtuAndDnsServers) {
    bring_up();
    std::vector<std::byte> mtu(8);
    mtu[0] = std::byte{ip6::opt_mtu};
    mtu[1] = std::byte{1};
    store_be32(mtu.data() + 4, 1400);
    std::vector<std::byte> rdnss(8 + 32);
    rdnss[0] = std::byte{ip6::opt_rdnss};
    rdnss[1] = std::byte{5};
    store_be32(rdnss.data() + 4, 600);
    parse_ipv6("2001:db8::53")->store(rdnss.data() + 8);
    parse_ipv6("2001:db8::54")->store(rdnss.data() + 24);
    deliver(ra(1800, {mtu, rdnss}, 0, 255, router_ll, ip6::ra_other));
    EXPECT_EQ(stack.ipv6().link(eth).mtu, 1400);
    EXPECT_TRUE(stack.ipv6().link(eth).other);
    std::array<Ipv6Address, 2> dns{};
    ASSERT_EQ(stack.ipv6().dns_servers(eth, dns), 2u);
    EXPECT_EQ(dns[0], *parse_ipv6("2001:db8::54"));
    EXPECT_EQ(dns[1], *parse_ipv6("2001:db8::53"));
    std::array<Ipv6Address, 2> routers{};
    EXPECT_EQ(stack.ipv6().routers(eth, routers), 1u);
    deliver(ra(0, {}));
    EXPECT_EQ(stack.ipv6().routers(eth, routers), 0u);
    poll(601'000);
    EXPECT_EQ(stack.ipv6().dns_servers(eth, dns), 0u) << "RDNSS lifetime over";
}

}  // namespace

// RFC 4861 8.1, 8.3: a valid Redirect (from the current first-hop router, link-local, hop
// limit 255, with the target's link-layer address) sends later packets to the target; others
// are ignored.
TEST_F(Ipv6Router, Redirect) {
    bring_up();
    const Ipv6Address prefix = *parse_ipv6("2001:db8:5::");
    deliver(ra(1800, {prefix_option(prefix, 64, ip6::prefix_on_link | ip6::prefix_autonomous, 86400, 14400)}));
    poll(1000);
    poll(1000);
    const Ipv6Address a = slaac(prefix);
    ASSERT_FALSE(a.is_unspecified());
    (void)sent();
    const Ipv6Address remote = *parse_ipv6("2001:db8:99::1");
    const Ipv6Address better = *parse_ipv6("fe80::99");
    const MacAddress better_mac = MacAddress::from(0x02, 0, 0, 0, 0, 0x99);
    const auto redirect = [&](Ipv6Address from, std::uint8_t hop_limit, Ipv6Address target) {
        std::vector<std::byte> body(4 + 32 + 8);
        target.store(body.data() + 4);
        remote.store(body.data() + 20);
        body[36] = std::byte{ip6::opt_target_lladdr};
        body[37] = std::byte{1};
        better_mac.store(body.data() + 38);
        return ipv6(ip6::icmp, icmp(ip6::redirect, 0, body, from, a), a, from, hop_limit, router_mac);
    };
    const auto reply_mac = [&] {
        deliver(echo_request(a, "far", remote));
        const auto frames = sent();
        EXPECT_EQ(frames.size(), 1u);
        return frames.empty() ? MacAddress{} : frames[0].dst_mac();
    };
    EXPECT_EQ(reply_mac(), router_mac);
    deliver(redirect(peer_ll, 255, better));
    EXPECT_EQ(reply_mac(), router_mac) << "not from our router";
    deliver(redirect(router_ll, 64, better));
    EXPECT_EQ(reply_mac(), router_mac) << "hop limit not 255";
    deliver(redirect(router_ll, 255, *parse_ipv6("2001:db8:7::1")));
    EXPECT_EQ(reply_mac(), router_mac) << "target neither link-local nor the destination";
    deliver(redirect(router_ll, 255, better));
    EXPECT_EQ(reply_mac(), better_mac);
    EXPECT_EQ(stack.ipv6().neighbor_state(eth, better), S::Ipv6Layer::NeighborState::Delay);
}

// RFC 3596 over IPv6: the resolver asks a server reachable over IPv6 for AAAA first when global
// IPv6 destinations have a route, falls back to A on NODATA (but not on NXDOMAIN), and asks
// for A only with DnsFamily::v4.
TEST_F(Ipv6Router, DnsAaaa) {
    bring_up();
    const Ipv6Address prefix = *parse_ipv6("2001:db8:5::");
    deliver(ra(1800, {prefix_option(prefix, 64, ip6::prefix_on_link | ip6::prefix_autonomous, 86400, 14400)}));
    poll(1000);
    poll(1000);
    (void)sent();
    const Ipv6Address server = *parse_ipv6("2001:db8:99::53");
    DnsResolver<S> resolver{stack};
    const std::array<IpAddress, 1> servers{IpAddress{server}};
    resolver.start(granted(resolver));
    resolver.set_servers(servers);
    std::vector<std::optional<IpAddress>> results;
    const auto resolve = [&](std::string_view name, DnsFamily family = DnsFamily::any) {
        return resolver.resolve(
            name,
            [](void* r, std::string_view, std::optional<IpAddress> a) noexcept {
                static_cast<std::vector<std::optional<IpAddress>>*>(r)->push_back(a);
            },
            &results, family);
    };
    struct Query {
        std::uint16_t port, id, type;
    };
    const auto query = [&]() -> Query {
        const auto frames = sent();
        EXPECT_EQ(frames.size(), 1u);
        if (frames.size() != 1 || frames[0].next_header() != ip6::udp) {
            return {};
        }
        const Frame6& f = frames[0];
        EXPECT_EQ(f.dst(), server);
        EXPECT_EQ(f.dst_mac(), router_mac);
        EXPECT_TRUE(f.checksum_ok());
        const std::byte* u = f.l4();
        return {load_be16(u), load_be16(u + 8), load_be16(u + f.l4_size() - 4)};
    };
    // A reply to `q` for `name` with an optional answer record.
    const auto reply = [&](const Query& q, std::string_view name, std::uint16_t rcode,
                           std::span<const std::byte> rdata = {}) {
        std::vector<std::byte> m(12);
        store_be16(m.data(), q.id);
        store_be16(m.data() + 2, static_cast<std::uint16_t>(0x8180 | rcode));
        store_be16(m.data() + 4, 1);
        store_be16(m.data() + 6, rdata.empty() ? 0 : 1);
        std::array<std::byte, 64> n{};
        m.insert(m.end(), n.begin(), n.begin() + static_cast<std::ptrdiff_t>(dns::write_name(n.data(), n.size(), name)));
        const std::size_t t = m.size();
        m.resize(t + 4);
        store_be16(m.data() + t, q.type);
        store_be16(m.data() + t + 2, dns::class_in);
        if (!rdata.empty()) {
            const std::size_t a = m.size();
            m.resize(a + 12);
            store_be16(m.data() + a, 0xC00C);
            store_be16(m.data() + a + 2, q.type);
            store_be16(m.data() + a + 4, dns::class_in);
            store_be32(m.data() + a + 6, 300);
            store_be16(m.data() + a + 10, static_cast<std::uint16_t>(rdata.size()));
            m.insert(m.end(), rdata.begin(), rdata.end());
        }
        std::vector<std::byte> u(8 + m.size());
        store_be16(u.data(), 53);
        store_be16(u.data() + 2, q.port);
        store_be16(u.data() + 4, static_cast<std::uint16_t>(u.size()));
        std::memcpy(u.data() + 8, m.data(), m.size());
        const Ipv6Address dst = slaac(prefix);
        store_be16(u.data() + 6,
                   checksum_finish(checksum_add(u, pseudo_header_sum(server, dst, ip6::udp, u.size()))));
        deliver(ipv6(ip6::udp, u, dst, server, 64, router_mac));
    };

    const Ipv6Address host6 = *parse_ipv6("2001:db8:77::1");
    ASSERT_TRUE(resolve("host.example"));
    Query q = query();
    EXPECT_EQ(q.type, dns::type_aaaa);
    std::array<std::byte, 16> a6{};
    host6.store(a6.data());
    reply(q, "host.example", 0, a6);
    ASSERT_EQ(results.size(), 1u);
    EXPECT_EQ(results[0], IpAddress{host6});
    EXPECT_EQ(resolver.lookup("host.example"), IpAddress{host6});

    ASSERT_TRUE(resolve("v4only.example"));
    q = query();
    EXPECT_EQ(q.type, dns::type_aaaa);
    reply(q, "v4only.example", 0);  // NODATA
    q = query();
    EXPECT_EQ(q.type, dns::type_a);
    const std::array<std::byte, 4> a4{std::byte{192}, std::byte{0}, std::byte{2}, std::byte{7}};
    reply(q, "v4only.example", 0, a4);
    ASSERT_EQ(results.size(), 2u);
    EXPECT_EQ(results[1], IpAddress{Ipv4Address::from(192, 0, 2, 7)});
    ASSERT_TRUE(resolve("v4only.example"));  // both answers cached
    EXPECT_TRUE(sent().empty());
    ASSERT_EQ(results.size(), 3u);
    EXPECT_EQ(results[2], IpAddress{Ipv4Address::from(192, 0, 2, 7)});

    ASSERT_TRUE(resolve("nothing.example"));
    q = query();
    reply(q, "nothing.example", 3);  // NXDOMAIN: no A query
    EXPECT_TRUE(sent().empty());
    ASSERT_EQ(results.size(), 4u);
    EXPECT_FALSE(results[3]);

    ASSERT_TRUE(resolve("legacy.example", DnsFamily::v4));
    EXPECT_EQ(query().type, dns::type_a);
}

// RFC 6762 over IPv6: the responder joins ff02::fb, probes and announces with its AAAA records
// once the link-local address passed DAD, answers AAAA queries to the IPv6 group (the A record
// as additional record, 6.2) and QU queries by unicast.
TEST_F(Ipv6Stack, MdnsOverIpv6) {
    MdnsResponder<S> mdns{stack, "fcu"};
    ASSERT_TRUE(mdns.start(granted(mdns)));
    std::vector<Frame6> v6;
    for (int i = 0; i < 60; ++i) {
        poll(250);
        mdns.service();
        for (auto& f : sent()) {
            if (f.ethertype() == ethertype_ipv6 && f.next_header() == ip6::udp) {
                v6.push_back(f);
            }
        }
    }
    ll = stack.ipv6().link_local(eth);
    ASSERT_FALSE(ll.is_unspecified());
    ASSERT_TRUE(mdns.ready(eth));
    std::array<std::byte, 16> ll_bytes{};
    ll.store(ll_bytes.data());
    const auto payload = [](const Frame6& f) { return std::span<const std::byte>(f.l4() + 8, f.l4_size() - 8); };
    // The AAAA records of a message (all sections).
    const auto aaaa = [](std::span<const std::byte> m) {
        std::vector<std::array<std::byte, 16>> out;
        std::size_t pos = dns::header_size;
        for (std::uint16_t q = 0; q < load_be16(m.data() + 4); ++q) {
            pos = *dns::skip_name(m, pos) + 4;
        }
        const std::size_t records = load_be16(m.data() + 6) + load_be16(m.data() + 8) + load_be16(m.data() + 10);
        for (std::size_t r = 0; r < records; ++r) {
            pos = *dns::skip_name(m, pos);
            const std::size_t length = load_be16(m.data() + pos + 8);
            if (load_be16(m.data() + pos) == dns::type_aaaa && length == 16) {
                std::array<std::byte, 16> a{};
                std::memcpy(a.data(), m.data() + pos + 10, 16);
                out.push_back(a);
            }
            pos += 10 + length;
        }
        return out;
    };
    std::size_t probes = 0, announcements = 0;
    for (const auto& f : v6) {
        if (f.dst() != mdns_group6 || load_be16(f.l4() + 2) != mdns_port) {
            continue;
        }
        EXPECT_EQ(f.src(), ll);
        EXPECT_TRUE(f.checksum_ok());
        const auto m = payload(f);
        const bool response = (load_be16(m.data() + 2) & dns::flag_qr) != 0;
        (response ? announcements : probes) += 1;
        const auto records = aaaa(m);
        EXPECT_TRUE(std::ranges::find(records, ll_bytes) != records.end());
    }
    EXPECT_EQ(probes, 3u);
    EXPECT_EQ(announcements, 2u);

    const auto query = [&](std::uint16_t type, bool qu) {
        std::vector<std::byte> m(12);
        store_be16(m.data() + 4, 1);
        std::array<std::byte, 32> n{};
        m.insert(m.end(), n.begin(), n.begin() + static_cast<std::ptrdiff_t>(dns::write_name(n.data(), n.size(), "FCU.local")));
        const std::size_t t = m.size();
        m.resize(t + 4);
        store_be16(m.data() + t, type);
        store_be16(m.data() + t + 2, static_cast<std::uint16_t>(dns::class_in | (qu ? 0x8000 : 0)));
        std::vector<std::byte> u(8 + m.size());
        store_be16(u.data(), mdns_port);
        store_be16(u.data() + 2, mdns_port);
        store_be16(u.data() + 4, static_cast<std::uint16_t>(u.size()));
        std::memcpy(u.data() + 8, m.data(), m.size());
        store_be16(u.data() + 6,
                   checksum_finish(checksum_add(u, pseudo_header_sum(peer_ll, mdns_group6, ip6::udp, u.size()))));
        deliver(ipv6(ip6::udp, u, mdns_group6, peer_ll, 255));
        mdns.service();
    };
    query(dns::type_aaaa, false);
    auto frames = sent();
    ASSERT_EQ(frames.size(), 1u);
    EXPECT_EQ(frames[0].dst(), mdns_group6);
    auto m = payload(frames[0]);
    EXPECT_EQ(load_be16(m.data() + 6), 1u) << "AAAA answer";
    EXPECT_EQ(load_be16(m.data() + 10), 1u) << "A as additional record";
    EXPECT_EQ(aaaa(m), (std::vector{ll_bytes}));

    query(dns::type_a, true);  // QU over IPv6: unicast to the querier
    frames = sent();
    answer_ns(frames);
    frames = sent();
    ASSERT_EQ(frames.size(), 1u);
    EXPECT_EQ(frames[0].dst(), peer_ll);
    m = payload(frames[0]);
    EXPECT_EQ(load_be16(m.data() + 6), 1u);
    EXPECT_EQ(load_be16(m.data() + 10), 1u);
    EXPECT_TRUE(frames[0].checksum_ok());
}

// RFC 8415 18.2.6 (stateless DHCPv6): an RA with the O flag starts an Information-Request from
// the link-local address to ff02::1:2 with our DUID-LL; retransmissions double; only a Reply with
// our transaction ID, a Server Identifier and our Client Identifier is taken; refresh after the
// Information Refresh Time.
TEST_F(Ipv6Router, StatelessDhcpv6) {
    bring_up();
    Dhcpv6Client<S> client{stack};
    std::vector<Dhcpv6Info> infos;
    ASSERT_TRUE(client.start(granted(client),
        [](void* c, InterfaceId, const Dhcpv6Info& i) noexcept {
            static_cast<std::vector<Dhcpv6Info>*>(c)->push_back(i);
        },
        &infos));
    const auto step = [&](std::uint32_t ms) {
        poll(ms);
        client.service();
        std::vector<Frame6> out;
        for (auto& f : sent()) {
            if (f.ethertype() == ethertype_ipv6 && f.next_header() == ip6::udp && load_be16(f.l4() + 2) == 547) {
                out.push_back(f);
            }
        }
        return out;
    };
    for (int i = 0; i < 5; ++i) {
        EXPECT_TRUE(step(1000).empty()) << "no O flag yet";
    }
    deliver(ra(1800, {}, 0, 255, router_ll, ip6::ra_other));
    std::vector<Frame6> requests;
    std::vector<std::uint32_t> times;
    for (std::uint32_t t = 0; t < 8000; t += 100) {
        for (auto& f : step(100)) {
            requests.push_back(f);
            times.push_back(now);
        }
    }
    ASSERT_GE(requests.size(), 3u);
    const Frame6& r = requests[0];
    EXPECT_EQ(r.dst(), dhcp6::all_servers);
    EXPECT_EQ(r.src(), ll);
    EXPECT_TRUE(r.checksum_ok());
    const std::byte* m = r.l4() + 8;
    EXPECT_EQ(m[0], std::byte{dhcp6::msg_information_request});
    EXPECT_EQ(load_be16(m + 4), dhcp6::opt_client_id);
    EXPECT_EQ(load_be16(m + 8), 3) << "DUID-LL";
    EXPECT_EQ(MacAddress::load(m + 12), test::device_mac);
    const std::uint32_t xid = load_be32(m) & 0xFFFFFF;
    EXPECT_EQ(load_be32(requests[1].l4() + 8) & 0xFFFFFF, xid) << "one exchange";
    EXPECT_GT(load_be16(requests[1].l4() + 8 + 22), 0) << "elapsed time";
    const std::uint32_t gap1 = times[1] - times[0], gap2 = times[2] - times[1];
    EXPECT_GE(gap1, 900u);
    EXPECT_LE(gap1, 1200u);
    EXPECT_GE(gap2, 1600u) << "doubled";
    EXPECT_LE(gap2, 2600u);

    const Ipv6Address dns6 = *parse_ipv6("2001:db8::53"), sntp6 = *parse_ipv6("2001:db8::123");
    const auto reply = [&](std::uint32_t id, bool with_client_id, bool with_server_id, std::uint16_t status = 0) {
        std::vector<std::byte> o(4);
        store_be32(o.data(), static_cast<std::uint32_t>(dhcp6::msg_reply) << 24 | id);
        const auto option = [&](std::uint16_t code, std::span<const std::byte> v) {
            const std::size_t at = o.size();
            o.resize(at + 4);
            store_be16(o.data() + at, code);
            store_be16(o.data() + at + 2, static_cast<std::uint16_t>(v.size()));
            o.insert(o.end(), v.begin(), v.end());
        };
        if (with_client_id) {
            option(dhcp6::opt_client_id, {m + 8, 10});
        }
        if (with_server_id) {
            const std::array<std::byte, 4> sid{std::byte{0}, std::byte{4}, std::byte{1}, std::byte{2}};
            option(dhcp6::opt_server_id, sid);
        }
        if (status != 0) {
            std::array<std::byte, 2> st{};
            store_be16(st.data(), status);
            option(dhcp6::opt_status_code, st);
        }
        std::array<std::byte, 16> a{};
        dns6.store(a.data());
        option(dhcp6::opt_dns_servers, a);
        sntp6.store(a.data());
        option(dhcp6::opt_sntp_servers, a);
        std::array<std::byte, 4> irt{};
        store_be32(irt.data(), 700);
        option(dhcp6::opt_information_refresh_time, irt);
        std::vector<std::byte> u(8 + o.size());
        store_be16(u.data(), 547);
        store_be16(u.data() + 2, 546);
        store_be16(u.data() + 4, static_cast<std::uint16_t>(u.size()));
        std::memcpy(u.data() + 8, o.data(), o.size());
        store_be16(u.data() + 6, checksum_finish(checksum_add(u, pseudo_header_sum(router_ll, ll, ip6::udp, u.size()))));
        deliver(ipv6(ip6::udp, u, ll, router_ll, 64, router_mac));
        client.service();
    };
    reply(xid ^ 1, true, true);
    reply(xid, false, true);
    reply(xid, true, false);
    reply(xid, true, true, 2);  // NoAddrsAvail... an error status
    EXPECT_TRUE(infos.empty());
    reply(xid, true, true);
    ASSERT_EQ(infos.size(), 1u);
    EXPECT_EQ(infos[0].dns[0], dns6);
    EXPECT_EQ(infos[0].sntp[0], sntp6);
    EXPECT_EQ(infos[0].refresh_s, 700u);
    EXPECT_TRUE(step(600'000).empty());
    EXPECT_EQ(step(100'000).size(), 1u) << "refresh after 700 s";
}

// The network thread sleeps until Stack::next_deadline(): polled only then, the stack must do
// everything a stack polled every second does - DAD, router solicitations, MLD reports, lifetimes -
// in the same second. A timer missing in next_deadline() would be noticed only when some frame arrives.
TEST_F(Ipv6Router, SleepingUntilTheDeadlineMissesNothing) {
    poll();
    std::size_t polls = 0;
    const auto sleep_until = [&](std::uint32_t end) {
        std::vector<std::pair<std::uint32_t, std::uint8_t>> out;  // when, ICMPv6 type
        for (;;) {
            const std::uint32_t d = stack.next_deadline();
            if (d == 0 || d > end) {
                now = end;
                return out;
            }
            poll(d > now ? d - now : 0);
            for (const auto& f : sent()) {
                if (f.ethertype() == ethertype_ipv6 && f.next_header() == ip6::icmp) {
                    out.emplace_back(now, f.icmp_type());
                }
            }
            if (++polls > 5'000) {
                ADD_FAILURE() << "the deadline does not advance: " << d << " at " << now;
                return out;
            }
        }
    };
    const auto count = [](const auto& frames, std::uint8_t type) {
        return std::ranges::count_if(frames, [&](const auto& f) { return f.second == type; });
    };
    const auto start = sleep_until(now + 30'000);
    EXPECT_EQ(count(start, ip6::neighbor_solicitation), 1) << "the DAD probe";
    EXPECT_EQ(count(start, ip6::router_solicitation), 3);
    EXPECT_GE(count(start, ip6::mld_report_v2), 2) << "the solicited-node group, repeated";
    EXPECT_FALSE(stack.ipv6().link_local(eth).is_unspecified());

    // a prefix that is preferred for 20 s and valid for 60 s, a router for 40 s
    const Ipv6Address prefix = *parse_ipv6("2001:db8:5::");
    deliver(ra(40, {prefix_option(prefix, 64, ip6::prefix_on_link | ip6::prefix_autonomous, 60, 20)}));
    const std::uint32_t t0 = now;
    AddressState state{};
    (void)sleep_until(t0 + 15'000);
    ASSERT_FALSE(slaac(prefix, &state).is_unspecified());
    EXPECT_EQ(state, AddressState::Preferred);
    (void)sleep_until(t0 + 22'000);
    EXPECT_FALSE(slaac(prefix, &state).is_unspecified());
    EXPECT_EQ(state, AddressState::Deprecated);
    std::array<Ipv6Address, 2> routers{};
    EXPECT_EQ(stack.ipv6().routers(eth, routers), 1u);
    (void)sleep_until(t0 + 42'000);
    EXPECT_EQ(stack.ipv6().routers(eth, routers), 0u);
    (void)sleep_until(t0 + 62'000);
    EXPECT_TRUE(slaac(prefix).is_unspecified());
    EXPECT_LT(polls, 500u) << "asleep most of the time";
}

// RFC 3810 5.1.9 / RFC 2710 4: a query for one group is answered for that group only; leaving a
// group is reported, with MLDv1 as Done.
TEST_F(Ipv6Stack, MldGroupQueryAndLeave) {
    bring_up();
    const Ipv6Address group = *parse_ipv6("ff05::1234");
    const Ipv6Address router = *parse_ipv6("fe80::99");
    const auto query = [&](const Ipv6Address& about, std::uint16_t delay, bool v1) {
        std::vector<std::byte> body(v1 ? 20 : 24);
        store_be16(body.data(), delay);
        about.store(body.data() + 4);
        std::vector<std::byte> hbh = {std::byte{ip6::icmp}, std::byte{0}, std::byte{5}, std::byte{2},
                                      std::byte{0}, std::byte{0}, std::byte{1}, std::byte{0}};
        const auto m = Ipv6Stack::icmp(ip6::mld_query, 0, body, router, about);
        hbh.insert(hbh.end(), m.begin(), m.end());
        return ipv6(ip6::hop_by_hop, hbh, about, router, 1);
    };
    ASSERT_TRUE(stack.ipv6().join(eth, group));
    ASSERT_TRUE(stack.ipv6().join(eth, group));  // two users of the group
    for (int i = 0; i < 5; ++i) {
        poll(1000);
    }
    (void)sent();
    deliver(query(group, 1000, false));
    poll(1001);
    auto frames = sent();
    ASSERT_EQ(frames.size(), 1u);
    ASSERT_TRUE(frames[0].icmp(ip6::mld_report_v2));
    EXPECT_EQ(Ipv6Address::load(frames[0].l4() + 12), group);
    // 5.1.3: 0x8000 is the exponential form of 32768 ms; the random delay here is 1 + 100000 % 32769
    deliver(query(group, 0x8000, false));
    poll(1693);
    EXPECT_TRUE(sent().empty());
    poll(1);
    EXPECT_EQ(sent().size(), 1u);

    stack.ipv6().leave(eth, group);
    EXPECT_TRUE(sent().empty()) << "one user is left";
    stack.ipv6().leave(eth, group);
    frames = sent();
    ASSERT_EQ(frames.size(), 1u);
    ASSERT_TRUE(frames[0].icmp(ip6::mld_report_v2));
    EXPECT_EQ(std::to_integer<int>(frames[0].l4()[8]), 3) << "CHANGE_TO_INCLUDE";

    ASSERT_TRUE(stack.ipv6().join(eth, group));
    deliver(query(group, 1000, true));  // an MLDv1 querier
    for (int i = 0; i < 5; ++i) {
        poll(1000);
    }
    (void)sent();
    stack.ipv6().leave(eth, group);
    frames = sent();
    ASSERT_EQ(frames.size(), 1u);
    EXPECT_TRUE(frames[0].icmp(ip6::mld_done));
    EXPECT_EQ(frames[0].dst(), *parse_ipv6("ff02::2"));
}

// RFC 4861 7.2.5: a router that advertises itself without the R flag is no default router any more.
TEST_F(Ipv6Router, RouterThatBecomesAHostIsDropped) {
    bring_up();
    ASSERT_TRUE(stack.ipv6().add_router(eth, peer_ll));
    std::array<Ipv6Address, 2> routers{};
    deliver(echo_request(ll));
    const auto resolve = sent();
    ASSERT_TRUE(find(resolve, ip6::neighbor_solicitation));
    deliver(na(peer_ll, ip6::na_solicited | ip6::na_override | ip6::na_router, ll));
    EXPECT_EQ(stack.ipv6().routers(eth, routers), 1u);
    deliver(na(peer_ll, ip6::na_solicited | ip6::na_override, ll));
    EXPECT_EQ(stack.ipv6().routers(eth, routers), 0u);
}
