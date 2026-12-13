// SPDX-License-Identifier: EUPL-1.2
//
// Symbols the ESP32-S3 Wi-Fi libraries reference outside their OS table and outside the ROM
// (found by linking libnet80211, libpp, libcore, libphy and libcoexist against the ROM's linker
// scripts: docs/esp32s3.md, stage 4). ESP-IDF provides them from other components or from the
// ESP-NOW, mesh and Bluetooth libraries, which rto5s does not link:
//
//   free, puts                    direct libc calls: the adapter's heap, the console
//   *_printf                      the libraries' diagnostic output (esp_wifi/src/lib_printf.c)
//   phy_enter/exit_critical       interrupt lock around PHY register sequences (esp_phy phy_init.c)
//   WIFI_EVENT                    the event base name (ESP_EVENT_DEFINE_BASE)
//   hexstr2bin                    wpa_supplicant utils/common.c
//   g_mt, mt_get_peer_info, g_espnow_user_oui    libespnow (no ESP-NOW: empty / Espressif's OUI)
//   mesh_*, ieee80211_*mesh*      libmesh (no mesh: never called while mesh is off)
//   coex_pti_print                libbtbb (no Bluetooth)
#include <cstdarg>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string_view>

#include "rtos/port/esp32s3/chip.hpp"
#include "rtos/port/xtensa/port.hpp"

namespace {

namespace console = rtos::port::esp32s3::console;

/// The libraries' printf hooks: one line to the boot console, prefixed with the library's name.
int lib_vprintf(const char* lib, const char* format, va_list args) noexcept {
    char line[160];
    const int n = std::vsnprintf(line, sizeof(line), format, args);
    console::write(lib);
    console::write(": ");
    std::string_view s(line);
    console::write(s);
    if (s.empty() || s.back() != '\n') {
        console::write("\n");
    }
    return n;
}

int hex_digit(char c) noexcept {
    if (c >= '0' && c <= '9') {
        return c - '0';
    }
    if (c >= 'a' && c <= 'f') {
        return c - 'a' + 10;
    }
    if (c >= 'A' && c <= 'F') {
        return c - 'A' + 10;
    }
    return -1;
}

}  // namespace

extern "C" {

// free: the libraries release memory from the OS table's allocators with a direct free(). The
// link wraps free (-Wl,--wrap=free): what the adapter's heap owns goes back there, anything else
// to newlib (whose printf family keeps its own, always empty, heap).
bool rtos_esp32s3_wifi_free(void* p) noexcept;  // RTOS_ESP32S3_WIFI_BIND: true if it was the heap's
void __real_free(void* p);
void __wrap_free(void* p) {
    if (!rtos_esp32s3_wifi_free(p)) {
        __real_free(p);
    }
}

// puts: the libraries' only stdio output; to the console, without newlib's FILE machinery.
int puts(const char* s) {
    console::write(s);
    console::write("\n");
    return 1;
}

#define RTOS_WIFI_LIB_PRINTF(name, lib)            \
    int name(const char* format, ...) {            \
        va_list args;                              \
        va_start(args, format);                    \
        const int n = lib_vprintf(lib, format, args); \
        va_end(args);                              \
        return n;                                  \
    }
RTOS_WIFI_LIB_PRINTF(net80211_printf, "net80211")
RTOS_WIFI_LIB_PRINTF(pp_printf, "pp")
RTOS_WIFI_LIB_PRINTF(phy_printf, "phy")
RTOS_WIFI_LIB_PRINTF(coexist_printf, "coexist")
#undef RTOS_WIFI_LIB_PRINTF

std::uint32_t phy_enter_critical() noexcept {
    return static_cast<std::uint32_t>(rtos::port::xtensa::XtensaPort::lock());
}
void phy_exit_critical(std::uint32_t state) noexcept {
    rtos::port::xtensa::XtensaPort::unlock(static_cast<rtos::port::xtensa::XtensaPort::LockState>(state));
}

extern const char* const WIFI_EVENT;
const char* const WIFI_EVENT = "WIFI_EVENT";

/// wpa_supplicant: `len` bytes from 2 * len hex digits; 0 or -1.
int hexstr2bin(const char* hex, std::uint8_t* buf, std::size_t len) noexcept {
    for (std::size_t i = 0; i < len; ++i) {
        const int hi = hex_digit(hex[2 * i]);
        const int lo = hi < 0 ? -1 : hex_digit(hex[2 * i + 1]);
        if (lo < 0) {
            return -1;
        }
        buf[i] = static_cast<std::uint8_t>(hi << 4 | lo);
    }
    return 0;
}

// libespnow: the ESP-NOW peer table (0x3C bytes, zero = no peers) and the vendor OUI.
alignas(4) std::uint8_t g_mt[0x3C] = {};
std::uint8_t g_espnow_user_oui[3] = {0x18, 0xFE, 0x34};
int mt_get_peer_info() noexcept { return -1; }

// libmesh: reached only with mesh enabled (esp_mesh_init), which rto5s never calls.
int ieee80211_init_mesh_assoc_ie() noexcept { return 0; }
int ieee80211_vnd_mesh_quick_get() noexcept { return 0; }
int ieee80211_vnd_mesh_quick_set() noexcept { return 0; }
int ieee80211_vnd_mesh_roots_get() noexcept { return 0; }
int ieee80211_vnd_mesh_roots_set() noexcept { return 0; }
int mesh_clear_parent_candidate() noexcept { return 0; }
int mesh_get_parent_candidate() noexcept { return 0; }
int mesh_get_parent_monitor_config() noexcept { return 0; }
int mesh_get_rssi_threshold() noexcept { return 0; }
int mesh_set_ie_crypto_config() noexcept { return 0; }
int mesh_set_parent_candidate() noexcept { return 0; }
int mesh_set_parent_monitor_config() noexcept { return 0; }
int mesh_set_rssi_threshold() noexcept { return 0; }

// libbtbb
void coex_pti_print() noexcept {}

}  // extern "C"
