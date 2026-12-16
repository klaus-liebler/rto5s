// SPDX-License-Identifier: MIT
//
// The Wi-Fi station as a NetDriver: Ethernet frames between rto5s' network stack and Espressif's
// Wi-Fi libraries (ESP-IDF v6.0 esp_private/wifi.h, as esp_wifi/src/wifi_netif.c uses them).
//
//   * receive: the libraries hand every frame for the station to one registered callback
//     (esp_wifi_internal_reg_rxcb), in the Wi-Fi task. The callback only queues the library's
//     buffer (pointer, length, owner `eb`) in a single-producer/single-consumer ring and calls the
//     application's wake function; receive(), in the network thread, copies the frame into a
//     packet buffer and gives the library's buffer back (esp_wifi_internal_free_rx_buffer). The
//     packet pool is thus touched by the network thread only, and a full pool leaves frames in the
//     ring (back pressure) instead of losing them. A full ring drops the frame at once. The ring
//     holds fewer frames than the libraries have RX buffers (dynamic_rx_buf_num): a network
//     thread that stalls would otherwise keep every buffer, the libraries could no longer receive
//     beacons and the access point is lost (beacon timeout, reason 200; seen on the board with a
//     ring of 32 = dynamic_rx_buf_num, board self-test "link survives a stalled network thread").
//   * transmit: esp_wifi_internal_tx copies the frame into a library buffer (the call wifi_netif.c
//     makes without PSRAM), so the packet reference is released on return. ESP_ERR_NO_MEM is the
//     only "try again" (false); every other error drops the frame, as a cable would.
//   * link: up between WIFI_EVENT_STA_CONNECTED and WIFI_EVENT_STA_DISCONNECTED (on_event, called
//     from the application's event handler); the libraries reject frames while it is down.
//
// One station per firmware: the libraries' RX callback carries no context.
#pragma once

#include <array>
#include <atomic>
#include <contracts>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "rtos/net/address.hpp"
#include "rtos/net/packet.hpp"

namespace rtos::port::esp32s3::wifi {

extern "C" {
// esp_private/wifi.h (wifi_interface_t is an int-sized enum, WIFI_IF_STA = 0)
int esp_wifi_internal_reg_rxcb(int ifx, int (*fn)(void* buffer, std::uint16_t len, void* eb));
int esp_wifi_internal_tx(int ifx, void* buffer, std::uint16_t len);
void esp_wifi_internal_free_rx_buffer(void* eb);
}

inline constexpr int esp_err_no_mem = 0x101;  // ESP_ERR_NO_MEM

/// Station driver. RxSlots: frames the Wi-Fi task may queue ahead of the network thread; fewer
/// than the libraries' dynamic RX buffers (wifi_init_config_t::dynamic_rx_buf_num, 32), so they
/// keep buffers for beacons and management frames (rx_slots_leave_buffers).
template <net::PacketAllocator Pool, std::size_t RxSlots = 16>
class Station {
    static_assert(RxSlots >= 2 && (RxSlots & (RxSlots - 1)) == 0, "RxSlots: a power of two");

public:
    static constexpr int interface = 0;  // WIFI_IF_STA
    static constexpr std::size_t rx_slots = RxSlots;

    /// The ring leaves the libraries at least half of their RX buffers.
    [[nodiscard]] static constexpr bool rx_slots_leave_buffers(std::size_t dynamic_rx_buf_num) noexcept {
        return 2 * RxSlots <= dynamic_rx_buf_num;
    }

    /// Called in the Wi-Fi task after a frame was queued: wake the network thread.
    using Wake = void (*)(void* context) noexcept;

    Station(Pool& pool, const net::MacAddress& mac) noexcept : pool_(pool), mac_(mac) {}
    Station(const Station&) = delete;
    Station& operator=(const Station&) = delete;

    /// Register the RX callback (after esp_wifi_init_internal). false: the libraries refused.
    bool start(Wake wake, void* context) noexcept {
        contract_assert(instance_ == nullptr || instance_ == this);
        wake_ = wake;
        wake_context_ = context;
        instance_ = this;
        return esp_wifi_internal_reg_rxcb(interface, &on_rx) == 0;
    }

    /// The application's event handler passes every WIFI_EVENT id on.
    void on_event(std::int32_t id) noexcept {
        if (id == 4) {  // WIFI_EVENT_STA_CONNECTED
            link_.store(true, std::memory_order_release);
        } else if (id == 5 || id == 3) {  // WIFI_EVENT_STA_DISCONNECTED, WIFI_EVENT_STA_STOP
            link_.store(false, std::memory_order_release);
        }
    }

    [[nodiscard]] net::MacAddress mac() const noexcept { return mac_; }
    [[nodiscard]] bool link_up() const noexcept { return link_.load(std::memory_order_acquire); }

    bool transmit(net::PacketRef frame) noexcept {
        if (!frame || frame->size() > net::PacketBuffer::capacity) {
            return true;  // nothing to send
        }
        if (!link_up()) {
            ++stats_.tx_dropped;
            return true;
        }
        const int r = esp_wifi_internal_tx(interface, frame->data(), static_cast<std::uint16_t>(frame->size()));
        if (r == esp_err_no_mem) {
            ++stats_.tx_busy;
            return false;
        }
        if (r != 0) {
            ++stats_.tx_dropped;
        } else {
            ++stats_.tx_frames;
        }
        return true;
    }

    net::PacketRef receive() noexcept {
        const std::uint32_t tail = tail_.load(std::memory_order_relaxed);
        if (tail == head_.load(std::memory_order_acquire)) {
            return {};
        }
        net::PacketRef p = pool_.allocate(0);
        if (!p) {
            ++stats_.rx_pool_empty;
            return {};  // the frame stays queued until a buffer is free
        }
        const Slot& s = ring_[tail % RxSlots];
        p->append(std::span<const std::byte>(static_cast<const std::byte*>(s.buffer), s.length));
        esp_wifi_internal_free_rx_buffer(s.eb);
        tail_.store(tail + 1, std::memory_order_release);
        ++stats_.rx_frames;
        return p;
    }

    struct Stats {
        std::uint32_t rx_frames = 0;
        std::uint32_t rx_dropped = 0;     ///< ring full or frame too large (Wi-Fi task)
        std::uint32_t rx_pool_empty = 0;  ///< receive() found no packet buffer
        std::uint32_t tx_frames = 0;
        std::uint32_t tx_busy = 0;     ///< ESP_ERR_NO_MEM: the stack retries
        std::uint32_t tx_dropped = 0;  ///< link down or another error
    };
    [[nodiscard]] Stats stats() const noexcept {
        Stats s = stats_;
        s.rx_dropped = rx_dropped_.load(std::memory_order_relaxed);
        return s;
    }

private:
    struct Slot {
        void* buffer;
        std::uint16_t length;
        void* eb;
    };

    /// The libraries' RX callback (Wi-Fi task): queue, never copy.
    static int on_rx(void* buffer, std::uint16_t length, void* eb) {
        Station* self = instance_;
        const std::uint32_t head = self->head_.load(std::memory_order_relaxed);
        if (head - self->tail_.load(std::memory_order_acquire) == RxSlots || length > net::PacketBuffer::capacity) {
            esp_wifi_internal_free_rx_buffer(eb);
            self->rx_dropped_.fetch_add(1, std::memory_order_relaxed);
            return 0;
        }
        self->ring_[head % RxSlots] = {buffer, length, eb};
        self->head_.store(head + 1, std::memory_order_release);
        if (self->wake_ != nullptr) {
            self->wake_(self->wake_context_);
        }
        return 0;  // ESP_OK
    }

    static inline Station* instance_ = nullptr;

    Pool& pool_;
    net::MacAddress mac_;
    Wake wake_ = nullptr;
    void* wake_context_ = nullptr;
    std::atomic<bool> link_{false};
    std::array<Slot, RxSlots> ring_{};
    std::atomic<std::uint32_t> head_{0};  // written by the Wi-Fi task
    std::atomic<std::uint32_t> tail_{0};  // written by the network thread
    std::atomic<std::uint32_t> rx_dropped_{0};
    Stats stats_{};
};

}  // namespace rtos::port::esp32s3::wifi
