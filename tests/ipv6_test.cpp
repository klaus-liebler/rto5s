// SPDX-License-Identifier: MIT
//
// IPv6 (docs/ipv6.md). The address tests follow RFC 4291 2.2 (text input) and RFC 5952
// (canonical text output, with its examples).
#include <gtest/gtest.h>

#include <string_view>

#include "rtos/net/address.hpp"
#include "rtos/net/checksum.hpp"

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

}  // namespace
