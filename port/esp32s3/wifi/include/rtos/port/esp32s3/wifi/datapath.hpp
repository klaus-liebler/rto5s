// SPDX-License-Identifier: MIT
//
// The Wi-Fi MAC's frame path in rto5s's own code (docs/esp32s3-wifi-open.md, phase 1): after
// the radio was started - by Espressif's libraries (PHY, MAC init, channel, filters), or since
// phase 3 without them (Adapter::start_radio, mac_init.hpp) - take_over() moves the MAC's
// receive list, its TX queue 0 and the Wi-Fi interrupt to this driver. From then on the
// libraries, if linked, see no interrupt and no frame; they keep only what they set up.
//
// Every register and bit used here is described, with its source, in docs/esp32s3-wifi-hw/dma.md
// (board runs of apps/esp32s3/wifi_probe.cpp and traces of the libraries in QEMU):
//
//   RX   a list of lldesc descriptors (word 0: size 11..0, length 23..12, end of frame 30, owner
//        31; word 1 buffer; word 2 next) at MAC 0x088 (20-bit offset from 0x3FC00000); MAC 0x084
//        bit 31 receives, bit 0 reloads the list after descriptors were appended at its end. A
//        filled descriptor has end of frame set (the owner bit stays set); its buffer starts with
//        the 48-byte RX header, word 11 bits 11..0 the length with FCS. The MAC has already
//        fetched the libraries' free descriptors: it fills them before it follows a new list
//        (board, 2026-12-14: 4 frames, 200..300 ms), so take_over() links the new list behind
//        them and receive() takes those frames first.
//   TX   queue 0: slot MAC 0xD08 (descriptor offset, bits 31/30 start), its
//        PLCP words MAC2 0x2F8 (rate, length with the 4 FCS bytes), 0x2FC, 0x300 (HT-SIG), 0x310
//        (rate bits, length again), 0x314 (bits 9..6 per rate), 0x318 (duration): the encodings
//        are mac_format.hpp's; done queues MAC 0xCB0, cleared through MAC 0xCAC.
//   IRQ  status MAC 0xC3C, clear MAC 0xC40: bit 7 TX done, bits 5, 14, 24 frame received.
//   CRYPTO MAC 0x800 (station; 0x804 SoftAP): bit 16 discards protected unicast frames while the
//        MAC's crypto engine is off; take_over() clears it, CCMP runs in software (ccmp.hpp).
//
// Configuration at compile time (DatapathConfig): the number of RX buffers and the TX rate; the
// TX register values of a rate are computed at compile time. No heap: the buffers are members
// (rx_buffers x 1600 bytes + one TX buffer). One thread owns the driver; the interrupt only
// notifies it (Kernel::notify_from_isr).
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>

#include "rtos/config.hpp"
#include "rtos/port/esp32s3/wifi/adapter.hpp"
#include "rtos/port/esp32s3/wifi/mac_format.hpp"

namespace rtos::port::esp32s3::wifi {

extern "C" {
// libphy (until phase 4): the RF PLL, AGC and gain tables for a 2.4 GHz frequency; what the
// libraries' chm_phy_change_channel calls between hal_mac_deinit and hal_mac_init
int phy_change_channel(int mhz, int enable, int force, int second_channel);
void ets_delay_us(std::uint32_t us);  // ROM
}

namespace mac_hw {
inline constexpr std::uintptr_t rx_control = 0x6003'3084;     // bit 31 RX on, bit 0 reload
inline constexpr std::uintptr_t rx_descriptor = 0x6003'3088;  // the next descriptor to fill
inline constexpr std::uintptr_t crypto_station = 0x6003'3800;  // crypto control, station interface
inline constexpr std::uintptr_t int_status = 0x6003'3C3C;
inline constexpr std::uintptr_t int_clear = 0x6003'3C40;
inline constexpr std::uintptr_t txq_fail = 0x6003'3CA8;  // bits 10..0 collision, 23..16 timeout (queue q)
inline constexpr std::uintptr_t txq_fail_clear = 0x6003'3CA4;
inline constexpr std::uint32_t txq_fail_mask = 0x00FF'07FFu;
inline constexpr std::uint32_t txq_fail_queue0 = (1u << 16) | (1u << 0);
inline constexpr std::uintptr_t txq_clear = 0x6003'3CAC;
// TX pause (hal_mac_deinit/hal_mac_init around the PHY's channel change): bits 23..16 and 12 set
// stop the TX blocks, bits 14..13 stay set while one is still busy
inline constexpr std::uintptr_t tx_pause = 0x6003'3CA0;
inline constexpr std::uint32_t tx_pause_bits = 0x00FF'1000u;
inline constexpr std::uint32_t tx_pause_busy = 0x0000'6000u;
inline constexpr std::uintptr_t txq_done = 0x6003'3CB0;
inline constexpr std::uintptr_t tx_slot0 = 0x6003'3D08;   // queue q: 0xD08 - 8q
inline constexpr std::uintptr_t tx_plcp1 = 0x6003'42F8;   // queue 0's PLCP words (MAC2 page)
inline constexpr std::uintptr_t tx_plcp1_b = 0x6003'42FC;
inline constexpr std::uintptr_t tx_ht_sig = 0x6003'4300;
inline constexpr std::uintptr_t tx_htsig = 0x6003'4310;
inline constexpr std::uintptr_t tx_power = 0x6003'4314;
inline constexpr std::uintptr_t tx_duration = 0x6003'4318;
inline constexpr std::uintptr_t tx_status0 = 0x6003'4320;  // queue q: 0x320 - 76q (hal_mac_get_txq_pmd)
inline constexpr std::uint32_t crypto_drop_protected = 1u << 16;  // see take_over()
// TX status bits 15..12 (lmacProcessTxComplete's dispatch): 0 acknowledged (or no ACK expected),
// 1 RTS error, 2 CTS timeout, 4 TX error, 5 ACK timeout
inline constexpr std::uint32_t tx_result_shift = 12;
inline constexpr std::uint32_t tx_result_mask = 0xF;
inline constexpr std::uint32_t tx_result_ack_timeout = 5;
inline constexpr std::uint32_t rx_on = 1u << 31;
inline constexpr std::uint32_t rx_reload = 1u << 0;
inline constexpr std::uint32_t tx_start = (1u << 31) | (1u << 30);
// Slot bits 25..24, the ACK policy (ROM mac_tx_set_plcp0 writes 1, 2 or 3; 0 = no ACK): with 1
// the MAC waits for the ACK and reports status 5 without one (board, 2026-12-14: 7 tries to an
// absent address, 588 us apart, each status 5; to the AP status 0 at once). The MAC does not
// retry by itself: the libraries do it in software (lmacProcessAckTimeout).
inline constexpr std::uint32_t tx_ack_normal = 1u << 24;
inline constexpr std::uint32_t irq_tx_done = 1u << 7;
inline constexpr std::uint32_t irq_tx_collision = 1u << 8;
inline constexpr std::uint32_t irq_tx_timeout = 1u << 19;
inline constexpr std::uint32_t irq_rx = (1u << 5) | (1u << 14) | (1u << 24);
inline constexpr std::uint32_t dma_window = 0x3FC0'0000;  // MAC 0x088 reads back 20 bits of it
inline constexpr std::size_t rx_header = mac_format::rx_header_bytes;
inline constexpr std::size_t fcs = mac_format::fcs_bytes;
inline constexpr std::size_t buffer_bytes = 1600;  // the libraries' RX buffer size (0x640)
// WDEV 0x000: the MAC's microsecond counter, the clock of the RX header's timestamp (word 3)
inline constexpr std::uintptr_t time_us = 0x6003'5000;
}  // namespace mac_hw

/// What the RX header says about a received frame (mac_format.hpp).
using RxInfo = mac_format::RxHeader;

/// The data path's compile-time configuration (a structural type: a template argument).
struct DatapathConfig {
    std::size_t rx_buffers = 8;
    mac_format::Rate rate = mac_format::Rate::dsss_1;  // what transmit() uses unless told otherwise
};

/// Events take_over()'s thread is notified with (bits of the notification value).
namespace datapath_event {
inline constexpr std::uint32_t tx_done = mac_hw::irq_tx_done;
inline constexpr std::uint32_t rx = mac_hw::irq_rx;
}  // namespace datapath_event

template <class K, DatapathConfig Cfg = DatapathConfig{}>
class Datapath {
    static constexpr std::size_t RxBuffers = Cfg.rx_buffers;
    static_assert(RxBuffers >= 2 && RxBuffers <= 64, "rx_buffers: 2..64");
    static_assert(mac_format::is_valid(Cfg.rate), "rate: a code of mac_format::Rate");

public:
    static constexpr std::size_t max_frame = mac_hw::buffer_bytes - mac_hw::rx_header - mac_hw::fcs;

    Datapath() = default;
    Datapath(const Datapath&) = delete;
    Datapath& operator=(const Datapath&) = delete;

    /// Takes the frame path over (after esp_wifi_start and the libraries' channel and filter
    /// set-up, or after mac_init::start()). `owner` is the one thread that calls transmit()/receive(); the interrupt
    /// notifies it on `notify_slot` with datapath_event bits. `Adapter` is the application's
    /// RTOS_ESP32S3_WIFI_BIND adapter.
    template <class Adapter>
    void take_over(K& kernel, typename K::Thread& owner, std::size_t notify_slot) noexcept {
        contract_assert(notify_slot < K::notify_slots);
        kernel_ = &kernel;
        owner_ = &owner;
        slot_ = notify_slot;
        for (std::size_t i = 0; i < RxBuffers; ++i) {
            rx_desc_[i] = {rx_ready, address(rx_buffer_[i].data()),
                           i + 1 < RxBuffers ? address(&rx_desc_[i + 1]) : 0};
        }
        head_ = 0;
        tail_ = RxBuffers - 1;
        typename K::Lock lock;
        instance_ = this;
        Adapter::set_interrupt_handler(&Datapath::on_interrupt);
        // The libraries' free descriptors from the MAC's next one on: the MAC fills them first
        // whatever MAC 0x088 says, so they lead into the own list and receive() drains them.
        adopted_count_ = 0;
        adopted_head_ = 0;
        std::uint32_t at = read(mac_hw::rx_descriptor) & 0xFFFFFu;
        at = at == 0 ? 0 : mac_hw::dma_window | at;
        Descriptor* last = nullptr;
        while (at != 0 && adopted_count_ < adopted_.size()) {
            last = reinterpret_cast<Descriptor*>(at);
            adopted_[adopted_count_++] = last;
            at = load(last->next);
        }
        // The libraries leave the station's crypto control at 0x00030000 (hal_crypto_init and
        // hal_crypto_disable). With bit 16 set the MAC discards every protected unicast frame to
        // the station (group frames pass): software CCMP never sees them (board, 2026-12-14: no
        // ping reached the station until the bit was cleared; bit 17 alone does not matter).
        write(mac_hw::crypto_station, read(mac_hw::crypto_station) & ~mac_hw::crypto_drop_protected);
        write(mac_hw::int_clear, mac_hw::irq_tx_done | mac_hw::irq_rx);
        if (last != nullptr) {
            // appended as the libraries append (wDev_AppendRxBlocks): next, then reload
            store(last->next, address(&rx_desc_[0]));
            write(mac_hw::rx_control, read(mac_hw::rx_control) | mac_hw::rx_reload);
        } else {
            write(mac_hw::rx_control, read(mac_hw::rx_control) & ~mac_hw::rx_on);
            write(mac_hw::rx_descriptor, address(&rx_desc_[0]));
            write(mac_hw::rx_control, read(mac_hw::rx_control) | mac_hw::rx_on);
        }
    }

    /// Tries of a unicast frame (the first and the retries after an ACK timeout).
    static constexpr std::uint8_t max_tx_tries = 7;

    /// Queues one frame (802.11 header and body, without FCS) on TX queue 0 at rate R. False
    /// while the previous frame is still on the air or when the frame does not fit. A unicast
    /// frame waits for its ACK and is sent again (Retry bit) up to max_tx_tries times. Control
    /// frames (a PS-Poll: 16 bytes) go out once, without waiting for an ACK.
    template <mac_format::Rate R = Cfg.rate>
    bool transmit(std::span<const std::uint8_t> frame) noexcept {
        static_assert(mac_format::is_valid(R), "a code of mac_format::Rate");
        namespace mf = mac_format;
        const bool control = frame.size() >= 2 && (frame[0] & 0x0C) == 0x04;
        if (tx_busy_.load(std::memory_order_acquire) || frame.size() < (control ? 10u : 24u) || frame.size() > max_frame) {
            return false;
        }
        for (std::size_t i = 0; i < frame.size(); ++i) {
            tx_buffer_[i] = frame[i];
        }
        const mf::TxRegisters t = mf::tx_registers(R, frame.size());
        const std::uint32_t length = t.plcp1 & mf::length_mask;
        tx_desc_ = {mf::tx_word0(frame.size()), address(tx_buffer_.data()), 0};
        tx_retry_ok_ = (frame[4] & 1) == 0 && (frame[0] & 0x0C) != 0x04;  // unicast, not control
        tx_tries_ = 1;
        tx_acked_ = false;
        tx_busy_.store(true, std::memory_order_release);
        // Bits 23..20 stay 0: the libraries write 6 (legacy) or 2 (HT) there; bit 21 enables the
        // lifetime in MAC 0xD04, which the own driver does not set (with it the first frame never
        // completed on the board, 2026-12-14). Unicast frames carry ACK policy 1 (bits 25..24).
        const std::uint32_t queued = (address(&tx_desc_) & 0xFFFFFu) | (tx_retry_ok_ ? mac_hw::tx_ack_normal : 0u);
        write(mac_hw::tx_slot0, queued);
        write(mac_hw::tx_plcp1, t.plcp1);
        write(mac_hw::tx_plcp1_b, 0);
        write(mac_hw::tx_duration, 0);
        write(mac_hw::tx_power, (read(mac_hw::tx_power) & ~mf::power_index_mask) | t.power_index);
        write(mac_hw::tx_htsig, (read(mac_hw::tx_htsig) & ~(mf::htsig_rate_mask | mf::length_mask)) | t.htsig_rate | length);
        if constexpr (mf::is_ht(R)) {
            write(mac_hw::tx_ht_sig, t.ht_sig);
        }
        tx_queued_ = queued;
        write(mac_hw::tx_slot0, queued | mac_hw::tx_start);
        return true;
    }

    /// Tunes the radio to 2.4 GHz channel 1..14 (20 MHz) without the libraries' upper layers:
    /// waits for the frame on the air, pauses the MAC's TX blocks as hal_mac_deinit does (set
    /// MAC 0xCA0 bits 23..16 and 12, 20 us, wait until bits 14..13 are clear, 5 us), lets libphy
    /// set the PLL and AGC (phy_change_channel(MHz, 1, 0, 0), as esp_wifi_set_channel's
    /// chm_phy_change_channel calls it: the first argument is the frequency; a channel number
    /// leaves the PLL where it was) and releases the TX blocks (hal_mac_init). Source: QEMU
    /// trace of esp_wifi_set_channel (docs/esp32s3-wifi-hw/phy.md). Only from the owner thread.
    bool set_channel(std::uint8_t channel) noexcept {
        const unsigned mhz = mac_format::channel_mhz(channel);
        if (mhz == 0) {
            return false;
        }
        for (unsigned waited = 0; waited < 20 && tx_busy(); ++waited) {
            (void)wait(1);
        }
        if (tx_busy()) {
            return false;
        }
        write(mac_hw::tx_pause, read(mac_hw::tx_pause) | mac_hw::tx_pause_bits);
        ets_delay_us(20);
        for (unsigned i = 0; i < 10'000 && (read(mac_hw::tx_pause) & mac_hw::tx_pause_busy) != 0; ++i) {
        }
        ets_delay_us(5);
        const bool ok = phy_change_channel(static_cast<int>(mhz), 1, 0, 0) == 0;
        write(mac_hw::tx_pause, read(mac_hw::tx_pause) & ~mac_hw::tx_pause_bits);
        return ok;
    }

    /// What became of the frames sent (the MAC's TX status, see mac_hw::tx_result_*).
    struct TxStats {
        std::uint32_t acknowledged = 0;  ///< status 0 (broadcast: sent)
        std::uint32_t retries = 0;       ///< ACK timeouts sent again
        std::uint32_t lost = 0;          ///< unicast frames without ACK after max_tx_tries
        std::uint32_t errors = 0;        ///< any other status
    };
    [[nodiscard]] TxStats tx_stats() const noexcept {
        return {tx_stats_.acknowledged, tx_stats_.retries, tx_stats_.lost, tx_stats_.errors};
    }

    /// What the MAC handed over (diagnostics): every filled RX buffer counts under its RX state
    /// (RX header word 11 bits 31..24: 0 received without error, 245 kept as well; the others are
    /// the MAC's error codes - FCS, PHY - and are dropped like a too long or empty one).
    struct RxStats {
        std::uint32_t delivered = 0;
        std::uint32_t dropped = 0;
        RxInfo last_dropped{};
        std::array<std::uint32_t, 256> by_state{};
    };
    [[nodiscard]] const RxStats& rx_stats() const noexcept { return rx_stats_; }
    void clear_rx_stats() noexcept { rx_stats_ = {}; }

    /// Wi-Fi interrupts since take_over() (diagnostics).
    [[nodiscard]] std::uint32_t interrupts() const noexcept { return interrupts_; }

    /// Word w of RX descriptor i (diagnostics).
    [[nodiscard]] std::uint32_t rx_descriptor_word(std::size_t i, std::size_t w) const noexcept {
        const std::uint32_t* p = &rx_desc_[i].word0;
        return load(p[w]);
    }
    [[nodiscard]] const void* rx_descriptor_address(std::size_t i) const noexcept { return &rx_desc_[i]; }

    [[nodiscard]] bool tx_busy() const noexcept { return tx_busy_.load(std::memory_order_acquire); }
    /// Whether the last frame was acknowledged (or expected no ACK); valid once tx_busy() is false.
    [[nodiscard]] bool tx_acked() const noexcept { return tx_acked_; }

    /// The MAC's microsecond clock (WDEV 0x000): `now_us() - info.timestamp_us` is the age of a
    /// received frame. It stands while the modem clocks are gated (Adapter::radio_sleep).
    [[nodiscard]] static std::uint32_t now_us() noexcept { return read(mac_hw::time_us); }

    /// After the modem clocks were gated (Adapter::radio_sleep/radio_wake): the RX list again, in
    /// case a descriptor came back while the MAC had no clock.
    void reload_rx() noexcept {
        typename K::Lock lock;
        write(mac_hw::rx_control, read(mac_hw::rx_control) | mac_hw::rx_reload);
    }

    /// Hands every received frame to `on_frame(const RxInfo&, std::span<const std::uint8_t>)`
    /// (802.11 header and body, without FCS) and gives its buffer back to the MAC. Returns the
    /// number of frames.
    template <class F>
    std::size_t receive(F&& on_frame) noexcept {
        std::size_t n = 0;
        // first the libraries' descriptors the MAC still filled after take_over(); once the own
        // list has a frame, the MAC is past them
        while (adopted_head_ < adopted_count_) {
            Descriptor& d = *adopted_[adopted_head_];
            const std::uint32_t w0 = load(d.word0);
            if (!mac_format::rx_filled(w0)) {
                if (mac_format::rx_filled(load(rx_desc_[head_].word0))) {
                    adopted_head_ = adopted_count_;
                }
                break;
            }
            deliver(reinterpret_cast<const std::uint8_t*>(load(d.buffer)), w0 & 0xFFFu, on_frame);
            ++adopted_head_;
            ++n;
        }
        while (true) {
            Descriptor& d = rx_desc_[head_];
            const std::uint32_t w0 = load(d.word0);
            // The MAC marks a filled descriptor with end of frame and its length; it leaves the
            // owner bit set (board, 2026-12-14; the libraries test only bit 30 as well).
            if (!mac_format::rx_filled(w0)) {
                break;
            }
            deliver(rx_buffer_[head_].data(), mac_hw::buffer_bytes, on_frame);
            give_back(head_);
            head_ = head_ + 1 == RxBuffers ? 0 : head_ + 1;
            ++n;
        }
        return n;
    }

    /// Waits for interrupt events (datapath_event bits) up to `timeout` ticks.
    std::uint32_t wait(rtos::Tick timeout) noexcept { return kernel_->notify_wait(slot_, timeout).value_or(0); }

private:
    struct Descriptor {
        std::uint32_t word0;
        std::uint32_t buffer;
        std::uint32_t next;
    };

    // An empty RX descriptor as the libraries hand it to the MAC: owner, length = size = buffer
    static constexpr std::uint32_t rx_ready = mac_format::rx_ready(mac_hw::buffer_bytes);

    static std::uint32_t address(const void* p) noexcept {
        return static_cast<std::uint32_t>(reinterpret_cast<std::uintptr_t>(p));
    }
    static std::uint32_t read(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }
    static void write(std::uintptr_t a, std::uint32_t v) noexcept { *reinterpret_cast<volatile std::uint32_t*>(a) = v; }
    static std::uint32_t load(const std::uint32_t& w) noexcept { return *static_cast<const volatile std::uint32_t*>(&w); }
    static void store(std::uint32_t& w, std::uint32_t v) noexcept { *static_cast<volatile std::uint32_t*>(&w) = v; }

    /// Hands the frame in a filled buffer (RX header, frame, FCS) of `buffer_bytes` to on_frame.
    template <class F>
    void deliver(const std::uint8_t* buffer, std::size_t buffer_bytes, F& on_frame) noexcept {
        const auto* header = reinterpret_cast<const volatile std::uint32_t*>(buffer);
        std::array<std::uint32_t, mac_hw::rx_header / 4> words;
        for (std::size_t i = 0; i < words.size(); ++i) {
            words[i] = header[i];
        }
        const RxInfo info = mac_format::parse_rx_header(words);
        ++rx_stats_.by_state[info.rx_state];
        if (const std::size_t bytes = mac_format::rx_frame_bytes(info, buffer_bytes); bytes != 0) {
            ++rx_stats_.delivered;
            on_frame(info, std::span<const std::uint8_t>(buffer + mac_hw::rx_header, bytes));
        } else {
            ++rx_stats_.dropped;
            rx_stats_.last_dropped = info;
        }
    }

    /// Puts descriptor i back at the end of the list (as the libraries' wDev_AppendRxBlocks does:
    /// append, then reload).
    void give_back(std::size_t i) noexcept {
        Descriptor& d = rx_desc_[i];
        store(d.next, 0);
        store(d.word0, rx_ready);
        typename K::Lock lock;
        store(rx_desc_[tail_].next, address(&d));
        tail_ = i;
        write(mac_hw::rx_control, read(mac_hw::rx_control) | mac_hw::rx_reload);
    }

    static void on_interrupt() noexcept {
        Datapath* self = instance_;
        const std::uint32_t status = read(mac_hw::int_status);
        write(mac_hw::int_clear, status);
        self->interrupts_ = self->interrupts_ + 1;
        std::uint32_t events = status & mac_hw::irq_rx;
        if ((status & (mac_hw::irq_tx_collision | mac_hw::irq_tx_timeout)) != 0) {
            // the libraries' lmacProcessCollisions_task / lmacProcessTxTimeout: the queue bits in
            // MAC 0xCA8 (10..0 collision, 23..16 timeout), stop the queue, clear the bits. Not seen
            // with the own TX settings (no lifetime, MAC 0xD04); the frame counts as an error.
            const std::uint32_t fail = read(mac_hw::txq_fail) & mac_hw::txq_fail_mask;
            if ((fail & mac_hw::txq_fail_queue0) != 0) {
                write(mac_hw::tx_slot0, read(mac_hw::tx_slot0) & ~mac_hw::tx_start);
            }
            write(mac_hw::txq_fail_clear, (read(mac_hw::txq_fail_clear) & ~mac_hw::txq_fail_mask) | fail);
            if ((fail & mac_hw::txq_fail_queue0) != 0 && self->tx_busy_.load(std::memory_order_relaxed)) {
                self->tx_stats_.errors = self->tx_stats_.errors + 1;
                self->tx_busy_.store(false, std::memory_order_release);
                events |= mac_hw::irq_tx_done;
            }
        }
        if ((status & mac_hw::irq_tx_done) != 0) {
            write(mac_hw::txq_clear, read(mac_hw::txq_done));
            const std::uint32_t result = (read(mac_hw::tx_status0) >> mac_hw::tx_result_shift) & mac_hw::tx_result_mask;
            if (result == mac_hw::tx_result_ack_timeout && self->tx_retry_ok_ && self->tx_tries_ < max_tx_tries) {
                // the MAC does not retry by itself (the libraries do it in lmacProcessAckTimeout):
                // the same frame again with the Retry bit (IEEE 802.11-2020 9.2.4.1.6)
                self->tx_buffer_[1] = static_cast<std::uint8_t>(self->tx_buffer_[1] | 0x08);
                self->tx_tries_ = static_cast<std::uint8_t>(self->tx_tries_ + 1);
                self->tx_stats_.retries = self->tx_stats_.retries + 1;
                write(mac_hw::tx_slot0, self->tx_queued_);
                write(mac_hw::tx_slot0, self->tx_queued_ | mac_hw::tx_start);
            } else {
                self->tx_acked_ = result == 0;
                if (result == 0) {
                    self->tx_stats_.acknowledged = self->tx_stats_.acknowledged + 1;
                } else if (result == mac_hw::tx_result_ack_timeout) {
                    self->tx_stats_.lost = self->tx_stats_.lost + 1;
                } else {
                    self->tx_stats_.errors = self->tx_stats_.errors + 1;
                }
                self->tx_busy_.store(false, std::memory_order_release);
                events |= mac_hw::irq_tx_done;
            }
        }
        if (events != 0) {
            self->kernel_->notify_from_isr(*self->owner_, self->slot_, events);
        }
    }

    alignas(4) std::array<Descriptor, RxBuffers> rx_desc_{};
    alignas(4) std::array<std::array<std::uint8_t, mac_hw::buffer_bytes>, RxBuffers> rx_buffer_{};
    alignas(4) Descriptor tx_desc_{};
    alignas(4) std::array<std::uint8_t, mac_hw::buffer_bytes> tx_buffer_{};
    std::size_t head_ = 0;
    std::size_t tail_ = 0;
    std::array<Descriptor*, 32> adopted_{};  // the libraries' list holds fewer (board: 4 free)
    std::size_t adopted_count_ = 0;
    std::size_t adopted_head_ = 0;
    std::atomic<bool> tx_busy_{false};
    std::uint32_t tx_queued_ = 0;  // slot value of the frame on the air
    bool tx_retry_ok_ = false;     // unicast: an ACK is expected, a timeout is retried
    volatile bool tx_acked_ = false;  // the last frame's result (the interrupt writes it)
    volatile std::uint8_t tx_tries_ = 0;
    volatile TxStats tx_stats_{};
    RxStats rx_stats_{};  // only the owner thread (receive()) writes it
    volatile std::uint32_t interrupts_ = 0;
    K* kernel_ = nullptr;
    typename K::Thread* owner_ = nullptr;
    std::size_t slot_ = 0;
    static inline Datapath* instance_ = nullptr;
};

}  // namespace rtos::port::esp32s3::wifi
