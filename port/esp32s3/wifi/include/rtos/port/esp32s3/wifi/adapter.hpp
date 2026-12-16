// SPDX-License-Identifier: MIT
//
// The operating system of the ESP32-S3 Wi-Fi libraries on rto5s: the table wifi_osi_funcs_t
// (osi_funcs.hpp) implemented with rto5s kernel objects - the counterpart of ESP-IDF's
// esp_wifi/esp32s3/esp_adapter.c and esp_coex's common wrappers, whose semantics it follows.
//
//   semaphores        rtos::Semaphore            mutexes        rtos::RecursiveMutex (no inheritance)
//   queues            rtos::MessageQueue (one)   event groups   rtos::EventGroup
//   tasks             kernel threads, stack and control block from the Wi-Fi heap
//   timers (ETSTimer) one timer thread; callbacks run there, like ESP-IDF's esp_timer task
//   malloc/free       rtos::foreign::Heap: one static block for the libraries only (measured)
//   interrupts        CPU interrupt 0 through the interrupt matrix; level 1, kernel-aware
//   NVS               "not found" (nvs_enable = 0: nothing is persisted)
//
// FreeRTOS conventions the libraries rely on: priorities 0..24 with 24 the most urgent (mapped
// below Cfg::base_priority, see priority()), ticks of 1 ms (the rto5s tick), 0xFFFFFFFF = wait
// forever, pdTRUE = 1 / pdFALSE = 0, stack sizes in bytes.
//
// Bind it once in the application: RTOS_ESP32S3_WIFI_BIND(kernel, Config) defines the table
// (g_wifi_osi_funcs), the Wi-Fi interrupt handler and the heap hooks of stubs.cpp.
#pragma once

#include <algorithm>
#include <array>
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <new>
#include <span>
#include <string_view>
#include <type_traits>

#include "rtos/config.hpp"
#include "rtos/foreign/heap.hpp"
#include "rtos/port/esp32s3/chip.hpp"
#include "rtos/port/esp32s3/registers.hpp"
#include "rtos/port/esp32s3/wifi/init_config.hpp"
#include "rtos/port/esp32s3/wifi/mapping.hpp"
#include "rtos/port/esp32s3/wifi/osi_funcs.hpp"
#include "rtos/port/esp32s3/wifi/phy_init_data.hpp"
#include "rtos/port/xtensa/port.hpp"
#include "rtos_board_profile.hpp"  // the build tree's board profile (boards/no_profile: none)
#include "rtos/sync/message_queue.hpp"
#include "rtos/sync/event_group.hpp"
#include "rtos/sync/recursive_mutex.hpp"
#include "rtos/sync/semaphore.hpp"

namespace rtos::port::esp32s3::wifi {

/// What the application decides (example: apps/esp32s3/wifi_init.cpp).
template <class C>
concept AdapterConfig = requires {
    { C::heap_bytes } -> std::convertible_to<std::size_t>;      // the libraries' heap
    { C::base_priority } -> std::convertible_to<std::uint8_t>;  // rto5s priority of FreeRTOS priority 24
    { C::lowest_priority } -> std::convertible_to<std::uint8_t>;  // rto5s priority of FreeRTOS priority 0 and below
    { C::log_level } -> std::convertible_to<unsigned>;          // 0 none .. 5 verbose (esp_log levels)
    { C::max_tx_power_dbm } -> std::convertible_to<unsigned>;   // CONFIG_ESP_PHY_MAX_WIFI_TX_POWER, 10..20
};

/// Hardware the adapter touches (ESP-IDF v6.0 register headers; see each use).
namespace hw {
inline constexpr std::uintptr_t rng_data = 0x6003'507C;           // wdev_reg.h WDEV_RND_REG
inline constexpr std::uintptr_t efuse_mac0 = 0x6000'7000 + 0x44;  // efuse_reg.h EFUSE_RD_MAC_SPI_SYS_0_REG
inline constexpr std::uintptr_t efuse_mac1 = 0x6000'7000 + 0x48;  // EFUSE_RD_MAC_SPI_SYS_1_REG (MAC 47:32 in 15:0)
inline constexpr std::uintptr_t wifi_rst_en = 0x6002'6000 + 0x18; // syscon_reg.h SYSCON_WIFI_RST_EN_REG
inline constexpr std::uint32_t wifimac_rst = 1u << 2;             // SYSTEM_WIFIMAC_RST
inline constexpr std::uintptr_t rtc_slow_clk_cal = 0x6000'8000 + 0x54;  // RTC_CNTL_STORE1_REG (RTC_SLOW_CLK_CAL_REG)
inline constexpr unsigned wifi_cpu_interrupt = 0;  // ETS_WMAC_INUM: level 1 (soc.h)
inline constexpr unsigned wifi_mac_source = 0;     // ETS_WIFI_MAC_INTR_SOURCE (soc/interrupts.h)
// Clock gates and resets of the modem (syscon_reg.h; esp_hal_clock/esp32s3 clk_gate_ll.h)
inline constexpr std::uintptr_t wifi_clk_en = 0x6002'6000 + 0x14;      // SYSCON_WIFI_CLK_EN_REG
inline constexpr std::uint32_t clk_wifi_bt_common = 0x0078'078F;       // SYSTEM_WIFI_CLK_WIFI_BT_COMMON_M
inline constexpr std::uint32_t clk_phy = 0x0040'0000;                  // SYSTEM_WIFI_CLK_PHY_EN_M
inline constexpr std::uint32_t clk_rng = 1u << 15;                     // SYSTEM_WIFI_CLK_RNG_EN
inline constexpr std::uint32_t phy_required_clocks = 0x0078'8F8F;      // PHY_INIT_MODEM_CLOCK_REQUIRED_BITS
// SYSTEM_WIFI_CLK_EN: what ESP-IDF's start-up turns on (esp_system/port/soc/esp32s3/clk.c,
// esp_perip_clk_init); among them bit 11 (Bluetooth baseband), which phy_required_clocks needs
// and no Wi-Fi/PHY clock gate function sets.
inline constexpr std::uint32_t clk_startup = 0x00FB'9FCF;
// SYSTEM_WIFIBB/FE/WIFIMAC/BTBB/BTMAC/RW_BTMAC/RW_BTMAC_REG/BTBB_REG_RST: MODEM_RESET_FIELD_WHEN_PU
inline constexpr std::uint32_t modem_reset_when_pu = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 4) |
                                                     (1u << 9) | (1u << 11) | (1u << 13);
// Power domain of Wi-Fi and Bluetooth (rtc_cntl_reg.h)
inline constexpr std::uintptr_t rtc_dig_pwc = 0x6000'8000 + 0x90;      // RTC_CNTL_DIG_PWC_REG
inline constexpr std::uint32_t wifi_force_pd = 1u << 17;               // RTC_CNTL_WIFI_FORCE_PD
inline constexpr std::uintptr_t rtc_dig_iso = 0x6000'8000 + 0x94;      // RTC_CNTL_DIG_ISO_REG
inline constexpr std::uint32_t wifi_force_iso = 1u << 28;              // RTC_CNTL_WIFI_FORCE_ISO

inline volatile std::uint32_t& reg(std::uintptr_t a) noexcept { return *reinterpret_cast<volatile std::uint32_t*>(a); }
}  // namespace hw

/// libphy (esp_phy/include/esp_private/phy.h, esp_phy_init.h): the parts the adapter drives.
extern "C" {
struct esp_phy_calibration_data_t {
    std::uint8_t version[4];
    std::uint8_t mac[6];
    std::uint8_t opaque[1894];
};
int register_chipv7_phy(const std::uint8_t* init_data, esp_phy_calibration_data_t* cal_data, int cal_mode);
void phy_wakeup_init();
void phy_bbpll_en_usb(bool en);
void phy_close_rf();
void phy_xpd_tsens();
void phy_wifi_enable_set(std::uint8_t enable);
void phy_init_param_set(std::uint8_t param);
std::uint8_t phy_dig_reg_backup(bool backup, std::uint32_t* mem);
void phy_param_track_tot(bool wifi, bool ble_154);
char* get_phy_version_str();
}
inline constexpr int phy_rf_cal_none = 1;  // PHY_RF_CAL_NONE: the stored calibration data (board profile)
inline constexpr int phy_rf_cal_full = 2;  // PHY_RF_CAL_FULL: no stored calibration data (no NVS)
/// The part of esp_phy_calibration_data_t that the PHY fills: version, MAC, phy_param, checksum
/// (phy_storage.cpp: the checksum at 0x2F0).
inline constexpr std::size_t phy_calibration_bytes = 0x2F4;

inline constexpr std::uint32_t osi_blocking = 0xFFFF'FFFF;  // OSI_FUNCS_TIME_BLOCKING
inline constexpr int esp_ok = 0;
inline constexpr int esp_fail = -1;
inline constexpr int esp_err_nvs_not_found = 0x1102;        // ESP_ERR_NVS_NOT_FOUND
inline constexpr int esp_err_nvs_not_initialized = 0x1101;  // ESP_ERR_NVS_NOT_INITIALIZED

/// ROM timer record (esp32s3/rom/ets_sys.h ETSTimer); the libraries own the storage.
struct EtsTimer {
    EtsTimer* next;
    std::uint32_t expire;  // rto5s: kernel tick of the next expiry
    std::uint32_t period;  // ticks, 0 = one-shot
    void (*func)(void*);
    void* arg;
};

template <class K, AdapterConfig Cfg>
class Adapter {
public:
    using Thread = typename K::Thread;
    using Heap = foreign::Heap;

    /// Must run in a thread before esp_wifi_init_internal(): the timer thread.
    static void start(K& kernel) noexcept {
        kernel_ = &kernel;
        static Thread timer_thread;
        alignas(16) static std::array<std::byte, 3072> timer_stack;
        timer_wake_ = new (&timer_wake_storage_) Semaphore<K>(kernel, 0, 1);
        phy_lock_ = new (&phy_lock_storage_) RecursiveMutex<K>(kernel);
        power_domain_on();
        kernel.create_thread(timer_thread, {.name = "wifi-timer",
                                            .entry = &timer_main,
                                            .arg = nullptr,
                                            .stack = timer_stack,
                                            .priority = map_priority(22, Cfg::base_priority, Cfg::lowest_priority)});
    }

    /// The table of osi_funcs.hpp, member by member in its order.
    static constexpr wifi_osi_funcs_t table() noexcept {
        return {
            ._version = osi_version,
            ._env_is_chip = [] { return true; },
            ._set_intr = &set_intr,
            ._clear_intr = [](std::uint32_t, std::uint32_t) {},
            ._set_isr = &set_isr,
            ._ints_on = [](std::uint32_t mask) { xtensa::write_intenable(xtensa::read_intenable() | mask); },
            ._ints_off = [](std::uint32_t mask) { xtensa::write_intenable(xtensa::read_intenable() & ~mask); },
            ._is_from_isr = [] { return K::in_isr(); },
            ._spin_lock_create = [] { return allocate(sizeof(std::uint32_t)); },
            ._spin_lock_delete = &deallocate,
            ._wifi_int_disable = [](void*) { return static_cast<std::uint32_t>(K::PortType::lock()); },
            ._wifi_int_restore = [](void*, std::uint32_t state) { K::PortType::unlock(static_cast<typename K::PortType::LockState>(state)); },
            ._task_yield_from_isr = [] {},  // the *_from_isr services already rescheduled
            ._semphr_create = &semphr_create,
            ._semphr_delete = &destroy<Semaphore<K>>,
            ._semphr_take = &semphr_take,
            ._semphr_give = &semphr_give,
            ._wifi_thread_semphr_get = &thread_semphr_get,
            ._mutex_create = &mutex_create,
            ._recursive_mutex_create = &mutex_create,
            ._mutex_delete = &destroy<RecursiveMutex<K>>,
            ._mutex_lock = [](void* m) -> std::int32_t { return static_cast<RecursiveMutex<K>*>(m)->lock() ? 1 : 0; },
            ._mutex_unlock = [](void* m) -> std::int32_t { return static_cast<RecursiveMutex<K>*>(m)->unlock() ? 1 : 0; },
            // the libraries have one queue (see PpQueue); entries they never call trap
            ._queue_create = [](std::uint32_t, std::uint32_t) -> void* { unused_entry(); },
            ._queue_delete = [](void*) { unused_entry(); },
            ._queue_send = &queue_send,
            ._queue_send_from_isr = &queue_send_from_isr,
            ._queue_send_to_back = &queue_send,
            ._queue_send_to_front = [](void*, void*, std::uint32_t) -> std::int32_t { unused_entry(); },
            ._queue_recv = &queue_recv,
            ._queue_msg_waiting = [](void* q) { return static_cast<std::uint32_t>(queue(q).size()); },
            ._event_group_create = [] { return create<EventGroup<K>>(*kernel_); },
            ._event_group_delete = &destroy<EventGroup<K>>,
            ._event_group_set_bits = [](void* e, std::uint32_t bits) {
                auto& g = *static_cast<EventGroup<K>*>(e);
                return K::in_isr() ? g.set_from_isr(bits) : g.set(bits);
            },
            ._event_group_clear_bits = [](void* e, std::uint32_t bits) { return static_cast<EventGroup<K>*>(e)->clear(bits); },
            ._event_group_wait_bits = [](void* e, std::uint32_t bits, int clear, int all, std::uint32_t t) {
                return static_cast<EventGroup<K>*>(e)->wait(bits, all != 0, clear != 0, ticks(t));
            },
            ._task_create_pinned_to_core = [](void* f, const char* name, std::uint32_t stack, void* p, std::uint32_t prio,
                                              void* handle, std::uint32_t) { return task_create(f, name, stack, p, prio, handle); },
            ._task_create = &task_create,
            ._task_delete = &task_delete,
            ._task_delay = [](std::uint32_t t) { kernel_->sleep(t); },
            ._task_ms_to_tick = [](std::uint32_t ms) { return static_cast<std::int32_t>(ms); },  // 1 ms tick
            ._task_get_current_task = [] { return static_cast<void*>(kernel_->current()); },
            ._task_get_max_priority = [] { return std::int32_t{25}; },  // configMAX_PRIORITIES
            ._malloc = &allocate,
            ._free = &deallocate,
            ._event_post = &event_post,
            ._get_free_heap_size = [] { return static_cast<std::uint32_t>(heap_stats().capacity - heap_stats().used); },
            ._rand = &random32,
            ._dport_access_stall_other_cpu_start_wrap = [] {},
            ._dport_access_stall_other_cpu_end_wrap = [] {},
            ._wifi_apb80m_request = [] {},
            ._wifi_apb80m_release = [] {},
            ._phy_disable = &phy_disable,
            ._phy_enable = &phy_enable,
            ._phy_update_country_info = [](const char*) { return esp_ok; },
            ._read_mac = &read_mac,
            ._timer_arm = [](void* t, std::uint32_t ms, bool repeat) { timer_arm(t, ms, repeat); },
            ._timer_disarm = &timer_disarm,
            ._timer_done = &timer_disarm,
            ._timer_setfn = &timer_setfn,
            ._timer_arm_us = [](void* t, std::uint32_t us, bool repeat) { timer_arm(t, (us + 999) / 1000, repeat); },
            ._wifi_reset_mac = [] {
                hw::reg(hw::wifi_rst_en) = hw::reg(hw::wifi_rst_en) | hw::wifimac_rst;  // periph_ll_reset
                hw::reg(hw::wifi_rst_en) = hw::reg(hw::wifi_rst_en) & ~hw::wifimac_rst;
            },
            ._wifi_clock_enable = [] {},   // SYSTEM_WIFI_CLK_WIFI_EN_M is 0 on the ESP32-S3 (clk_gate_ll.h)
            ._wifi_clock_disable = [] {},
            ._wifi_rtc_enable_iso = [] {},  // only with CONFIG_MAC_BB_PD
            ._wifi_rtc_disable_iso = [] {},
            ._esp_timer_get_time = [] { return static_cast<std::int64_t>(micros()); },
            ._nvs_set_i8 = [](std::uint32_t, const char*, std::int8_t) { return esp_err_nvs_not_initialized; },
            ._nvs_get_i8 = [](std::uint32_t, const char*, std::int8_t*) { return esp_err_nvs_not_found; },
            ._nvs_set_u8 = [](std::uint32_t, const char*, std::uint8_t) { return esp_err_nvs_not_initialized; },
            ._nvs_get_u8 = [](std::uint32_t, const char*, std::uint8_t*) { return esp_err_nvs_not_found; },
            ._nvs_set_u16 = [](std::uint32_t, const char*, std::uint16_t) { return esp_err_nvs_not_initialized; },
            ._nvs_get_u16 = [](std::uint32_t, const char*, std::uint16_t*) { return esp_err_nvs_not_found; },
            ._nvs_open = [](const char*, unsigned, std::uint32_t*) { return esp_err_nvs_not_initialized; },
            ._nvs_close = [](std::uint32_t) {},
            ._nvs_commit = [](std::uint32_t) { return esp_err_nvs_not_initialized; },
            ._nvs_set_blob = [](std::uint32_t, const char*, const void*, std::size_t) { return esp_err_nvs_not_initialized; },
            ._nvs_get_blob = [](std::uint32_t, const char*, void*, std::size_t*) { return esp_err_nvs_not_found; },
            ._nvs_erase_key = [](std::uint32_t, const char*) { return esp_err_nvs_not_initialized; },
            ._get_random = [](std::uint8_t* buf, std::size_t len) {
                fill_random(buf, len);
                return 0;
            },
            ._get_time = [](void* t) {  // struct os_time { os_time_t sec; suseconds_t usec; } (long, long)
                const std::uint64_t us = micros();
                static_cast<long*>(t)[0] = static_cast<long>(us / 1'000'000);
                static_cast<long*>(t)[1] = static_cast<long>(us % 1'000'000);
                return 0;
            },
            ._random = [] { return static_cast<unsigned long>(random32()); },
            ._slowclk_cal_get = [] {
                const std::uint32_t cal = hw::reg(hw::rtc_slow_clk_cal);
                return cal != 0 ? cal : nominal_slowclk_cal;
            },
            ._log_write = &log_write,
            ._log_writev = &log_writev,
            ._log_timestamp = [] { return static_cast<std::uint32_t>(micros() / 1000); },
            ._malloc_internal = &allocate,
            ._realloc_internal = &reallocate,
            ._calloc_internal = &allocate_zeroed,
            ._zalloc_internal = [](std::size_t n) { return allocate_zeroed(1, n); },
            ._wifi_malloc = &allocate,
            ._wifi_realloc = &reallocate,
            ._wifi_calloc = &allocate_zeroed,
            ._wifi_zalloc = [](std::size_t n) { return allocate_zeroed(1, n); },
            ._wifi_create_queue = [](int len, int size) { return wifi_queue_create(len, size); },
            ._wifi_delete_queue = &wifi_queue_delete,
            // Coexistence: no Bluetooth yet, the coexistence library is not initialised (the
            // values of esp_adapter.c without CONFIG_SW_COEXIST_ENABLE).
            ._coex_init = [] { return 0; },
            ._coex_deinit = [] {},
            ._coex_enable = [] { return 0; },
            ._coex_disable = [] {},
            ._coex_status_get = [] { return std::uint32_t{0}; },
            ._coex_condition_set = nullptr,
            ._coex_wifi_request = [](std::uint32_t, std::uint32_t, std::uint32_t) { return 0; },
            ._coex_wifi_release = [](std::uint32_t) { return 0; },
            ._coex_wifi_channel_set = [](std::uint8_t, std::uint8_t) { return 0; },
            ._coex_event_duration_get = [](std::uint32_t, std::uint32_t* d) {
                *d = 0;
                return 0;
            },
            ._coex_pti_get = [](std::uint32_t, std::uint8_t* pti) {
                *pti = 0;
                return 0;
            },
            ._coex_schm_status_bit_clear = [](std::uint32_t, std::uint32_t) {},
            ._coex_schm_status_bit_set = [](std::uint32_t, std::uint32_t) {},
            ._coex_schm_interval_set = [](std::uint32_t) { return 0; },
            ._coex_schm_interval_get = [] { return std::uint32_t{0}; },
            ._coex_schm_curr_period_get = [] { return std::uint8_t{0}; },
            ._coex_schm_curr_phase_get = [] { return static_cast<void*>(nullptr); },
            ._coex_schm_process_restart = [] { return 0; },
            ._coex_schm_register_cb = [](int, int (*)(int)) { return 0; },
            ._coex_register_start_cb = [](int (*)()) { return 0; },
            ._coex_schm_flexible_period_set = [](std::uint8_t) { return 0; },
            ._coex_schm_flexible_period_get = [] { return std::uint8_t{1}; },
            ._coex_schm_get_phase_by_idx = [](int) { return static_cast<void*>(nullptr); },
            ._magic = static_cast<std::int32_t>(osi_magic),
        };
    }

    /// The Wi-Fi CPU interrupt (level 1): the handler the libraries registered with _set_isr.
    static void on_interrupt() noexcept {
        if (observer_ != nullptr) {
            observer_();
        }
        if (handler_ != nullptr) {
            handler_();
        } else if (isr_ != nullptr) {
            isr_(isr_arg_);
        }
    }

    static Heap::Stats heap_stats() noexcept {
        typename K::Lock lock;
        return heap().stats();
    }

    // Heap entry points (also free() for the libraries, stubs.cpp)
    static void* allocate(std::size_t n) noexcept {
        typename K::Lock lock;
        return heap().allocate(n);
    }
    static void* allocate_zeroed(std::size_t n, std::size_t size) noexcept {
        typename K::Lock lock;
        return heap().allocate_zeroed(n, size);
    }
    static void* reallocate(void* p, std::size_t n) noexcept {
        typename K::Lock lock;
        return heap().reallocate(p, n);
    }
    static void deallocate(void* p) noexcept {
        typename K::Lock lock;
        heap().free(p);
    }

    /// free() of the libraries: false if the block is not the heap's (stubs.cpp).
    static bool release(void* p) noexcept {
        typename K::Lock lock;
        if (p == nullptr || !heap().owns(p)) {
            return p == nullptr;
        }
        heap().free(p);
        return true;
    }

    /// Where the libraries' events go (esp_event_post): the application sets it.
    using EventHandler = void (*)(const char* base, std::int32_t id, const void* data, std::size_t size);
    static void set_event_handler(EventHandler h) noexcept { event_handler_ = h; }

    /// Called in the Wi-Fi interrupt before the libraries' handler: for reading the interrupt
    /// status the libraries are about to handle (apps/esp32s3/wifi_probe.cpp, docs/esp32s3-wifi-hw).
    using InterruptObserver = void (*)() noexcept;
    static void set_interrupt_observer(InterruptObserver o) noexcept { observer_ = o; }

    /// Takes the Wi-Fi interrupt from the libraries: `h` runs instead of their handler
    /// (datapath.hpp, phase 1 of docs/esp32s3-wifi-open.md); nullptr gives it back.
    static void set_interrupt_handler(InterruptObserver h) noexcept {
        handler_ = h;
        if (h != nullptr) {  // without the libraries nobody else enables it (_ints_on)
            xtensa::write_intenable(xtensa::read_intenable() | (1u << hw::wifi_cpu_interrupt));
        }
    }

    /// The efuse MAC address of `type` (0 station, 1 SoftAP; esp_read_mac).
    static std::array<std::uint8_t, 6> mac_address(unsigned type) noexcept {
        std::array<std::uint8_t, 6> m{};
        (void)read_mac(m.data(), type);
        return m;
    }

    /// Starts the radio without esp_wifi_init/esp_wifi_start (docs/esp32s3-wifi-open.md, phase 3):
    /// the PHY (libphy until phase 4, as the libraries' esp_phy_enable), the MAC reset
    /// (wifi_reset_mac) and the Wi-Fi MAC interrupt's route to CPU interrupt 0 (the libraries'
    /// _set_intr). Then mac_init::start() and Datapath::take_over(). After start().
    /// The calibration data of the last start (esp32s3_phy_cal prints them for the board profile).
    static std::span<const std::uint8_t> phy_calibration() noexcept {
        return {reinterpret_cast<const std::uint8_t*>(&phy_cal_data_), phy_calibration_bytes};
    }

    /// Whether the PHY started from the board profile's calibration data (no calibration).
    static bool phy_from_profile() noexcept { return phy_from_profile_; }

    /// Modem sleep of the station's power save (rtos/wifi/link.hpp), as ESP-IDF's esp_phy_disable
    /// for it: the PHY's digital registers saved, the RF closed (phy_close_rf), the Wi-Fi/BT
    /// common modem clocks gated - the MAC keeps its state but neither receives nor counts. The
    /// temperature sensor stays on (esp_phy_disable powers it down with phy_xpd_tsens; the
    /// application may read it). The caller makes sure no frame is on the air. Returns the
    /// microseconds it took.
    static std::uint32_t radio_sleep() noexcept {
        const std::uint64_t t0 = micros();
        phy_lock_->lock();
        phy_wifi_enable_set(0);
        phy_on_ = false;
        timer_disarm(&pll_timer_);
        (void)phy_dig_reg_backup(true, phy_dig_regs_.data());  // phy_digital_regs_store
        phy_close_rf();
        if constexpr (gate_modem_clocks) {
            clear_bits(hw::wifi_clk_en, hw::clk_wifi_bt_common);  // esp_phy_common_clock_disable
        }
        phy_lock_->unlock();
        return static_cast<std::uint32_t>(micros() - t0);
    }
    /// The radio back from radio_sleep (esp_phy_enable after a modem sleep): clocks, the PHY's
    /// wake-up (phy_wakeup_init), its digital registers, the PLL tracking when its period is due.
    static std::uint32_t radio_wake() noexcept {
        const std::uint64_t t0 = micros();
        phy_lock_->lock();
        set_bits(hw::wifi_clk_en, hw::clk_wifi_bt_common);
        set_bits(hw::wifi_clk_en, hw::clk_phy | hw::clk_rng);
        phy_wakeup_init();
        (void)phy_dig_reg_backup(false, phy_dig_regs_.data());  // phy_digital_regs_load
        phy_track_pll_start();
        phy_on_ = true;
        phy_track_pll(false);
        phy_wifi_enable_set(1);
        phy_lock_->unlock();
        return static_cast<std::uint32_t>(micros() - t0);
    }
    /// Whether radio_sleep gates the modem clocks (Config::modem_sleep_gates_clocks, default true).
    static constexpr bool gate_modem_clocks = [] {
        if constexpr (requires { Cfg::modem_sleep_gates_clocks; }) {
            return static_cast<bool>(Cfg::modem_sleep_gates_clocks);
        } else {
            return true;
        }
    }();

    static void start_radio() noexcept {
        // as the libraries: esp_wifi_init's PHY on (the full calibration) and off at its end,
        // esp_wifi_start's PHY on (phy_wakeup_init: the RX/AGC settings of the wake-up path,
        // rx_11b_opt, noise_floor_auto_set; QEMU trace 2026-12-14)
        phy_enable();
        phy_disable();
        phy_enable();
        hw::reg(hw::wifi_rst_en) = hw::reg(hw::wifi_rst_en) | hw::wifimac_rst;
        hw::reg(hw::wifi_rst_en) = hw::reg(hw::wifi_rst_en) & ~hw::wifimac_rst;
        intmatrix::map(hw::wifi_mac_source) = hw::wifi_cpu_interrupt;
    }

private:
    static Heap& heap() noexcept {
        alignas(8) static std::array<std::byte, Cfg::heap_bytes> memory;
        static Heap h{memory};
        return h;
    }

    template <class T, class... A>
    static void* create(A&&... a) noexcept {
        void* p = allocate(sizeof(T));
        return p != nullptr ? new (p) T(static_cast<A&&>(a)...) : nullptr;
    }
    template <class T>
    static void destroy(void* p) noexcept {
        if (p != nullptr) {
            static_cast<T*>(p)->~T();
            deallocate(p);
        }
    }

    static Tick ticks(std::uint32_t t) noexcept { return t == osi_blocking ? wait_forever : t; }

    // ---- interrupts --------------------------------------------------------------------------
    static void set_intr(std::int32_t, std::uint32_t source, std::uint32_t cpu_int, std::int32_t) {
        contract_assert(cpu_int == hw::wifi_cpu_interrupt);
        intmatrix::map(source) = cpu_int;  // esp_rom_route_intr_matrix
    }
    static void set_isr(std::int32_t n, void* f, void* arg) {
        contract_assert(n == static_cast<std::int32_t>(hw::wifi_cpu_interrupt));
        typename K::Lock lock;
        isr_ = reinterpret_cast<void (*)(void*)>(f);
        isr_arg_ = arg;
    }

    // ---- semaphores, mutexes -----------------------------------------------------------------
    static void* semphr_create(std::uint32_t max, std::uint32_t init) { return create<Semaphore<K>>(*kernel_, init, max); }
    static std::int32_t semphr_take(void* s, std::uint32_t t) {
        return static_cast<Semaphore<K>*>(s)->take(ticks(t)) ? 1 : 0;
    }
    static std::int32_t semphr_give(void* s) {
        auto& sem = *static_cast<Semaphore<K>*>(s);
        return (K::in_isr() ? sem.give_from_isr() : sem.give()) ? 1 : 0;
    }
    static void* mutex_create() { return create<RecursiveMutex<K>>(*kernel_); }

    /// One binary semaphore per thread that asks (the libraries' synchronous calls).
    static void* thread_semphr_get() {
        Thread* self = kernel_->current();
        for (auto& e : thread_sems_) {
            if (e.thread == self) {
                return e.sem;
            }
        }
        void* sem = semphr_create(1, 0);
        typename K::Lock lock;
        for (auto& e : thread_sems_) {
            if (e.thread == nullptr) {
                e = {self, sem};
                return sem;
            }
        }
        return nullptr;  // more threads than slots
    }

    // ---- queues -------------------------------------------------------------------------------
    // The libraries create exactly one queue, with constant arguments: pp_create_task (libpp)
    // calls _wifi_create_queue(200, 8), the event queue of the Wi-Fi task. pp_post (ROM) sends to
    // it (_queue_send, _queue_send_from_isr), ppTask receives (_queue_recv, _queue_msg_waiting).
    // No other code of the linked libraries or of the ROM functions they use reaches
    // _queue_create, _queue_delete or _queue_send_to_front (data flow from g_osi_funcs_p through
    // every function, ESP-IDF v6.0 libraries and ROM esp32s3_rev0). So the queue is a
    // MessageQueue of 8-byte items with static storage; the creation checks the arguments.
    static constexpr std::size_t pp_queue_length = 200;
    struct PpEvent {
        std::array<std::byte, 8> bytes;
    };
    using PpQueue = MessageQueue<K, PpEvent, pp_queue_length>;

    [[noreturn]] static void unused_entry() noexcept {
        contract_assert(false);  // an OS table entry the libraries were analysed not to call
        __builtin_trap();
    }
    static PpQueue& queue(void* q) noexcept {
        contract_assert(q == pp_queue_);
        return *static_cast<PpQueue*>(q);
    }
    static PpEvent event_from(const void* item) noexcept {
        PpEvent e;
        std::memcpy(e.bytes.data(), item, e.bytes.size());
        return e;
    }
    static std::int32_t queue_send(void* q, void* item, std::uint32_t t) {
        return queue(q).send(event_from(item), ticks(t)) ? 1 : 0;
    }
    static std::int32_t queue_send_from_isr(void* q, void* item, void* woken) {
        if (woken != nullptr) {
            *static_cast<std::int32_t*>(woken) = 0;  // the kernel already pended the switch
        }
        return queue(q).try_send_from_isr(event_from(item)) ? 1 : 0;
    }
    static std::int32_t queue_recv(void* q, void* item, std::uint32_t t) {
        const auto e = K::in_isr() ? queue(q).try_receive_from_isr() : queue(q).receive(ticks(t));
        if (!e) {
            return 0;
        }
        std::memcpy(item, e->bytes.data(), e->bytes.size());
        return 1;
    }
    /// wifi_static_queue_t { void* handle; void* storage; }: the libraries read `handle`.
    static void* wifi_queue_create(int len, int size) {
        contract_assert(len == static_cast<int>(pp_queue_length) && size == static_cast<int>(sizeof(PpEvent)));
        typename K::Lock lock;
        contract_assert(pp_queue_ == nullptr);  // one at a time
        pp_queue_ = new (&pp_queue_storage_) PpQueue(*kernel_);
        pp_queue_handle_ = {pp_queue_, nullptr};
        return pp_queue_handle_.data();
    }
    static void wifi_queue_delete(void* w) {
        if (w != nullptr) {
            contract_assert(w == pp_queue_handle_.data());
            typename K::Lock lock;
            pp_queue_->~PpQueue();
            pp_queue_ = nullptr;
        }
    }

    // ---- tasks ---------------------------------------------------------------------------------
    struct Task {
        Thread tcb;
        void (*entry)(void*);
        void* arg;
    };
    static std::int32_t task_create(void* f, const char* name, std::uint32_t stack_bytes, void* p, std::uint32_t prio,
                                    void* handle) {
        auto* task = static_cast<Task*>(create<Task>());
        auto* stack = static_cast<std::byte*>(allocate((stack_bytes + 15) & ~15u));
        if (task == nullptr || stack == nullptr) {
            destroy<Task>(task);
            deallocate(stack);
            return 0;
        }
        task->entry = reinterpret_cast<void (*)(void*)>(f);
        task->arg = p;
        kernel_->create_thread(task->tcb, {.name = name,
                                           .entry = task->entry,
                                           .arg = p,
                                           .stack = std::span(stack, (stack_bytes + 15) & ~15u),
                                           .priority = map_priority(prio, Cfg::base_priority, Cfg::lowest_priority)});
        if (handle != nullptr) {
            *static_cast<void**>(handle) = &task->tcb;
        }
        return 1;
    }
    /// The kernel registers threads for good: a deleted task is suspended (the libraries delete
    /// their task only in esp_wifi_deinit; its memory stays).
    static void task_delete(void* handle) {
        Thread* t = handle != nullptr ? static_cast<Thread*>(handle) : kernel_->current();
        (void)kernel_->suspend(*t);
    }

    // ---- timers ----------------------------------------------------------------------------------
    static bool timer_linked_locked(EtsTimer* t) noexcept {
        for (EtsTimer* p = timers_; p != nullptr; p = p->next) {
            if (p == t) {
                return true;
            }
        }
        return false;
    }
    static void timer_unlink_locked(EtsTimer* t) noexcept {
        for (EtsTimer** p = &timers_; *p != nullptr; p = &(*p)->next) {
            if (*p == t) {
                *p = t->next;
                t->next = nullptr;
                return;
            }
        }
    }
    static void timer_arm(void* timer, std::uint32_t ticks_, bool repeat) {
        auto* t = static_cast<EtsTimer*>(timer);
        const std::uint32_t n = std::max<std::uint32_t>(ticks_, 1);
        {
            typename K::Lock lock;
            timer_unlink_locked(t);
            t->expire = kernel_->now() + n;
            t->period = repeat ? n : 0;
            t->next = timers_;
            timers_ = t;
        }
        (void)timer_wake_->give();
    }
    static void timer_disarm(void* timer) {
        typename K::Lock lock;
        timer_unlink_locked(static_cast<EtsTimer*>(timer));
    }
    static void timer_setfn(void* timer, void* f, void* arg) {
        auto* t = static_cast<EtsTimer*>(timer);
        typename K::Lock lock;
        if (!timer_linked_locked(t)) {
            t->next = nullptr;  // a fresh record may hold anything
        }
        t->func = reinterpret_cast<void (*)(void*)>(f);
        t->arg = arg;
    }
    static void timer_main(void*) {
        for (;;) {
            EtsTimer* due = nullptr;
            Tick wait = wait_forever;
            {
                typename K::Lock lock;
                const Tick now = kernel_->now();
                for (EtsTimer* t = timers_; t != nullptr; t = t->next) {
                    if (reached(now, t->expire)) {
                        due = t;
                        break;
                    }
                    wait = std::min<Tick>(wait, t->expire - now);
                }
                if (due != nullptr) {
                    timer_unlink_locked(due);
                    if (due->period != 0) {  // re-arm before the callback: it may disarm
                        due->expire += due->period;
                        due->next = timers_;
                        timers_ = due;
                    }
                }
            }
            if (due != nullptr) {
                due->func(due->arg);
                continue;
            }
            (void)timer_wake_->take(wait);
        }
    }
    static bool reached(Tick now, Tick deadline) noexcept { return static_cast<std::int32_t>(now - deadline) >= 0; }

    // ---- time, randomness, MAC -------------------------------------------------------------------
    static std::uint64_t micros() noexcept {
        typename K::Lock lock;
        return micros_locked();
    }
    static std::uint64_t micros_locked() noexcept {
        systimer::UNIT0_OP::write(systimer::unit0_update);
        while ((systimer::UNIT0_OP::read() & systimer::unit0_value_valid) == 0) {
        }
        const std::uint64_t count = (static_cast<std::uint64_t>(systimer::UNIT0_VALUE_HI::read() & 0xFFFFF) << 32) |
                                    systimer::UNIT0_VALUE_LO::read();
        return count / (systimer::hz / 1'000'000);
    }
    static std::uint32_t random32() noexcept { return hw::reg(hw::rng_data); }
    static void fill_random(std::uint8_t* buf, std::size_t len) noexcept {
        for (std::size_t i = 0; i < len; i += 4) {
            const std::uint32_t r = random32();
            std::memcpy(buf + i, &r, std::min<std::size_t>(4, len - i));
        }
    }
    static int read_mac(std::uint8_t* mac, unsigned type) {
        if (type > 3) {
            return esp_fail;
        }
        const auto m = mac_from_efuse(hw::reg(hw::efuse_mac0), hw::reg(hw::efuse_mac1), type);
        std::memcpy(mac, m.data(), m.size());
        return esp_ok;
    }

    // ---- PHY: esp_phy/src/phy_init.c esp_phy_enable/esp_phy_disable for the Wi-Fi modem alone ---
    // (no Bluetooth: no modem reference counting; no NVS: a full calibration at the first enable;
    // no antenna diversity GPIOs: phy_ant_update never needed).
    static void set_bits(std::uintptr_t a, std::uint32_t m) noexcept { hw::reg(a) = hw::reg(a) | m; }
    static void clear_bits(std::uintptr_t a, std::uint32_t m) noexcept { hw::reg(a) = hw::reg(a) & ~m; }

    /// The modem clocks of ESP-IDF's start-up, then esp_wifi_bt_power_domain_on
    /// (SOC_PM_MODEM_PD_BY_SW): before esp_wifi_init_internal.
    static void power_domain_on() noexcept {
        typename K::Lock lock;
        set_bits(hw::wifi_clk_en, hw::clk_startup);
        clear_bits(hw::rtc_dig_pwc, hw::wifi_force_pd);
        busy_wait_us(10);
        set_bits(hw::wifi_clk_en, hw::clk_wifi_bt_common);
        set_bits(hw::wifi_rst_en, hw::modem_reset_when_pu);  // modem reset at power-up
        clear_bits(hw::wifi_rst_en, hw::modem_reset_when_pu);
        clear_bits(hw::rtc_dig_iso, hw::wifi_force_iso);
        clear_bits(hw::wifi_clk_en, hw::clk_wifi_bt_common);
    }
    static void busy_wait_us(std::uint32_t us) noexcept {
        const std::uint64_t end = micros_locked() + us;
        while (micros_locked() < end) {
        }
    }

    static void phy_enable() {
        phy_lock_->lock();
        set_bits(hw::wifi_clk_en, hw::clk_wifi_bt_common);    // esp_phy_common_clock_enable
        set_bits(hw::wifi_clk_en, hw::clk_phy | hw::clk_rng);  // phy_module_enable (Wi-Fi: no bit)
        contract_assert((hw::reg(hw::wifi_clk_en) & hw::phy_required_clocks) == hw::phy_required_clocks);
        if (!phy_calibrated_) {
            log_write(3, "phy_init", "phy_version %s", get_phy_version_str());
            phy_init_param_set(1);  // SOC_PHY_COMBO_MODULE
            static constexpr auto init_data = phy_init_data<Cfg::max_tx_power_dbm>();
            // With the board profile's calibration data of this chip (their MAC is the chip's: the
            // PHY's checksum does not cover the chip, esp_phy compares the MAC itself) the PHY starts
            // from them without calibrating; register_chipv7_phy still calibrates when their
            // version or checksum does not fit (it returns 1 then). Another chip: calibration.
            constexpr auto& stored = rtos::board_profile::esp32s3_phy_calibration;
            static_assert(stored.size() == 0 || stored.size() == phy_calibration_bytes);
            phy_cal_data_ = {};
            (void)read_mac(phy_cal_data_.mac, 0);
            int cal_mode = phy_rf_cal_full;
            if constexpr (stored.size() != 0) {
                if (std::memcmp(stored.data() + offsetof(esp_phy_calibration_data_t, mac), phy_cal_data_.mac,
                                sizeof phy_cal_data_.mac) == 0) {
                    std::memcpy(&phy_cal_data_, stored.data(), stored.size());
                    cal_mode = phy_rf_cal_none;
                } else {
                    log_write(2, "phy_init", "board profile %s is of another chip: calibrating", rtos::board_profile::id.data());
                }
            }
            // Without this the PHY's initialization switches the USB PHY off (it can lower the
            // Wi-Fi performance): the USB-Serial-JTAG (debugger, console) disappears from the host
            // as soon as the radio starts. ESP-IDF keeps it on by default on the ESP32-S3
            // (CONFIG_ESP_PHY_ENABLE_USB, esp_phy/src/phy_init.c); Cfg::keep_usb_phy = false turns
            // it off.
            if constexpr (requires { Cfg::keep_usb_phy; }) {
                phy_bbpll_en_usb(Cfg::keep_usb_phy);
            } else {
                phy_bbpll_en_usb(true);
            }
            const int replaced = register_chipv7_phy(init_data.data(), &phy_cal_data_, cal_mode);
            phy_from_profile_ = cal_mode == phy_rf_cal_none && replaced == 0;
            if (cal_mode == phy_rf_cal_none) {  // id: a string literal, null-terminated
                log_write(replaced != 0 ? 2 : 3, "phy_init", replaced != 0 ? "calibration data of board profile %s rejected: calibrated"
                                                                           : "calibration data of board profile %s",
                          rtos::board_profile::id.data());
            }
            phy_calibrated_ = true;
        } else {
            phy_wakeup_init();
            (void)phy_dig_reg_backup(false, phy_dig_regs_.data());  // phy_digital_regs_load
        }
        phy_track_pll_start();
        // phy_module_disable: the PHY and RNG clocks stay on (ESP-IDF keeps them)
        phy_on_ = true;
        phy_track_pll(true);
        phy_wifi_enable_set(1);
        phy_lock_->unlock();
    }
    static void phy_disable() {
        phy_lock_->lock();
        phy_wifi_enable_set(0);
        phy_on_ = false;
        timer_disarm(&pll_timer_);
        (void)phy_dig_reg_backup(true, phy_dig_regs_.data());  // phy_digital_regs_store
        phy_close_rf();
        phy_xpd_tsens();
        clear_bits(hw::wifi_clk_en, hw::clk_wifi_bt_common);  // esp_phy_common_clock_disable
        phy_lock_->unlock();
    }
    /// phy_track_pll_init: phy_param_track_tot once per CONFIG_ESP_PHY_PLL_TRACK_PERIOD_MS (1000).
    static void phy_track_pll_start() {
        timer_setfn(&pll_timer_, reinterpret_cast<void*>(+[](void*) { phy_track_pll(false); }), nullptr);
        timer_arm(&pll_timer_, pll_track_period_ms, true);
    }
    static void phy_track_pll(bool now) {
        phy_lock_->lock();
        const std::uint64_t t = micros();
        if (phy_on_ && (now || t - pll_tracked_us_ >= pll_track_period_ms * 1000ull)) {
            pll_tracked_us_ = t;
            phy_param_track_tot(true, false);
        }
        phy_lock_->unlock();
    }
    static constexpr std::uint32_t pll_track_period_ms = 1000;

    // ---- events and log ------------------------------------------------------------------------
    static std::int32_t event_post(const char* base, std::int32_t id, void* data, std::size_t size, std::uint32_t) {
        if (event_handler_ != nullptr) {
            event_handler_(base, id, data, size);
        }
        return esp_ok;
    }
    static void log_writev(unsigned level, const char* tag, const char* format, va_list args) {
        if (level == 0 || level > Cfg::log_level) {
            return;
        }
        char line[160];
        const int n = std::vsnprintf(line, sizeof(line), format, args);
        (void)n;
        log_line(level, tag, line);
    }
    static void log_write(unsigned level, const char* tag, const char* format, ...) {
        va_list args;
        va_start(args, format);
        log_writev(level, tag, format, args);
        va_end(args);
    }
    static void log_line(unsigned level, const char* tag, const char* text) {
        if (level > Cfg::log_level) {
            return;
        }
        static constexpr char letters[] = "NEWIDV";
        console::put(letters[std::min(level, 5u)]);
        console::write(" (");
        console::write(tag);
        console::write(") ");
        std::string_view s(text);
        while (!s.empty() && (s.back() == '\n' || s.back() == '\r')) {
            s.remove_suffix(1);
        }
        console::write(s);
        console::write("\n");
    }

    struct ThreadSem {
        Thread* thread;
        void* sem;
    };

    static inline K* kernel_ = nullptr;
    static inline void (*isr_)(void*) = nullptr;
    static inline void* isr_arg_ = nullptr;
    static inline EtsTimer* timers_ = nullptr;
    alignas(Semaphore<K>) static inline std::byte timer_wake_storage_[sizeof(Semaphore<K>)];
    static inline Semaphore<K>* timer_wake_ = nullptr;
    static inline std::array<ThreadSem, 16> thread_sems_{};
    static inline EventHandler event_handler_ = nullptr;
    static inline InterruptObserver observer_ = nullptr;
    static inline InterruptObserver handler_ = nullptr;
    alignas(PpQueue) static inline std::byte pp_queue_storage_[sizeof(PpQueue)];
    static inline PpQueue* pp_queue_ = nullptr;
    static inline std::array<void*, 2> pp_queue_handle_{};
    alignas(RecursiveMutex<K>) static inline std::byte phy_lock_storage_[sizeof(RecursiveMutex<K>)];
    static inline RecursiveMutex<K>* phy_lock_ = nullptr;
    static inline bool phy_calibrated_ = false;
    static inline bool phy_from_profile_ = false;
    static inline esp_phy_calibration_data_t phy_cal_data_{};  // the PHY's copy (it writes MAC and checksum)
    static inline bool phy_on_ = false;
    static inline std::uint64_t pll_tracked_us_ = 0;
    static inline EtsTimer pll_timer_{};
    static inline std::array<std::uint32_t, 21> phy_dig_regs_{};  // SOC_PHY_DIG_REGS_MEM_SIZE / 4
};

}  // namespace rtos::port::esp32s3::wifi

/// Binds the adapter to the application's kernel object (one translation unit): the table the
/// libraries and the supplicant use (g_wifi_osi_funcs, ESP-IDF's name), the Wi-Fi interrupt (CPU
/// interrupt 0) and the heap behind the direct malloc/calloc/realloc/free calls (stubs.cpp,
/// supplicant_os.cpp).
#define RTOS_ESP32S3_WIFI_BIND(kernel_object, Config)                                                        \
    using rtos_esp32s3_wifi_adapter =                                                                    \
        ::rtos::port::esp32s3::wifi::Adapter<std::remove_cvref_t<decltype(kernel_object)>, Config>;      \
    extern "C" {                                                                                         \
    constinit ::rtos::port::esp32s3::wifi::wifi_osi_funcs_t g_wifi_osi_funcs = rtos_esp32s3_wifi_adapter::table(); \
    void rtos_xtensa_irq_0() noexcept { rtos_esp32s3_wifi_adapter::on_interrupt(); }                     \
    bool rtos_esp32s3_wifi_free(void* p) noexcept { return rtos_esp32s3_wifi_adapter::release(p); }      \
    void* rtos_esp32s3_wifi_malloc(std::size_t n) noexcept { return rtos_esp32s3_wifi_adapter::allocate(n); } \
    void* rtos_esp32s3_wifi_calloc(std::size_t n, std::size_t size) noexcept {                         \
        return rtos_esp32s3_wifi_adapter::allocate_zeroed(n, size);                                      \
    }                                                                                                    \
    void* rtos_esp32s3_wifi_realloc(void* p, std::size_t n) noexcept {                                 \
        return rtos_esp32s3_wifi_adapter::reallocate(p, n);                                              \
    }                                                                                                    \
    }
