// SPDX-License-Identifier: MIT
//
// The frames of an access point (IEEE Std 802.11-2020 9.3): beacon and probe response, the
// answers to authentication and association, deauthentication of a station, and data frames
// between the distribution system and the stations (FromDS / ToDS). frame.hpp has the station's
// side; both are constexpr and heap-free.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

#include "rtos/wifi/frame.hpp"

namespace rtos::wifi {

/// What an access point announces.
struct ApIdentity {
    MacAddress bssid{};
    std::string_view ssid;
    std::uint8_t channel = 1;
    bool rsn = false;  ///< WPA2-PSK, CCMP (rsn_ap); open without
    std::uint16_t beacon_interval_tu = 100;
};

/// The RSN element of the access point: rsn_wpa2_psk_ccmp (the station's) - both sides offer the
/// same suites, capabilities 0.
inline constexpr std::span<const std::uint8_t> rsn_ap{rsn_wpa2_psk_ccmp};

namespace detail {
inline constexpr std::array<std::uint8_t, 8> ap_rates{0x82, 0x84, 0x8B, 0x96, 0x0C, 0x12, 0x18, 0x24};
inline constexpr std::array<std::uint8_t, 4> ap_more_rates{0x30, 0x48, 0x60, 0x6C};

/// The capability information of the BSS (9.4.1.4): ESS, Privacy with RSN, short slot time.
constexpr std::uint16_t ap_capability(const ApIdentity& ap) noexcept {
    return static_cast<std::uint16_t>(0x0001 | (ap.rsn ? 0x0010 : 0) | 0x0400);
}
}  // namespace detail

/// A beacon (`to` broadcast) or probe response (`to` the station) of `ap`: timestamp, beacon
/// interval, capability, SSID, rates, DS parameter set, RSN element. `out` must hold 128 bytes.
/// Returns the length.
[[nodiscard]] constexpr std::size_t build_beacon(std::span<std::uint8_t> out, const ApIdentity& ap,
                                                 const MacAddress& to, std::uint64_t timestamp_us,
                                                 std::uint16_t sequence) noexcept {
    contract_assert(ap.ssid.size() <= max_ssid);
    contract_assert(out.size() >= 128);
    const bool probe = to != broadcast;
    detail::put_header(out, probe ? subtype::probe_response : subtype::beacon, to, ap.bssid, ap.bssid, sequence);
    std::size_t n = header_bytes;
    const auto put = [&](std::uint8_t v) { out[n++] = v; };
    for (unsigned i = 0; i < 8; ++i) put(static_cast<std::uint8_t>(timestamp_us >> (8 * i)));
    put(static_cast<std::uint8_t>(ap.beacon_interval_tu));
    put(static_cast<std::uint8_t>(ap.beacon_interval_tu >> 8));
    const std::uint16_t cap = detail::ap_capability(ap);
    put(static_cast<std::uint8_t>(cap));
    put(static_cast<std::uint8_t>(cap >> 8));
    put(element::ssid);
    put(static_cast<std::uint8_t>(ap.ssid.size()));
    for (const char c : ap.ssid) put(static_cast<std::uint8_t>(c));
    put(element::supported_rates);
    put(detail::ap_rates.size());
    for (const std::uint8_t r : detail::ap_rates) put(r);
    put(element::ds_parameter_set);
    put(1);
    put(ap.channel);
    put(element::extended_rates);
    put(detail::ap_more_rates.size());
    for (const std::uint8_t r : detail::ap_more_rates) put(r);
    if (ap.rsn) {
        for (const std::uint8_t b : rsn_ap) put(b);
    }
    return n;
}

/// A probe request: who asks and for which SSID (empty: any).
struct ProbeRequest {
    MacAddress station;
    std::string_view ssid;
};

[[nodiscard]] constexpr std::optional<ProbeRequest> parse_probe_request(std::span<const std::uint8_t> f) noexcept {
    const auto h = parse_management(f);
    if (!h || h->subtype != subtype::probe_request) {
        return std::nullopt;
    }
    const auto ssid = Elements(f.subspan(header_bytes)).find(element::ssid);
    if (!ssid || ssid->size() > max_ssid) {
        return std::nullopt;
    }
    return ProbeRequest{h->transmitter,
                        std::string_view(reinterpret_cast<const char*>(ssid->data()), ssid->size())};
}

/// Open System authentication, transaction 2 (the answer), with `status`.
[[nodiscard]] constexpr std::size_t build_authentication_response(std::span<std::uint8_t> out, const MacAddress& station,
                                                                  const MacAddress& bssid, std::uint16_t status,
                                                                  std::uint16_t sequence) noexcept {
    contract_assert(out.size() >= header_bytes + 6);
    detail::put_header(out, subtype::authentication, station, bssid, bssid, sequence);
    const std::array<std::uint8_t, 6> body{0, 0, 2, 0, static_cast<std::uint8_t>(status),
                                           static_cast<std::uint8_t>(status >> 8)};
    std::copy(body.begin(), body.end(), out.begin() + header_bytes);
    return header_bytes + body.size();
}

/// An association request (9.3.3.6): the SSID it names and its RSN element (with id and length;
/// empty without one).
struct AssociationRequest {
    MacAddress station;
    std::string_view ssid;
    std::span<const std::uint8_t> rsn;
};

[[nodiscard]] constexpr std::optional<AssociationRequest> parse_association_request(std::span<const std::uint8_t> f) noexcept {
    const auto h = parse_management(f);
    if (!h || h->subtype != subtype::association_request || f.size() < header_bytes + 4) {
        return std::nullopt;
    }
    AssociationRequest r{h->transmitter, {}, {}};
    const std::span<const std::uint8_t> body = f.subspan(header_bytes + 4);  // capability, listen interval
    for (const auto e : Elements(body)) {
        if (e.id == element::ssid && e.data.size() <= max_ssid) {
            r.ssid = std::string_view(reinterpret_cast<const char*>(e.data.data()), e.data.size());
        } else if (e.id == element::rsn) {
            const auto at = static_cast<std::size_t>(e.data.data() - f.data()) - 2;
            r.rsn = f.subspan(at, e.data.size() + 2);
        }
    }
    return r;
}

/// An association response (9.3.3.7) with `status` and association ID `aid`.
[[nodiscard]] constexpr std::size_t build_association_response(std::span<std::uint8_t> out, const ApIdentity& ap,
                                                               const MacAddress& station, std::uint16_t status,
                                                               std::uint16_t aid, std::uint16_t sequence) noexcept {
    contract_assert(out.size() >= header_bytes + 6 + 2 + detail::ap_rates.size() + 2 + detail::ap_more_rates.size());
    detail::put_header(out, subtype::association_response, station, ap.bssid, ap.bssid, sequence);
    std::size_t n = header_bytes;
    const auto put = [&](std::uint8_t v) { out[n++] = v; };
    const std::uint16_t cap = detail::ap_capability(ap);
    put(static_cast<std::uint8_t>(cap));
    put(static_cast<std::uint8_t>(cap >> 8));
    put(static_cast<std::uint8_t>(status));
    put(static_cast<std::uint8_t>(status >> 8));
    const std::uint16_t id = aid | 0xC000;  // the two top bits are set (9.4.1.8)
    put(static_cast<std::uint8_t>(id));
    put(static_cast<std::uint8_t>(id >> 8));
    put(element::supported_rates);
    put(detail::ap_rates.size());
    for (const std::uint8_t r : detail::ap_rates) put(r);
    put(element::extended_rates);
    put(detail::ap_more_rates.size());
    for (const std::uint8_t r : detail::ap_more_rates) put(r);
    return n;
}

/// A deauthentication from the access point to `station` with `reason`.
[[nodiscard]] constexpr std::size_t build_deauthentication_from_ap(std::span<std::uint8_t> out, const MacAddress& station,
                                                                   const MacAddress& bssid, std::uint16_t reason,
                                                                   std::uint16_t sequence) noexcept {
    contract_assert(out.size() >= header_bytes + 2);
    detail::put_header(out, subtype::deauthentication, station, bssid, bssid, sequence);
    out[header_bytes] = static_cast<std::uint8_t>(reason);
    out[header_bytes + 1] = static_cast<std::uint8_t>(reason >> 8);
    return header_bytes + 2;
}

/// What a data frame from a station to the access point carries (ToDS 1, FromDS 0).
struct DataToAp {
    MacAddress bssid;        // address 1
    MacAddress source;       // address 2: the station
    MacAddress destination;  // address 3
    bool is_protected;
    std::uint16_t ethertype;  // from LLC/SNAP; 0 if protected or none
    std::span<const std::uint8_t> payload;
};

[[nodiscard]] constexpr std::optional<DataToAp> parse_data_to_ap(std::span<const std::uint8_t> f) noexcept {
    if (f.size() < header_bytes || (f[0] & 0x0C) != 0x08 || (f[1] & 0x03) != 0x01) {
        return std::nullopt;
    }
    const bool qos = (f[0] & 0x80) != 0;
    const bool has_body = (f[0] & 0x40) == 0;
    const std::size_t body = header_bytes + (qos ? 2 : 0);
    if (!has_body || f.size() < body) {
        return std::nullopt;
    }
    DataToAp d{address_at(f, 4), address_at(f, 10), address_at(f, 16), (f[1] & 0x40) != 0, 0, f.subspan(body)};
    if (!d.is_protected && d.payload.size() >= 8 && std::equal(llc_snap.begin(), llc_snap.end(), d.payload.begin())) {
        d.ethertype = static_cast<std::uint16_t>(d.payload[6] << 8 | d.payload[7]);
        d.payload = d.payload.subspan(8);
    }
    return d;
}

/// An unprotected data frame from the access point (FromDS 1) to `destination` (a station or a
/// group address), from `source`, with LLC/SNAP and `ethertype`.
[[nodiscard]] constexpr std::size_t build_data_from_ap(std::span<std::uint8_t> out, const MacAddress& bssid,
                                                       const MacAddress& destination, const MacAddress& source,
                                                       std::uint16_t ethertype, std::span<const std::uint8_t> payload,
                                                       std::uint16_t sequence) noexcept {
    contract_assert(out.size() >= header_bytes + 8 + payload.size());
    detail::put_header(out, 0x08, destination, bssid, source, sequence);
    out[1] = 0x02;  // FromDS
    std::size_t n = header_bytes;
    for (const std::uint8_t b : llc_snap) out[n++] = b;
    out[n++] = static_cast<std::uint8_t>(ethertype >> 8);
    out[n++] = static_cast<std::uint8_t>(ethertype);
    for (const std::uint8_t b : payload) out[n++] = b;
    return n;
}

}  // namespace rtos::wifi
