// SPDX-License-Identifier: MIT
//
// BACnet/IP (rtos/net/bacnet_ip.hpp) through the network stack: BVLC framing, broadcasts on
// the subnet, BBMD (Annex J.4: BDT, FDT, forwarding) and foreign device registration (J.5).
#include <gtest/gtest.h>

#include <array>
#include <initializer_list>
#include <vector>

#include "net_grant.hpp"
#include "net_fixture.hpp"
#include "trace_fixture.hpp"
#include "rtos/bacnet/device.hpp"
#include "rtos/modbus/register_bank.hpp"
#include "rtos/net/bacnet_ip.hpp"

namespace {

using namespace test;
namespace bn = rtos::bacnet;

std::vector<std::byte> bytes(std::initializer_list<int> v) {
    std::vector<std::byte> out;
    for (const int b : v) {
        out.push_back(static_cast<std::byte>(b));
    }
    return out;
}

constexpr std::uint16_t bip = 47808;
constexpr Ipv4Address subnet_broadcast = Ipv4Address::from(192, 168, 77, 255);
constexpr Ipv4Address gateway = Ipv4Address::from(192, 168, 77, 254);
constexpr MacAddress gateway_mac = MacAddress::from(0x02, 0x00, 0x00, 0x00, 0x00, 0xFE);
constexpr std::array<bn::PointDef, 1> points{{
    {.type = bn::ObjectType::AnalogInput, .instance = 5, .name = "Temperatur",
     .value = {rtos::modbus::Table::Input, 0}},
}};

/// BVLC + NPDU (no routing) + APDU.
std::vector<std::byte> bvlc(bn::BvlcFunction f, const std::vector<std::byte>& body) {
    std::vector<std::byte> m = bytes({0x81, static_cast<int>(f), 0, 0});
    m.insert(m.end(), body.begin(), body.end());
    m[2] = static_cast<std::byte>(m.size() >> 8);
    m[3] = static_cast<std::byte>(m.size());
    return m;
}
std::vector<std::byte> npdu(const std::vector<std::byte>& apdu, bool expecting_reply = false) {
    std::vector<std::byte> n = bytes({0x01, expecting_reply ? 0x04 : 0x00});
    n.insert(n.end(), apdu.begin(), apdu.end());
    return n;
}
const std::vector<std::byte> who_is = bytes({0x10, 0x08});
const std::vector<std::byte> read_pv = bytes({0x00, 0x05, 0x01, 0x0C, 0x0C, 0x00, 0x00, 0x00, 0x05, 0x19, 0x55});

std::vector<std::byte> payload(const Frame& f) {
    const auto p = f.udp_payload();
    return {reinterpret_cast<const std::byte*>(p.data()), reinterpret_cast<const std::byte*>(p.data()) + p.size()};
}

class BacnetIpTest : public NetTest {
protected:
    rtos::modbus::RegisterBank<4, 4> bank;
    bn::DeviceStorage<1, 0, 0, 0, 2, 2> storage;
    bn::Device device{bn::DeviceConfig{.instance = 7, .name = "FCU"}, {points, {}, {}}, storage.view(), bank};

    std::vector<Frame> bacnet_frames() {
        std::vector<Frame> out;
        for (Frame& f : sent()) {
            if (f.ethertype() == ethertype_ipv4 && f.ip_protocol() == ip_proto_udp && f.udp_src_port() == bip) {
                out.push_back(std::move(f));
            }
        }
        return out;
    }
};

TEST_F(BacnetIpTest, AnnouncesAndAnswersWhoIsOnTheSubnet) {
    rtos::net::BacnetIpServer<TestStack> server{stack, device};
    ASSERT_TRUE(server.start(granted(server)));
    poll();
    auto f = bacnet_frames();
    ASSERT_EQ(f.size(), 1u);  // the I-Am at start
    EXPECT_EQ(f[0].ip_dst(), subnet_broadcast);
    const auto announce = payload(f[0]);
    EXPECT_EQ(announce[1], std::byte{0x0B});  // Original-Broadcast-NPDU
    deliver(udp(bip, bip, bvlc(bn::BvlcFunction::OriginalBroadcastNpdu, npdu(who_is)), subnet_broadcast));
    f = bacnet_frames();
    ASSERT_EQ(f.size(), 1u);
    EXPECT_EQ(f[0].ip_dst(), subnet_broadcast);
    const auto m = payload(f[0]);
    // BVLC Original-Broadcast, NPDU (local), I-Am of device 7
    EXPECT_EQ(m, bvlc(bn::BvlcFunction::OriginalBroadcastNpdu,
                      npdu(bytes({0x10, 0x00, 0xC4, 0x02, 0x00, 0x00, 0x07, 0x22, 0x04, 0x00, 0x91, 0x03, 0x21, 0x00}))));
}

TEST_F(BacnetIpTest, UnicastRequestGetsUnicastResponse) {
    rtos::net::BacnetIpServer<TestStack> server{stack, device};
    ASSERT_TRUE(server.start(granted(server)));
    poll();
    (void)bacnet_frames();
    bank.set_input(0, 72);
    deliver(udp(50000, bip, bvlc(bn::BvlcFunction::OriginalUnicastNpdu, npdu(read_pv, true))));
    const auto f = bacnet_frames();
    ASSERT_EQ(f.size(), 1u);
    EXPECT_EQ(f[0].ip_dst(), peer_ip);
    EXPECT_EQ(f[0].udp_dst_port(), 50000);
    EXPECT_EQ(payload(f[0]), bvlc(bn::BvlcFunction::OriginalUnicastNpdu,
                                  npdu(bytes({0x30, 0x01, 0x0C, 0x0C, 0x00, 0x00, 0x00, 0x05, 0x19, 0x55, 0x3E, 0x44,
                                              0x42, 0x90, 0x00, 0x00, 0x3F}))));
}

TEST_F(BacnetIpTest, RoutedRequestIsAnsweredThroughTheRouter) {
    rtos::net::BacnetIpServer<TestStack> server{stack, device};
    ASSERT_TRUE(server.start(granted(server)));
    poll();
    (void)bacnet_frames();
    // from station 0x42 on network 9, through the router at the peer address
    std::vector<std::byte> n = bytes({0x01, 0x0C, 0x00, 0x09, 0x01, 0x42});
    n.insert(n.end(), read_pv.begin(), read_pv.end());
    deliver(udp(bip, bip, bvlc(bn::BvlcFunction::OriginalUnicastNpdu, n)));
    const auto f = bacnet_frames();
    ASSERT_EQ(f.size(), 1u);
    const auto m = payload(f[0]);
    EXPECT_EQ(std::vector<std::byte>(m.begin() + 4, m.begin() + 11), bytes({0x01, 0x20, 0x00, 0x09, 0x01, 0x42, 0xFF}));
    // a message for another network is not for this device (not a router)
    std::vector<std::byte> other = bytes({0x01, 0x24, 0x00, 0x05, 0x00, 0xFF});
    other.insert(other.end(), read_pv.begin(), read_pv.end());
    deliver(udp(bip, bip, bvlc(bn::BvlcFunction::OriginalUnicastNpdu, other)));
    EXPECT_TRUE(bacnet_frames().empty());
    EXPECT_EQ(server.stats().not_for_us, 1u);
}

TEST_F(BacnetIpTest, NormalModeNaksBbmdMessages) {
    rtos::net::BacnetIpServer<TestStack> server{stack, device};
    ASSERT_TRUE(server.start(granted(server)));
    poll();
    (void)bacnet_frames();
    deliver(udp(bip, bip, bvlc(bn::BvlcFunction::ReadBdt, {})));
    deliver(udp(bip, bip, bvlc(bn::BvlcFunction::RegisterForeignDevice, bytes({0x00, 0x3C}))));
    const auto f = bacnet_frames();
    ASSERT_EQ(f.size(), 2u);
    EXPECT_EQ(payload(f[0]), bytes({0x81, 0x00, 0x00, 0x06, 0x00, 0x20}));
    EXPECT_EQ(payload(f[1]), bytes({0x81, 0x00, 0x00, 0x06, 0x00, 0x30}));
}

TEST_F(BacnetIpTest, BbmdForwardsBroadcastsAndServesForeignDevices) {
    constexpr Ipv4Address peer_bbmd = Ipv4Address::from(10, 1, 0, 1);
    const std::array<bn::BdtEntry, 2> bdt{{{{device_ip.value, bip}, 0xFFFF'FFFF}, {{peer_bbmd.value, bip}, 0xFFFF'FFFF}}};
    prime_arp(gateway, gateway_mac);  // the peer BBMD is reached through the gateway
    rtos::net::BacnetIpServer<TestStack> server{stack, device, {.mode = bn::IpMode::Bbmd, .bdt = bdt}};
    ASSERT_TRUE(server.start(granted(server)));
    poll();
    auto f = bacnet_frames();
    // I-Am: local broadcast + Forwarded-NPDU to the peer BBMD (via the gateway), not to itself
    ASSERT_EQ(f.size(), 2u);
    EXPECT_EQ(f[0].ip_dst(), subnet_broadcast);
    EXPECT_EQ(f[1].ip_dst(), peer_bbmd);
    const auto fwd = payload(f[1]);
    EXPECT_EQ(fwd[1], std::byte{0x04});
    EXPECT_EQ(std::vector<std::byte>(fwd.begin() + 4, fwd.begin() + 10), bytes({192, 168, 77, 2, 0xBA, 0xC0}));

    // a foreign device registers (TTL 60 s) and reads the FDT
    deliver(udp(bip, bip, bvlc(bn::BvlcFunction::RegisterForeignDevice, bytes({0x00, 0x3C}))));
    f = bacnet_frames();
    ASSERT_EQ(f.size(), 1u);
    EXPECT_EQ(payload(f[0]), bytes({0x81, 0x00, 0x00, 0x06, 0x00, 0x00}));
    deliver(udp(bip, bip, bvlc(bn::BvlcFunction::ReadFdt, {})));
    f = bacnet_frames();
    ASSERT_EQ(f.size(), 1u);
    EXPECT_EQ(payload(f[0]), bytes({0x81, 0x07, 0x00, 0x0E, 192, 168, 77, 1, 0xBA, 0xC0, 0x00, 0x3C, 0x00, 0x5A}));

    // its Distribute-Broadcast-To-Network: processed (I-Am), on the subnet and to the peer
    deliver(udp(bip, bip, bvlc(bn::BvlcFunction::DistributeBroadcastToNetwork, npdu(who_is))));
    f = bacnet_frames();
    std::size_t to_subnet = 0, to_peer = 0, to_fd = 0;
    for (const Frame& x : f) {
        to_subnet += x.ip_dst() == subnet_broadcast;
        to_peer += x.ip_dst() == peer_bbmd;
        to_fd += x.ip_dst() == peer_ip;
    }
    // Who-Is: forwarded to the subnet and the peer; the I-Am: subnet, peer and the foreign device
    EXPECT_EQ(to_subnet, 2u);
    EXPECT_EQ(to_peer, 2u);
    EXPECT_EQ(to_fd, 1u);

    // read the BDT back
    deliver(udp(bip, bip, bvlc(bn::BvlcFunction::ReadBdt, {})));
    f = bacnet_frames();
    ASSERT_EQ(f.size(), 1u);
    EXPECT_EQ(payload(f[0]).size(), 4u + 20u);

    // after TTL + 30 s the registration is gone: Distribute-Broadcast is refused
    poll(91'000);
    server.service();
    (void)bacnet_frames();
    deliver(udp(bip, bip, bvlc(bn::BvlcFunction::DistributeBroadcastToNetwork, npdu(who_is))));
    f = bacnet_frames();
    ASSERT_EQ(f.size(), 1u);
    EXPECT_EQ(payload(f[0]), bytes({0x81, 0x00, 0x00, 0x06, 0x00, 0x60}));
}

TEST_F(BacnetIpTest, BbmdRebroadcastsTwoHopForwardsFromPeers) {
    constexpr Ipv4Address peer_bbmd = Ipv4Address::from(10, 1, 0, 1);
    const std::array<bn::BdtEntry, 2> bdt{{{{device_ip.value, bip}, 0xFFFF'FFFF}, {{peer_bbmd.value, bip}, 0xFFFF'FFFF}}};
    prime_arp(gateway, gateway_mac);  // the peer BBMD is reached through the gateway
    rtos::net::BacnetIpServer<TestStack> server{stack, device, {.mode = bn::IpMode::Bbmd, .bdt = bdt}};
    ASSERT_TRUE(server.start(granted(server)));
    poll();
    (void)bacnet_frames();
    // Forwarded-NPDU from the peer (via the gateway's MAC) by unicast, origin 10.1.0.9
    std::vector<std::byte> body = bytes({10, 1, 0, 9, 0xBA, 0xC0});
    const auto n = npdu(bytes({0x10, 0x08, 0x09, 0x00, 0x19, 0x05}));  // Who-Is 0..5: not for device 7
    body.insert(body.end(), n.begin(), n.end());
    deliver(udp(bip, bip, bvlc(bn::BvlcFunction::ForwardedNpdu, body), device_ip, peer_bbmd));
    const auto f = bacnet_frames();
    ASSERT_EQ(f.size(), 1u);
    EXPECT_EQ(f[0].ip_dst(), subnet_broadcast);
    const auto m = payload(f[0]);
    EXPECT_EQ(m[1], std::byte{0x04});
    EXPECT_EQ(std::vector<std::byte>(m.begin() + 4, m.begin() + 10), bytes({10, 1, 0, 9, 0xBA, 0xC0}));
    // the same from a station that is not in the BDT is dropped
    deliver(udp(bip, bip, bvlc(bn::BvlcFunction::ForwardedNpdu, body)));
    EXPECT_TRUE(bacnet_frames().empty());
}

TEST_F(BacnetIpTest, ForeignDeviceRegistersAndDistributesBroadcasts) {
    constexpr Ipv4Address bbmd = Ipv4Address::from(192, 168, 77, 1);
    rtos::net::BacnetIpServer<TestStack> server{
        stack, device, {.mode = bn::IpMode::Foreign, .fd_bbmd = bbmd, .fd_ttl_s = 60}};
    ASSERT_TRUE(server.start(granted(server)));
    server.service();
    poll();
    auto f = bacnet_frames();
    // the I-Am of start() as Distribute-Broadcast-To-Network, then the registration
    ASSERT_EQ(f.size(), 2u);
    EXPECT_EQ(payload(f[0])[1], std::byte{0x09});
    EXPECT_EQ(payload(f[1]), bytes({0x81, 0x05, 0x00, 0x06, 0x00, 0x3C}));
    deliver(udp(bip, bip, bytes({0x81, 0x00, 0x00, 0x06, 0x00, 0x30}), device_ip, bbmd));
    EXPECT_FALSE(server.fd_registered());
    EXPECT_EQ(server.port(0).reliability, bn::Reliability::RenewFdRegistrationFailure);
    deliver(udp(bip, bip, bytes({0x81, 0x00, 0x00, 0x06, 0x00, 0x00}), device_ip, bbmd));
    EXPECT_TRUE(server.fd_registered());
    // re-registration after TTL/2
    poll(30'000);
    server.service();
    poll();
    f = bacnet_frames();
    ASSERT_EQ(f.size(), 1u);
    EXPECT_EQ(payload(f[0])[1], std::byte{0x05});
}

TEST_F(BacnetIpTest, MalformedDatagramsAreCounted) {
    rtos::net::BacnetIpServer<TestStack> server{stack, device};
    ASSERT_TRUE(server.start(granted(server)));
    poll();
    (void)bacnet_frames();
    deliver(udp(bip, bip, bytes({0x81, 0x0A, 0x00, 0x09, 0x01})));           // length mismatch
    deliver(udp(bip, bip, bvlc(bn::BvlcFunction::OriginalUnicastNpdu, bytes({0x02, 0x00}))));  // NPDU version
    EXPECT_EQ(server.stats().malformed, 2u);
    EXPECT_EQ(server.activity()[0].received, 2u);
    EXPECT_EQ(server.activity()[0].errors, 2u);
    EXPECT_EQ(server.activity()[0].peer, peer_ip);
    EXPECT_TRUE(bacnet_frames().empty());
}

TEST_F(BacnetIpTest, TracesRequestsWithObjectPropertyAndValue) {
    rtos::net::BacnetIpServer<TestStack> server{stack, device};
    ASSERT_TRUE(server.start(granted(server)));
    test::TraceLog log;
    server.set_trace(log.sink());
    const auto request = [&](std::initializer_list<int> apdu) {
        auto npdu = bytes({0x01, 0x04});
        const auto a = bytes(apdu);
        npdu.insert(npdu.end(), a.begin(), a.end());
        deliver(udp(bip, bip, bvlc(bn::BvlcFunction::OriginalUnicastNpdu, npdu)));
    };
    request({0x00, 0x05, 0x01, 0x0C, 0x0C, 0x02, 0x3F, 0xFF, 0xFF, 0x19, 0x62});  // ReadProperty device,4194303 protocol-version
    request({0x00, 0x05, 0x02, 0x0C, 0x0C, 0x00, 0x3F, 0xFF, 0x00, 0x19, 0x55});  // an unknown analog input
    request({0x10, 0x08});                                                       // Who-Is
    const auto e = log.take();
    ASSERT_EQ(e.size(), 3u);
    EXPECT_EQ(e[0].op.code, 12);
    EXPECT_EQ(e[0].op.peer, rtos::net::IpAddress{peer_ip});
    EXPECT_EQ(e[0].op.interface, 0);
    EXPECT_EQ(e[0].op.item, 98u);
    EXPECT_FALSE(e[0].text.empty()) << "the object's name";
    EXPECT_EQ(e[0].op.kind, rtos::trace::ValueKind::Unsigned);
    EXPECT_EQ(e[0].op.value, 1u);
    EXPECT_FALSE(e[0].op.error);
    EXPECT_EQ(e[1].op.object, 0x003F'FF00u);
    EXPECT_EQ(e[1].op.status, 1u << 16 | 31u) << "object, unknown-object";
    EXPECT_EQ(e[2].op.code, rtos::trace::bacnet_unconfirmed | 8);
}

TEST_F(BacnetIpTest, BbmdTablesAreWrittenReadAndPruned) {
    rtos::net::BacnetIpServer<TestStack> server{stack, device, {.mode = bn::IpMode::Bbmd}};
    ASSERT_TRUE(server.start(granted(server)));
    poll();
    (void)bacnet_frames();
    const auto ask = [&](bn::BvlcFunction f, const std::vector<std::byte>& body) {
        deliver(udp(bip, bip, bvlc(f, body)));
        const auto f1 = bacnet_frames();
        return f1.size() == 1 ? payload(f1[0]) : std::vector<std::byte>{};
    };
    const auto success = bytes({0x81, 0x00, 0x00, 0x06, 0x00, 0x00});
    // Write-BDT with one peer, read back as it was written; a cut entry is refused and changes nothing
    const auto entry = bytes({10, 1, 0, 1, 0xBA, 0xC0, 255, 255, 255, 0});
    EXPECT_EQ(ask(bn::BvlcFunction::WriteBdt, entry), success);
    EXPECT_EQ(ask(bn::BvlcFunction::WriteBdt, bytes({10, 1, 0, 2, 0xBA})), bytes({0x81, 0x00, 0x00, 0x06, 0x00, 0x10}));
    EXPECT_EQ(ask(bn::BvlcFunction::ReadBdt, {}), bvlc(bn::BvlcFunction::ReadBdtAck, entry));
    // the same tables as the Network Port object's properties
    std::array<std::byte, 64> buf{};
    bn::Writer bdt(buf);
    server.encode_bdt(0, bdt);
    EXPECT_EQ(std::vector<std::byte>(bdt.data().begin(), bdt.data().end()),
              bytes({0x0E, 0x0E, 0x1C, 10, 1, 0, 1, 0x0F, 0x1A, 0xBA, 0xC0, 0x0F, 0x1C, 255, 255, 255, 0}));
    ASSERT_EQ(ask(bn::BvlcFunction::RegisterForeignDevice, bytes({0x00, 0x3C})), success);
    bn::Writer fdt(buf);
    server.encode_fdt(0, fdt);
    EXPECT_EQ(std::vector<std::byte>(fdt.data().begin(), fdt.data().end()),
              bytes({0x0D, 0x06, 192, 168, 77, 1, 0xBA, 0xC0, 0x19, 60, 0x29, 90}));  // TTL + 30 s grace
    // Delete-Foreign-Device-Table-Entry: once, then there is none
    const auto fd = bytes({192, 168, 77, 1, 0xBA, 0xC0});
    EXPECT_EQ(ask(bn::BvlcFunction::DeleteFdtEntry, fd), success);
    EXPECT_EQ(ask(bn::BvlcFunction::DeleteFdtEntry, fd), bytes({0x81, 0x00, 0x00, 0x06, 0x00, 0x50}));
    EXPECT_EQ(ask(bn::BvlcFunction::ReadFdt, {}), bvlc(bn::BvlcFunction::ReadFdtAck, {}));
}

TEST_F(BacnetIpTest, WhatIsNetworkNumberIsAnsweredLocally) {
    rtos::net::BacnetIpServer<TestStack> server{stack, device, {.network_number = 5}};
    ASSERT_TRUE(server.start(granted(server)));
    poll();
    (void)bacnet_frames();
    deliver(udp(bip, bip, bvlc(bn::BvlcFunction::OriginalBroadcastNpdu, bytes({0x01, 0x80, 0x12})), subnet_broadcast));
    const auto f = bacnet_frames();
    ASSERT_EQ(f.size(), 1u);
    EXPECT_EQ(f[0].ip_dst(), subnet_broadcast);
    EXPECT_EQ(payload(f[0]), bvlc(bn::BvlcFunction::OriginalBroadcastNpdu, bytes({0x01, 0x80, 0x13, 0x00, 0x05, 0x01})));
    // through a router (with a source network) it is not for us (6.4.19)
    deliver(udp(bip, bip, bvlc(bn::BvlcFunction::OriginalBroadcastNpdu, bytes({0x01, 0x88, 0x00, 0x09, 0x01, 0x42, 0x12})),
                subnet_broadcast));
    // messages with a vendor id, complete and cut off
    deliver(udp(bip, bip, bvlc(bn::BvlcFunction::OriginalUnicastNpdu, bytes({0x01, 0x80, 0x80, 0x01, 0x02}))));
    EXPECT_EQ(server.stats().malformed, 0u);
    deliver(udp(bip, bip, bvlc(bn::BvlcFunction::OriginalUnicastNpdu, bytes({0x01, 0x80, 0x80, 0x01}))));
    deliver(udp(bip, bip, bvlc(bn::BvlcFunction::OriginalUnicastNpdu, bytes({0x01, 0x80}))));
    EXPECT_EQ(server.stats().malformed, 2u);
    EXPECT_TRUE(bacnet_frames().empty());
}

}  // namespace
