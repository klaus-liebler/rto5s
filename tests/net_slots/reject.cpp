// SPDX-License-Identifier: MIT
//
// Programs that must not compile (rtos/net/slots.hpp): the error has to name the mistake. CASE 0 is
// the correct program. ctest net_slots_* compiles each case and looks for the message (tests/CMakeLists.txt).
#include "rtos/modbus/register_bank.hpp"
#include "rtos/net/dhcp.hpp"
#include "rtos/net/dns_resolver.hpp"
#include "rtos/net/mdns.hpp"
#include "rtos/net/http_redirect.hpp"
#include "rtos/net/modbus_tcp_server.hpp"
#include "rtos/net/packet.hpp"
#include "rtos/net/service.hpp"
#include "rtos/net/stack.hpp"

namespace net = rtos::net;

struct Config : net::DefaultStackConfig {
    static constexpr std::size_t tcp_listeners = CASE == 1 ? 1 : 2;
    static constexpr std::size_t udp_sockets = CASE == 2 ? 3 : 4;
    static constexpr std::size_t event_handlers = CASE == 3 ? 1 : 2;
};
using Pool = net::PacketPool<16>;
using Stack = net::Stack<Pool, Config>;

/// An application's server that forgets to declare its TcpServer (case 5), or a second listener (6).
struct Server {
    using Tcp = net::HttpRedirectServer<Stack>;
    Stack& stack;
    Tcp tcp{stack};
#if CASE == 6
    using NetParts = net::NetPartList<net::UdpSocketSlot>;
#elif CASE != 5
    using NetParts = net::NetPartList<Tcp>;
#endif
    [[nodiscard]] bool start(net::NetGrant<Server> grant) noexcept { return tcp.start(grant.part(tcp)); }
    void service() noexcept { tcp.service(); }
    [[nodiscard]] std::uint32_t next_deadline() const noexcept { return tcp.next_deadline(); }
};

int main() {
    static Pool pool;
    static Stack stack{pool};
    static rtos::modbus::RegisterBank<4, 0> registers;
    static net::ModbusTcpServer<Stack, 1> modbus{stack, registers};
    static net::DhcpClient<Stack> dhcp{stack, 0, "x", {}};
    static net::DnsResolver<Stack> dns{stack};
    static net::MdnsResponder<Stack> mdns{stack, "x"};
    static Server server{stack};
    static net::NetRuntime runtime{stack,
                                   net::service<"modbus">(modbus),
                                   net::service<"server">(server),
                                   net::service<"dhcp">(dhcp),
                                   net::service<"dns">(dns),
#if CASE == 7
                                   net::service<"dns">(mdns)
#else
                                   net::service<"mdns">(mdns)
#endif
    };
    bool ok = runtime.start<"modbus">(502) && runtime.start<"server">() && runtime.start<"dhcp">() &&
              runtime.start<"mdns">();
    runtime.start<"dns">();
#if CASE == 4
    ok = ok && runtime.start<"opcua">(4840);
#elif CASE == 8
    ok = ok && runtime.start<"modbus", 1>(503);
#elif CASE == 9
    ok = ok && modbus.start(503);  // past the runtime
#elif CASE == 10
    runtime.start<"modbus">(502);
#endif
    return ok ? 0 : 1;
}
