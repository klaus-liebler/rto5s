// SPDX-License-Identifier: MIT
//
// The result of a scan without heap: up to N BSSs, one entry per BSSID, keeping the strongest
// reception and the latest frame's contents (frame.hpp parses them). When the table is full, a
// new BSS replaces the weakest entry if it is stronger.
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <inplace_vector>
#include <span>

#include "rtos/wifi/frame.hpp"

namespace rtos::wifi {

template <std::size_t N>
class ScanTable {
    static_assert(N >= 1);

public:
    /// Takes a received frame: beacons and probe responses go into the table. `channel` is the
    /// channel the receiver was on, for a BSS that does not name its own. True if it was one.
    bool add(std::span<const std::uint8_t> frame, std::int8_t rssi_dbm, std::uint8_t channel) noexcept {
        auto bss = parse_bss(frame);
        if (!bss) {
            return false;
        }
        bss->rssi_dbm = rssi_dbm;
        if (bss->channel == 0) {
            bss->channel = channel;
        }
        const auto same = std::ranges::find(entries_, bss->bssid, &Bss::bssid);
        if (same != entries_.end()) {
            const std::int8_t best = std::max(same->rssi_dbm, rssi_dbm);
            *same = *bss;
            same->rssi_dbm = best;
            return true;
        }
        if (entries_.size() < N) {
            entries_.push_back(*bss);
            return true;
        }
        const auto weakest = std::ranges::min_element(entries_, {}, &Bss::rssi_dbm);
        if (weakest->rssi_dbm < rssi_dbm) {
            *weakest = *bss;
        }
        return true;
    }

    /// The entries, strongest first.
    [[nodiscard]] std::span<const Bss> sorted() noexcept {
        std::ranges::sort(entries_, std::ranges::greater{}, &Bss::rssi_dbm);
        return entries_;
    }

    [[nodiscard]] std::size_t size() const noexcept { return entries_.size(); }
    void clear() noexcept { entries_.clear(); }

private:
    std::inplace_vector<Bss, N> entries_;
};

}  // namespace rtos::wifi
