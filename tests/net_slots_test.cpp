// SPDX-License-Identifier: MIT
//
// The stack's places counted at compile time (rtos/net/slots.hpp, NetRuntime in service.hpp).
// What must not compile is in tests/net_slots (ctest net_slots_*).
#include <gtest/gtest.h>

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "net_fixture.hpp"
#include "net_grant.hpp"
#include "rtos/log/log.hpp"
#include "rtos/modbus/register_bank.hpp"
#include "rtos/net/bacnet_ip.hpp"
#include "rtos/net/dhcp.hpp"
#include "rtos/net/dhcp_server.hpp"
#include "rtos/net/dhcpv6.hpp"
#include "rtos/net/dns_resolver.hpp"
#include "rtos/net/http_redirect.hpp"
#include "rtos/net/https_server.hpp"
#include "rtos/net/mdns.hpp"
#include "rtos/net/modbus_tcp_server.hpp"
#include "rtos/net/mqtt_registers.hpp"
#include "rtos/net/opcua_server.hpp"
#include "rtos/net/service.hpp"
#include "rtos/net/sntp.hpp"

namespace {

using namespace rtos::net;
using namespace test;

struct Dual : DefaultStackConfig {
    static constexpr bool ipv6 = true;
};
using Stack6 = Stack<TestPool, Dual>;

// ---- what each service takes -------------------------------------------------------------------
static_assert(net_slots_of<DhcpClient<TestStack>>() == NetSlots{.udp_sockets = 1, .event_handlers = 1});
static_assert(net_slots_of<Dhcpv6Client<Stack6>>() == NetSlots{.udp_sockets = 1, .event_handlers = 1});
static_assert(net_slots_of<DhcpServer<TestStack>>() == NetSlots{.udp_sockets = 1});
static_assert(net_slots_of<DnsResolver<TestStack>>() == NetSlots{.udp_sockets = 2});
static_assert(net_slots_of<DnsResolver<TestStack, 4, 5>>() == NetSlots{.udp_sockets = 5});
static_assert(net_slots_of<MdnsResponder<TestStack>>() == NetSlots{.udp_sockets = 1, .event_handlers = 1});
static_assert(net_slots_of<SntpClient<TestStack>>() == NetSlots{.udp_sockets = 1});
static_assert(net_slots_of<BacnetIpServer<TestStack>>() == NetSlots{.udp_sockets = 1, .event_handlers = 1});
static_assert(net_slots_of<HttpRedirectServer<TestStack>>() == NetSlots{.tcp_listeners = 1});
static_assert(net_slots_of<HttpsServer<TestStack, 1>>() == NetSlots{.tcp_listeners = 2});  // and the redirect
static_assert(net_slots_of<ModbusTcpServer<TestStack>>() == NetSlots{.tcp_listeners = 1});
static_assert(net_slots_of<OpcUaServer<TestStack>>() == NetSlots{.tcp_listeners = 1});
static_assert(net_slots_of<MqttRegisters<TestStack, 3>>() == NetSlots{});

/// A service of an application without network places.
struct AppTasks {
    std::string* order = nullptr;
    char tag = '-';
    void service() noexcept {
        if (order != nullptr) {
            order->push_back(tag);
        }
    }
    [[nodiscard]] std::uint32_t next_deadline() const noexcept { return 0; }
};
static_assert(net_slots_of<AppTasks>() == NetSlots{});

/// A service of an application on the bare stack: a UDP port and the events.
struct Watcher {
    using NetParts = NetPartList<UdpSocketSlot, EventHandlerSlot>;
    TestStack& stack;
    int datagrams = 0;
    UdpHandler udp{this, [](void* s, const UdpDatagram&) noexcept { ++static_cast<Watcher*>(s)->datagrams; }};
    NetEventHandler events{};
    [[nodiscard]] bool start(NetGrant<Watcher> grant, std::uint16_t port) noexcept {
        return stack.udp_bind(grant.part(UdpSocketSlot{}), port, udp) &&
               stack.subscribe(grant.part(EventHandlerSlot{}), events);
    }
    void service() noexcept {}
    [[nodiscard]] std::uint32_t next_deadline() const noexcept { return 0; }
};

class NetSlotsTest : public NetTest {};

TEST_F(NetSlotsTest, TheListAddsUpAndStartsItsServices) {
    rtos::modbus::RegisterBank<4, 0> registers;
    ModbusTcpServer<TestStack, 1> modbus{stack, registers};
    Watcher watcher{stack};
    AppTasks app;
    NetRuntime runtime{stack, service<"app">(app), service<"modbus">(modbus), service<"watcher">(watcher)};
    static_assert(decltype(runtime)::slots == NetSlots{1, 1, 1});
    static_assert(runtime.size() == 3);
    EXPECT_EQ(runtime.name(0), "app");
    EXPECT_EQ(runtime.name(2), "watcher");

    ASSERT_TRUE(runtime.start<"modbus">(502));
    ASSERT_TRUE(runtime.start<"watcher">(4000));
    EXPECT_FALSE(runtime.start<"modbus">(502));  // the service's own result: the port is in use
    deliver(udp(5000, 4000, as_bytes("x")));
    EXPECT_EQ(watcher.datagrams, 1);
}

// Started twice on disjoint interfaces: the list says 2, both places count.
TEST_F(NetSlotsTest, AServiceStartedTwiceCountsTwice) {
    const InterfaceId second = 1;
    rtos::modbus::RegisterBank<4, 0> registers;
    ModbusTcpServer<TestStack, 1> modbus{stack, registers};
    NetRuntime runtime{stack, service<"modbus", 2>(modbus)};
    static_assert(decltype(runtime)::slots == NetSlots{.tcp_listeners = 2});
    EXPECT_TRUE(runtime.start<"modbus">(502, InterfaceSet::of({eth})));
    EXPECT_TRUE((runtime.start<"modbus", 1>(502, InterfaceSet::of({second}))));
}

TEST_F(NetSlotsTest, ServicesRunInTheOrderOfTheList) {
    std::string order;
    AppTasks a{&order, 'a'}, b{&order, 'b'}, c{&order, 'c'};
    NetRuntime runtime{stack, service<"b">(b), service<"c">(c), service<"a">(a)};
    (void)runtime.run_once(now);
    (void)runtime.run_once(now);
    EXPECT_EQ(order, "bcabca");
}

// A combination: stop() gives the UDP socket back but the events stay subscribed + a new start()
// subscribed the same handler again. After some restarts the table was full and start() failed.
TEST_F(NetSlotsTest, RestartsKeepOneEventHandler) {
    DhcpClient<TestStack> dhcp{stack, eth, "fcu", {}};
    NetRuntime runtime{stack, service<"dhcp">(dhcp)};
    for (std::size_t i = 0; i < 2 * TestStack::Config::event_handlers; ++i) {
        ASSERT_TRUE(runtime.start<"dhcp">()) << "start " << i;
        dhcp.stop();
    }
}

}  // namespace
