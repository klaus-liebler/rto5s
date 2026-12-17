// SPDX-License-Identifier: MIT
//
// Power save of a Wi-Fi station (IEEE Std 802.11-2020, 11.2.3: PS mode of a non-AP STA in an
// infrastructure BSS): what the station (link.hpp) needs to sleep between beacons.
//
//   * PowerSaveConfig: the mode and its times, by default from the application's
//     rto5s_config.hpp (namespace rto5s_config::wifi, defaults in rtos/app_config.hpp).
//   * PowerRadio: a radio that can switch its receiver off and on and tells whether its last frame
//     was acknowledged (the ESP32-S3: the RF closed and the modem clocks gated, as ESP-IDF's modem
//     sleep does).
//   * BeaconClock: the AP's target beacon transmission times (TBTT, 11.1.3) on the station's own
//     clock, learned from the beacons' timestamps: a beacon goes out at a TBTT of the AP's TSF or
//     later (the medium may be busy), never earlier, so the clock follows the earliest arrivals
//     and drifts up slowly with late ones. Which beacon is a DTIM comes from the TIM element.
//
// Times on the station side are microseconds of a 32-bit clock that wraps (differences only):
// the millisecond clock of the caller times 1000, less the age of the frame.
#pragma once

#include <cstddef>
#include <cstdint>

#include "rtos/app_config.hpp"

namespace rtos::wifi {

/// The station's power save settings (a structural type: a template argument).
struct PowerSaveConfig {
    PowerSave mode = rtos::config::wifi::power_save;
    std::uint8_t listen_interval = rtos::config::wifi::listen_interval;     ///< max_modem: beacons per wake-up
    std::uint32_t awake_ms = rtos::config::wifi::power_save_awake_ms;       ///< awake after traffic
    std::uint32_t wake_lead_ms = rtos::config::wifi::power_save_wake_lead_ms;
    std::uint32_t beacon_wait_ms = rtos::config::wifi::power_save_beacon_wait_ms;
    bool ps_poll = rtos::config::wifi::power_save_ps_poll;
    std::uint32_t group_wait_ms = 20;     ///< after a DTIM beacon with group frames, and after each of them
    std::uint32_t poll_wait_ms = 20;      ///< for the frame a PS-Poll asks for
    std::uint8_t poll_tries = 3;          ///< PS-Polls without an answer, then a Null frame with PM 0
    std::uint8_t resync_after = 4;        ///< beacons missed in a row: the receiver stays on until one comes
    std::uint32_t startup_awake_ms = 2000;  ///< awake after the link came up (DHCP, ARP)
    /// Asleep this long without sending: a Null frame with PM 1 at the next beacon keeps the
    /// association alive (ESP-IDF: ESP_WIFI_SLP_DEFAULT_MAX_ACTIVE_TIME, 10 s).
    std::uint32_t keepalive_ms = rtos::config::wifi::power_save_keepalive_ms;

    /// The listen interval of the association request: the AP keeps frames that long.
    [[nodiscard]] constexpr std::uint16_t announced_listen_interval() const noexcept {
        return mode == PowerSave::max_modem ? listen_interval : std::uint16_t{10};
    }
};

/// A radio whose receiver can sleep: `set_receiver(false)` switches it off (false: refused, it
/// stays on - another user of the radio needs it), `set_receiver(true)` on again before it
/// returns; `tx_idle()` once the last frame is done, `tx_acked()` then whether it was acknowledged
/// (or needed no acknowledgement).
template <class R>
concept PowerRadio = requires(R& r, bool on) {
    { r.set_receiver(on) } -> std::same_as<bool>;
    { r.tx_idle() } -> std::same_as<bool>;
    { r.tx_acked() } -> std::same_as<bool>;
};

/// The AP's beacon times on the station's clock (see the top of the file).
class BeaconClock {
public:
    /// A beacon received at `rx_us` with the AP's `timestamp_us`, its beacon interval and the TIM's
    /// DTIM count and period. A beacon far off the learned times (the AP restarted, another
    /// interval) starts over.
    constexpr void on_beacon(std::uint32_t rx_us, std::uint64_t timestamp_us, std::uint16_t interval_tu,
                             std::uint8_t dtim_count, std::uint8_t dtim_period) noexcept {
        if (interval_tu == 0) {
            return;
        }
        const std::uint32_t bi = interval_tu * 1024u;
        // the TBTT this beacon belongs to: it went out timestamp mod interval after it
        const std::uint32_t tbtt = rx_us - static_cast<std::uint32_t>(timestamp_us % bi);
        const std::uint8_t period = dtim_period == 0 ? 1 : dtim_period;
        if (!valid_ || bi != interval_us_ || period != dtim_period_) {
            set(tbtt, bi, dtim_count, period);
            return;
        }
        const std::int64_t beacons = nearest_beacon(tbtt);
        const std::uint32_t predicted = anchor_ + static_cast<std::uint32_t>(beacons * bi);
        const auto error = static_cast<std::int32_t>(tbtt - predicted);
        const std::uint8_t predicted_count = count_at(beacons);
        if (error > static_cast<std::int32_t>(bi / 4) || error < -static_cast<std::int32_t>(bi / 4) ||
            predicted_count != dtim_count % period) {
            set(tbtt, bi, dtim_count, period);
            ++resyncs_;
            return;
        }
        // earlier: that is when the AP's TBTT is; later: the medium was busy, follow slowly (drift)
        anchor_ = error < 0 ? tbtt : predicted + static_cast<std::uint32_t>(error / 16);
        anchor_count_ = predicted_count;
    }

    [[nodiscard]] constexpr bool valid() const noexcept { return valid_; }
    [[nodiscard]] constexpr std::uint32_t interval_us() const noexcept { return interval_us_; }
    [[nodiscard]] constexpr std::uint8_t dtim_period() const noexcept { return dtim_period_; }
    /// Beacons that did not fit the learned times (the clock started over).
    [[nodiscard]] constexpr std::uint32_t resyncs() const noexcept { return resyncs_; }
    void reset() noexcept { valid_ = false; }

    /// The first TBTT at or after `at_us`; with `dtim_only` the first DTIM's.
    [[nodiscard]] constexpr std::uint32_t next(std::uint32_t at_us, bool dtim_only) const noexcept {
        const auto delta = static_cast<std::int32_t>(at_us - anchor_);
        const std::int64_t bi = interval_us_;
        // ceil(delta / bi), also for a negative delta
        std::int64_t j = delta >= 0 ? (delta + bi - 1) / bi : -((-static_cast<std::int64_t>(delta)) / bi);
        if (dtim_only) {
            j += count_at(j);  // forward to the beacon whose DTIM count is 0
        }
        return anchor_ + static_cast<std::uint32_t>(j * bi);
    }

    /// Whether the beacon at TBTT `tbtt_us` (a value next() returned) is a DTIM.
    [[nodiscard]] constexpr bool is_dtim(std::uint32_t tbtt_us) const noexcept {
        return count_at(nearest_beacon(tbtt_us)) == 0;
    }

private:
    constexpr void set(std::uint32_t tbtt, std::uint32_t bi, std::uint8_t count, std::uint8_t period) noexcept {
        anchor_ = tbtt;
        interval_us_ = bi;
        dtim_period_ = period;
        anchor_count_ = static_cast<std::uint8_t>(count % period);
        valid_ = true;
    }
    /// The beacon nearest to `t`, counted from the anchor.
    [[nodiscard]] constexpr std::int64_t nearest_beacon(std::uint32_t t) const noexcept {
        const std::int64_t d = static_cast<std::int32_t>(t - anchor_);
        const std::int64_t bi = interval_us_;
        return d >= 0 ? (d + bi / 2) / bi : -((-d + bi / 2) / bi);
    }
    /// The DTIM count of beacon j (counted from the anchor): it counts down by one per beacon.
    [[nodiscard]] constexpr std::uint8_t count_at(std::int64_t j) const noexcept {
        const std::int64_t p = dtim_period_;
        return static_cast<std::uint8_t>(((anchor_count_ - j) % p + p) % p);
    }

    std::uint32_t anchor_ = 0;       ///< a TBTT on the station's clock
    std::uint32_t interval_us_ = 0;
    std::uint8_t anchor_count_ = 0;  ///< the anchor beacon's DTIM count
    std::uint8_t dtim_period_ = 1;
    bool valid_ = false;
    std::uint32_t resyncs_ = 0;
};

}  // namespace rtos::wifi
