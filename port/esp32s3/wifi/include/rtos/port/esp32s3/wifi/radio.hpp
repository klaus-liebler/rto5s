// SPDX-License-Identifier: MIT
//
// The own data path (datapath.hpp) as the radio of rto5s's upper MAC: rtos::wifi::Dual (station
// and access point) or a rtos::wifi::Link alone. It satisfies rtos::wifi::DualRadio and
// rtos::wifi::PowerRadio:
//
//   * transmit: waits up to 20 ms for the frame before on the air, then queues it;
//   * receive: every frame with its RSSI and its age (the MAC's microsecond clock against the RX
//     header's timestamp), which the station's power save times the beacons with;
//   * set_receiver: the modem sleep of the station's power save (Adapter::radio_sleep /
//     radio_wake: the RF closed, the modem clocks gated) - refused while a frame is on the air.
//
//   wifi::Datapath<Kernel, wifi::DatapathConfig{.rx_buffers = 12}> datapath;
//   wifi::Radio<decltype(datapath), Adapter> radio{datapath};
//   rtos::wifi::Dual<decltype(radio), Pool> roles{radio, ...};
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>

#include "rtos/port/esp32s3/wifi/datapath.hpp"

namespace rtos::port::esp32s3::wifi {

template <class Datapath, class Adapter>
class Radio {
public:
    explicit Radio(Datapath& datapath) noexcept : datapath_(datapath) {}
    Radio(const Radio&) = delete;
    Radio& operator=(const Radio&) = delete;

    bool transmit(std::span<const std::uint8_t> frame) noexcept {
        if (asleep_) {  // the station wakes it before it sends; anyone else, too
            (void)set_receiver(true);
        }
        for (unsigned waited = 0; waited < 20 && datapath_.tx_busy(); ++waited) {
            (void)datapath_.wait(1);
        }
        return datapath_.transmit(frame);
    }

    /// Calls `f(frame, rssi_dbm, age_us)` for every frame received.
    template <class F>
    std::size_t receive(F&& f) noexcept {
        if (asleep_) {  // the MAC has no clock: nothing new
            return 0;
        }
        const std::uint32_t now_us = Datapath::now_us();
        return datapath_.receive([&](const RxInfo& info, std::span<const std::uint8_t> frame) {
            f(frame, info.rssi_dbm, now_us - info.timestamp_us);
        });
    }

    bool set_channel(std::uint8_t channel) noexcept {
        if (asleep_) {
            (void)set_receiver(true);
        }
        return datapath_.set_channel(channel);
    }

    // ---- power save --------------------------------------------------------------------------------
    bool set_receiver(bool on) noexcept {
        if (on != asleep_) {
            return true;
        }
        if (!on) {
            for (unsigned waited = 0; waited < 20 && datapath_.tx_busy(); ++waited) {
                (void)datapath_.wait(1);
            }
            if (datapath_.tx_busy()) {
                return false;
            }
            stats_.sleep_us_max = std::max(stats_.sleep_us_max, Adapter::radio_sleep());
            asleep_ = true;
            ++stats_.sleeps;
        } else {
            const std::uint32_t us = Adapter::radio_wake();
            stats_.wake_us_max = std::max(stats_.wake_us_max, us);
            stats_.wake_us_total += us;
            ++stats_.wakes;
            asleep_ = false;
            datapath_.reload_rx();
        }
        return true;
    }
    bool tx_idle() noexcept { return !datapath_.tx_busy(); }
    bool tx_acked() noexcept { return datapath_.tx_acked(); }

    /// How long the modem sleep's switches take (diagnostics).
    struct Stats {
        std::uint32_t sleeps = 0;
        std::uint32_t wakes = 0;
        std::uint32_t sleep_us_max = 0;
        std::uint32_t wake_us_max = 0;
        std::uint64_t wake_us_total = 0;
    };
    [[nodiscard]] const Stats& stats() const noexcept { return stats_; }
    [[nodiscard]] bool asleep() const noexcept { return asleep_; }

private:
    Datapath& datapath_;
    bool asleep_ = false;
    Stats stats_{};
};

}  // namespace rtos::port::esp32s3::wifi
