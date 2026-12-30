// SPDX-License-Identifier: MIT
//
// Network firmware for the Factory Control Unit.
//
//   IPv4   DHCP (host name "fcu"); optionally a static fallback address when no
//          DHCP server answers within 10 s
//   DNS    servers from the DHCP lease (option 6)
//   mDNS   fcu.local
//   SNTP   server from DHCP option 42, else the DNS name sntp_host
//   Build configuration (fcu_net_config.hpp, generated from CMake cache variables):
//          preset "board" = real network (port 123, no fallback), preset "arm" =
//          emulation (SNTP port 12300, fallback 192.168.77.2/24 via 192.168.77.1)
//   HTTPS  https://fcu.local/        web app (brotli, compiled in with #embed)
//          https://fcu.local/blob    100 KB test blob (throughput)
//          POST /api/pbkdf2          the API hook and its background steps: the body (a password)
//                                    through PBKDF2-HMAC-SHA256 (rtos/auth/pbkdf2.hpp, salt
//                                    "rto5s-net-test", 1000 iterations, 32 per step), answered
//                                    as {"hash":"<hex>","cycles":n,"steps":n}
//          wss://fcu.local/ws        binary WebSocket, messages <= 512 bytes:
//            device -> browser  0x01 status (10 Hz, see send_status()), incl. cycle
//                               counts of TLS handshake, record crypto and echo
//                               0x21 echo reply (payload of the request)
//            browser -> device  0x10 set LED (1 byte: 0/1)
//                               0x20 echo request (up to 511 bytes)
//   Modbus TCP  port 502 (2 clients), unit id: any
//            holding 0     LED (0/1), the same LED as the WebSocket command
//            input 0..1    uptime in s (u32, high word first)
//            input 2       WebSocket clients
//            input 3       HTTPS requests (low 16 bits)
//            input 4       Modbus requests (low 16 bits)
//            input 5       OPC UA messages (low 16 bits)
//   OPC UA   opc.tcp://fcu.local:4840 (2 clients), Objects/FCU: Led (UInt16, holding 0),
//            Uptime (UInt32, input 0..1), WebSocketClients, HttpsRequests, ModbusRequests,
//            OpcUaMessages (UInt16, inputs 2..5) - the same registers as Modbus.
//            Basic256Sha256 Sign or SignAndEncrypt with a client certificate signed by the CA: read and
//            write; SecurityPolicy None: read only. RSA-2048 (OPC UA only, see CLAUDE.md).
//            Subscriptions (data changes) on every variable.
//   BACnet   BACnet/IP on UDP 47808, device 7 "fcu": Binary Output 1 "Led" (holding 0, priority
//            array), Analog Input 1 "Uptime" (s, inputs 0..1) - the same registers again; I-Am at
//            start and on Who-Is, ReadProperty(Multiple), WriteProperty, COV (rtos/bacnet)
//   MQTT     client of the broker fcu_net_config::mqtt_host (none: off), base topic "fcu": Led (holding 0)
//            and Uptime (inputs 0..1), Led is published when it changes (rtos/net/mqtt_registers.hpp)
//   SSH      log terminal on port 22: ssh -i certs/ssh_client.key.pem log@fcu.local shows the
//            log journal (boot log, then live lines); key: certs/ssh_client.pub
//
// One network thread owns the whole stack: it runs Stack::poll() whenever the ETH
// interrupt signals it (notify_from_isr) or the next protocol timer is due.
//
// Timing: DWT_CYCCNT at SYSCLK (250 MHz). On the hardware the cycle counts are
// real; in the emulators (Renode, QEMU -icount) they count instructions (CPI 1).
#include <algorithm>
#include <array>
#include <contracts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string_view>

#include "board/fcu.hpp"
#include "fcu_net_config.hpp"
#include "rtos/auth/pbkdf2.hpp"
#include "rtos/net/dhcp.hpp"
#include "rtos/net/dhcpv6.hpp"
#include "rtos/net/dns_resolver.hpp"
#include "rtos/log/log.hpp"
#include "rtos/bacnet/device.hpp"
#include "rtos/modbus/register_bank.hpp"
#include "rtos/net/https_server.hpp"
#include "rtos/net/log_terminal.hpp"
#include "rtos/net/bacnet_ip.hpp"
#include "rtos/net/modbus_tcp_server.hpp"
#include "rtos/net/mqtt_registers.hpp"
#include "rtos/net/opcua_server.hpp"
#include "rtos/net/service.hpp"
#include "rtos/net/mdns.hpp"
#include "rtos/net/sntp.hpp"
#include "rtos/net/ssh.hpp"
#include "rtos/net/stack.hpp"
#include "rtos/net/tls.hpp"
#include "rtos/net/tls_memory.hpp"
#include "rtos/opcua/clock.hpp"
#include "rtos/opcua/ns0_base.hpp"
#include "rtos/opcua/ns0_full.hpp"
#include "rtos/opcua/registers.hpp"
#include "register_map.hpp"         // generated from registers/*.cs by the builder (tools/builder/rto5s_builder)
#include "register_map_bacnet.hpp"
#include "register_map_opcua.hpp"
#include "board/chip.hpp"
#include "rtos/port/cortex_m/fault_record.hpp"
#include "rtos/rtos.hpp"
#include "rtos/time.hpp"

namespace {

// The kernel's and the network stack's settings: config/rto5s_config.hpp.
using Port = board::Port;
// Config has internal linkage: the kernel of this program is then known to be used here only, and GCC
// inlines and specialises it at -Os (performance_comparisons/RESULTS.md, "Kernel service latencies").
struct Config : rtos::DefaultConfig {};
using Kernel = rtos::Kernel<Port, Config>;

}  // namespace

Kernel kernel;
RTOS_BOARD_BIND_KERNEL(kernel)

namespace {

namespace net = rtos::net;

// ---- compiled-in assets (C++26 #embed) ------------------------------------------------
constexpr unsigned char index_html_br[] = {
#embed "index.html.br"
};
constexpr unsigned char test_blob[] = {
#embed "blob.bin"
};
constexpr unsigned char server_certificate[] = {
#embed "server.der"
};
constexpr unsigned char server_private_key[] = {
#embed "server.key.der"
};
constexpr unsigned char opcua_certificate[] = {
#embed "opcua.der"
};
constexpr unsigned char opcua_private_key[] = {
#embed "opcua.key.der"
};
constexpr unsigned char ca_certificate[] = {
#embed "ca.der"
};
constexpr unsigned char opcua_chain[] = {  // the OPC UA CA (RTOS_OPCUA_CA_CERT)
#embed "opcua_chain.der"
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

// ---- network stack ---------------------------------------------------------------------
using Pool = net::PacketPool<36>;
constexpr std::size_t eth_rx_descriptors = 8;
using Ethernet = board::Ethernet<Pool, eth_rx_descriptors>;
using NetConfig = net::DefaultStackConfig;  // config/rto5s_config.hpp
using Stack = net::Stack<Pool>;
// Buffer budget (stack.hpp): the receive ring keeps its buffers, the reserve is for
// receiving only, and every connection must still get at least one segment out.
static_assert(Pool::capacity() >= eth_rx_descriptors + NetConfig::rx_reserve + NetConfig::tcp_connections,
              "packet pool too small for RX ring + receive reserve + one segment per connection");
constexpr std::size_t max_https_sessions = 6;
using Server = net::HttpsServer<Stack, max_https_sessions>;

using fcu_net_config::sntp_host;
using fcu_net_config::sntp_port;
constexpr rtos::Tick dhcp_fallback_ms = 10'000;

RTOS_DMA_BUFFER Pool packet_pool;
RTOS_DMA_BUFFER Ethernet ethernet{packet_pool, board::mac_address(), board::phy_address};
Stack stack{packet_pool};
constexpr net::InterfaceId eth_if = 0;  // first attach(): Ethernet, unconfigured until DHCP
net::MdnsResponder<Stack> mdns{stack, "fcu"};
net::SntpClient<Stack> sntp{stack, net::Ipv4Address::any(), sntp_port, 60'000};
net::DnsResolver<Stack> dns{stack};

// ---- TLS + HTTPS ----------------------------------------------------------------------
// wolfSSL static pool (no heap) of TLS and OPC UA, sized from measurements (tls_memory.hpp):
// Renode net_test with 6 HTTPS sessions (5 downloads, a WebSocket), handshakes and the OPC UA
// RSA opens. Measured peak blocks (largest request): 64:43 (63), 128:14, 256:24, 512:4,
// 1024:2 (896), 2432-bucket:7 (2112), 16128-bucket:1 (5496), 29.6 KB in all. Block sizes fit the
// largest requests; counts are the peaks plus ~50 %, the largest blocks for 2 concurrent
// handshakes (max_handshakes) plus one. The 10 s report prints the marks (tls: pool peak).
// On the real FCU (hwtest, 13.12.2026) more sessions overlap their handshakes than in Renode:
// with 10 blocks of 2176 bytes the 5 parallel downloads plus WebSocket took all ten (and all
// three 5632-byte blocks) and one allocation failed; with 14 the peak was 14, with 16 it was 15.
// 18 and 4 leave a margin.
// A client may send records of 2^14 bytes plaintext (RFC 8446 5.1; browsers' uploads,
// Autobahn's 64 KB messages, tlsfuzzer's record limits): wolfSSL grows the input buffer of
// the session to the whole record (up to 2^14 + 256 + 5 bytes). Without a block of that size the
// allocation failed (MEMORY_E) and the connection ended with an alert instead of a 1009 close.
// Two such blocks: two sessions may receive full records at the same time.
constexpr std::array<std::uint32_t, 8> tls_bucket_sizes{64, 128, 256, 512, 1024, 2176, 5632, 16704};
constexpr std::array<std::uint32_t, 8> tls_bucket_counts{64, 24, 36, 8, 6, 18, 4, 2};
alignas(16) std::array<std::byte, 130 * 1024> tls_memory;
net::TlsServerContext tls_context;

const std::array<net::HttpResource, 2> resources{{
    {"/", "text/html; charset=utf-8", "br", as_span(index_html_br)},
    {"/blob", "application/octet-stream", "", as_span(test_blob)},
}};

// fcu_net_wsecho, the server under test of the Autobahn|Testsuite (docs/conformance.md):
// /ws sends every message back unchanged and nothing else (no status messages).
#ifdef FCU_NET_WS_ECHO
inline constexpr bool ws_echo = true;
#else
inline constexpr bool ws_echo = false;
#endif

constexpr std::uint8_t msg_status = 0x01, msg_set_led = 0x10, msg_echo = 0x20, msg_echo_reply = 0x21;
bool led_state = false;
std::uint32_t echo_cycles = 0;  ///< last echo: start of the TLS read -> reply handed to TCP

void on_ws_opened(void*, Server::SessionId id) noexcept;
void on_ws_message(void*, Server::SessionId id, std::span<const std::byte> data, bool binary) noexcept;
void on_ws_closed(void*, Server::SessionId id) noexcept;

const Server::WebSocketHandler ws_handler{nullptr, &on_ws_opened, &on_ws_message, &on_ws_closed};
constexpr net::HttpsServerConfig https_config{.ws_ping_interval_ms = fcu_net_config::ws_ping_interval_ms,
                                              .ws_pong_timeout_ms = fcu_net_config::ws_pong_timeout_ms};
Server server{stack, tls_context, resources, "/ws", ws_handler, https_config};

// ---- API: PBKDF2 as background steps (the hook a login uses, docs/security.md) ------------
struct PbkdfJob {
    rtos::auth::Pbkdf2Sha256 kdf;
    std::uint32_t cycles = 0;
    std::uint32_t steps = 0;
};
std::array<PbkdfJob, max_https_sessions> pbkdf_jobs;

Server::ApiResult api_begin(void*, const Server::ApiRequest& r, Server::ApiResponse& out) noexcept {
    if (r.path != "/api/pbkdf2" || r.method != "POST") {
        out.status = "404 Not Found";
        out.write("{}");
        return Server::ApiResult::Done;
    }
    PbkdfJob& j = pbkdf_jobs[r.id];
    j.cycles = j.steps = 0;
    constexpr std::string_view salt = "rto5s-net-test";
    if (!j.kdf.start(std::as_bytes(std::span(r.body)), std::as_bytes(std::span(salt)), 1000)) {
        out.status = "400 Bad Request";
        out.write(R"({"error":"1..64 bytes"})");
        return Server::ApiResult::Done;
    }
    return Server::ApiResult::Pending;
}

Server::ApiResult api_step(void*, Server::SessionId id, Server::ApiResponse& out) noexcept {
    PbkdfJob& j = pbkdf_jobs[id];
    const std::uint32_t t0 = board::CycleCounter::now();
    const bool more = j.kdf.step(32);
    j.cycles += board::CycleCounter::now() - t0;
    ++j.steps;
    if (more) return Server::ApiResult::Pending;
    std::array<char, 160> text{};
    std::size_t n = 0;
    const auto put = [&](std::string_view s) { for (char c : s) if (n < text.size()) text[n++] = c; };
    put(R"({"hash":")");
    for (const std::byte b : j.kdf.result()) {
        constexpr std::string_view hex = "0123456789abcdef";
        put({&hex[std::to_integer<unsigned>(b) >> 4], 1});
        put({&hex[std::to_integer<unsigned>(b) & 15], 1});
    }
    const auto num = [&](std::uint32_t v) {
        std::array<char, 10> d{};
        std::size_t k = 0;
        do { d[k++] = static_cast<char>('0' + v % 10); v /= 10; } while (v != 0);
        while (k != 0) put({&d[--k], 1});
    };
    put(R"(","cycles":)");
    num(j.cycles);
    put(R"(,"steps":)");
    num(j.steps);
    put("}");
    out.write({text.data(), n});
    j.kdf.clear();
    return Server::ApiResult::Done;
}

const Server::ApiHandler api_handler{.context = nullptr, .prefix = "/api/", .begin = &api_begin, .step = &api_step,
                                     .cancel = [](void*, Server::SessionId id) noexcept { pbkdf_jobs[id].kdf.clear(); },
                                     .authorize_upgrade = nullptr};

// ---- log journal, SSH log terminal -------------------------------------------------------
using Journal = rtos::log::Journal<64, 120, Kernel::Lock>;
Journal journal;
// wolfSSH static pool for 2 terminals, from the Renode net_test peaks: a session holds two
// 8 KB blocks (packet buffers) and the session (2.5 KB) and handshake (4.2 KB) objects;
// 69 KB of blocks plus wolfSSL's per-block headers.
constexpr std::array<std::uint32_t, 8> ssh_bucket_sizes{64, 128, 256, 512, 1024, 2560, 4352, 8192};
constexpr std::array<std::uint32_t, 8> ssh_bucket_counts{48, 16, 16, 8, 4, 4, 2, 4};
alignas(16) std::array<std::byte, 80 * 1024> ssh_memory;
net::SshServerContext ssh_context;
const std::array<std::string_view, 1> ssh_authorized{
    std::string_view(ssh_client_pub).substr(0, std::string_view(ssh_client_pub).find('\n'))};
net::LogTerminal<Stack, Journal, 2> log_terminal{stack, ssh_context, journal};

// ---- Modbus TCP -----------------------------------------------------------------------
// The register bank is shared with application threads: every access takes the
// kernel lock (one BASEPRI section per request block, register_bank.hpp).
void on_registers_written(void*, std::uint16_t start, std::uint16_t count) noexcept;
// The addresses come from the schema (registers/*.cs, register_map.hpp).
using Registers = rtos::modbus::RegisterBank<register_map::holding_count, register_map::input_count, Kernel::Lock>;
Registers registers{rtos::modbus::WriteHook{nullptr, &on_registers_written}};
net::ModbusTcpServer<Stack, 2> modbus{stack, registers};
constexpr std::uint16_t reg_led = register_map::holding::led;
constexpr std::uint16_t reg_uptime = register_map::input::uptime;
static_assert(register_map::input::web_socket_clients == reg_uptime + 2 &&
              register_map::input::opc_ua_messages == reg_uptime + 5);  // update_input_registers: one block

// ---- MQTT -----------------------------------------------------------------------------
constexpr std::array<net::MqttVariable, 2> mqtt_variables{{
    {.name = "Led", .table = rtos::modbus::Table::Holding, .address = reg_led, .writable = true},
    {.name = "Uptime", .table = rtos::modbus::Table::Input, .address = reg_uptime, .words = 2},
}};
static_assert(net::valid_mqtt_variables(mqtt_variables));
net::MqttRegisters<Stack, mqtt_variables.size()> mqtt{stack, dns, registers, mqtt_variables,
                                                      []() noexcept { return sntp.unix_ms(kernel.now()); }};

// ---- OPC UA ---------------------------------------------------------------------------
// Objects/FCU/Example: variables backed by the Modbus registers above (rtos/opcua/registers.hpp),
// generated from the schema (register_map_opcua.hpp).
namespace ua = rtos::opcua;
using rtos::modbus::Table;
constexpr const auto& ua_app_nodes = register_map::opcua::nodes;
constexpr const auto& ua_app_references = register_map::opcua::references;
// The full namespace 0 of the specification in flash (ns0_full.hpp: 5477 nodes, compact tables,
// no RAM); the live Server variables and the FCU's own nodes come first.
constexpr auto ua_nodes = ua::JoinNodes(ua::kNs0LiveNodes, ua_app_nodes);
static_assert(ua::AllTypedNodesHaveDataType(ua_nodes));
static_assert(ua::AllDataTypesResolve(ua_nodes, &ua::kNs0Full));
static_assert(ua::AllReferencesResolve(ua_nodes, ua_app_references, &ua::kNs0Full));
static_assert(ua::NodesReplaceNs0Consistently(ua_nodes, &ua::kNs0Full));
static_assert(ua::NoReferenceRepeatsNs0(ua_app_references, &ua::kNs0Full));
constexpr auto ua_references = ua::IndexReferences(ua_nodes, ua_app_references, &ua::kNs0Full);
constexpr ua::AddressSpace ua_space(ua_nodes, ua_references, &ua::kNs0Full);

// The OpenSecureChannel's RSA-2048 work runs in background steps (opcua_server.hpp). Its
// wolfCrypt allocations (RNG, CA, client certificate checks) share the TLS pool.
net::OpcUaServer<Stack, 2> opcua{stack, ua_space, "opc.tcp://fcu.local:4840"};

// ---- BACnet/IP ------------------------------------------------------------------------------
// The LED as a commandable Binary Output and the uptime as an Analog Input, on the same registers
// ([BacnetObject] in registers/*.cs).
namespace bn = rtos::bacnet;
constexpr const auto& bacnet_points = register_map::bacnet::points;  // from the schema
static_assert(bn::points_valid(bacnet_points));
bn::DeviceStorage<bacnet_points.size(), 0, 0, 0, 4, 2> bacnet_storage;
bn::Device bacnet{{.instance = 7, .name = "fcu", .description = "rtoos network example", .model_name = "fcu_net"},
                  {bacnet_points, {}, {}},
                  bacnet_storage.view(),
                  registers};
net::BacnetIpServer<Stack> bacnet_ip{stack, bacnet};

void set_led(bool on, std::string_view source) noexcept {
    led_state = on;
    registers.set_holding(reg_led, on ? 1 : 0);
    board::led_info(on);
    board::print(source);
    board::print(on ? ": led on\n" : ": led off\n");
}

void on_registers_written(void*, std::uint16_t start, std::uint16_t count) noexcept {
    if (start <= reg_led && reg_led < start + count) {
        set_led(registers.holding(reg_led) != 0, "registers");
    }
}

void update_input_registers() noexcept {
    const std::uint32_t seconds = kernel.now() / 1000;
    const std::array<std::uint16_t, 6> values{
        static_cast<std::uint16_t>(seconds >> 16),         static_cast<std::uint16_t>(seconds),
        static_cast<std::uint16_t>(server.websocket_clients()), static_cast<std::uint16_t>(server.requests()),
        static_cast<std::uint16_t>(modbus.stats().requests), static_cast<std::uint16_t>(opcua.stats().messages)};
    registers.set_inputs(reg_uptime, values);
}

// ---- thread ---------------------------------------------------------------------------
Kernel::Thread net_tcb;
// Deepest path: an OPC UA OpenSecureChannel step with the RSA-2048 private key -
// SecureChannel::HandleOpen (1.1 KB) -> wolfCrypt -> sp_RsaPrivate_2048 (1.4 KB) ->
// sp_2048_mod_exp_32 (8.6 KB, window table) plus the runtime above it: ~13.5 KB.
// The paint below does not see such frames reliably (they are not written densely), and
// Renode does not enforce PSPLIM: size by the frames (arm-none-eabi-objdump, "sub sp").
alignas(8) std::array<std::byte, 20 * 1024> net_stack;
constexpr std::byte stack_paint{0xA5};  ///< untouched stack (main() paints it, report_latency() measures)

std::size_t net_stack_used() noexcept {
    const auto untouched = std::find_if(net_stack.begin(), net_stack.end(), [](std::byte b) { return b != stack_paint; });
    return static_cast<std::size_t>(net_stack.end() - untouched);
}
constexpr std::size_t slot_wake = 0;
constexpr rtos::Tick link_poll_ms = 500;
constexpr rtos::Tick status_period_ms = 100;
constexpr rtos::Tick latency_report_ms = 10'000;

// ---- console helpers -----------------------------------------------------------------

void print_ip(net::Ipv4Address a) {
    for (int shift = 24; shift >= 0; shift -= 8) {
        board::print_dec((a.value >> shift) & 0xFF);
        if (shift != 0) {
            board::print(".");
        }
    }
}

void print_ip(const net::IpAddress& a) {
    if (a.is_v4()) {
        print_ip(a.v4());
    } else {
        board::print(net::to_text(a).view());
    }
}

void print_mac(const net::MacAddress& m) {
    constexpr const char* hex = "0123456789abcdef";
    for (std::size_t i = 0; i < 6; ++i) {
        const auto b = std::to_integer<unsigned>(m.octets[i]);
        const char s[3] = {hex[b >> 4], hex[b & 15], ':'};
        board::print(std::string_view(s, i == 5 ? 2 : 3));
    }
}

/// "YYYY-MM-DD hh:mm:ss UTC" (H. Hinnant's civil_from_days).
void print_utc(std::uint64_t unix_ms) {
    const std::int64_t secs = static_cast<std::int64_t>(unix_ms / 1000);
    std::int64_t days = secs / 86400;
    const std::int64_t rem = secs % 86400;
    days += 719468;
    const std::int64_t era = days / 146097;
    const std::int64_t doe = days - era * 146097;
    const std::int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    const std::int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    const std::int64_t mp = (5 * doy + 2) / 153;
    const std::int64_t day = doy - (153 * mp + 2) / 5 + 1;
    const std::int64_t month = mp < 10 ? mp + 3 : mp - 9;
    const std::int64_t year = yoe + era * 400 + (month <= 2);
    auto two = [](std::int64_t v) {
        const char s[2] = {static_cast<char>('0' + v / 10), static_cast<char>('0' + v % 10)};
        board::print(std::string_view(s, 2));
    };
    board::print_dec(static_cast<std::uint32_t>(year));
    board::print("-");
    two(month);
    board::print("-");
    two(day);
    board::print(" ");
    two(rem / 3600);
    board::print(":");
    two(rem / 60 % 60);
    board::print(":");
    two(rem % 60);
    board::print(" UTC");
}

// ---- addressing: DHCP, DNS, SNTP server ---------------------------------------------

void on_sntp_host(void*, std::string_view name, std::optional<net::IpAddress> address) noexcept {
    board::print("dns: ");
    board::print(name);
    if (!address) {
        board::print(" not resolved\n");
        return;
    }
    board::print(" -> ");
    print_ip(*address);
    board::print("\n");
    sntp.set_server(*address, sntp_port);
}

void use_time_server(net::Ipv4Address from_dhcp) noexcept {
    if (from_dhcp != net::Ipv4Address::any()) {
        sntp.set_server(from_dhcp, sntp_port);
    } else if (!dns.resolve(sntp_host, &on_sntp_host, nullptr)) {
        board::print("dns: no server for the SNTP host name\n");
    }
}

void on_dhcp_bound(void*, const net::DhcpLease& lease, bool renewed) noexcept {
    const unsigned a = lease.config.address.value;
    RTOS_LOG_INFO("dhcp: %s %u.%u.%u.%u", renewed ? "renewed" : "bound", a >> 24, (a >> 16) & 0xFF, (a >> 8) & 0xFF,
                  a & 0xFF);
    board::print(renewed ? "dhcp: renewed " : "dhcp: bound ");
    print_ip(lease.config.address);
    board::print(" mask ");
    print_ip(lease.config.netmask);
    board::print(", router ");
    print_ip(lease.config.gateway);
    board::print(", dns ");
    print_ip(lease.dns[0]);
    board::print(", lease ");
    board::print_dec(lease.lease_s);
    board::print(" s\n");
    if (!renewed) {
        dns.set_servers(lease.dns);
        use_time_server(lease.ntp[0]);  // mDNS re-probes and announces by itself (stack event)
    }
}

void on_dhcp_lost(void*) noexcept { board::print("dhcp: lease lost\n"); }

/// Stateless DHCPv6 (router advertisement with the O flag): DNS and SNTP servers over IPv6,
/// used where DHCPv4 gave none.
void on_dhcpv6(void*, net::InterfaceId, const net::Dhcpv6Info& info) noexcept {
    board::print("dhcpv6: dns ");
    print_ip(net::IpAddress{info.dns[0]});
    board::print(", sntp ");
    print_ip(net::IpAddress{info.sntp[0]});
    board::print("\n");
    if (dns.servers() == 0) {
        const std::array<net::IpAddress, 2> servers{info.dns[0], info.dns[1]};
        dns.set_servers(servers);
    }
    if (sntp.server().is_unspecified() && !info.sntp[0].is_unspecified()) {
        sntp.set_server(info.sntp[0], sntp_port);
    }
}

void on_dhcp_declined(void*, net::Ipv4Address address) noexcept {
    board::print("dhcp: ");
    print_ip(address);
    board::print(" is in use by another station, declined\n");
}

void on_mdns_renamed(void*, std::string_view name) noexcept {
    board::print("mdns: name conflict, now ");
    board::print(name);
    board::print("\n");
}

const net::DhcpClient<Stack>::Handler dhcp_handler{nullptr, &on_dhcp_bound, &on_dhcp_lost, &on_dhcp_declined};
net::DhcpClient<Stack> dhcp{stack, eth_if, "fcu", dhcp_handler};
net::Dhcpv6Client<Stack> dhcpv6{stack};

// ---- application ---------------------------------------------------------------------

void store_le16(std::byte* p, std::uint16_t v) {
    p[0] = static_cast<std::byte>(v);
    p[1] = static_cast<std::byte>(v >> 8);
}
void store_le32(std::byte* p, std::uint32_t v) {
    for (int i = 0; i < 4; ++i) {
        p[i] = static_cast<std::byte>(v >> (8 * i));
    }
}

/// Integer sine (Bhaskara I approximation), amplitude 32767, period 4 s.
std::int16_t sample(std::uint32_t now_ms) {
    const std::int32_t x = static_cast<std::int32_t>(now_ms % 4000) * 360 / 4000;  // degrees
    const std::int32_t d = x % 180;
    const std::int32_t v = 4 * d * (180 - d) * 32767 / (40500 - d * (180 - d));
    return static_cast<std::int16_t>(x < 180 ? v : -v);
}

std::uint16_t per_byte_x16(const net::TlsCostModel& m) {
    return static_cast<std::uint16_t>(std::clamp(m.per_byte() * 16 + 0.5, 0.0, 65535.0));
}
std::uint32_t fixed_cycles(const net::TlsCostModel& m) {
    return static_cast<std::uint32_t>(std::clamp(m.fixed() + 0.5, 0.0, 4.0e9));
}

/// Status (47 bytes, little endian):
///   0 type 0x01 | 1 uptime ms u32 | 5 sample i16 | 7 LED u8 | 8 clients u8
///   9 rx frames u32 | 13 tx frames u32 | 17 unix ms u64 (0: not synchronised)
///   25 last TLS handshake, CPU cycles u32 | 29 encrypt cycles/byte x16 u16
///   31 decrypt cycles/byte x16 u16 | 33 last echo cycles u32 | 37 SYSCLK MHz u16
///   39 encrypt fixed cycles per record u32 | 43 decrypt fixed cycles per record u32
///   (cycles = fixed + per byte x bytes, least-squares fit over all records)
std::array<std::byte, 47> status_message() {
    std::array<std::byte, 47> m{};
    const std::uint32_t now = kernel.now();
    m[0] = std::byte{msg_status};
    store_le32(&m[1], now);
    store_le16(&m[5], static_cast<std::uint16_t>(sample(now)));
    m[7] = std::byte{led_state ? std::uint8_t{1} : std::uint8_t{0}};
    m[8] = static_cast<std::byte>(server.websocket_clients());
    store_le32(&m[9], stack.stats().rx_frames);
    store_le32(&m[13], stack.stats().tx_frames);
    const std::uint64_t unix_ms = sntp.unix_ms(now);
    store_le32(&m[17], static_cast<std::uint32_t>(unix_ms));
    store_le32(&m[21], static_cast<std::uint32_t>(unix_ms >> 32));
    const net::TlsStats& tls = net::TlsServerContext::stats();
    store_le32(&m[25], tls.handshake_cycles);
    store_le16(&m[29], per_byte_x16(tls.write));
    store_le16(&m[31], per_byte_x16(tls.read));
    store_le32(&m[33], echo_cycles);
    store_le16(&m[37], static_cast<std::uint16_t>(board::sysclk_hz / 1'000'000));
    store_le32(&m[39], fixed_cycles(tls.write));
    store_le32(&m[43], fixed_cycles(tls.read));
    return m;
}

void send_status() {
    if constexpr (ws_echo) {
        return;
    }
    const auto m = status_message();
    server.broadcast(m);
}

void on_ws_opened(void*, Server::SessionId id) noexcept {
    RTOS_LOG_INFO("ws: client %u connected", static_cast<unsigned>(id));
    board::print("ws: client ");
    board::print_dec(id);
    board::print(" connected\n");
    if constexpr (ws_echo) {
        return;
    }
    const auto m = status_message();
    server.send(id, m);  // first data at once, not with the next 100 ms tick
}

void on_ws_closed(void*, Server::SessionId id) noexcept {
    board::print("ws: client ");
    board::print_dec(id);
    board::print(" closed\n");
}

void on_ws_message(void*, Server::SessionId id, std::span<const std::byte> data, bool binary) noexcept {
    if constexpr (ws_echo) {
        server.send(id, data, binary);
        return;
    }
    if (!binary || data.empty()) {
        return;
    }
    switch (std::to_integer<std::uint8_t>(data[0])) {
        case msg_set_led:
            if (data.size() >= 2) {
                set_led(data[1] != std::byte{0}, "app");
            }
            break;
        case msg_echo: {
            std::array<std::byte, 512> reply{};
            reply[0] = std::byte{msg_echo_reply};
            std::memcpy(reply.data() + 1, data.data() + 1, data.size() - 1);
            if (server.send(id, std::span(reply).first(data.size()))) {
                echo_cycles = board::CycleCounter::now() - server.read_cycle_stamp(id);
            }
            break;
        }
        default: break;
    }
}

// ---- application tasks of the network thread (a NetService) ----------------------------

// IPv6 addresses on the console (emulation/net_test.py reaches the device by its link-local one).
const net::NetEventHandler ipv6_events{
    .ipv6_address = [](void*, net::InterfaceId, const net::Ipv6Address& address, net::ip6::AddressEvent event) noexcept {
        const auto text = net::to_text(address);
        const char* what = event == net::ip6::AddressEvent::Added     ? "added"
                           : event == net::ip6::AddressEvent::Removed ? "removed"
                                                                      : "duplicate";
        RTOS_LOG_INFO("ipv6: %.*s %s", static_cast<int>(text.size), text.chars.data(), what);
        board::print("ipv6: ");
        board::print(text.view());
        board::print(" ");
        board::print(what);
        board::print("\n");
    }};

/// PHY link polling (MDIO), the static fallback, the 10 Hz status broadcast and the
/// log lines for TLS handshakes and SNTP.
struct AppTasks {
    using NetParts = net::NetPartList<net::EventHandlerSlot>;
    rtos::Tick next_link_poll = 0;
    rtos::Tick next_status = 0;
    rtos::Tick fallback_at = 0;
    bool link = false;
    bool fallback_armed = false;
    bool synced = false;
    std::uint32_t handshakes = 0;
    rtos::Tick next_latency_report = latency_report_ms;
    static inline std::size_t tcp_peak = 0;  ///< TCP slots in use, highest since the last report

    /// Longest service() call and background step since the last report (service.hpp).
    static void report_latency() noexcept;

    [[nodiscard]] bool start(net::NetGrant<AppTasks> grant) noexcept {
        return stack.subscribe(grant.part(net::EventHandlerSlot{}), ipv6_events);
    }

    void service() noexcept {
        const rtos::Tick now = stack.now_ms();
        tcp_peak = std::max(tcp_peak, stack.tcp().active_connections());
        if (rtos::reached(now, next_latency_report)) {
            next_latency_report = now + latency_report_ms;
            report_latency();
        }
        if (rtos::reached(now, next_link_poll)) {
            next_link_poll = now + link_poll_ms;
            if (ethernet.poll_link() != link) {  // the stack sees it at its next poll
                link = !link;
                board::print(link ? "net: link up\n" : "net: link down\n");
                if (link && !fallback_armed && fcu_net_config::static_fallback) {
                    fallback_armed = true;  // DHCP restarts by itself on link changes
                    fallback_at = now + dhcp_fallback_ms;
                }
            }
        }
        if (fallback_at != 0 && rtos::reached(now, fallback_at)) {
            fallback_at = 0;
            using DhcpState = net::DhcpClient<Stack>::State;
            if (dhcp.state() == DhcpState::Requesting || dhcp.state() == DhcpState::Checking) {
                // A server answered and DHCP is still at work (the RFC 5227 check of the
                // offered address alone takes up to 7 s): don't take its address away.
                fallback_at = now + dhcp_fallback_ms;
            } else if (!dhcp.bound()) {
                dhcp.stop();
                stack.claim_address(eth_if, fcu_net_config::fallback);  // probed like a lease (RFC 5227)
                board::print("dhcp: no server, static ");
                print_ip(fcu_net_config::fallback.address);
                board::print("\n");
                sntp.set_server(fcu_net_config::fallback.gateway, sntp_port);
            }
        }
        if (rtos::reached(now, next_status)) {
            next_status = now + status_period_ms;
            update_input_registers();
            if (server.websocket_clients() != 0) {
                send_status();
            }
        }
        if (const auto& tls = net::TlsServerContext::stats(); tls.handshakes != handshakes) {
            handshakes = tls.handshakes;
            board::print("tls: handshake ");
            board::print_dec(tls.handshake_cycles);
            board::print(" cycles = ");
            board::print_dec(tls.handshake_cycles / (board::sysclk_hz / 1000));
            board::print(" ms CPU\n");
        }
        if (sntp.synchronized() && !synced) {
            synced = true;
            board::print("net: sntp synchronized, ");
            print_utc(sntp.unix_ms(now));
            board::print("\n");
        }
    }

    [[nodiscard]] std::uint32_t next_deadline() const noexcept {
        return net::earliest(net::earliest(net::earliest(next_link_poll, next_status), fallback_at),
                             next_latency_report);
    }
} app_tasks;

// Everything the network thread runs, in this order; a further server is one more entry. The TCP
// listeners, UDP sockets and event handlers they need are checked against rto5s_config.hpp here.
net::NetRuntime runtime{stack,
                        net::service<"app">(app_tasks),
                        net::service<"dhcp">(dhcp),
                        net::service<"dhcpv6">(dhcpv6),
                        net::service<"dns">(dns),
                        net::service<"mdns">(mdns),
                        net::service<"sntp">(sntp),
                        net::service<"https">(server),
                        net::service<"modbus">(modbus),
                        net::service<"opcua">(opcua),
                        net::service<"bacnet">(bacnet_ip),
                        net::service<"mqtt">(mqtt),
                        net::service<"ssh">(log_terminal)};

void AppTasks::report_latency() noexcept {
    std::size_t worst_service = 0, worst_step = 0;
    for (std::size_t i = 0; i < runtime.size(); ++i) {
        if (runtime.stats(i).max_service_cycles > runtime.stats(worst_service).max_service_cycles) {
            worst_service = i;
        }
        if (runtime.stats(i).max_step_cycles > runtime.stats(worst_step).max_step_cycles) {
            worst_step = i;
        }
    }
    constexpr std::uint32_t cycles_per_us = board::sysclk_hz / 1'000'000;
    board::print("net: longest service ");
    board::print(runtime.name(worst_service));
    board::print(" ");
    board::print_dec(runtime.stats(worst_service).max_service_cycles / cycles_per_us);
    board::print(" us, longest step ");
    if (runtime.stats(worst_step).steps == 0) {
        board::print("none\n");
    } else {
        board::print(runtime.name(worst_step));
        board::print(" ");
        board::print_dec(runtime.stats(worst_step).max_step_cycles / cycles_per_us);
        board::print(" us\n");
    }
    // wolfSSL pool (TLS + OPC UA): high-water mark overall and per bucket
    // (size:peak/total<largest request)
    const net::TlsPoolStats& pool = net::tls_pool_stats();
    board::print("tls: pool peak ");
    board::print_dec(pool.peak_bytes);
    board::print(" of ");
    board::print_dec(pool.total_bytes);
    board::print(" bytes, failures ");
    board::print_dec(pool.failures);
    board::print(", buckets");
    for (std::size_t i = 0; i < pool.count; ++i) {
        board::print(" ");
        board::print_dec(pool.buckets[i].size);
        board::print(":");
        board::print_dec(pool.buckets[i].peak);
        board::print("/");
        board::print_dec(pool.buckets[i].total);
        board::print("<");
        board::print_dec(pool.buckets[i].largest);
    }
    board::print("\n");
    // TCP slots in use: peak since the last report, then local port/state of each
    // (state: TcpState's index; 3 = Established, 9 = TimeWait)
    board::print("tcp: peak ");
    board::print_dec(static_cast<std::uint32_t>(tcp_peak));
    board::print(" of ");
    board::print_dec(static_cast<std::uint32_t>(NetConfig::tcp_connections));
    board::print(",");
    tcp_peak = 0;
    stack.tcp().for_each_connection([](const auto& c) noexcept {
        board::print(" ");
        board::print_dec(c.local_port());
        board::print("/");
        board::print_dec(static_cast<std::uint32_t>(c.state()));
    });
    board::print("\n");
    board::print("https: refused ");
    board::print_dec(server.refused());
    board::print(", evictions ");
    board::print_dec(server.evictions());
    board::print(", stale handshakes ");
    board::print_dec(server.stale_handshakes());
    board::print(", handshake failures ");
    board::print_dec(server.handshake_failures());
    board::print(" (last -");
    board::print_dec(static_cast<std::uint32_t>(-server.last_handshake_error()));
    board::print("), tls failures ");
    board::print_dec(server.tls_failures());
    board::print(" (last wolfSSL error -");
    board::print_dec(static_cast<std::uint32_t>(-server.last_tls_error()));
    board::print("), timeouts ");
    board::print_dec(server.timeouts());
    board::print("\n");
    board::print("net: stack ");
    board::print_dec(static_cast<std::uint32_t>(net_stack_used()));
    board::print(" of ");
    board::print_dec(static_cast<std::uint32_t>(net_stack.size()));
    board::print(" bytes\n");
    runtime.reset_stats();
}

// ---- network thread ------------------------------------------------------------------

bool rng_fill(std::span<std::byte> out) noexcept {
    for (std::size_t i = 0; i < out.size(); i += 4) {
        const std::uint32_t r = board::Rng::next();
        for (std::size_t j = 0; j < 4 && i + j < out.size(); ++j) {
            out[i + j] = static_cast<std::byte>(r >> (8 * j));
        }
    }
    return true;
}

void net_main(void*) {
    board::init_ethernet();
    if (!ethernet.init(board::hclk_hz)) {
        board::print("net: ETH DMA reset timed out (no RMII reference clock?)\n");
        return;
    }
    board::Rng::init();
    const net::InterfaceId attached = stack.attach(ethernet);
    contract_assert(attached == eth_if);
    stack.set_random([](void*) noexcept { return board::Rng::next(); }, nullptr);

    constexpr unsigned eth_irq = Ethernet::irq_number;
    board::nvic::ipr(eth_irq) = 6u << (8 - board::irq_priority_bits);
    board::nvic::enable(eth_irq);

    board::print("net: mac ");
    print_mac(ethernet.mac());
    board::print("\n");

    if (!net::TlsServerContext::initialize_library(
            &rng_fill, []() noexcept -> std::uint32_t { return kernel.now() / 1000; },
            []() noexcept { return board::CycleCounter::now(); })) {
        board::print("tls: library init failed\n");
        return;
    }
    net::tls_pool_tracking_start();  // before the pool is loaded: counts its buckets
    if (const auto r = tls_context.init(tls_memory, {as_span(server_certificate), as_span(server_private_key)},
                                        static_cast<int>(max_https_sessions), {tls_bucket_sizes, tls_bucket_counts});
        r != net::TlsInitResult::Ok) {
        board::print("tls: context init failed, step ");
        board::print_dec(static_cast<std::uint32_t>(r));
        board::print("\n");
        return;
    }

    // OPC UA: after the TLS library (wolfCrypt is initialised, the global heap hint set).
    ua::SetClock([]() noexcept { return sntp.unix_ms(kernel.now()); }, []() noexcept { return kernel.now64(); });
    if (const auto r = opcua.init({as_span(opcua_certificate), as_span(opcua_private_key), as_span(ca_certificate),
                                       as_span(opcua_chain)},
                                      {});
        r != net::OpcUaInitResult::Ok) {
        board::print("opcua: init failed, step ");
        board::print_dec(static_cast<std::uint32_t>(r));
        board::print("\n");
        return;
    }
    ua::registers::Bind(registers);

    if (const auto r = ssh_context.init(ssh_memory, {as_span(ssh_host_key), ssh_authorized}, 2,
                                        {ssh_bucket_sizes, ssh_bucket_counts});
        r != net::SshInitResult::Ok) {
        board::print("ssh: init failed, step ");
        board::print_dec(static_cast<std::uint32_t>(r));
        board::print("\n");
        return;
    }

    runtime.start<"dns">();
    if (!runtime.start<"app">() || !runtime.start<"mdns">(net::InterfaceSet::all(), &on_mdns_renamed) ||
        !runtime.start<"dhcp">() || !runtime.start<"dhcpv6">(&on_dhcpv6, nullptr) || !runtime.start<"sntp">()) {
        board::print("net: a service did not start\n");
    }
    server.set_api(api_handler);
    if (!runtime.start<"https">(443)) {  // all interfaces (a list: net::InterfaceSet::of({...}))
        board::print("https: listen failed\n");
    }
    board::print("net: mdns ");
    board::print(mdns.name());
    board::print(", https://");
    board::print(mdns.name());
    board::print("/\n");

    if (!runtime.start<"modbus">()) {
        board::print("modbus: listen failed\n");
    }
    if (!runtime.start<"opcua">()) {
        board::print("opcua: listen failed\n");
    }
    if (!runtime.start<"bacnet">()) {
        board::print("bacnet: bind failed\n");
    }
    if constexpr (!fcu_net_config::mqtt_host.empty()) {
        mqtt.select(0b01);  // Led
        runtime.start<"mqtt">(net::MqttRegistersConfig{
            .client = {.host = fcu_net_config::mqtt_host, .connect = {.client_id = "fcu"}}, .base = "fcu"});
    }
    if (!runtime.start<"ssh">(22)) {
        board::print("ssh: listen failed\n");
    }
    RTOS_LOG_INFO("net: services up, log terminal on port 22");
    runtime.set_cycle_counter([]() noexcept { return board::CycleCounter::now(); });
    for (;;) {
        const std::uint32_t wake = runtime.run_once(kernel.now());
        // 0 while background work (downloads, handshakes) waits: no sleep, but every
        // pass receives frames first (service.hpp).
        (void)kernel.notify_wait(slot_wake, runtime.sleep_ms(wake, kernel.now()));
    }
}

}  // namespace

/// What ended the last run, if it was a fault (docs/kernel.md "After a fault"): into the log, where
/// the web app, the SSH terminal and the console see it, and forgotten.
void report_last_fault() noexcept {
    namespace cm = rtos::port::cortex_m;
    if (const auto fault = cm::last_fault()) {
        const char* what = !fault->stack_overflow()  ? (fault->in_interrupt() ? "fault in an interrupt" : "fault")
                           : fault->interrupt_stack() ? "overflow of the interrupt stack"
                                                      : "stack overflow";
        RTOS_LOG_ERROR("last run: %s, thread %s", what, fault->thread.data());
        RTOS_LOG_ERROR("exc %u pc %08x lr %08x sp %08x", unsigned(fault->exception), unsigned(fault->pc),
                       unsigned(fault->lr), unsigned(fault->sp));
        RTOS_LOG_ERROR("cfsr %08x hfsr %08x mmfar %08x bfar %08x", unsigned(fault->cfsr), unsigned(fault->hfsr),
                       unsigned(fault->mmfar), unsigned(fault->bfar));
        cm::clear_last_fault();
    }
}

extern "C" void ETH_IRQHandler() noexcept {
    if (ethernet.irq()) {
        kernel.notify_from_isr(net_tcb, slot_wake, 1, rtos::NotifyAction::SetBits);
    }
}

int main() {
    board::init();
    board::print("\nrto5s net - ");
    board::print(board::mcu_name);
    board::print(" / Factory Control Unit\n");
    rtos::log::set_sink(journal.sink([]() noexcept { return kernel.now(); }));
    RTOS_LOG_INFO("rto5s net - %s / Factory Control Unit", board::mcu_name.data());
    report_last_fault();
    board::CycleCounter::enable();
    Port::configure(board::sysclk_hz, 1000);
    std::ranges::fill(net_stack, stack_paint);
    kernel.create_thread(net_tcb, {.name = "net", .entry = &net_main, .stack = net_stack, .priority = 8});
    kernel.start();
}
