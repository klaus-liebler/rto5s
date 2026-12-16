// SPDX-License-Identifier: MIT
//
// Joining a BSS as a station (IEEE Std 802.11-2020, 11.3: authentication and association):
// Open System authentication, then association with the BSS's SSID and, for WPA2-PSK, the RSN
// element of a CCMP station. Each request is retried after `timeout_ms` up to `attempts` times.
// Once associated, data frames from the BSS are handed to the caller (the 4-way handshake takes
// the EAPOL ones); a deauthentication or disassociation from the BSS ends the association.
//
// Independent of the chip: the radio is anything with `bool transmit(std::span<const uint8_t>)`
// (a frame without FCS); time is a millisecond counter the caller passes in. No heap: one frame
// buffer of 256 bytes.
#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

#include "rtos/wifi/frame.hpp"

namespace rtos::wifi {

template <class R>
concept FrameRadio = requires(R& r, std::span<const std::uint8_t> f) {
    { r.transmit(f) } -> std::same_as<bool>;
};

template <FrameRadio Radio>
class Station {
public:
    enum class State : std::uint8_t { idle, authenticating, associating, associated, failed };

    static constexpr std::uint32_t timeout_ms = 200;
    static constexpr unsigned attempts = 4;

    Station(Radio& radio, const MacAddress& own) noexcept : radio_(radio), own_(own) {}

    /// The listen interval the association request announces (beacons; default 10).
    void set_listen_interval(std::uint16_t beacons) noexcept { listen_interval_ = beacons; }

    /// Starts joining `bss`. Only open and WPA2-PSK (CCMP) BSSs: false for others.
    bool join(const Bss& bss, std::uint32_t now_ms) noexcept {
        if (bss.security != Security::open && bss.security != Security::wpa2_psk &&
            bss.security != Security::wpa2_wpa3) {
            return false;
        }
        bss_ = bss;
        rsn_ = bss.security != Security::open;
        status_ = 0;
        aid_ = 0;
        enter(State::authenticating, now_ms);
        return true;
    }

    /// Takes a received frame. Returns a data frame from the BSS to the station or to a group
    /// while associated, for the layer above (a protected one with is_protected and the
    /// encrypted body: the caller decrypts it with the pairwise or group key).
    std::optional<DataFrame> on_frame(std::span<const std::uint8_t> f, std::uint32_t now_ms) noexcept {
        if (state_ == State::idle || state_ == State::failed) {
            return std::nullopt;
        }
        if (const auto h = parse_management(f)) {
            if (h->receiver != own_ || h->transmitter != bss_.bssid) {
                return std::nullopt;
            }
            if (const auto reason = parse_leave(f)) {
                status_ = *reason;
                state_ = State::failed;
                return std::nullopt;
            }
            if (state_ == State::authenticating) {
                if (const auto a = parse_authentication(f); a && a->algorithm == 0 && a->transaction == 2) {
                    status_ = a->status;
                    if (a->status == status_success) {
                        enter(State::associating, now_ms);
                    } else {
                        state_ = State::failed;
                    }
                }
            } else if (state_ == State::associating) {
                if (const auto r = parse_association_response(f)) {
                    status_ = r->status;
                    aid_ = r->aid;
                    state_ = r->status == status_success ? State::associated : State::failed;
                }
            }
            return std::nullopt;
        }
        if (state_ == State::associated) {
            // to the station or a group address, not the station's own frames the AP repeats
            if (const auto d = parse_data_from_ap(f);
                d && (d->destination == own_ || (d->destination[0] & 1) != 0) && d->bssid == bss_.bssid &&
                d->source != own_) {
                return d;
            }
        }
        return std::nullopt;
    }

    /// Retries a request whose answer is overdue; gives up after `attempts`.
    void poll(std::uint32_t now_ms) noexcept {
        if ((state_ != State::authenticating && state_ != State::associating) || now_ms - sent_at_ < timeout_ms) {
            return;
        }
        if (tries_ >= attempts) {
            state_ = State::failed;
            return;
        }
        send(now_ms);
    }

    /// Sends a data frame to the BSS (unprotected: EAPOL before the keys are installed).
    bool send_data(std::uint16_t ethertype, std::span<const std::uint8_t> payload) noexcept {
        const std::size_t n = build_data(buffer_, bss_.bssid, ethertype, payload);
        return n != 0 && radio_.transmit(std::span<const std::uint8_t>(buffer_.data(), n));
    }

    /// Builds an unprotected data frame through the AP to `destination` with the next sequence
    /// number, for the caller to protect and send (link.hpp). 0 if not associated or too large.
    std::size_t build_data(std::span<std::uint8_t> out, const MacAddress& destination, std::uint16_t ethertype,
                           std::span<const std::uint8_t> payload) noexcept {
        if (state_ != State::associated || header_bytes + 8 + payload.size() > out.size()) {
            return 0;
        }
        return build_data_to_ap(out, own_, bss_.bssid, destination, ethertype, payload, next_sequence());
    }

    /// A Null frame to the BSS with power management bit `pm` (power save, link.hpp); 0 if not
    /// associated.
    std::size_t build_null(std::span<std::uint8_t> out, bool pm) noexcept {
        if (state_ != State::associated || out.size() < header_bytes) {
            return 0;
        }
        return build_null_data(out, own_, bss_.bssid, pm, next_sequence());
    }

    /// Leaves the BSS (deauthentication, reason 3).
    void leave() noexcept {
        if (state_ == State::associated || state_ == State::associating) {
            const std::size_t n = build_deauthentication(buffer_, own_, bss_.bssid, 3, next_sequence());
            (void)radio_.transmit(std::span<const std::uint8_t>(buffer_.data(), n));
        }
        state_ = State::idle;
    }

    [[nodiscard]] State state() const noexcept { return state_; }
    /// The last status or reason code the BSS sent (0: success).
    [[nodiscard]] std::uint16_t status() const noexcept { return status_; }
    [[nodiscard]] std::uint16_t aid() const noexcept { return aid_; }
    [[nodiscard]] const Bss& bss() const noexcept { return bss_; }
    [[nodiscard]] const MacAddress& own() const noexcept { return own_; }
    /// The RSN element of the association request (the 4-way handshake's message 2 repeats it).
    [[nodiscard]] std::span<const std::uint8_t> own_rsn() const noexcept {
        return rsn_ ? std::span<const std::uint8_t>(rsn_wpa2_psk_ccmp) : std::span<const std::uint8_t>{};
    }

private:
    void enter(State s, std::uint32_t now_ms) noexcept {
        state_ = s;
        tries_ = 0;
        send(now_ms);
    }

    void send(std::uint32_t now_ms) noexcept {
        std::size_t n = 0;
        if (state_ == State::authenticating) {
            n = build_authentication(buffer_, own_, bss_.bssid, next_sequence());
        } else {
            n = build_association_request(buffer_, own_, bss_.bssid, bss_.ssid_view(),
                                          rsn_ ? std::span<const std::uint8_t>(rsn_wpa2_psk_ccmp)
                                               : std::span<const std::uint8_t>{},
                                          next_sequence(), listen_interval_);
        }
        (void)radio_.transmit(std::span<const std::uint8_t>(buffer_.data(), n));
        sent_at_ = now_ms;
        ++tries_;
    }

    std::uint16_t next_sequence() noexcept {
        sequence_ = static_cast<std::uint16_t>((sequence_ + 1) & 0xFFF);
        return sequence_;
    }

    Radio& radio_;
    MacAddress own_;
    Bss bss_{};
    bool rsn_ = false;
    State state_ = State::idle;
    std::uint16_t status_ = 0;
    std::uint16_t aid_ = 0;
    std::uint16_t sequence_ = 0;
    std::uint16_t listen_interval_ = 10;
    unsigned tries_ = 0;
    std::uint32_t sent_at_ = 0;
    std::array<std::uint8_t, 256> buffer_{};
};

}  // namespace rtos::wifi
