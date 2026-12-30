// SPDX-License-Identifier: MIT
//
// MQTT 3.1.1 client over TCP: a network-thread service (service.hpp) that keeps one connection to a
// broker.
//
//   start(config)      (NetRuntime::start; again with the kept NetGrant) connects and, whenever the connection is lost, connects again: after 1 s,
//                      doubled up to 64 s while it keeps failing, plus up to 1 s at random (many
//                      devices, one broker that restarts)
//   Handler::online    the broker accepted us: subscribe and publish the current state here. The
//                      session is clean: what was published while we were away is gone
//   Handler::received  a message of a subscription
//   publish()          QoS 0. False: not online, or no room right now - keep the value and try again
//                      in a later pass
//
// Deliberate limits
//   * Outgoing messages have QoS 0: over one TCP connection nothing gets lost, and after a lost
//     connection the application publishes its current state anyway (Handler::online).
//   * Subscriptions ask for QoS 1 (commands are repeated until acknowledged: make them idempotent);
//     QoS 2 does not exist.
//   * No TLS: name, password and values are readable in the network.
//   * The host is an IPv4 address or a DNS name (no mDNS: .local).
//   * A packet we send fits one TCP segment; received packets larger than RxBytes are acknowledged
//     and dropped (stats().oversized).
//
// Output: packets are written straight into a packet buffer, one behind the other, and leave as one
// segment at the end of the pass (flush()) or when it is full.
#pragma once

#include <algorithm>
#include <array>
#include <contracts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string_view>
#include <utility>

#include "rtos/mqtt/packet.hpp"
#include "rtos/net/dns_resolver.hpp"
#include "rtos/net/slots.hpp"
#include "rtos/net/tcp.hpp"
#include "rtos/time.hpp"
#include "rtos/trace.hpp"

namespace rtos::net {

/// The views must stay valid until stop().
struct MqttClientConfig {
    std::string_view host;
    std::uint16_t port = 1883;
    mqtt::ConnectOptions connect{};
};

struct MqttHandler {
    void* context = nullptr;
    void (*online)(void* context) noexcept = nullptr;
    void (*received)(void* context, const mqtt::Message& message) noexcept = nullptr;
};

enum class MqttState : std::uint8_t { Stopped, Waiting, Resolving, Connecting, Handshake, Online };

/// Why the last connection (or attempt) ended.
enum class MqttError : std::uint8_t {
    None,
    NoNetwork,        ///< no address yet, no route, no buffer
    UnknownHost,      ///< DNS
    Unreachable,      ///< refused or no answer
    Refused,          ///< by the broker: identifier, protocol version or "server unavailable"
    NotAuthorized,    ///< user name or password
    Timeout,          ///< no answer to CONNECT or PINGREQ
    ConnectionLost,
    Protocol,         ///< a malformed or unexpected packet
};

struct MqttClientStats {
    std::uint32_t connections = 0;  ///< accepted by the broker
    std::uint32_t published = 0;
    std::uint32_t received = 0;
    std::uint32_t oversized = 0;
    std::uint32_t refused_subscriptions = 0;
    std::uint32_t failures = 0;  ///< connections lost and attempts that failed
    std::uint32_t last_rx_ms = 0;  ///< the broker's last packet, also a ping response (valid if connections != 0)
};

template <class Stack, std::size_t RxBytes = 512, class Dns = DnsResolver<Stack>>
class MqttClient {
public:
    static constexpr std::uint32_t connect_timeout_ms = 10'000;
    static constexpr std::uint32_t min_retry_ms = 1000, max_retry_ms = 64'000;

    MqttClient(Stack& stack, Dns& dns, const MqttHandler& handler) noexcept : stack_(stack), dns_(dns), handler_(handler) {}
    ~MqttClient() { stack_.tcp().unlisten(tcp_); }

    MqttClient(const MqttClient&) = delete;
    MqttClient& operator=(const MqttClient&) = delete;

    void start(NetGrant<MqttClient>, const MqttClientConfig& config) noexcept {
        contract_assert(!config.host.empty() && config.connect.keep_alive_s >= 2);
        stop();
        config_ = config;
        error_ = MqttError::None;
        backoff_ms_ = min_retry_ms;
        wait(0);
    }

    /// Ends the session: what was published still leaves, then DISCONNECT (no will) and FIN.
    void stop() noexcept {
        if (online()) {
            (void)send([](auto out) { return mqtt::encode_empty(out, mqtt::PacketType::Disconnect); });
            flush();
        }
        const bool graceful = online();
        state_ = MqttState::Stopped;
        segment_.reset();
        if (Connection* c = std::exchange(connection_, nullptr)) {
            graceful ? c->close() : c->abort();
        }
    }

    [[nodiscard]] MqttState state() const noexcept { return state_; }
    [[nodiscard]] bool online() const noexcept { return state_ == MqttState::Online; }
    [[nodiscard]] MqttError last_error() const noexcept { return error_; }
    [[nodiscard]] const MqttClientStats& stats() const noexcept { return stats_; }
    /// The connection to the broker, also while it is being set up (nullptr: none).
    [[nodiscard]] const typename Stack::TcpConnection* connection() const noexcept { return connection_; }

    /// The topics sent and received with their payload, and the connection's begin and end (trace.hpp).
    void set_trace(const trace::Sink& sink) noexcept { trace_ = sink; }

    bool publish(const mqtt::Message& m) noexcept {
        const bool ok = online() && send([&](auto out) { return mqtt::encode_publish(out, m); });
        stats_.published += ok;
        if (ok) {
            record(static_cast<std::uint16_t>(mqtt::PacketType::Publish) | trace::mqtt_out, m);
        }
        return ok;
    }

    bool subscribe(std::string_view filter) noexcept {
        next_id_ = next_id_ == 0xFFFF ? 1 : static_cast<std::uint16_t>(next_id_ + 1);
        return online() && send([&](auto out) { return mqtt::encode_subscribe(out, next_id_, filter); });
    }

    /// Sends what was written since the last call (service() does it too: for a caller that
    /// publishes after service() in the same pass).
    void flush() noexcept { (void)push(); }

    // ---- NetService ------------------------------------------------------------------------------

    void service() noexcept {
        const std::uint32_t now = stack_.now_ms();
        const bool due = rtos::reached(now, deadline_ms_);
        switch (state_) {
            case MqttState::Stopped:
            case MqttState::Resolving: return;
            case MqttState::Waiting:
                if (due) {
                    open();
                }
                return;
            case MqttState::Connecting:
                if (connection_->can_send() && send([&](auto out) { return mqtt::encode_connect(out, config_.connect); })) {
                    state_ = MqttState::Handshake;
                }
                break;
            case MqttState::Handshake: break;
            case MqttState::Online:
                if (due && !ping_pending_) {
                    ping_pending_ = true;  // not sent for want of room: then the next period ends the connection
                    (void)send([](auto out) { return mqtt::encode_empty(out, mqtt::PacketType::Pingreq); });
                    deadline_ms_ = now + ping_period_ms();
                }
                break;
        }
        if (due && rtos::reached(now, deadline_ms_)) {
            lost(MqttError::Timeout);
            return;
        }
        receive();
        flush();
    }

    [[nodiscard]] std::uint32_t next_deadline() const noexcept {
        return state_ == MqttState::Stopped || state_ == MqttState::Resolving ? 0 : deadline_ms_;
    }

private:
    using Connection = typename Stack::TcpConnection;

    [[nodiscard]] std::uint32_t ping_period_ms() const noexcept { return config_.connect.keep_alive_s * 500u; }

    void wait(std::uint32_t ms) noexcept {
        state_ = MqttState::Waiting;
        deadline_ms_ = stack_.now_ms() + ms;
    }

    /// The connection (or the attempt) is over: try again later.
    void lost(MqttError error) noexcept {
        const bool stable = online() && rtos::reached(stack_.now_ms(), online_ms_ + max_retry_ms);
        error_ = error;
        ++stats_.failures;
        record(0, {.topic = config_.host, .payload = {}}, error);
        segment_.reset();
        wait((stable ? min_retry_ms : backoff_ms_) + stack_.random32() % 1000);
        if (stable || error == MqttError::NoNetwork) {
            backoff_ms_ = min_retry_ms;
        } else {
            backoff_ms_ = std::min(backoff_ms_ * 2, max_retry_ms);
        }
        if (Connection* c = std::exchange(connection_, nullptr)) {
            c->abort();
        }
    }

    // ---- connecting --------------------------------------------------------------------------------

    void open() noexcept {
        if (const auto address = parse_ip(config_.host)) {
            connect(*address);
            return;
        }
        state_ = MqttState::Resolving;
        if (!dns_.resolve(config_.host, &MqttClient::resolved, this)) {
            lost(MqttError::NoNetwork);
        }
    }

    static void resolved(void* self, std::string_view name, std::optional<IpAddress> address) noexcept {
        auto& client = *static_cast<MqttClient*>(self);
        if (client.state_ != MqttState::Resolving || name != client.config_.host) {
            return;  // stopped, or started with another host since
        }
        if (address) {
            client.connect(*address);
        } else {
            client.lost(MqttError::UnknownHost);
        }
    }

    void connect(const IpAddress& address) noexcept {
        connection_ = stack_.tcp().connect(address, config_.port, tcp_);
        if (connection_ == nullptr) {
            lost(MqttError::NoNetwork);
            return;
        }
        rx_size_ = skip_ = 0;
        state_ = MqttState::Connecting;
        deadline_ms_ = stack_.now_ms() + connect_timeout_ms;
    }

    static void on_received(void* self, TcpConnectionBase& c) noexcept {
        auto& client = *static_cast<MqttClient*>(self);
        if (&c == client.connection_) {
            client.receive();  // here already: a RST behind the data would discard it
        }
    }
    static void on_closed(void* self, TcpConnectionBase& c, TcpCloseReason) noexcept {
        auto& client = *static_cast<MqttClient*>(self);
        if (&c == client.connection_) {
            client.connection_ = nullptr;
            client.lost(client.state_ == MqttState::Connecting ? MqttError::Unreachable : MqttError::ConnectionLost);
        }
    }

    // ---- sending -----------------------------------------------------------------------------------

    /// `encode(span)` writes one packet behind the others of the open segment, else into a new one.
    template <class Encode>
    bool send(Encode encode) noexcept {
        do {
            if (!segment_ && !(segment_ = connection_->allocate())) {
                return false;
            }
            PacketBuffer& b = *segment_;
            const std::size_t room = std::min<std::size_t>(b.tailroom(), connection_->mss() - b.size());
            if (const std::size_t n = encode(std::span(b.data() + b.size(), room)); n != 0) {
                b.append(n);
                return true;
            }
        } while (segment_->size() != 0 && push());
        return false;
    }

    /// Hands the open segment to TCP. False: the window is closed, it stays open.
    bool push() noexcept {
        if (!segment_ || segment_->size() == 0) {
            return true;
        }
        if (!connection_->send(segment_)) {
            return false;
        }
        segment_.reset();
        return true;
    }

    // ---- receiving ---------------------------------------------------------------------------------

    void receive() noexcept {
        while (connection_ != nullptr) {
            const std::size_t skip = std::min(skip_, connection_->readable());
            connection_->consume(skip);
            skip_ -= skip;
            rx_size_ += skip_ == 0 ? connection_->read(std::span(rx_).subspan(rx_size_)) : 0;
            const auto data = std::span<const std::byte>(rx_).first(rx_size_);
            const auto h = mqtt::parse_header(data);
            if (!h) {
                lost(MqttError::Protocol);
                return;
            }
            const std::size_t total = std::size_t{h->size} + h->remaining;
            const std::size_t here = std::min(total, rx_.size());
            if (h->size == 0 || rx_size_ < here) {
                if (connection_->eof()) {
                    lost(MqttError::ConnectionLost);
                }
                return;
            }
            if (!packet(*h, data.subspan(h->size, here - h->size), total > here)) {
                return;  // no room for the acknowledgment, or the connection is over
            }
            rx_size_ -= here;
            std::memmove(rx_.data(), rx_.data() + here, rx_size_);
            skip_ = total - here;
        }
    }

    /// One packet. `truncated`: only its start is here. False: leave it there (or lost()).
    bool packet(const mqtt::FixedHeader& h, std::span<const std::byte> body, bool truncated) noexcept {
        using enum mqtt::PacketType;
        stats_.last_rx_ms = stack_.now_ms();
        if (state_ == MqttState::Handshake && h.type == Connack && body.size() == 2) {
            return accepted(std::to_integer<unsigned>(body[1]));
        }
        if (online()) {
            switch (h.type) {
                case Publish: return message(h.flags, body, truncated);
                case Suback:
                    stats_.refused_subscriptions += std::ranges::count(body.subspan(std::min<std::size_t>(2, body.size())), std::byte{0x80});
                    return true;
                case Pingresp: ping_pending_ = false; return true;
                default: break;
            }
        }
        lost(MqttError::Protocol);
        return false;
    }

    bool accepted(unsigned code) noexcept {
        if (code != 0) {
            lost(code == 4 || code == 5 ? MqttError::NotAuthorized : MqttError::Refused);
            return false;
        }
        state_ = MqttState::Online;
        error_ = MqttError::None;
        ++stats_.connections;
        online_ms_ = stack_.now_ms();
        deadline_ms_ = online_ms_ + ping_period_ms();
        ping_pending_ = false;
        record(static_cast<std::uint16_t>(mqtt::PacketType::Connack), {.topic = config_.host, .payload = {}});
        if (handler_.online != nullptr) {
            handler_.online(handler_.context);
        }
        return online();
    }

    void record(std::uint16_t code, const mqtt::Message& m, MqttError error = MqttError::None) const noexcept {
        if (trace_) {
            trace_({.code = code,
                    .error = error != MqttError::None,
                    .interface = connection_ != nullptr ? connection_->arrival_interface() : any_interface,
                    .peer = connection_ != nullptr ? connection_->remote_address() : net::IpAddress{},
                    .status = static_cast<std::uint32_t>(error),
                    .text = m.topic,
                    .detail = m.payload});
        }
    }

    bool message(std::uint8_t flags, std::span<const std::byte> body, bool truncated) noexcept {
        const auto p = mqtt::parse_publish(flags, body);
        if (!p && truncated) {  // the topic alone is larger than our buffer: no packet ID to acknowledge
            ++stats_.oversized;
            return true;
        }
        if (!p) {
            lost(MqttError::Protocol);
            return false;
        }
        // The acknowledgment first: without it the broker stops sending after a few messages, so a
        // message waits until there is room for it.
        if (p->packet_id != 0 && !send([&](auto out) { return mqtt::encode_puback(out, p->packet_id); })) {
            return false;
        }
        if (truncated) {
            ++stats_.oversized;
            return true;
        }
        ++stats_.received;
        record(static_cast<std::uint16_t>(mqtt::PacketType::Publish), p->message);
        if (handler_.received != nullptr) {
            handler_.received(handler_.context, p->message);
        }
        return online();  // the handler may have called stop()
    }

    Stack& stack_;
    Dns& dns_;
    MqttHandler handler_;
    TcpHandler tcp_{this, nullptr, &MqttClient::on_received, nullptr, &MqttClient::on_closed};
    MqttClientConfig config_{};
    Connection* connection_ = nullptr;
    PacketRef segment_;             ///< packets not handed to TCP yet
    std::uint32_t deadline_ms_ = 0;  ///< retry, connect timeout, next ping
    std::uint32_t online_ms_ = 0;
    std::uint32_t backoff_ms_ = min_retry_ms;
    std::size_t rx_size_ = 0;
    std::size_t skip_ = 0;  ///< rest of an oversized packet
    std::uint16_t next_id_ = 0;
    MqttState state_ = MqttState::Stopped;
    MqttError error_ = MqttError::None;
    bool ping_pending_ = false;
    MqttClientStats stats_{};
    trace::Sink trace_{};
    std::array<std::byte, RxBytes> rx_{};
};

}  // namespace rtos::net
