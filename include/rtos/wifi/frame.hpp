// SPDX-License-Identifier: MIT
//
// IEEE 802.11 management frames for rto5s's own upper MAC (docs/esp32s3-wifi-open.md, phase 2):
// reading beacons and probe responses, building probe requests. Independent of the chip: the
// frames are the 802.11 header and body without FCS, as a driver hands them over
// (rtos::port::esp32s3::wifi::Datapath).
//
// Source: IEEE Std 802.11-2020, 9.2.4 (frame control, sequence control), 9.3.3.3 (beacon),
// 9.3.3.5 (disassociation), 9.3.3.6/9.3.3.7 (association request/response), 9.3.3.10 (probe
// request), 9.3.3.11 (probe response), 9.3.3.12 (authentication), 9.3.3.13 (deauthentication),
// 9.4.1.1 (authentication algorithm), 9.4.1.4 (capability information), 9.4.1.7 (reason code),
// 9.4.1.9 (status code),
// 9.4.2 (elements: SSID 0, Supported Rates 1, DSSS Parameter Set 3, RSN 48, Extended Supported
// Rates 50, HT Operation 61, Vendor Specific 221), 9.4.2.24 (RSNE: cipher and AKM suite
// selectors 00-0F-AC); the WPA (version 1) element is the vendor element 00-50-F2 type 1.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace rtos::wifi {

using MacAddress = std::array<std::uint8_t, 6>;
inline constexpr MacAddress broadcast{0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};

inline constexpr std::size_t header_bytes = 24;  // management frame header
inline constexpr std::size_t max_ssid = 32;

namespace subtype {  // management frames: frame control byte 0 (type 0, subtype << 4)
inline constexpr std::uint8_t association_request = 0x00;
inline constexpr std::uint8_t association_response = 0x10;
inline constexpr std::uint8_t probe_request = 0x40;
inline constexpr std::uint8_t probe_response = 0x50;
inline constexpr std::uint8_t beacon = 0x80;
inline constexpr std::uint8_t disassociation = 0xA0;
inline constexpr std::uint8_t authentication = 0xB0;
inline constexpr std::uint8_t deauthentication = 0xC0;
}  // namespace subtype

namespace element {
inline constexpr std::uint8_t ssid = 0;
inline constexpr std::uint8_t supported_rates = 1;
inline constexpr std::uint8_t ds_parameter_set = 3;
inline constexpr std::uint8_t rsn = 48;
inline constexpr std::uint8_t extended_rates = 50;
inline constexpr std::uint8_t ht_operation = 61;
inline constexpr std::uint8_t vendor = 221;
}  // namespace element

[[nodiscard]] constexpr std::uint16_t load_le16(std::span<const std::uint8_t> b, std::size_t at) noexcept {
    return static_cast<std::uint16_t>(b[at] | b[at + 1] << 8);
}

[[nodiscard]] constexpr MacAddress address_at(std::span<const std::uint8_t> f, std::size_t at) noexcept {
    MacAddress a{};
    std::copy_n(f.begin() + static_cast<std::ptrdiff_t>(at), 6, a.begin());
    return a;
}

/// The management header's fields (9.3.3.2).
struct Header {
    std::uint8_t subtype;  // frame control byte 0 with type 0: subtype << 4
    MacAddress receiver;   // address 1
    MacAddress transmitter;  // address 2
    MacAddress bssid;      // address 3
    std::uint16_t sequence;  // sequence number (12 bits)
};

/// The header of a management frame, nullopt for other types or a frame too short.
[[nodiscard]] constexpr std::optional<Header> parse_management(std::span<const std::uint8_t> f) noexcept {
    if (f.size() < header_bytes || (f[0] & 0x0C) != 0 || (f[0] & 0x03) != 0) {
        return std::nullopt;
    }
    return Header{static_cast<std::uint8_t>(f[0] & 0xF0), address_at(f, 4), address_at(f, 10), address_at(f, 16),
                  static_cast<std::uint16_t>(load_le16(f, 22) >> 4)};
}

/// The elements of a frame body, in order; stops at the first one that runs past the end.
class Elements {
public:
    struct Element {
        std::uint8_t id;
        std::span<const std::uint8_t> data;
    };
    class Iterator {
    public:
        constexpr Iterator(std::span<const std::uint8_t> rest) noexcept : rest_(valid(rest) ? rest : rest.last(0)) {}
        constexpr Element operator*() const noexcept { return {rest_[0], rest_.subspan(2, rest_[1])}; }
        constexpr Iterator& operator++() noexcept {
            const auto next = rest_.subspan(2u + rest_[1]);
            rest_ = valid(next) ? next : next.last(0);
            return *this;
        }
        constexpr bool operator==(const Iterator& o) const noexcept { return rest_.size() == o.rest_.size(); }

    private:
        static constexpr bool valid(std::span<const std::uint8_t> r) noexcept {
            return r.size() >= 2 && r.size() >= 2u + r[1];
        }
        std::span<const std::uint8_t> rest_;
    };

    constexpr explicit Elements(std::span<const std::uint8_t> body) noexcept : body_(body) {}
    constexpr Iterator begin() const noexcept { return Iterator(body_); }
    constexpr Iterator end() const noexcept { return Iterator(body_.last(0)); }

    /// The first element with `id`.
    [[nodiscard]] constexpr std::optional<std::span<const std::uint8_t>> find(std::uint8_t id) const noexcept {
        for (const Element e : *this) {
            if (e.id == id) {
                return e.data;
            }
        }
        return std::nullopt;
    }

private:
    std::span<const std::uint8_t> body_;
};

enum class Security : std::uint8_t {
    open,
    wep,         // privacy bit without RSN or WPA element
    wpa_psk,     // WPA (version 1) element only
    wpa2_psk,    // RSN, AKM PSK (00-0F-AC:2 or :6)
    wpa3_sae,    // RSN, AKM SAE (00-0F-AC:8) only
    wpa2_wpa3,   // RSN with both PSK and SAE (transition mode)
    enterprise,  // RSN or WPA with an 802.1X AKM only
};

[[nodiscard]] constexpr std::string_view name(Security s) noexcept {
    switch (s) {
        case Security::open: return "open";
        case Security::wep: return "WEP";
        case Security::wpa_psk: return "WPA-PSK";
        case Security::wpa2_psk: return "WPA2-PSK";
        case Security::wpa3_sae: return "WPA3-SAE";
        case Security::wpa2_wpa3: return "WPA2/WPA3";
        case Security::enterprise: return "802.1X";
    }
    return "?";
}

/// What a beacon or probe response says about a BSS.
struct Bss {
    MacAddress bssid{};
    std::array<char, max_ssid> ssid{};
    std::uint8_t ssid_length = 0;
    std::uint8_t channel = 0;  // DSSS Parameter Set, else HT Operation's primary channel, else 0
    std::uint16_t beacon_interval_tu = 0;
    std::uint16_t capability = 0;
    Security security = Security::open;
    std::int8_t rssi_dbm = 0;  // from the receiver, not from the frame
    // the RSN element as the BSS sent it (id and length included): the 4-way handshake checks
    // message 3's copy against it (12.7.6.4); 0 if none or longer than the array
    std::array<std::uint8_t, 64> rsn_element{};
    std::uint8_t rsn_length = 0;

    [[nodiscard]] constexpr std::string_view ssid_view() const noexcept { return {ssid.data(), ssid_length}; }
};

namespace detail {
/// The AKM suites of an RSN element (9.4.2.24.1): version, group cipher, pairwise suites, AKMs.
struct Akms {
    bool psk = false, sae = false, ieee8021x = false, valid = false;
};
[[nodiscard]] constexpr Akms rsn_akms(std::span<const std::uint8_t> rsn, bool wpa1) noexcept {
    // the WPA element has the 4 bytes OUI + type in front and uses OUI 00-50-F2 for its suites
    const std::size_t start = wpa1 ? 4 : 0;
    const std::array<std::uint8_t, 3> oui = wpa1 ? std::array<std::uint8_t, 3>{0x00, 0x50, 0xF2}
                                                 : std::array<std::uint8_t, 3>{0x00, 0x0F, 0xAC};
    Akms a{};
    std::size_t at = start + 2 + 4;  // version, group cipher suite
    if (rsn.size() < at + 2) {
        return a;
    }
    at += 2 + 4u * load_le16(rsn, at);  // pairwise suites
    if (rsn.size() < at + 2) {
        return a;
    }
    const std::size_t count = load_le16(rsn, at);
    at += 2;
    if (rsn.size() < at + 4 * count) {
        return a;
    }
    for (std::size_t i = 0; i < count; ++i, at += 4) {
        if (rsn[at] != oui[0] || rsn[at + 1] != oui[1] || rsn[at + 2] != oui[2]) {
            continue;
        }
        switch (rsn[at + 3]) {
            case 1: case 5: a.ieee8021x = true; break;  // 802.1X, 802.1X-SHA256
            case 2: case 6: a.psk = true; break;        // PSK, PSK-SHA256
            case 8: a.sae = true; break;                // SAE
            default: break;
        }
    }
    a.valid = true;
    return a;
}
}  // namespace detail

/// A beacon or probe response (9.3.3.3, 9.3.3.11): nullopt for any other frame or a body too
/// short for timestamp, beacon interval and capability.
[[nodiscard]] constexpr std::optional<Bss> parse_bss(std::span<const std::uint8_t> f) noexcept {
    const auto h = parse_management(f);
    if (!h || (h->subtype != subtype::beacon && h->subtype != subtype::probe_response) ||
        f.size() < header_bytes + 12) {
        return std::nullopt;
    }
    Bss b{};
    b.bssid = h->bssid;
    b.beacon_interval_tu = load_le16(f, header_bytes + 8);
    b.capability = load_le16(f, header_bytes + 10);
    const Elements elements(f.subspan(header_bytes + 12));
    bool rsn = false, wpa = false;
    detail::Akms akms{};
    for (const auto e : elements) {
        switch (e.id) {
            case element::ssid:
                b.ssid_length = static_cast<std::uint8_t>(std::min(e.data.size(), max_ssid));
                std::copy_n(e.data.begin(), b.ssid_length, b.ssid.begin());
                break;
            case element::ds_parameter_set:
                if (!e.data.empty()) {
                    b.channel = e.data[0];
                }
                break;
            case element::ht_operation:
                if (!e.data.empty() && b.channel == 0) {
                    b.channel = e.data[0];
                }
                break;
            case element::rsn:
                rsn = true;
                akms = detail::rsn_akms(e.data, false);
                if (e.data.size() + 2 <= b.rsn_element.size()) {
                    b.rsn_element[0] = element::rsn;
                    b.rsn_element[1] = static_cast<std::uint8_t>(e.data.size());
                    std::copy(e.data.begin(), e.data.end(), b.rsn_element.begin() + 2);
                    b.rsn_length = static_cast<std::uint8_t>(e.data.size() + 2);
                }
                break;
            case element::vendor:
                if (!rsn && e.data.size() >= 4 && e.data[0] == 0x00 && e.data[1] == 0x50 && e.data[2] == 0xF2 &&
                    e.data[3] == 1) {
                    wpa = true;
                    akms = detail::rsn_akms(e.data, true);
                }
                break;
            default:
                break;
        }
    }
    constexpr std::uint16_t privacy = 1u << 4;  // capability information bit 4
    if (rsn) {
        b.security = akms.sae && akms.psk ? Security::wpa2_wpa3
                     : akms.sae           ? Security::wpa3_sae
                     : akms.psk           ? Security::wpa2_psk
                                          : Security::enterprise;
    } else if (wpa) {
        b.security = akms.psk ? Security::wpa_psk : Security::enterprise;
    } else {
        b.security = (b.capability & privacy) != 0 ? Security::wep : Security::open;
    }
    return b;
}

namespace detail {
/// Writes a management header (frame control, duration 0, addresses, sequence) at out[0..23].
constexpr void put_header(std::span<std::uint8_t> out, std::uint8_t subtype, const MacAddress& to,
                          const MacAddress& from, const MacAddress& bssid, std::uint16_t sequence) noexcept {
    out[0] = subtype;
    out[1] = 0;
    out[2] = 0;
    out[3] = 0;
    std::copy(to.begin(), to.end(), out.begin() + 4);
    std::copy(from.begin(), from.end(), out.begin() + 10);
    std::copy(bssid.begin(), bssid.end(), out.begin() + 16);
    out[22] = static_cast<std::uint8_t>(sequence << 4);
    out[23] = static_cast<std::uint8_t>(sequence >> 4);
}
}  // namespace detail

inline constexpr std::uint16_t status_success = 0;

/// Open System authentication, transaction 1 (9.3.3.12, 12.3.3.2): 30 bytes.
[[nodiscard]] constexpr std::size_t build_authentication(std::span<std::uint8_t> out, const MacAddress& station,
                                                         const MacAddress& bssid, std::uint16_t sequence) noexcept {
    contract_assert(out.size() >= header_bytes + 6);
    detail::put_header(out, subtype::authentication, bssid, station, bssid, sequence);
    constexpr std::array<std::uint8_t, 6> body{0, 0, 1, 0, 0, 0};  // algorithm 0, transaction 1, status 0
    std::copy(body.begin(), body.end(), out.begin() + header_bytes);
    return header_bytes + body.size();
}

/// An authentication frame's fixed fields.
struct Authentication {
    std::uint16_t algorithm;
    std::uint16_t transaction;
    std::uint16_t status;
};

[[nodiscard]] constexpr std::optional<Authentication> parse_authentication(std::span<const std::uint8_t> f) noexcept {
    const auto h = parse_management(f);
    if (!h || h->subtype != subtype::authentication || f.size() < header_bytes + 6) {
        return std::nullopt;
    }
    return Authentication{load_le16(f, header_bytes), load_le16(f, header_bytes + 2), load_le16(f, header_bytes + 4)};
}

/// The RSN element a WPA2-PSK station sends (9.4.2.24): version 1, group and pairwise CCMP-128
/// (00-0F-AC:4), AKM PSK (00-0F-AC:2), RSN capabilities 0.
inline constexpr std::array<std::uint8_t, 22> rsn_wpa2_psk_ccmp{
    element::rsn, 20, 1, 0, 0x00, 0x0F, 0xAC, 4, 1, 0, 0x00, 0x0F, 0xAC, 4, 1, 0, 0x00, 0x0F, 0xAC, 2, 0, 0};

/// An association request (9.3.3.6) for `ssid` with the rates of build_probe_request and `rsn`
/// (an RSN element, empty for an open BSS). Capability: ESS, short preamble, short slot time,
/// Privacy with an RSN element;
/// `listen_interval` in beacons (9.4.1.6: how long the AP keeps frames for a dozing station).
/// Returns the length.
[[nodiscard]] constexpr std::size_t build_association_request(std::span<std::uint8_t> out, const MacAddress& station,
                                                              const MacAddress& bssid, std::string_view ssid,
                                                              std::span<const std::uint8_t> rsn,
                                                              std::uint16_t sequence,
                                                              std::uint16_t listen_interval = 10) noexcept {
    constexpr std::array<std::uint8_t, 8> rates{0x82, 0x84, 0x8B, 0x96, 0x0C, 0x12, 0x18, 0x24};
    constexpr std::array<std::uint8_t, 4> more_rates{0x30, 0x48, 0x60, 0x6C};
    contract_assert(ssid.size() <= max_ssid);
    contract_assert(out.size() >= header_bytes + 4 + 2 + ssid.size() + 2 + rates.size() + 2 + more_rates.size() + rsn.size());
    detail::put_header(out, subtype::association_request, bssid, station, bssid, sequence);
    std::size_t n = header_bytes;
    const auto put = [&](std::uint8_t v) { out[n++] = v; };
    // ESS, short preamble, short slot; Privacy (9.4.1.4) with an RSN element: the Windows mobile
    // hotspot answers a request with an RSN element but without Privacy with status 45 (board,
    // 2026-12-14; the libraries set it)
    const std::uint16_t capability = 0x0001 | 0x0020 | 0x0400 | (rsn.empty() ? 0 : 0x0010);
    put(capability & 0xFF);
    put(capability >> 8);
    put(static_cast<std::uint8_t>(listen_interval));
    put(static_cast<std::uint8_t>(listen_interval >> 8));
    put(element::ssid);
    put(static_cast<std::uint8_t>(ssid.size()));
    for (const char c : ssid) put(static_cast<std::uint8_t>(c));
    put(element::supported_rates);
    put(rates.size());
    for (const std::uint8_t r : rates) put(r);
    put(element::extended_rates);
    put(more_rates.size());
    for (const std::uint8_t r : more_rates) put(r);
    for (const std::uint8_t b : rsn) put(b);
    return n;
}

/// An association response's fixed fields (9.3.3.7).
struct AssociationResponse {
    std::uint16_t capability;
    std::uint16_t status;
    std::uint16_t aid;  // association ID, bits 13..0
};

[[nodiscard]] constexpr std::optional<AssociationResponse> parse_association_response(
    std::span<const std::uint8_t> f) noexcept {
    const auto h = parse_management(f);
    if (!h || h->subtype != subtype::association_response || f.size() < header_bytes + 6) {
        return std::nullopt;
    }
    return AssociationResponse{load_le16(f, header_bytes), load_le16(f, header_bytes + 2),
                               static_cast<std::uint16_t>(load_le16(f, header_bytes + 4) & 0x3FFF)};
}

/// The reason code of a deauthentication or disassociation (9.4.1.7).
[[nodiscard]] constexpr std::optional<std::uint16_t> parse_leave(std::span<const std::uint8_t> f) noexcept {
    const auto h = parse_management(f);
    if (!h || (h->subtype != subtype::deauthentication && h->subtype != subtype::disassociation) ||
        f.size() < header_bytes + 2) {
        return std::nullopt;
    }
    return load_le16(f, header_bytes);
}

/// A deauthentication (9.3.3.13) with `reason` (3: the station leaves).
[[nodiscard]] constexpr std::size_t build_deauthentication(std::span<std::uint8_t> out, const MacAddress& station,
                                                           const MacAddress& bssid, std::uint16_t reason,
                                                           std::uint16_t sequence) noexcept {
    contract_assert(out.size() >= header_bytes + 2);
    detail::put_header(out, subtype::deauthentication, bssid, station, bssid, sequence);
    out[header_bytes] = static_cast<std::uint8_t>(reason);
    out[header_bytes + 1] = static_cast<std::uint8_t>(reason >> 8);
    return header_bytes + 2;
}

// ---- data frames (9.3.2.1, 9.2.4.1: type 2; subtype 0 data, 8 QoS data) ------------------------
inline constexpr std::array<std::uint8_t, 6> llc_snap{0xAA, 0xAA, 0x03, 0x00, 0x00, 0x00};  // RFC 1042
inline constexpr std::uint16_t ethertype_eapol = 0x888E;

/// What a data frame from the AP to a station carries (FromDS 1, ToDS 0).
struct DataFrame {
    MacAddress destination;  // address 1
    MacAddress bssid;        // address 2
    MacAddress source;       // address 3
    bool is_protected;       // frame control bit 14
    std::uint16_t ethertype; // from the LLC/SNAP header; 0 if the frame is protected or has none
    std::span<const std::uint8_t> payload;  // behind LLC/SNAP (or the whole body when protected)
};

[[nodiscard]] constexpr std::optional<DataFrame> parse_data_from_ap(std::span<const std::uint8_t> f) noexcept {
    if (f.size() < header_bytes || (f[0] & 0x0C) != 0x08 || (f[1] & 0x03) != 0x02) {
        return std::nullopt;
    }
    const bool qos = (f[0] & 0x80) != 0;
    const bool has_body = (f[0] & 0x40) == 0;  // the "null" subtypes carry none
    const std::size_t body = header_bytes + (qos ? 2 : 0);
    if (!has_body || f.size() < body) {
        return std::nullopt;
    }
    DataFrame d{address_at(f, 4), address_at(f, 10), address_at(f, 16), (f[1] & 0x40) != 0, 0, f.subspan(body)};
    if (!d.is_protected && d.payload.size() >= 8 && std::equal(llc_snap.begin(), llc_snap.end(), d.payload.begin())) {
        d.ethertype = static_cast<std::uint16_t>(d.payload[6] << 8 | d.payload[7]);
        d.payload = d.payload.subspan(8);
    }
    return d;
}

/// An unprotected data frame from the station to the AP (ToDS 1) with LLC/SNAP and `ethertype`.
[[nodiscard]] constexpr std::size_t build_data_to_ap(std::span<std::uint8_t> out, const MacAddress& station,
                                                     const MacAddress& bssid, const MacAddress& destination,
                                                     std::uint16_t ethertype, std::span<const std::uint8_t> payload,
                                                     std::uint16_t sequence) noexcept {
    contract_assert(out.size() >= header_bytes + 8 + payload.size());
    detail::put_header(out, 0x08, bssid, station, destination, sequence);
    out[1] = 0x01;  // ToDS
    std::size_t n = header_bytes;
    for (const std::uint8_t b : llc_snap) out[n++] = b;
    out[n++] = static_cast<std::uint8_t>(ethertype >> 8);
    out[n++] = static_cast<std::uint8_t>(ethertype);
    for (const std::uint8_t b : payload) out[n++] = b;
    return n;
}

// ---- power save (11.2.3: PS mode of a non-AP STA in an infrastructure BSS) ---------------------
inline constexpr std::uint8_t fc_power_management = 0x10;  ///< frame control byte 1 bit 4 (9.2.4.1.7)
inline constexpr std::uint8_t fc_more_data = 0x20;         ///< frame control byte 1 bit 5 (9.2.4.1.8)

/// Whether frame `f` has the More Data bit: the AP holds more buffered frames for the receiver.
[[nodiscard]] constexpr bool more_data(std::span<const std::uint8_t> f) noexcept {
    return f.size() >= 2 && (f[1] & fc_more_data) != 0;
}

/// A Null frame (9.3.2.1, data subtype 4: no body) to the AP that tells it the station's power
/// management mode (11.2.3.2): `power_save` true = the station dozes, the AP buffers its frames.
/// 24 bytes.
[[nodiscard]] constexpr std::size_t build_null_data(std::span<std::uint8_t> out, const MacAddress& station,
                                                    const MacAddress& bssid, bool power_save,
                                                    std::uint16_t sequence) noexcept {
    contract_assert(out.size() >= header_bytes);
    detail::put_header(out, 0x48, bssid, station, bssid, sequence);
    out[1] = static_cast<std::uint8_t>(0x01 | (power_save ? fc_power_management : 0));  // ToDS
    return header_bytes;
}

/// A PS-Poll (9.3.1.5, control subtype 10): the station asks the AP for one buffered frame. The
/// Duration/ID field carries the AID with bits 15 and 14 set (9.2.4.2); address 1 the BSSID,
/// address 2 the station. The Power Management bit is set (the station stays in PS mode). 16 bytes.
[[nodiscard]] constexpr std::size_t build_ps_poll(std::span<std::uint8_t> out, const MacAddress& station,
                                                  const MacAddress& bssid, std::uint16_t aid) noexcept {
    contract_assert(out.size() >= 16);
    const auto id = static_cast<std::uint16_t>((aid & 0x3FFF) | 0xC000);
    out[0] = 0xA4;
    out[1] = fc_power_management;
    out[2] = static_cast<std::uint8_t>(id);
    out[3] = static_cast<std::uint8_t>(id >> 8);
    std::copy(bssid.begin(), bssid.end(), out.begin() + 4);
    std::copy(station.begin(), station.end(), out.begin() + 10);
    return 16;
}

/// The Traffic Indication Map element of a beacon (9.4.2.5): which stations and whether group
/// addressed frames have buffered frames at the AP.
struct Tim {
    std::uint8_t dtim_count = 0;   ///< beacons until the next DTIM; 0: this beacon is one
    std::uint8_t dtim_period = 1;  ///< beacons from DTIM to DTIM
    bool group = false;            ///< bitmap control bit 0: group frames follow this DTIM beacon
    std::uint8_t offset = 0;       ///< the bitmap's first octet, N1 (bitmap control bits 7..1 x 2)
    std::array<std::uint8_t, 251> bitmap{};  ///< the partial virtual bitmap, octets N1..N2
    std::uint8_t bitmap_length = 0;

    /// Whether the bitmap has frames for association ID `aid` (bit aid of the virtual bitmap).
    [[nodiscard]] constexpr bool has(std::uint16_t aid) const noexcept {
        const std::size_t octet = aid / 8u;
        if (aid == 0 || octet < offset || octet - offset >= bitmap_length) {
            return false;
        }
        return (bitmap[octet - offset] >> (aid % 8u) & 1u) != 0;
    }
};

/// What a station in PS mode reads from its AP's beacon (9.3.3.3): the TSF timestamp, the beacon
/// interval and the TIM element.
struct BeaconTiming {
    std::uint64_t timestamp_us = 0;
    std::uint16_t beacon_interval_tu = 0;
    std::optional<Tim> tim;
};

/// A beacon's timing fields; nullopt for any other frame. The TIM element (id 5) is optional.
[[nodiscard]] constexpr std::optional<BeaconTiming> parse_beacon_timing(std::span<const std::uint8_t> f) noexcept {
    const auto h = parse_management(f);
    if (!h || h->subtype != subtype::beacon || f.size() < header_bytes + 12) {
        return std::nullopt;
    }
    BeaconTiming b{};
    for (std::size_t i = 8; i-- > 0;) {
        b.timestamp_us = b.timestamp_us << 8 | f[header_bytes + i];
    }
    b.beacon_interval_tu = load_le16(f, header_bytes + 8);
    if (const auto e = Elements(f.subspan(header_bytes + 12)).find(5); e && e->size() >= 4) {
        Tim t{};
        t.dtim_count = (*e)[0];
        t.dtim_period = (*e)[1] == 0 ? 1 : (*e)[1];
        t.group = ((*e)[2] & 1) != 0;
        t.offset = static_cast<std::uint8_t>((*e)[2] & 0xFE);
        t.bitmap_length = static_cast<std::uint8_t>(std::min<std::size_t>(e->size() - 3, t.bitmap.size()));
        std::copy_n(e->begin() + 3, t.bitmap_length, t.bitmap.begin());
        b.tim = t;
    }
    return b;
}

/// A probe request (9.3.3.10) from `station` for `ssid` (empty: any), with the rates 1, 2, 5.5
/// and 11 Mb/s (basic) and 6..54 Mb/s; `out` must hold 24 + 2 + 32 + 10 + 10 bytes. Returns the
/// length.
[[nodiscard]] constexpr std::size_t build_probe_request(std::span<std::uint8_t> out, const MacAddress& station,
                                                        std::string_view ssid, std::uint16_t sequence) noexcept {
    constexpr std::array<std::uint8_t, 8> rates{0x82, 0x84, 0x8B, 0x96, 0x0C, 0x12, 0x18, 0x24};
    constexpr std::array<std::uint8_t, 4> more_rates{0x30, 0x48, 0x60, 0x6C};
    contract_assert(ssid.size() <= max_ssid);
    contract_assert(out.size() >= header_bytes + 2 + max_ssid + 2 + rates.size() + 2 + more_rates.size());
    std::size_t n = 0;
    const auto put = [&](std::uint8_t v) { out[n++] = v; };
    put(subtype::probe_request);
    put(0);
    put(0);  // duration
    put(0);
    for (const std::uint8_t v : broadcast) put(v);  // address 1: DA
    for (const std::uint8_t v : station) put(v);    // address 2: SA
    for (const std::uint8_t v : broadcast) put(v);  // address 3: BSSID wildcard
    put(static_cast<std::uint8_t>(sequence << 4));
    put(static_cast<std::uint8_t>(sequence >> 4));
    put(element::ssid);
    put(static_cast<std::uint8_t>(ssid.size()));
    for (const char c : ssid) put(static_cast<std::uint8_t>(c));
    put(element::supported_rates);
    put(rates.size());
    for (const std::uint8_t r : rates) put(r);
    put(element::extended_rates);
    put(more_rates.size());
    for (const std::uint8_t r : more_rates) put(r);
    return n;
}

}  // namespace rtos::wifi
