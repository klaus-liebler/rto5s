// SPDX-License-Identifier: EUPL-1.2
//
// BACnet/IP virtual link layer (ANSI/ASHRAE 135-2020 Annex J): BVLC messages, the Broadcast
// Distribution Table (BDT) of a BBMD and its Foreign Device Table (FDT).
//
//   BVLC header: type 0x81, function, length (big endian, the whole message).
//   B/IP address ("BIP"): 4 octets IPv4 address + 2 octets UDP port.
//   FDT (J.5.2.1): an entry lives for its time-to-live plus a fixed grace period of 30 s;
//   Read-FDT reports the remaining time including the grace period.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <inplace_vector>
#include <optional>
#include <span>

#include "rtos/bacnet/codec.hpp"
#include "rtos/time.hpp"

namespace rtos::bacnet {

inline constexpr std::uint8_t bvlc_type = 0x81;
inline constexpr std::uint16_t default_udp_port = 0xBAC0;  ///< 47808
inline constexpr std::size_t bvlc_header = 4;

enum class BvlcFunction : std::uint8_t {
    Result = 0x00,
    WriteBdt = 0x01,
    ReadBdt = 0x02,
    ReadBdtAck = 0x03,
    ForwardedNpdu = 0x04,
    RegisterForeignDevice = 0x05,
    ReadFdt = 0x06,
    ReadFdtAck = 0x07,
    DeleteFdtEntry = 0x08,
    DistributeBroadcastToNetwork = 0x09,
    OriginalUnicastNpdu = 0x0A,
    OriginalBroadcastNpdu = 0x0B,
    SecureBvll = 0x0C,
};

/// BVLC-Result codes (J.2.1.1).
enum class BvlcResult : std::uint16_t {
    Success = 0x0000,
    WriteBdtNak = 0x0010,
    ReadBdtNak = 0x0020,
    RegisterForeignDeviceNak = 0x0030,
    ReadFdtNak = 0x0040,
    DeleteFdtEntryNak = 0x0050,
    DistributeBroadcastToNetworkNak = 0x0060,
};

/// A B/IP address.
struct BipAddress {
    std::uint32_t ip = 0;
    std::uint16_t port = default_udp_port;
    friend constexpr bool operator==(BipAddress, BipAddress) noexcept = default;

    void encode(Writer& w) const noexcept {
        w.be32(ip);
        w.be16(port);
    }
    [[nodiscard]] static BipAddress load(std::span<const std::byte, 6> b) noexcept {
        const auto at = [&](std::size_t i) { return std::uint32_t{std::to_integer<std::uint8_t>(b[i])}; };
        return {at(0) << 24 | at(1) << 16 | at(2) << 8 | at(3), static_cast<std::uint16_t>(at(4) << 8 | at(5))};
    }
};

/// A received BVLC message.
struct Bvlc {
    BvlcFunction function{};
    std::span<const std::byte> payload;  ///< after the header (and the originating address)
    BipAddress origin{};                 ///< Forwarded-NPDU only
};

/// Parse a datagram; false if it is not a well-formed BVLC message.
[[nodiscard]] inline bool decode_bvlc(std::span<const std::byte> d, Bvlc& out) noexcept {
    if (d.size() < bvlc_header || std::to_integer<std::uint8_t>(d[0]) != bvlc_type) {
        return false;
    }
    const auto length = static_cast<std::size_t>(std::to_integer<std::uint8_t>(d[2]) << 8 | std::to_integer<std::uint8_t>(d[3]));
    if (length != d.size()) {
        return false;
    }
    out = Bvlc{};
    out.function = static_cast<BvlcFunction>(std::to_integer<std::uint8_t>(d[1]));
    out.payload = d.subspan(bvlc_header);
    if (out.function == BvlcFunction::ForwardedNpdu) {
        if (out.payload.size() < 6) {
            return false;
        }
        out.origin = BipAddress::load(out.payload.first<6>());
        out.payload = out.payload.subspan(6);
    }
    return true;
}

/// Writes the header with a placeholder length; finish() patches the length in.
inline void begin_bvlc(Writer& w, BvlcFunction f) noexcept {
    w.u8(bvlc_type);
    w.u8(static_cast<std::uint8_t>(f));
    w.be16(0);
}
inline void finish_bvlc(std::span<std::byte> message) noexcept {
    message[2] = static_cast<std::byte>(message.size() >> 8);
    message[3] = static_cast<std::byte>(message.size());
}

/// One BDT entry (J.2.2.1): a peer BBMD and the broadcast distribution mask of its subnet.
struct BdtEntry {
    BipAddress address;
    std::uint32_t mask = 0xFFFF'FFFFu;  ///< all ones: send to the BBMD itself (two-hop)
    friend constexpr bool operator==(BdtEntry, BdtEntry) noexcept = default;

    /// Where a Forwarded-NPDU for this peer goes (J.4.5): the directed broadcast of its subnet
    /// for a one-hop mask, the BBMD itself for an all-ones mask.
    [[nodiscard]] constexpr BipAddress forward_address() const noexcept { return {address.ip | ~mask, address.port}; }
};

/// One FDT entry (J.5.2.1).
struct FdtEntry {
    BipAddress address;
    std::uint16_t ttl_s = 0;
    std::uint32_t expires_ms = 0;  ///< TTL + 30 s grace after the registration
};

inline constexpr std::uint32_t fdt_grace_s = 30;

/// An IPv4 address as the 4-octet OCTET STRING of the Network Port properties.
[[nodiscard]] inline std::array<std::byte, 4> ip_octets(std::uint32_t ip) noexcept {
    return {static_cast<std::byte>(ip >> 24), static_cast<std::byte>(ip >> 16), static_cast<std::byte>(ip >> 8),
            static_cast<std::byte>(ip)};
}
[[nodiscard]] inline std::array<std::byte, 6> bip_octets(BipAddress a) noexcept {
    return {static_cast<std::byte>(a.ip >> 24), static_cast<std::byte>(a.ip >> 16), static_cast<std::byte>(a.ip >> 8),
            static_cast<std::byte>(a.ip),       static_cast<std::byte>(a.port >> 8), static_cast<std::byte>(a.port)};
}
/// BACnetHostNPort with the ip-address choice: { host [0] { ip-address [1] }, port [1] }.
inline void encode_host_n_port(Writer& w, BipAddress a) noexcept {
    w.opening(0);
    w.context_octet_string(1, ip_octets(a.ip));
    w.closing(0);
    w.context_unsigned(1, a.port);
}
/// BACnetBDTEntry: { bbmd-address [0] BACnetHostNPort, broadcast-mask [1] OCTET STRING }.
inline void encode_bdt_entry(Writer& w, const BdtEntry& e) noexcept {
    w.opening(0);
    encode_host_n_port(w, e.address);
    w.closing(0);
    w.context_octet_string(1, ip_octets(e.mask));
}
/// BACnetFDTEntry: { bacnetip-address [0], time-to-live [1], remaining-time-to-live [2] }.
inline void encode_fdt_entry(Writer& w, const FdtEntry& e, std::uint16_t remaining_s) noexcept {
    w.context_octet_string(0, bip_octets(e.address));
    w.context_unsigned(1, e.ttl_s);
    w.context_unsigned(2, remaining_s);
}

template <std::size_t MaxBdt, std::size_t MaxFdt>
class BbmdTables {
public:
    [[nodiscard]] std::span<const BdtEntry> bdt() const noexcept { return bdt_; }
    [[nodiscard]] std::span<const FdtEntry> fdt() const noexcept { return fdt_; }

    /// Replace the BDT (Write-BDT, or the configuration); false if it does not fit.
    bool set_bdt(std::span<const BdtEntry> entries) noexcept {
        if (entries.size() > MaxBdt) {
            return false;
        }
        bdt_.clear();
        for (const BdtEntry& e : entries) {
            bdt_.push_back(e);
        }
        return true;
    }
    /// Parse and apply a Write-BDT payload (10 octets per entry); false: malformed or too long.
    bool write_bdt(std::span<const std::byte> payload) noexcept {
        if (payload.size() % 10 != 0 || payload.size() / 10 > MaxBdt) {
            return false;
        }
        std::inplace_vector<BdtEntry, MaxBdt> entries;
        for (std::size_t i = 0; i < payload.size(); i += 10) {
            const BipAddress a = BipAddress::load(payload.subspan(i).first<6>());
            const auto m = [&](std::size_t k) { return std::uint32_t{std::to_integer<std::uint8_t>(payload[i + 6 + k])}; };
            entries.push_back({a, m(0) << 24 | m(1) << 16 | m(2) << 8 | m(3)});
        }
        return set_bdt(entries);
    }
    [[nodiscard]] bool in_bdt(BipAddress a) const noexcept {
        return std::ranges::any_of(bdt_, [&](const BdtEntry& e) { return e.address == a; });
    }

    /// Register-Foreign-Device: add or refresh; false if the table is full.
    bool register_foreign(BipAddress a, std::uint16_t ttl_s, std::uint32_t now_ms) noexcept {
        const std::uint32_t expires = now_ms + (std::uint32_t{ttl_s} + fdt_grace_s) * 1000;
        for (FdtEntry& e : fdt_) {
            if (e.address == a) {
                e.ttl_s = ttl_s;
                e.expires_ms = expires;
                return true;
            }
        }
        if (fdt_.size() == MaxFdt) {
            return false;
        }
        fdt_.push_back({a, ttl_s, expires});
        return true;
    }
    bool delete_foreign(BipAddress a) noexcept {
        const auto it = std::ranges::find_if(fdt_, [&](const FdtEntry& e) { return e.address == a; });
        if (it == fdt_.end()) {
            return false;
        }
        fdt_.erase(it);
        return true;
    }
    [[nodiscard]] bool registered(BipAddress a) const noexcept {
        return std::ranges::any_of(fdt_, [&](const FdtEntry& e) { return e.address == a; });
    }
    /// Remove expired registrations; returns the earliest expiry left (0: none).
    std::uint32_t expire(std::uint32_t now_ms) noexcept {
        std::erase_if(fdt_, [&](const FdtEntry& e) { return rtos::reached(now_ms, e.expires_ms); });
        std::uint32_t next = 0;
        for (const FdtEntry& e : fdt_) {
            if (next == 0 || rtos::earlier(e.expires_ms, next)) {
                next = e.expires_ms;
            }
        }
        return next;
    }
    /// Seconds an entry has left (Read-FDT, Network Port BBMD_Foreign_Device_Table).
    [[nodiscard]] static std::uint16_t remaining_s(const FdtEntry& e, std::uint32_t now_ms) noexcept {
        if (rtos::reached(now_ms, e.expires_ms)) {
            return 0;
        }
        return static_cast<std::uint16_t>(std::min<std::uint32_t>((e.expires_ms - now_ms + 999) / 1000, 0xFFFF));
    }

    void encode_bdt(Writer& w) const noexcept {
        for (const BdtEntry& e : bdt_) {
            e.address.encode(w);
            w.be32(e.mask);
        }
    }
    void encode_fdt(Writer& w, std::uint32_t now_ms) const noexcept {
        for (const FdtEntry& e : fdt_) {
            e.address.encode(w);
            w.be16(e.ttl_s);
            w.be16(remaining_s(e, now_ms));
        }
    }

private:
    std::inplace_vector<BdtEntry, MaxBdt> bdt_;
    std::inplace_vector<FdtEntry, MaxFdt> fdt_;
};

}  // namespace rtos::bacnet
