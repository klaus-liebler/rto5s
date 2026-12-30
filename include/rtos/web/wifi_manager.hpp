// SPDX-License-Identifier: MIT
//
// Wi-Fi manager plugin (manager.hpp): the device opens its own access point when it has no network
// to join, the user picks a network in the web app, the device joins it as a station and closes its
// access point a while later. The rto5s successor of espidf-component-webmanager's
// webmanager::M (namespace 'wifimanager'), independent of the chip and the Wi-Fi driver:
//
//   rtos::web::WifiManager<Wifi, Store> wifi{radio, store, clock, {.hostname = "esp32s3",
//                                            .ap_ssid = "rto5s-5d64", .ap_passphrase = "..."}};
//
// Behaviour (service(), a NetService in the network thread):
//   * Credentials stored: join that network at start. Not joined within connect_timeout_ms, or lost
//     for ap_fallback_ms: the access point opens (the station keeps retrying every
//     retry_interval_ms; every retry_with_clients_ms while a client uses the access point, since a
//     join scans and leaves the channel).
//   * No credentials: the access point is open, the station idle.
//   * RequestWifiConnect (from the web app, usually over the access point): the station tries the
//     new network while the access point stays up (one radio: the access point follows the
//     station's channel). Success: the credentials are stored, the answer carries the address, and
//     the access point closes ap_close_delay_ms later - time for the page to show the new address.
//     Failure (wrong passphrase, no such network, no DHCP lease within connect_timeout_ms): the
//     answer says so, the old credentials stay.
//   * RequestWifiDisconnect: leave, forget the credentials, open the access point.
//   * RequestNetworkInformation: the state and the last scan; with ForceNewSearch (or no scan yet)
//     a new scan first, answered when it is done.
//
// Wi-Fi (concept WifiControl) is the application's adapter to its driver: for the ESP32-S3 the own
// upper MAC (rtos::wifi::Link as station, rtos::wifi::ApLink as access point, one radio), on the
// host a fake. Addresses are IPv4 in the protocol's form: the first octet in the lowest byte (as
// lwIP's ip4_addr_t; the web app reads them so).
//
// Store (concept CredentialStore): where the credentials survive a restart (rtos::storage::Nvs in
// the application). save() and erase() may block for a flash write: the manager calls them only on
// the rare events above.
#pragma once

#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string_view>

#include "rtos/web/manager.hpp"
#include "rtos/wifi/frame.hpp"

namespace rtos::web {

/// The station's credentials (trivially copyable, no padding: storable as one NVS value).
struct WifiCredentials {
    std::array<char, 33> ssid{};        ///< terminated
    std::array<char, 64> passphrase{};  ///< terminated; empty: open network
    [[nodiscard]] std::string_view ssid_view() const noexcept { return ssid.data(); }
    [[nodiscard]] std::string_view passphrase_view() const noexcept { return passphrase.data(); }
    [[nodiscard]] bool empty() const noexcept { return ssid[0] == '\0'; }
};

enum class StaState : std::uint8_t { idle, connecting, connected, failed };

struct StaInfo {
    std::uint32_t ip = 0;
    std::uint32_t netmask = 0;
    std::uint32_t gateway = 0;
    std::int8_t rssi_dbm = 0;
    std::uint8_t channel = 0;
};

struct ApSettings {
    std::string_view ssid;
    std::string_view passphrase;  ///< empty: open; else WPA2-PSK, 8..63 characters
    std::uint8_t channel = 1;     ///< while the station is not joined
};

template <class W>
concept WifiControl = requires(W& w, const W& cw, const ApSettings& ap, std::string_view s) {
    { w.ap_start(ap) } noexcept -> std::same_as<bool>;
    { w.ap_stop() } noexcept;
    { cw.ap_active() } noexcept -> std::same_as<bool>;
    { cw.ap_stations() } noexcept -> std::convertible_to<std::uint8_t>;
    { cw.ap_address() } noexcept -> std::convertible_to<std::uint32_t>;
    { cw.channel() } noexcept -> std::convertible_to<std::uint8_t>;
    { w.scan_start() } noexcept -> std::same_as<bool>;
    { cw.scan_busy() } noexcept -> std::same_as<bool>;
    { cw.scan_results() } noexcept -> std::convertible_to<std::span<const wifi::Bss>>;
    { w.sta_connect(s, s) } noexcept -> std::same_as<bool>;  // ssid, passphrase
    { w.sta_disconnect() } noexcept;
    { cw.sta_state() } noexcept -> std::same_as<StaState>;
    { cw.sta_info() } noexcept -> std::same_as<StaInfo>;
};

template <class S>
concept CredentialStore = requires(S& s, WifiCredentials& out, const WifiCredentials& in) {
    { s.load(out) } noexcept -> std::same_as<bool>;
    { s.save(in) } noexcept -> std::same_as<bool>;
    { s.erase() } noexcept -> std::same_as<bool>;
};

struct WifiManagerConfig {
    std::uint32_t connect_timeout_ms = 30'000;   ///< a join (association, handshake, DHCP)
    std::uint32_t ap_fallback_ms = 60'000;       ///< station without network this long: access point
    std::uint32_t ap_close_delay_ms = 60'000;    ///< after a join: the access point stays this long
    std::uint32_t retry_interval_ms = 30'000;    ///< station retries while not joined
    std::uint32_t retry_with_clients_ms = 300'000;  ///< ... while a client uses the access point
};

struct WifiManagerSettings {
    std::string_view hostname;
    ApSettings ap;
};

template <WifiControl Wifi, CredentialStore Store, WifiManagerConfig Config = WifiManagerConfig{}>
class WifiManager {
public:
    using Clock = std::uint32_t (*)() noexcept;

    WifiManager(Wifi& wifi, Store& store, Clock clock, const WifiManagerSettings& settings) noexcept
        : wifi_(wifi), store_(store), clock_(clock), settings_(settings) {}
    WifiManager(const WifiManager&) = delete;
    WifiManager& operator=(const WifiManager&) = delete;

    /// Loads the credentials and starts: joining them, or the access point (NetRuntime::start).
    void start(net::NetGrant<WifiManager>) noexcept {
        const std::uint32_t now = clock_();
        has_credentials_ = store_.load(credentials_) && !credentials_.empty();
        lost_since_ = now;
        if (has_credentials_) {
            join(credentials_, now);
        } else {
            open_ap();
        }
    }

    // ---- Plugin ------------------------------------------------------------------------------
    void on_attach(Context& c) noexcept { context_ = &c; }

    bool on_message(Context& c, WsProtocol::Responder& reply, std::span<const std::uint8_t> frame) noexcept {
        namespace wm = WsProtocol::wifimanager;
        const auto& h = reply.Request();
        if (h.namespaceId != wm::NAMESPACE_ID) {
            return false;
        }
        switch (h.messageTypeId) {
            case wm::RequestNetworkInformation::TYPE_ID:
                WsProtocol::Dispatch(reply, frame.data(), frame.size(), wm::RequestNetworkInformation::Decode,
                                     [&](WsProtocol::Responder& r, const wm::RequestNetworkInformation::Payload& p) {
                                         on_network_information(c, r, p.forceNewSearch);
                                     });
                return true;
            case wm::RequestWifiConnect::TYPE_ID:
                WsProtocol::Dispatch(reply, frame.data(), frame.size(), wm::RequestWifiConnect::Decode,
                                     [&](WsProtocol::Responder& r, const wm::RequestWifiConnect::Payload& p) {
                                         on_connect(c, r, p.ssid, p.password);
                                     });
                return true;
            case wm::RequestWifiDisconnect::TYPE_ID:
                forget();
                reply.Send(wm::ResponseWifiDisconnect::Encode, wm::ResponseWifiDisconnect::Payload{});
                return true;
            default: break;
        }
        reply.Error(WsProtocol::ErrorCode::UnknownMessage, "unknown wifimanager message");
        return true;
    }

    // ---- NetService ----------------------------------------------------------------------------
    void service() noexcept {
        const std::uint32_t now = clock_();
        if (info_waiting_.waiting() && !wifi_.scan_busy()) {
            answer_network_information();
        }
        if (trying_) {
            service_trial(now);
            return;
        }
        if (!has_credentials_) {
            if (!wifi_.ap_active()) {
                open_ap();
            }
            return;
        }
        if (wifi_.sta_state() == StaState::connected) {
            lost_since_ = now;
            joined_once_ = true;
            if (!announced_) {
                announced_ = true;
                push_connected();
            }
            if (wifi_.ap_active() && ap_close_at_ == 0) {
                ap_close_at_ = at(now + Config.ap_close_delay_ms);
            }
            if (ap_close_at_ != 0 && reached(now, ap_close_at_)) {
                ap_close_at_ = 0;
                wifi_.ap_stop();
            }
            return;
        }
        announced_ = false;
        ap_close_at_ = 0;
        if (!wifi_.ap_active() && now - lost_since_ >= (joined_once_ ? Config.ap_fallback_ms : Config.connect_timeout_ms)) {
            open_ap();
        }
        const StaState s = wifi_.sta_state();
        if ((s == StaState::idle || s == StaState::failed) && reached(now, retry_at_)) {
            join(credentials_, now);
        }
    }

    [[nodiscard]] std::uint32_t next_deadline() const noexcept {
        // the states change through the driver (its own deadlines wake the runtime); a coarse tick
        // covers the timers here
        const std::uint32_t at = clock_() + 500;
        return at == 0 ? 1 : at;
    }

    // ---- state (for the application and tests) ---------------------------------------------------
    [[nodiscard]] bool has_credentials() const noexcept { return has_credentials_; }
    [[nodiscard]] const WifiCredentials& credentials() const noexcept { return credentials_; }
    [[nodiscard]] bool trying() const noexcept { return trying_; }

private:
    static constexpr bool reached(std::uint32_t now, std::uint32_t at) noexcept {
        return static_cast<std::int32_t>(now - at) >= 0;
    }
    static constexpr std::uint32_t at(std::uint32_t t) noexcept { return t == 0 ? 1 : t; }

    void open_ap() noexcept {
        if (!wifi_.ap_active()) {
            (void)wifi_.ap_start(settings_.ap);
        }
        ap_close_at_ = 0;
    }

    void join(const WifiCredentials& c, std::uint32_t now) noexcept {
        (void)wifi_.sta_connect(c.ssid_view(), c.passphrase_view());
        join_started_ = now;
        retry_at_ = at(now + (wifi_.ap_stations() != 0 ? Config.retry_with_clients_ms : Config.retry_interval_ms));
    }

    void forget() noexcept {
        trying_ = false;
        wifi_.sta_disconnect();
        if (has_credentials_) {
            (void)store_.erase();
        }
        has_credentials_ = false;
        credentials_ = WifiCredentials{};
        announced_ = false;
        open_ap();
    }

    void on_connect(Context& c, WsProtocol::Responder& r, std::string_view ssid, std::string_view passphrase) noexcept {
        if (ssid.empty() || ssid.size() > 32 || passphrase.size() > 63 || (!passphrase.empty() && passphrase.size() < 8)) {
            r.Error(WsProtocol::ErrorCode::Failed, "SSID 1..32, passphrase empty or 8..63 characters");
            return;
        }
        if (connect_waiting_.waiting()) {  // an earlier request is answered now: superseded
            answer_connect(false);
        }
        copy_string(trial_.ssid, ssid);
        copy_string(trial_.passphrase, passphrase);
        connect_waiting_ = c.later(r);
        trying_ = true;
        announced_ = true;  // the answer reports it
        wifi_.sta_disconnect();
        join(trial_, clock_());
    }

    void service_trial(std::uint32_t now) noexcept {
        const StaState s = wifi_.sta_state();
        if (s == StaState::connected) {
            credentials_ = trial_;
            has_credentials_ = true;
            joined_once_ = true;
            lost_since_ = now;
            (void)store_.save(credentials_);
            trying_ = false;
            answer_connect(true);
            if (wifi_.ap_active()) {
                ap_close_at_ = at(now + Config.ap_close_delay_ms);
            }
            return;
        }
        if (s == StaState::failed || now - join_started_ >= Config.connect_timeout_ms) {
            trying_ = false;
            wifi_.sta_disconnect();
            answer_connect(false);
            retry_at_ = at(now + Config.retry_interval_ms);  // the stored network again later
            lost_since_ = now;
        }
    }

    void on_network_information(Context& c, WsProtocol::Responder& r, bool force) noexcept {
        if ((force || wifi_.scan_results().empty()) && !trying_ && wifi_.scan_start()) {
            if (info_waiting_.waiting()) {
                answer_network_information();  // the older request gets the old list
            }
            info_waiting_ = c.later(r);
            return;
        }
        if (wifi_.scan_busy()) {
            if (!info_waiting_.waiting()) {
                info_waiting_ = c.later(r);
                return;
            }
        }
        send_network_information(r);
    }

    void answer_network_information() noexcept {
        if (context_ == nullptr) {
            info_waiting_ = {};
            return;
        }
        auto r = context_->responder(info_waiting_, buffer_);
        send_network_information(r);
    }

    void send_network_information(WsProtocol::Responder& r) noexcept {
        namespace wm = WsProtocol::wifimanager;
        std::array<std::uint8_t, 12 * 48> elements{};
        std::size_t pos = 0, count = 0;
        std::array<char, 33> ssid{};
        for (const wifi::Bss& b : wifi_.scan_results()) {
            if (b.ssid_length == 0 || count == 12) {
                continue;  // hidden networks cannot be joined by name
            }
            const wm::AccessPoint::Payload ap{.ssid = copy_string(ssid, b.ssid_view()),
                                              .primaryChannel = b.channel,
                                              .rssi = b.rssi_dbm,
                                              .authMode = static_cast<std::int32_t>(b.security)};
            const std::size_t next = wm::AppendResponseNetworkInformationAccesspointsAccessPointElement(
                ap, elements.data(), pos, elements.size());
            if (next == 0) {
                break;
            }
            pos = next;
            ++count;
        }
        const StaInfo sta = wifi_.sta_info();
        const StaState s = wifi_.sta_state();
        const wm::ResponseNetworkInformation::Payload p{
            .hostname = copy_string(hostname_, settings_.hostname),
            .apActive = wifi_.ap_active(),
            .apChannel = static_cast<std::uint8_t>(wifi_.channel()),
            .apStations = static_cast<std::uint8_t>(wifi_.ap_stations()),
            .ssidAp = copy_string(ap_ssid_, settings_.ap.ssid),
            .passwordAp = copy_string(ap_passphrase_, settings_.ap.passphrase),
            .ipAp = wifi_.ap_address(),
            .staState = static_cast<wm::StationState>(s),
            .isConnectedSta = s == StaState::connected,
            .ssidSta = copy_string(sta_ssid_, has_credentials_ ? credentials_.ssid_view() : std::string_view{}),
            .ipSta = sta.ip,
            .netmaskSta = sta.netmask,
            .gatewaySta = sta.gateway,
            .rssiSta = sta.rssi_dbm,
            .apClosesInS = static_cast<std::uint16_t>(
                ap_close_at_ == 0 || reached(clock_(), ap_close_at_) ? 0 : (ap_close_at_ - clock_() + 999) / 1000),
            .accesspointsData = elements.data(),
            .accesspointsCount = count,
            .accesspointsDataSize = pos};
        r.Send(wm::ResponseNetworkInformation::Encode, p);
    }

    void answer_connect(bool success) noexcept {
        if (context_ == nullptr || !connect_waiting_.waiting()) {
            connect_waiting_ = {};
            return;
        }
        auto r = context_->responder(connect_waiting_, buffer_);
        send_connect_result(r, success);
    }

    /// After a join the device made by itself: an event (correlation 0) to every page.
    void push_connected() noexcept {
        if (context_ == nullptr || context_->open_sessions() == 0) {
            return;
        }
        namespace wm = WsProtocol::wifimanager;
        const auto p = connect_payload(true);
        const std::size_t n = wm::ResponseWifiConnect::Encode(p, buffer_.data(), buffer_.size(), 0);
        if (n != 0) {
            (void)context_->broadcast(std::span<const std::uint8_t>(buffer_.data(), n));
        }
    }

    WsProtocol::wifimanager::ResponseWifiConnect::Payload connect_payload(bool success) noexcept {
        const StaInfo sta = wifi_.sta_info();
        return {.success = success,
                .ssid = copy_string(sta_ssid_, success ? credentials_.ssid_view() : trial_.ssid_view()),
                .ip = success ? sta.ip : 0,
                .netmask = success ? sta.netmask : 0,
                .gateway = success ? sta.gateway : 0,
                .rssi = success ? sta.rssi_dbm : std::int8_t{0}};
    }

    void send_connect_result(WsProtocol::Responder& r, bool success) noexcept {
        r.Send(WsProtocol::wifimanager::ResponseWifiConnect::Encode, connect_payload(success));
    }

    Wifi& wifi_;
    Store& store_;
    Clock clock_;
    WifiManagerSettings settings_;
    Context* context_ = nullptr;
    WifiCredentials credentials_{};
    WifiCredentials trial_{};
    bool has_credentials_ = false;
    bool trying_ = false;
    bool joined_once_ = false;
    bool announced_ = false;
    std::uint32_t join_started_ = 0;
    std::uint32_t retry_at_ = 0;
    std::uint32_t lost_since_ = 0;
    std::uint32_t ap_close_at_ = 0;
    Context::Pending connect_waiting_{};
    Context::Pending info_waiting_{};
    std::array<char, 33> hostname_{};
    std::array<char, 33> ap_ssid_{};
    std::array<char, 64> ap_passphrase_{};
    std::array<char, 33> sta_ssid_{};
    std::array<std::uint8_t, WsProtocol::wifimanager::ResponseNetworkInformation::ResponseNetworkInformation_MAX_SIZE> buffer_{};
};

}  // namespace rtos::web
