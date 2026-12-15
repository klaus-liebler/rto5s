// SPDX-License-Identifier: MIT
//
// The Wi-Fi manager's driver adapter (concept WifiControl, wifi_manager.hpp) for the own upper MAC:
// rtos::wifi::Dual (station and access point on one radio) plus the station's DHCP client. Chip
// independent; the application composes it:
//
//   rtos::wifi::Dual<Radio, Pool> radio_roles{...};
//   stack.attach(radio_roles.station());       // interface 0
//   stack.attach(radio_roles.access_point());  // interface 1: a DhcpServer of the application
//   rtos::web::DualWifiControl<decltype(radio_roles), Stack> wifi{radio_roles, stack, 0, "esp32s3",
//                                                                 ap_address};
//   runtime.add(radio_roles, "wifi"); runtime.add(wifi, "wifi-control");
//   rtos::web::WifiManager<decltype(wifi), Store> manager{wifi, store, clock, settings};
//
// sta_connect(ssid, passphrase): the PMK is derived (PBKDF2, 4096 rounds: once per connect, in
// the network thread), the network comes from the last scan or a new one, then Dual::join; the
// state is `connected` once the DHCP client holds a lease. A network that is not found, a failed
// join or a lost link make it `failed` (the manager retries and times out).
#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <span>
#include <string_view>

#include "rtos/net/dhcp.hpp"
#include "rtos/web/wifi_manager.hpp"
#include "rtos/wifi/dual.hpp"
#include "rtos/wifi/wpa_crypto.hpp"

namespace rtos::web {

/// An address in the protocol's form: the first octet in the lowest byte.
[[nodiscard]] constexpr std::uint32_t protocol_address(net::Ipv4Address a) noexcept {
    const std::uint32_t v = a.value;
    return (v >> 24) | ((v >> 8) & 0xFF00u) | ((v << 8) & 0xFF0000u) | (v << 24);
}

template <class DualT, class Stack>
class DualWifiControl {
public:
    /// Why the last connect ended in `failed` (diagnosis, the web app's message).
    enum class Failure : std::uint8_t { none, bad_credentials, not_found, join_refused, join_failed, link_lost, dhcp };

    DualWifiControl(DualT& dual, Stack& stack, net::InterfaceId sta_interface, std::string_view host_name,
                    net::Ipv4Address ap_address) noexcept
        : dual_(dual), stack_(stack), ap_address_(ap_address), dhcp_(stack, sta_interface, host_name, handler_) {}
    DualWifiControl(const DualWifiControl&) = delete;
    DualWifiControl& operator=(const DualWifiControl&) = delete;

    // ---- WifiControl ---------------------------------------------------------------------------
    bool ap_start(const ApSettings& ap) noexcept { return dual_.ap_start(ap.ssid, ap.passphrase, ap.channel); }
    void ap_stop() noexcept { dual_.ap_stop(); }
    [[nodiscard]] bool ap_active() const noexcept { return dual_.access_point().running(); }
    [[nodiscard]] std::uint8_t ap_stations() const noexcept {
        return static_cast<std::uint8_t>(dual_.access_point().station_count());
    }
    [[nodiscard]] std::uint32_t ap_address() const noexcept { return protocol_address(ap_address_); }
    [[nodiscard]] std::uint8_t channel() const noexcept { return dual_.channel(); }

    bool scan_start() noexcept { return dual_.scan_start(); }
    [[nodiscard]] bool scan_busy() const noexcept { return dual_.scan_busy(); }
    [[nodiscard]] std::span<const wifi::Bss> scan_results() const noexcept { return dual_.scan_results(); }

    bool sta_connect(std::string_view ssid, std::string_view passphrase) noexcept {
        sta_disconnect();
        if (ssid.empty() || ssid.size() > wifi::max_ssid ||
            (!passphrase.empty() && !wifi::pmk_from_passphrase(passphrase, ssid, pmk_))) {
            state_ = StaState::failed;
            failure_ = Failure::bad_credentials;
            return false;
        }
        std::ranges::fill(ssid_, '\0');
        std::ranges::copy(ssid, ssid_.begin());
        ssid_length_ = ssid.size();
        state_ = StaState::connecting;
        if (!try_join()) {
            phase_ = Phase::scanning;
            (void)dual_.scan_start(ssid);  // naming it: hidden networks and late beacons
        }
        return true;
    }
    void sta_disconnect() noexcept {
        if (phase_ != Phase::idle) {
            dual_.leave();
        }
        phase_ = Phase::idle;
        bound_ = false;
        state_ = StaState::idle;
        wifi::wipe(pmk_);  // a new connect derives it again
    }
    [[nodiscard]] StaState sta_state() const noexcept { return state_; }
    [[nodiscard]] StaInfo sta_info() const noexcept {
        if (state_ != StaState::connected) {
            return {};
        }
        return {.ip = protocol_address(lease_.config.address),
                .netmask = protocol_address(lease_.config.netmask),
                .gateway = protocol_address(lease_.config.gateway),
                .rssi_dbm = rssi_,
                .channel = dual_.channel()};
    }
    [[nodiscard]] const net::DhcpLease& lease() const noexcept { return lease_; }
    [[nodiscard]] Failure failure() const noexcept { return failure_; }

    // ---- NetService ----------------------------------------------------------------------------
    void service() noexcept {
        if (dhcp_started_) {
            dhcp_.service();
        }
        using LinkState = typename DualT::Sta::State;
        const LinkState link = dual_.station().state();
        switch (phase_) {
            case Phase::idle: break;
            case Phase::scanning:
                if (!dual_.scan_busy() && !try_join()) {
                    fail(Failure::not_found);
                }
                break;
            case Phase::joining:
                if (link == LinkState::up) {
                    // the client runs from the first link on and verifies its lease at every
                    // new link itself (DhcpClient::on_link): a bound() follows
                    phase_ = Phase::addressing;
                    bound_ = false;
                    if (!dhcp_started_ && !(dhcp_started_ = dhcp_.start())) {
                        fail(Failure::dhcp);
                    }
                } else if (link == LinkState::failed || link == LinkState::idle) {
                    fail(Failure::join_failed);
                }
                break;
            case Phase::addressing:
            case Phase::up:
                if (link != LinkState::up) {
                    fail(Failure::link_lost);
                    break;
                }
                if (bound_) {
                    phase_ = Phase::up;
                    state_ = StaState::connected;
                } else if (phase_ == Phase::up) {
                    phase_ = Phase::addressing;  // the lease was lost: the client asks again
                    state_ = StaState::connecting;
                }
                break;
        }
    }
    [[nodiscard]] std::uint32_t next_deadline() const noexcept {
        return dhcp_started_ ? dhcp_.next_deadline() : 0;
    }

private:
    enum class Phase : std::uint8_t { idle, scanning, joining, addressing, up };

    /// Joins the strongest network of the last scan with the SSID; false: none.
    bool try_join() noexcept {
        const std::string_view ssid(ssid_.data(), ssid_length_);
        for (const wifi::Bss& b : dual_.scan_results()) {
            if (b.ssid_view() == ssid) {
                rssi_ = b.rssi_dbm;
                if (!dual_.join(b, pmk_)) {
                    fail(Failure::join_refused);
                    return true;
                }
                phase_ = Phase::joining;
                return true;
            }
        }
        return false;
    }
    void fail(Failure why) noexcept {
        failure_ = why;
        dual_.leave();
        phase_ = Phase::idle;
        bound_ = false;
        state_ = StaState::failed;
    }

    static void on_bound(void* self, const net::DhcpLease& lease, bool) noexcept {
        auto& c = *static_cast<DualWifiControl*>(self);
        c.lease_ = lease;
        c.bound_ = true;
    }
    static void on_lost(void* self) noexcept { static_cast<DualWifiControl*>(self)->bound_ = false; }

    DualT& dual_;
    Stack& stack_;
    net::Ipv4Address ap_address_;
    typename net::DhcpClient<Stack>::Handler handler_{this, &on_bound, &on_lost, nullptr};
    net::DhcpClient<Stack> dhcp_;
    net::DhcpLease lease_{};
    wifi::Pmk pmk_{};
    std::array<char, 33> ssid_{};
    std::size_t ssid_length_ = 0;
    std::int8_t rssi_ = 0;
    Phase phase_ = Phase::idle;
    StaState state_ = StaState::idle;
    bool bound_ = false;
    bool dhcp_started_ = false;
    Failure failure_ = Failure::none;
};

}  // namespace rtos::web
