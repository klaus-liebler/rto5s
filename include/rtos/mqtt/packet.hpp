// SPDX-License-Identifier: EUPL-1.2
//
// MQTT 3.1.1 control packets (OASIS standard), as a client sends and receives them. Pure functions:
// the encoders write one packet into a buffer and return its size (0: it does not fit), the parsers
// return views into the received bytes. Client with connection: rtos/net/mqtt_client.hpp.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <string_view>

#include "rtos/net/bytes.hpp"

namespace rtos::mqtt {

enum class PacketType : std::uint8_t {
    Connect = 1,
    Connack = 2,
    Publish = 3,
    Puback = 4,
    Subscribe = 8,
    Suback = 9,
    Pingreq = 12,
    Pingresp = 13,
    Disconnect = 14,
};

/// A received or sent application message.
struct Message {
    std::string_view topic;
    std::string_view payload;
    bool retain = false;  ///< received: the broker had stored it before we subscribed
};

// ---- encoding ---------------------------------------------------------------------------------

namespace detail {

/// Bytes of the variable-length "remaining length" field.
[[nodiscard]] constexpr std::size_t length_size(std::size_t n) noexcept { return n < 0x80 ? 1 : n < 0x4000 ? 2 : n < 0x20'0000 ? 3 : 4; }

/// Writes one packet of known length.
class PacketWriter {
public:
    /// `remaining`: bytes after the fixed header. Without room nothing is written and size() is 0.
    PacketWriter(std::span<std::byte> out, PacketType type, std::uint8_t flags, std::size_t remaining) noexcept
        : p_(out.data()), size_(1 + length_size(remaining) + remaining), ok_(size_ <= out.size()) {
        u8(static_cast<std::uint8_t>(static_cast<unsigned>(type) << 4 | flags));
        for (; remaining >= 0x80; remaining >>= 7) {
            u8(static_cast<std::uint8_t>(remaining | 0x80));
        }
        u8(static_cast<std::uint8_t>(remaining));
    }
    PacketWriter& u8(std::uint8_t v) noexcept {
        if (ok_) {
            *p_++ = static_cast<std::byte>(v);
        }
        return *this;
    }
    PacketWriter& u16(std::uint16_t v) noexcept { return u8(static_cast<std::uint8_t>(v >> 8)).u8(static_cast<std::uint8_t>(v)); }
    PacketWriter& raw(std::string_view s) noexcept {
        if (ok_ && !s.empty()) {
            std::memcpy(p_, s.data(), s.size());
            p_ += s.size();
        }
        return *this;
    }
    PacketWriter& text(std::string_view s) noexcept { return u16(static_cast<std::uint16_t>(s.size())).raw(s); }
    [[nodiscard]] std::size_t size() const noexcept { return ok_ ? size_ : 0; }

private:
    std::byte* p_;
    std::size_t size_;
    bool ok_;
};

}  // namespace detail

struct ConnectOptions {
    std::string_view client_id;
    std::string_view user{};    ///< empty: none (the password is not sent then either)
    std::string_view password{};
    std::uint16_t keep_alive_s = 30;
    Message will{};             ///< QoS 0; empty topic: none
};

/// CONNECT with a clean session: the broker keeps nothing for us while we are away.
inline std::size_t encode_connect(std::span<std::byte> out, const ConnectOptions& o) noexcept {
    constexpr std::uint8_t clean_session = 0x02, has_will = 0x04, will_retain = 0x20, has_password = 0x40, has_user = 0x80;
    const bool will = !o.will.topic.empty(), user = !o.user.empty(), password = user && !o.password.empty();
    const auto flags = static_cast<std::uint8_t>(clean_session | (will ? has_will : 0) | (will && o.will.retain ? will_retain : 0) |
                                                 (user ? has_user : 0) | (password ? has_password : 0));
    const std::size_t remaining = 10 + 2 + o.client_id.size() + (will ? 4 + o.will.topic.size() + o.will.payload.size() : 0) +
                                  (user ? 2 + o.user.size() : 0) + (password ? 2 + o.password.size() : 0);
    detail::PacketWriter w{out, PacketType::Connect, 0, remaining};
    w.text("MQTT").u8(4).u8(flags).u16(o.keep_alive_s).text(o.client_id);
    if (will) {
        w.text(o.will.topic).text(o.will.payload);
    }
    if (user) {
        w.text(o.user);
    }
    if (password) {
        w.text(o.password);
    }
    return w.size();
}

/// PUBLISH with QoS 0.
inline std::size_t encode_publish(std::span<std::byte> out, const Message& m) noexcept {
    detail::PacketWriter w{out, PacketType::Publish, m.retain, 2 + m.topic.size() + m.payload.size()};
    return w.text(m.topic).raw(m.payload).size();
}

/// SUBSCRIBE to one topic filter with a maximum QoS of 1.
inline std::size_t encode_subscribe(std::span<std::byte> out, std::uint16_t packet_id, std::string_view filter) noexcept {
    detail::PacketWriter w{out, PacketType::Subscribe, 2, 2 + 2 + filter.size() + 1};
    return w.u16(packet_id).text(filter).u8(1).size();
}

inline std::size_t encode_puback(std::span<std::byte> out, std::uint16_t packet_id) noexcept {
    return detail::PacketWriter{out, PacketType::Puback, 0, 2}.u16(packet_id).size();
}

/// PINGREQ or DISCONNECT: a fixed header alone.
inline std::size_t encode_empty(std::span<std::byte> out, PacketType type) noexcept {
    return detail::PacketWriter{out, type, 0, 0}.size();
}

// ---- decoding ---------------------------------------------------------------------------------

struct FixedHeader {
    PacketType type{};
    std::uint8_t flags = 0;
    std::uint8_t size = 0;       ///< of this header; 0: more bytes needed
    std::uint32_t remaining = 0;  ///< bytes after it
};

/// The fixed header at the start of `data`; nullopt: malformed (a length of more than four bytes).
[[nodiscard]] constexpr std::optional<FixedHeader> parse_header(std::span<const std::byte> data) noexcept {
    FixedHeader h{};
    for (std::size_t i = 1; i < data.size(); ++i) {
        if (i > 4) {
            return std::nullopt;
        }
        const auto b = std::to_integer<std::uint32_t>(data[i]);
        h.remaining |= (b & 0x7F) << (7 * (i - 1));
        if ((b & 0x80) == 0) {
            const auto first = std::to_integer<unsigned>(data[0]);
            h.type = static_cast<PacketType>(first >> 4);
            h.flags = static_cast<std::uint8_t>(first & 0x0F);
            h.size = static_cast<std::uint8_t>(i + 1);
            return h;
        }
    }
    return data.size() > 4 ? std::nullopt : std::optional(FixedHeader{});
}

struct Publish {
    Message message;
    std::uint16_t packet_id = 0;  ///< QoS 1: to be acknowledged; QoS 0: 0
};

/// The PUBLISH with `flags` and the bytes after its fixed header; nullopt: malformed or QoS 2.
[[nodiscard]] inline std::optional<Publish> parse_publish(std::uint8_t flags, std::span<const std::byte> body) noexcept {
    const unsigned qos = flags >> 1 & 3;
    if (qos > 1 || body.size() < 2) {
        return std::nullopt;
    }
    const std::size_t topic = net::load_be16(body.data());
    const std::size_t payload = 2 + topic + 2 * qos;
    if (topic == 0 || payload > body.size()) {
        return std::nullopt;
    }
    Publish p{};
    if (qos != 0) {
        p.packet_id = net::load_be16(&body[2 + topic]);
        if (p.packet_id == 0) {
            return std::nullopt;
        }
    }
    const char* const text = reinterpret_cast<const char*>(body.data());
    p.message = {.topic = {text + 2, topic}, .payload = {text + payload, body.size() - payload}, .retain = (flags & 1) != 0};
    return p;
}

}  // namespace rtos::mqtt
