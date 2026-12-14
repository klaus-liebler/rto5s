// SPDX-License-Identifier: MIT
#pragma once

#include <array>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

#include "rtos/net/bytes.hpp"

namespace rtos::net {

struct MacAddress {
    std::array<std::byte, 6> octets{};

    static constexpr MacAddress from(std::uint8_t a, std::uint8_t b, std::uint8_t c, std::uint8_t d,
                                     std::uint8_t e, std::uint8_t f) noexcept {
        return {{std::byte{a}, std::byte{b}, std::byte{c}, std::byte{d}, std::byte{e}, std::byte{f}}};
    }
    static constexpr MacAddress broadcast() noexcept { return from(0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF); }

    void store(std::byte* p) const noexcept {
        for (std::size_t i = 0; i < 6; ++i) {
            p[i] = octets[i];
        }
    }
    static MacAddress load(const std::byte* p) noexcept {
        MacAddress m;
        for (std::size_t i = 0; i < 6; ++i) {
            m.octets[i] = p[i];
        }
        return m;
    }
    friend constexpr bool operator==(const MacAddress&, const MacAddress&) noexcept = default;
};

/// IPv4 address in host byte order.
struct Ipv4Address {
    std::uint32_t value = 0;

    static constexpr Ipv4Address from(std::uint8_t a, std::uint8_t b, std::uint8_t c, std::uint8_t d) noexcept {
        return {(std::uint32_t{a} << 24) | (std::uint32_t{b} << 16) | (std::uint32_t{c} << 8) | d};
    }
    static constexpr Ipv4Address any() noexcept { return {0}; }
    static constexpr Ipv4Address broadcast() noexcept { return {0xFFFF'FFFFu}; }

    [[nodiscard]] constexpr bool is_multicast() const noexcept { return (value >> 28) == 0xE; }
    [[nodiscard]] constexpr bool is_broadcast() const noexcept { return value == 0xFFFF'FFFFu; }

    /// Ethernet multicast MAC for this group (RFC 1112: 01:00:5E + low 23 bits).
    [[nodiscard]] constexpr MacAddress multicast_mac() const noexcept {
        return MacAddress::from(0x01, 0x00, 0x5E, static_cast<std::uint8_t>((value >> 16) & 0x7F),
                                static_cast<std::uint8_t>(value >> 8), static_cast<std::uint8_t>(value));
    }

    void store(std::byte* p) const noexcept { store_be32(p, value); }
    static Ipv4Address load(const std::byte* p) noexcept { return {load_be32(p)}; }

    friend constexpr auto operator<=>(const Ipv4Address&, const Ipv4Address&) noexcept = default;
};

/// "192.168.77.1"; nullopt: anything else (a host name).
[[nodiscard]] constexpr std::optional<Ipv4Address> parse_ipv4(std::string_view s) noexcept {
    std::uint32_t value = 0;
    for (int part = 0; part < 4; ++part) {
        if (part != 0) {
            if (!s.starts_with('.')) {
                return std::nullopt;
            }
            s.remove_prefix(1);
        }
        std::uint32_t octet = 0;
        std::size_t n = 0;
        for (; n < s.size() && s[n] >= '0' && s[n] <= '9' && n < 4; ++n) {
            octet = octet * 10 + static_cast<std::uint32_t>(s[n] - '0');
        }
        if (n == 0 || octet > 255 || (n > 1 && s[0] == '0')) {
            return std::nullopt;
        }
        value = value << 8 | octet;
        s.remove_prefix(n);
    }
    return s.empty() ? std::optional(Ipv4Address{value}) : std::nullopt;
}

/// IPv6 address (RFC 4291), network byte order.
struct Ipv6Address {
    std::array<std::uint8_t, 16> octets{};

    /// From the eight 16-bit groups of the text form: from(0xfe80, 0, 0, 0, 0, 0, 0, 1).
    static constexpr Ipv6Address from(std::uint16_t a, std::uint16_t b, std::uint16_t c, std::uint16_t d,
                                      std::uint16_t e, std::uint16_t f, std::uint16_t g, std::uint16_t h) noexcept {
        const std::uint16_t w[8] = {a, b, c, d, e, f, g, h};
        Ipv6Address r;
        for (std::size_t i = 0; i < 8; ++i) {
            r.octets[2 * i] = static_cast<std::uint8_t>(w[i] >> 8);
            r.octets[2 * i + 1] = static_cast<std::uint8_t>(w[i]);
        }
        return r;
    }
    static constexpr Ipv6Address any() noexcept { return {}; }
    static constexpr Ipv6Address loopback() noexcept { return from(0, 0, 0, 0, 0, 0, 0, 1); }
    static constexpr Ipv6Address all_nodes() noexcept { return from(0xff02, 0, 0, 0, 0, 0, 0, 1); }
    static constexpr Ipv6Address all_routers() noexcept { return from(0xff02, 0, 0, 0, 0, 0, 0, 2); }
    /// ::ffff:a.b.c.d (RFC 4291 2.5.5.2).
    static constexpr Ipv6Address v4_mapped(Ipv4Address a) noexcept {
        return from(0, 0, 0, 0, 0, 0xFFFF, static_cast<std::uint16_t>(a.value >> 16),
                    static_cast<std::uint16_t>(a.value));
    }

    [[nodiscard]] constexpr std::uint16_t group(std::size_t i) const noexcept {
        return static_cast<std::uint16_t>(octets[2 * i] << 8 | octets[2 * i + 1]);
    }
    [[nodiscard]] constexpr bool is_unspecified() const noexcept { return *this == any(); }
    [[nodiscard]] constexpr bool is_loopback() const noexcept { return *this == loopback(); }
    [[nodiscard]] constexpr bool is_multicast() const noexcept { return octets[0] == 0xFF; }
    /// fe80::/10
    [[nodiscard]] constexpr bool is_link_local() const noexcept {
        return octets[0] == 0xFE && (octets[1] & 0xC0) == 0x80;
    }
    /// fc00::/7 (RFC 4193)
    [[nodiscard]] constexpr bool is_unique_local() const noexcept { return (octets[0] & 0xFE) == 0xFC; }
    [[nodiscard]] constexpr bool is_v4_mapped() const noexcept {
        for (std::size_t i = 0; i < 10; ++i) {
            if (octets[i] != 0) {
                return false;
            }
        }
        return octets[10] == 0xFF && octets[11] == 0xFF;
    }
    /// The embedded IPv4 address of a v4-mapped address.
    [[nodiscard]] constexpr Ipv4Address v4() const noexcept {
        return {std::uint32_t{octets[12]} << 24 | std::uint32_t{octets[13]} << 16 | std::uint32_t{octets[14]} << 8 |
                octets[15]};
    }
    /// Scope of a multicast address (RFC 4291 2.7: 1 interface, 2 link, 5 site, 0xE global).
    [[nodiscard]] constexpr std::uint8_t multicast_scope() const noexcept { return octets[1] & 0x0F; }
    /// ff02::1:ffXX:XXXX with the low 24 bits of this address (RFC 4291 2.7.1).
    [[nodiscard]] constexpr Ipv6Address solicited_node() const noexcept {
        Ipv6Address r = from(0xff02, 0, 0, 0, 0, 1, 0xff00, 0);
        r.octets[13] = octets[13];
        r.octets[14] = octets[14];
        r.octets[15] = octets[15];
        return r;
    }
    /// Ethernet multicast MAC for this group (RFC 2464 7: 33:33 + low 32 bits).
    [[nodiscard]] constexpr MacAddress multicast_mac() const noexcept {
        return MacAddress::from(0x33, 0x33, octets[12], octets[13], octets[14], octets[15]);
    }
    /// The first `bits` bits equal those of `other`.
    [[nodiscard]] constexpr bool same_prefix(const Ipv6Address& other, std::size_t bits) const noexcept {
        std::size_t i = 0;
        for (; bits >= 8; bits -= 8, ++i) {
            if (octets[i] != other.octets[i]) {
                return false;
            }
        }
        const auto mask = static_cast<std::uint8_t>(0xFF00u >> bits);
        return bits == 0 || ((octets[i] ^ other.octets[i]) & mask) == 0;
    }

    void store(std::byte* p) const noexcept {
        for (std::size_t i = 0; i < 16; ++i) {
            p[i] = std::byte{octets[i]};
        }
    }
    static Ipv6Address load(const std::byte* p) noexcept {
        Ipv6Address a;
        for (std::size_t i = 0; i < 16; ++i) {
            a.octets[i] = std::to_integer<std::uint8_t>(p[i]);
        }
        return a;
    }

    friend constexpr auto operator<=>(const Ipv6Address&, const Ipv6Address&) noexcept = default;
};

/// An address of either family, for everything that serves both (TCP connections,
/// datagrams, listeners, DNS results): IPv4 as v4-mapped IPv6 address, so there is no
/// family tag to keep consistent. Converts implicitly from both address types.
struct IpAddress {
    Ipv6Address address{};

    constexpr IpAddress() noexcept = default;
    constexpr IpAddress(Ipv4Address a) noexcept : address(Ipv6Address::v4_mapped(a)) {}  // NOLINT: implicit
    constexpr IpAddress(const Ipv6Address& a) noexcept : address(a) {}                   // NOLINT: implicit

    [[nodiscard]] constexpr bool is_v4() const noexcept { return address.is_v4_mapped(); }
    [[nodiscard]] constexpr bool is_v6() const noexcept { return !is_v4(); }
    /// The IPv4 address (0.0.0.0 for an IPv6 one).
    [[nodiscard]] constexpr Ipv4Address v4() const noexcept { return is_v4() ? address.v4() : Ipv4Address{}; }
    [[nodiscard]] constexpr const Ipv6Address& v6() const noexcept { return address; }
    /// :: or 0.0.0.0
    [[nodiscard]] constexpr bool is_unspecified() const noexcept {
        return address.is_unspecified() || (is_v4() && address.v4() == Ipv4Address::any());
    }
    [[nodiscard]] constexpr bool is_multicast() const noexcept {
        return is_v4() ? address.v4().is_multicast() : address.is_multicast();
    }

    friend constexpr auto operator<=>(const IpAddress&, const IpAddress&) noexcept = default;
};

/// Text of an address: at most 45 characters ("ffff:...:255.255.255.255" with v4-mapped tail).
struct IpText {
    std::array<char, 46> chars{};
    std::uint8_t size = 0;

    [[nodiscard]] constexpr std::string_view view() const noexcept { return {chars.data(), size}; }
    constexpr void put(char c) noexcept { chars[size++] = c; }
    constexpr void put_decimal(std::uint32_t v) noexcept {
        if (v >= 10) {
            put_decimal(v / 10);
        }
        put(static_cast<char>('0' + v % 10));
    }
    constexpr void put_hex(std::uint16_t v) noexcept {
        if (v >= 16) {
            put_hex(static_cast<std::uint16_t>(v >> 4));
        }
        put("0123456789abcdef"[v & 0xF]);
    }
};

[[nodiscard]] constexpr IpText to_text(Ipv4Address a) noexcept {
    IpText t;
    for (int shift = 24; shift >= 0; shift -= 8) {
        t.put_decimal((a.value >> shift) & 0xFF);
        if (shift != 0) {
            t.put('.');
        }
    }
    return t;
}

/// RFC 5952 canonical text: lower case, no leading zeros, "::" for the longest run (the
/// first of equal ones) of two or more zero groups, v4-mapped addresses as ::ffff:a.b.c.d.
[[nodiscard]] constexpr IpText to_text(const Ipv6Address& a) noexcept {
    IpText t;
    const bool mapped = a.is_v4_mapped();
    const std::size_t groups = mapped ? 6 : 8;
    std::size_t best = groups, best_len = 0;
    for (std::size_t i = 0; i < groups;) {
        std::size_t n = 0;
        while (i + n < groups && a.group(i + n) == 0) {
            ++n;
        }
        if (n > best_len) {
            best = i;
            best_len = n;
        }
        i += n == 0 ? 1 : n;
    }
    if (best_len < 2) {
        best = groups;
    }
    for (std::size_t i = 0; i < groups;) {
        if (i == best) {
            t.put(':');
            t.put(':');
            i += best_len;
            continue;
        }
        if (i != 0 && i != best + best_len) {
            t.put(':');
        }
        t.put_hex(a.group(i));
        ++i;
    }
    if (mapped) {
        if (best + best_len != groups) {
            t.put(':');
        }
        const IpText v4 = to_text(a.v4());
        for (char c : v4.view()) {
            t.put(c);
        }
    }
    return t;
}

/// IPv4 addresses in dotted form, everything else as IPv6.
[[nodiscard]] constexpr IpText to_text(const IpAddress& a) noexcept {
    return a.is_v4() ? to_text(a.v4()) : to_text(a.v6());
}

/// RFC 4291 2.2 text form, with an embedded IPv4 address in the last 32 bits allowed;
/// nullopt: anything else (no zone index: the caller splits "%zone" off first).
[[nodiscard]] constexpr std::optional<Ipv6Address> parse_ipv6(std::string_view s) noexcept {
    std::uint16_t head[8]{}, tail[8]{};
    std::size_t heads = 0, tails = 0;
    bool compressed = false;
    if (s.starts_with("::")) {
        compressed = true;
        s.remove_prefix(2);
    }
    while (!s.empty()) {
        if (heads + tails >= 8) {
            return std::nullopt;
        }
        // An embedded IPv4 address ends the text and takes two groups.
        std::size_t dot = 0;
        while (dot < s.size() && s[dot] != '.' && s[dot] != ':') {
            ++dot;
        }
        if (dot < s.size() && s[dot] == '.') {
            const auto v4 = parse_ipv4(s);
            if (!v4 || heads + tails > 6) {
                return std::nullopt;
            }
            std::uint16_t* out = compressed ? tail : head;
            std::size_t& n = compressed ? tails : heads;
            out[n++] = static_cast<std::uint16_t>(v4->value >> 16);
            out[n++] = static_cast<std::uint16_t>(v4->value);
            s = {};
            break;
        }
        std::uint32_t group = 0;
        std::size_t digits = 0;
        for (; digits < s.size() && digits <= 4; ++digits) {
            const char c = s[digits];
            const int v = c >= '0' && c <= '9'   ? c - '0'
                          : c >= 'a' && c <= 'f' ? c - 'a' + 10
                          : c >= 'A' && c <= 'F' ? c - 'A' + 10
                                                 : -1;
            if (v < 0) {
                break;
            }
            group = group << 4 | static_cast<std::uint32_t>(v);
        }
        if (digits == 0 || digits > 4) {
            return std::nullopt;
        }
        (compressed ? tail[tails++] : head[heads++]) = static_cast<std::uint16_t>(group);
        s.remove_prefix(digits);
        if (s.empty()) {
            break;
        }
        if (s.starts_with("::")) {
            if (compressed) {
                return std::nullopt;  // a second "::"
            }
            compressed = true;
            s.remove_prefix(2);
        } else if (s.starts_with(':')) {
            s.remove_prefix(1);
            if (s.empty()) {
                return std::nullopt;  // trailing single ':'
            }
        } else {
            return std::nullopt;
        }
    }
    if (compressed ? heads + tails > 7 : heads != 8) {
        return std::nullopt;  // "::" stands for at least one group
    }
    std::uint16_t g[8]{};
    for (std::size_t i = 0; i < heads; ++i) {
        g[i] = head[i];
    }
    for (std::size_t i = 0; i < tails; ++i) {
        g[8 - tails + i] = tail[i];
    }
    return Ipv6Address::from(g[0], g[1], g[2], g[3], g[4], g[5], g[6], g[7]);
}

/// "192.168.1.2" or an IPv6 address; nullopt: anything else (a host name).
[[nodiscard]] constexpr std::optional<IpAddress> parse_ip(std::string_view s) noexcept {
    if (const auto v4 = parse_ipv4(s)) {
        return IpAddress{*v4};
    }
    if (const auto v6 = parse_ipv6(s)) {
        return IpAddress{*v6};
    }
    return std::nullopt;
}

/// Static interface configuration (DHCP can fill the same structure later).
struct Ipv4Config {
    Ipv4Address address{};
    Ipv4Address netmask{};
    Ipv4Address gateway{};

    [[nodiscard]] constexpr bool on_link(Ipv4Address a) const noexcept {
        return (a.value & netmask.value) == (address.value & netmask.value);
    }
    [[nodiscard]] constexpr Ipv4Address subnet_broadcast() const noexcept {
        return {address.value | ~netmask.value};
    }
};

}  // namespace rtos::net
