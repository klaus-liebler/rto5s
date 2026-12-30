// SPDX-License-Identifier: MIT
//
// BACnet/IP (ANSI/ASHRAE 135-2020 Annex J) for an rtos::bacnet::Device: a network service of
// the NetRuntime on UDP port 47808 (0xBAC0).
//
//   Ports: every interface of `on` is a BACnet/IP port (and a Network Port object of the
//   device, in interface order). Requests are answered on the interface they came in on;
//   a broadcast of the device (I-Am, I-Have, ...) goes out on every port.
//
//   Mode (BACnet_IP_Mode) of the port `mode_interface`, the other ports are NORMAL:
//     NORMAL   broadcasts as Original-Broadcast-NPDU to the subnet's broadcast address
//     BBMD     J.4: Broadcast Distribution Table (BDT; Write-BDT/Read-BDT), Foreign Device
//              Table (FDT; Register-Foreign-Device, Read-FDT, Delete-FDT-Entry, TTL + 30 s).
//              A local broadcast is forwarded (Forwarded-NPDU) to the BDT peers and the
//              foreign devices; a Forwarded-NPDU from a peer that arrived by unicast (two-hop
//              mask) is re-broadcast on the subnet and given to the foreign devices;
//              Distribute-Broadcast-To-Network from a registered foreign device goes everywhere.
//     FOREIGN  J.5: registers with `fd_bbmd` at start and every TTL/2; its broadcasts are
//              Distribute-Broadcast-To-Network to the BBMD. A NAK sets the port's Reliability
//              to RENEW_FD_REGISTRATION_FAILURE.
//   A port in NORMAL mode answers the BBMD management messages with their NAK (J.2).
//
//   Network layer: the device is not a router. NPDUs for another network are dropped; a
//   What-Is-Network-Number is answered with Network-Number-Is when `network_number` is set.
//
// Interactive service: every datagram is handled inline (one request, one response), within
// the fairness rules of service.hpp.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <inplace_vector>
#include <span>
#include <string_view>

#include "rtos/bacnet/bvll.hpp"
#include "rtos/bacnet/device.hpp"
#include "rtos/bacnet/npdu.hpp"
#include "rtos/net/activity.hpp"
#include "rtos/net/interface.hpp"
#include "rtos/net/stack.hpp"
#include "rtos/time.hpp"
#include "rtos/trace.hpp"

namespace rtos::net {

struct BacnetIpConfig {
    std::uint16_t port = bacnet::default_udp_port;
    InterfaceSet on = InterfaceSet::all();
    bacnet::IpMode mode = bacnet::IpMode::Normal;  ///< of mode_interface
    InterfaceId mode_interface = 0;
    // BBMD
    std::span<const bacnet::BdtEntry> bdt{};  ///< initial BDT (including this BBMD's own entry)
    bool accept_fd_registrations = true;
    // foreign device
    Ipv4Address fd_bbmd{};
    std::uint16_t fd_bbmd_port = bacnet::default_udp_port;
    std::uint16_t fd_ttl_s = 300;
    // network layer
    std::uint16_t network_number = 0;  ///< 0: unknown (Network_Number_Quality UNKNOWN)
    /// Network Port Object_Name per interface id (missing: "port<n>").
    std::span<const std::string_view> port_names{};
    /// Link speed in bit/s per interface (null: 0, unknown).
    float (*link_speed)(void* context, InterfaceId interface) noexcept = nullptr;
    void* link_speed_context = nullptr;
    /// The interface's address came from DHCP (Network Port IP_DHCP_Enable).
    InterfaceSet dhcp = InterfaceSet::none();
};

struct BacnetIpStats {
    std::uint32_t received = 0;
    std::uint32_t malformed = 0;     ///< not BVLC or not an NPDU
    std::uint32_t not_for_us = 0;    ///< NPDUs for another network
    std::uint32_t sent = 0;
    std::uint32_t send_failed = 0;   ///< no packet buffer or no route
    std::uint32_t forwarded = 0;     ///< BBMD: Forwarded-NPDUs sent
    std::uint32_t fd_registrations = 0;
    std::uint32_t naks = 0;          ///< BVLC-Result NAKs sent
};

template <class Stack, std::size_t MaxBdt = 8, std::size_t MaxFdt = 16>
class BacnetIpServer final : public bacnet::Link {
public:
    using NetParts = NetPartList<UdpSocketSlot, EventHandlerSlot>;
    static constexpr std::size_t max_ports = 8;

    BacnetIpServer(Stack& stack, bacnet::Device& device, const BacnetIpConfig& config = {}) noexcept
        : stack_(stack), device_(device), config_(config) {
        device_.attach(*this);
    }
    ~BacnetIpServer() { stack_.udp_unbind(config_.port, udp_handler_); }
    BacnetIpServer(const BacnetIpServer&) = delete;
    BacnetIpServer& operator=(const BacnetIpServer&) = delete;

    /// Bind the UDP port, set up the ports (after every stack.attach()) and announce the device.
    [[nodiscard]] bool start(NetGrant<BacnetIpServer> grant) noexcept {
        ports_.clear();
        for (InterfaceId i = 0; i < stack_.interface_count() && ports_.size() < max_ports; ++i) {
            if (config_.on.contains(i)) {
                ports_.push_back(i);
            }
        }
        if (!tables_.set_bdt(config_.bdt) ||
            !stack_.udp_bind(grant.part(UdpSocketSlot{}), config_.port, udp_handler_, config_.on) ||
            !stack_.subscribe(grant.part(EventHandlerSlot{}), events_)) {
            return false;
        }
        next_fd_ms_ = stack_.now_ms();
        device_.start(stack_.now_ms());
        return true;
    }

    // ---- NetService ------------------------------------------------------------------
    void service() noexcept {
        const std::uint32_t now = stack_.now_ms();
        if (rtos::reached(now, next_expire_ms_) || next_expire_ms_ == 0) {
            next_expire_ms_ = tables_.expire(now);
        }
        if (config_.mode == bacnet::IpMode::Foreign && rtos::reached(now, next_fd_ms_)) {
            register_foreign(now);
        }
        device_.service(now);
    }
    [[nodiscard]] std::uint32_t next_deadline() const noexcept {
        std::uint32_t next = device_.next_deadline();
        const auto earliest = [&](std::uint32_t t) {
            if (t != 0 && (next == 0 || rtos::earlier(t, next))) {
                next = t;
            }
        };
        earliest(next_expire_ms_);
        if (config_.mode == bacnet::IpMode::Foreign) {
            earliest(next_fd_ms_);
        }
        return next;
    }

    [[nodiscard]] const BacnetIpStats& stats() const noexcept { return stats_; }
    /// Datagrams, errors and the last station per interface (activity.hpp).
    [[nodiscard]] const auto& activity() const noexcept { return activity_; }
    /// Every request the device answered, and unconfirmed ones (trace.hpp).
    void set_trace(const rtos::trace::Sink& sink) noexcept { trace_ = sink; }
    [[nodiscard]] const bacnet::BbmdTables<MaxBdt, MaxFdt>& tables() const noexcept { return tables_; }
    [[nodiscard]] bool fd_registered() const noexcept { return fd_registered_; }

    // ---- bacnet::Link ----------------------------------------------------------------
    bool send(const bacnet::Address& to, bool expecting_reply, std::span<const std::byte> apdu) noexcept override {
        bacnet::Writer w(npdu_);
        bacnet::encode_npdu(w, to, expecting_reply);
        w.bytes(apdu);
        if (w.overflow()) {
            ++stats_.send_failed;
            return false;
        }
        const std::span<const std::byte> npdu = w.data();
        if (to.mac_len == 6) {  // a station on the link (or the router to its network)
            return send_bvlc(bacnet::BvlcFunction::OriginalUnicastNpdu, nullptr, npdu,
                             {to.ip_address(), to.ip_port()}, any_interface);
        }
        bool any = false;
        for (std::size_t k = 0; k < ports_.size(); ++k) {
            if (to.link == bacnet::all_links || to.link == ports_[k]) {
                any |= broadcast(ports_[k], npdu, nullptr);
            }
        }
        return any;
    }
    void trace(const bacnet::Address& from, const rtos::trace::Operation& operation) noexcept override {
        if (trace_) {
            rtos::trace::Operation op = operation;
            op.interface = from.link;
            op.peer = from.mac_len == 6 ? net::IpAddress{net::Ipv4Address{from.ip_address()}} : net::IpAddress{};
            trace_(op);
        }
    }
    [[nodiscard]] std::size_t port_count() const noexcept override { return ports_.size(); }
    [[nodiscard]] bacnet::PortInfo port(std::size_t index) const noexcept override {
        bacnet::PortInfo p;
        if (index >= ports_.size()) {
            return p;
        }
        const InterfaceId i = ports_[index];
        const Ipv4Config& c = stack_.config(i);
        p.name = i < config_.port_names.size() ? config_.port_names[i] : std::string_view(default_names[i % max_ports]);
        p.up = stack_.link_up(i) && stack_.configured(i);
        p.ip = c.address.value;
        p.mask = c.netmask.value;
        p.gateway = c.gateway.value;
        p.udp_port = config_.port;
        p.dhcp = config_.dhcp.contains(i);
        p.link_speed = config_.link_speed != nullptr ? config_.link_speed(config_.link_speed_context, i) : 0.0f;
        p.mode = mode_of(i);
        p.network_number = config_.network_number;
        p.reliability = !stack_.link_up(i) ? bacnet::Reliability::CommunicationFailure : bacnet::Reliability::NoFaultDetected;
        if (p.mode == bacnet::IpMode::Foreign && fd_failed_) {
            p.reliability = bacnet::Reliability::RenewFdRegistrationFailure;
        }
        p.accept_fd_registrations = config_.accept_fd_registrations;
        p.fd_bbmd = {config_.fd_bbmd.value, config_.fd_bbmd_port};
        p.fd_ttl_s = config_.fd_ttl_s;
        return p;
    }
    void encode_bdt(std::size_t index, bacnet::Writer& w) const noexcept override {
        if (index < ports_.size() && mode_of(ports_[index]) == bacnet::IpMode::Bbmd) {
            for (const bacnet::BdtEntry& e : tables_.bdt()) {
                bacnet::encode_bdt_entry(w, e);
            }
        }
    }
    void encode_fdt(std::size_t index, bacnet::Writer& w) const noexcept override {
        if (index < ports_.size() && mode_of(ports_[index]) == bacnet::IpMode::Bbmd) {
            const std::uint32_t now = stack_.now_ms();
            for (const bacnet::FdtEntry& e : tables_.fdt()) {
                bacnet::encode_fdt_entry(w, e, bacnet::BbmdTables<MaxBdt, MaxFdt>::remaining_s(e, now));
            }
        }
    }

private:
    static constexpr std::array<std::string_view, max_ports> default_names{"port0", "port1", "port2", "port3",
                                                                           "port4", "port5", "port6", "port7"};
    static constexpr InterfaceId any_interface = 0xFF;

    [[nodiscard]] bacnet::IpMode mode_of(InterfaceId i) const noexcept {
        return i == config_.mode_interface ? config_.mode : bacnet::IpMode::Normal;
    }
    [[nodiscard]] bacnet::BipAddress own(InterfaceId i) const noexcept {
        return {stack_.local_address(i).value, config_.port};
    }

    // ---- transmit ------------------------------------------------------------------------
    /// One BVLC message to `to` (any_interface: routed by the stack; else sent on `on`).
    bool send_bvlc(bacnet::BvlcFunction f, const bacnet::BipAddress* origin, std::span<const std::byte> body,
                   bacnet::BipAddress to, InterfaceId on) noexcept {
        PacketRef p = stack_.allocate();
        const std::size_t size = bacnet::bvlc_header + (origin != nullptr ? 6 : 0) + body.size();
        if (!p || size > p->tailroom() || size > 1472) {
            ++stats_.send_failed;
            return false;
        }
        std::byte* m = p->append(size);
        bacnet::Writer w(std::span(m, size));
        bacnet::begin_bvlc(w, f);
        if (origin != nullptr) {
            origin->encode(w);
        }
        w.bytes(body);
        bacnet::finish_bvlc(std::span(m, size));
        const Ipv4Address dst{to.ip};
        const bool ok = on == any_interface ? stack_.udp_send(std::move(p), dst, to.port, config_.port)
                                            : stack_.udp_send_on(on, std::move(p), dst, to.port, config_.port);
        ok ? ++stats_.sent : ++stats_.send_failed;
        Activity& activity = activity_.at(on == any_interface ? stack_.route(dst) : on);
        ok ? ++activity.sent : ++activity.errors;
        return ok;
    }
    bool send_result(bacnet::BipAddress to, bacnet::BvlcResult code) noexcept {
        std::array<std::byte, 2> b{static_cast<std::byte>(static_cast<std::uint16_t>(code) >> 8),
                                   static_cast<std::byte>(static_cast<std::uint16_t>(code))};
        if (code != bacnet::BvlcResult::Success) {
            ++stats_.naks;
        }
        return send_bvlc(bacnet::BvlcFunction::Result, nullptr, b, to, any_interface);
    }
    /// The subnet broadcast of interface `i`, if it has an address.
    bool local_broadcast(InterfaceId i, bacnet::BvlcFunction f, const bacnet::BipAddress* origin,
                         std::span<const std::byte> npdu) noexcept {
        if (!stack_.configured(i)) {
            return false;
        }
        return send_bvlc(f, origin, npdu, {stack_.config(i).subnet_broadcast().value, config_.port}, i);
    }
    /// Forwarded-NPDU to the BDT peers (not this BBMD) and the foreign devices (not `except`).
    void forward(InterfaceId i, const bacnet::BipAddress& origin, std::span<const std::byte> npdu, bool peers,
                 const bacnet::BipAddress* except) noexcept {
        if (peers) {
            for (const bacnet::BdtEntry& e : tables_.bdt()) {
                if (e.address != own(i) && send_bvlc(bacnet::BvlcFunction::ForwardedNpdu, &origin, npdu,
                                                     e.forward_address(), any_interface)) {
                    ++stats_.forwarded;
                }
            }
        }
        for (const bacnet::FdtEntry& e : tables_.fdt()) {
            if ((except == nullptr || e.address != *except) &&
                send_bvlc(bacnet::BvlcFunction::ForwardedNpdu, &origin, npdu, e.address, any_interface)) {
                ++stats_.forwarded;
            }
        }
    }
    /// A broadcast of the device on port `i`, by the port's mode.
    bool broadcast(InterfaceId i, std::span<const std::byte> npdu, const bacnet::BipAddress*) noexcept {
        switch (mode_of(i)) {
            case bacnet::IpMode::Foreign:
                return send_bvlc(bacnet::BvlcFunction::DistributeBroadcastToNetwork, nullptr, npdu,
                                 {config_.fd_bbmd.value, config_.fd_bbmd_port}, any_interface);
            case bacnet::IpMode::Bbmd: {
                const bool ok = local_broadcast(i, bacnet::BvlcFunction::OriginalBroadcastNpdu, nullptr, npdu);
                const bacnet::BipAddress self = own(i);
                forward(i, self, npdu, true, nullptr);
                return ok;
            }
            default: return local_broadcast(i, bacnet::BvlcFunction::OriginalBroadcastNpdu, nullptr, npdu);
        }
    }

    void register_foreign(std::uint32_t now) noexcept {
        next_fd_ms_ = now + std::max<std::uint32_t>(config_.fd_ttl_s * 500u, 1000u);  // every TTL/2
        if (config_.fd_bbmd == Ipv4Address::any() || !stack_.routable(config_.fd_bbmd)) {
            next_fd_ms_ = now + 5000;  // no address yet: try again soon
            return;
        }
        std::array<std::byte, 2> ttl{static_cast<std::byte>(config_.fd_ttl_s >> 8), static_cast<std::byte>(config_.fd_ttl_s)};
        if (send_bvlc(bacnet::BvlcFunction::RegisterForeignDevice, nullptr, ttl,
                      {config_.fd_bbmd.value, config_.fd_bbmd_port}, any_interface)) {
            ++stats_.fd_registrations;
        }
    }

    // ---- receive ---------------------------------------------------------------------------
    static void received(void* self, const UdpDatagram& d) noexcept { static_cast<BacnetIpServer*>(self)->handle(d); }
    static void address_changed(void* self, InterfaceId, const Ipv4Config&) noexcept {
        auto* s = static_cast<BacnetIpServer*>(self);
        s->next_fd_ms_ = s->stack_.now_ms();  // register again from the new address
        s->device_.announce();
    }

    void handle(const UdpDatagram& d) noexcept {
        ++stats_.received;
        const InterfaceId i = d.interface;
        if (std::ranges::find(ports_, i) == ports_.end() || !d.source.is_v4() || d.source == stack_.local_address(i)) {
            return;  // not a BACnet port (BACnet/IP is IPv4: Annex J), or our own broadcast
        }
        activity_.at(i).message(d.source, stack_.now_ms());
        bacnet::Bvlc b;
        if (!bacnet::decode_bvlc(d.payload, b)) {
            ++stats_.malformed;
            ++activity_.at(i).errors;
            return;
        }
        const bacnet::BipAddress src{d.source.v4().value, d.source_port};
        const bool bbmd = mode_of(i) == bacnet::IpMode::Bbmd;
        const std::uint32_t now = stack_.now_ms();
        using F = bacnet::BvlcFunction;
        using R = bacnet::BvlcResult;
        switch (b.function) {
            case F::Result:
                if (mode_of(i) == bacnet::IpMode::Foreign && src == bacnet::BipAddress{config_.fd_bbmd.value, config_.fd_bbmd_port} &&
                    b.payload.size() == 2) {
                    const bool ok = b.payload[0] == std::byte{0} && b.payload[1] == std::byte{0};
                    fd_registered_ = ok;
                    fd_failed_ = !ok;
                }
                break;
            case F::WriteBdt:
                (void)send_result(src, bbmd && tables_.write_bdt(b.payload) ? R::Success : R::WriteBdtNak);
                break;
            case F::ReadBdt:
                if (bbmd) {
                    std::array<std::byte, MaxBdt * 10> body [[indeterminate]];
                    bacnet::Writer w(body);
                    tables_.encode_bdt(w);
                    (void)send_bvlc(F::ReadBdtAck, nullptr, w.data(), src, any_interface);
                } else {
                    (void)send_result(src, R::ReadBdtNak);
                }
                break;
            case F::RegisterForeignDevice: {
                const bool ok = bbmd && config_.accept_fd_registrations && b.payload.size() == 2 &&
                                tables_.register_foreign(src, static_cast<std::uint16_t>(
                                                                  std::to_integer<std::uint16_t>(b.payload[0]) << 8 |
                                                                  std::to_integer<std::uint16_t>(b.payload[1])),
                                                         now);
                if (ok) {
                    next_expire_ms_ = tables_.expire(now);
                }
                (void)send_result(src, ok ? R::Success : R::RegisterForeignDeviceNak);
                break;
            }
            case F::ReadFdt:
                if (bbmd) {
                    std::array<std::byte, MaxFdt * 10> body [[indeterminate]];
                    bacnet::Writer w(body);
                    tables_.encode_fdt(w, now);
                    (void)send_bvlc(F::ReadFdtAck, nullptr, w.data(), src, any_interface);
                } else {
                    (void)send_result(src, R::ReadFdtNak);
                }
                break;
            case F::DeleteFdtEntry: {
                const bool ok = bbmd && b.payload.size() == 6 &&
                                tables_.delete_foreign(bacnet::BipAddress::load(b.payload.first<6>()));
                (void)send_result(src, ok ? R::Success : R::DeleteFdtEntryNak);
                break;
            }
            case F::DistributeBroadcastToNetwork:
                if (!bbmd || !tables_.registered(src)) {
                    (void)send_result(src, R::DistributeBroadcastToNetworkNak);
                    break;
                }
                (void)local_broadcast(i, F::ForwardedNpdu, &src, b.payload);
                forward(i, src, b.payload, true, &src);
                deliver(i, src, b.payload, now);
                break;
            case F::OriginalUnicastNpdu: deliver(i, src, b.payload, now); break;
            case F::OriginalBroadcastNpdu:
                if (bbmd) {
                    forward(i, src, b.payload, true, nullptr);
                }
                deliver(i, src, b.payload, now);
                break;
            case F::ForwardedNpdu:
                if (bbmd) {
                    if (!tables_.in_bdt(src) || b.origin == own(i)) {
                        break;  // only peers forward to a BBMD (J.4.5); our own broadcast came back
                    }
                    if (!d.destination.v4().is_broadcast() && d.destination != stack_.config(i).subnet_broadcast()) {
                        // two-hop distribution: the peer sent it to us, the subnet has not seen it
                        (void)local_broadcast(i, F::ForwardedNpdu, &b.origin, b.payload);
                    }
                    forward(i, b.origin, b.payload, false, nullptr);
                }
                deliver(i, b.origin, b.payload, now);
                break;
            default: break;  // acks of the management messages, Secure-BVLL
        }
    }

    /// An NPDU from B/IP station `from`, received on interface `i`.
    void deliver(InterfaceId i, const bacnet::BipAddress& from, std::span<const std::byte> payload,
                 std::uint32_t now) noexcept {
        bacnet::Npdu n;
        if (!bacnet::decode_npdu(payload, n)) {
            ++stats_.malformed;
            ++activity_.at(i).errors;
            return;
        }
        if (n.network_message) {
            network_message(i, n);
            return;
        }
        if (!bacnet::for_this_device(n, config_.network_number)) {
            ++stats_.not_for_us;
            return;
        }
        const bacnet::Address link = bacnet::Address::ip(static_cast<std::uint8_t>(i), from.ip, from.port);
        device_.receive(bacnet::source_address(n, link), n.payload, now);
    }

    void network_message(InterfaceId i, const bacnet::Npdu& n) noexcept {
        if (n.message != bacnet::NetworkMessage::WhatIsNetworkNumber || n.has_source || n.has_destination ||
            config_.network_number == 0) {
            return;  // 6.4.19: only a locally sent query; routers answer the rest
        }
        std::array<std::byte, 8> buf [[indeterminate]];
        bacnet::Writer w(buf);
        bacnet::encode_network_message(w, bacnet::NetworkMessage::NetworkNumberIs);
        w.be16(config_.network_number);
        w.u8(1);  // configured
        (void)local_broadcast(i, bacnet::BvlcFunction::OriginalBroadcastNpdu, nullptr, w.data());
    }

    Stack& stack_;
    bacnet::Device& device_;
    // the stack keeps pointers to both handlers: they live as long as the server
    const UdpHandler udp_handler_{this, &received};
    const NetEventHandler events_{this, nullptr, &address_changed, nullptr};
    BacnetIpConfig config_;
    bacnet::BbmdTables<MaxBdt, MaxFdt> tables_;
    std::inplace_vector<InterfaceId, max_ports> ports_;
    std::uint32_t next_expire_ms_ = 0;
    std::uint32_t next_fd_ms_ = 0;
    bool fd_registered_ = false, fd_failed_ = false;
    BacnetIpStats stats_{};
    InterfaceActivity<Stack::max_interfaces> activity_;
    rtos::trace::Sink trace_{};
    std::array<std::byte, bacnet::device_max_apdu + 32> npdu_{};
};

}  // namespace rtos::net
