// SPDX-License-Identifier: MIT
// AFL++ harness: what a broker sends (rtos/mqtt/packet.hpp, MqttClient, MqttRegisters). Input: byte
// 0 = the segment size; the rest = the byte stream behind the CONNACK. The client sits on a stub of
// the stack: a connection that takes everything.
#include <algorithm>
#include <array>
#include <vector>

#include "net_grant.hpp"
#include "fuzz_main.hpp"
#include "rtos/modbus/register_bank.hpp"
#include "rtos/net/mqtt_registers.hpp"
#include "rtos/net/packet.hpp"

namespace net = rtos::net;

namespace {

using Pool = net::PacketPool<4>;

struct StubStack {
    struct TcpConnection : net::TcpConnectionBase {
        StubStack* stack = nullptr;
        std::vector<std::byte> rx;
        net::PacketRef allocate() noexcept { return stack->pool.allocate(64); }
        bool send(const net::PacketRef& p) noexcept { return p->size() <= mss(); }
        std::uint16_t mss() const noexcept { return 1460; }
        bool can_send() const noexcept { return true; }
        bool eof() const noexcept { return false; }
        std::size_t readable() const noexcept { return rx.size(); }
        void consume(std::size_t n) noexcept { rx.erase(rx.begin(), rx.begin() + static_cast<std::ptrdiff_t>(n)); }
        std::size_t read(std::span<std::byte> out) noexcept {
            const std::size_t n = std::min(out.size(), rx.size());
            std::copy_n(rx.begin(), n, out.begin());
            consume(n);
            return n;
        }
        void close() noexcept {}
        void abort() noexcept { rx.clear(); }
    };
    struct Tcp {
        StubStack* stack;
        TcpConnection connection{};
        TcpConnection* connect(const net::IpAddress&, std::uint16_t, const net::TcpHandler&) noexcept {
            connection.stack = stack;
            return &connection;
        }
        void unlisten(const net::TcpHandler&) noexcept {}
    };
    Pool pool{};
    Tcp tcp_{this};
    Tcp& tcp() noexcept { return tcp_; }
    std::uint32_t now_ms() const noexcept { return 1000; }
    std::uint32_t random32() noexcept { return 0; }
};

struct NoDns {
    bool resolve(std::string_view, void (*)(void*, std::string_view, std::optional<net::IpAddress>) noexcept, void*) noexcept { return false; }
};

constexpr std::array<net::MqttVariable, 2> variables{{
    {.name = "a", .table = rtos::modbus::Table::Holding, .address = 0, .writable = true},
    {.name = "b", .table = rtos::modbus::Table::Holding, .address = 1, .words = 2, .is_signed = true, .writable = true},
}};

}  // namespace

void fuzz_one(std::span<const std::uint8_t> input) {
    if (input.empty()) return;
    StubStack stack;
    NoDns dns;
    rtos::modbus::RegisterBank<8, 8> bank;
    net::MqttRegisters<StubStack, 2, net::MqttClient<StubStack, 64, NoDns>> gateway{stack, dns, bank, variables};
    gateway.start(granted(gateway), {.client = {.host = "1.2.3.4", .connect = {.client_id = "c"}}, .base = "x"});
    gateway.service();  // connects
    gateway.service();  // CONNECT
    auto& rx = stack.tcp_.connection.rx;
    rx = {std::byte{0x20}, std::byte{2}, std::byte{0}, std::byte{0}};
    gateway.service();
    if (!gateway.client().online()) __builtin_trap();
    const auto data = std::as_bytes(input.subspan(1));
    const std::size_t segment = 1 + input[0];
    for (std::size_t pos = 0; pos < data.size() && gateway.client().online(); pos += segment) {
        const auto part = data.subspan(pos, std::min(segment, data.size() - pos));
        rx.insert(rx.end(), part.begin(), part.end());
        gateway.service();
        if (!rx.empty()) __builtin_trap();  // taken, or the connection is over
    }
}
