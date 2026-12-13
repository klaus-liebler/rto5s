// SPDX-License-Identifier: EUPL-1.2
//
// The operating system of ESP-IDF's WPA supplicant (components/wpa_supplicant, built as C by
// port/esp32s3/CMakeLists.txt) beyond the Wi-Fi OS table it shares with the libraries: what
// ESP-IDF's port/os_xtensa.c provides (time, randomness, sleep), FreeRTOS's vTaskDelay, the heap
// (the supplicant's os_malloc family is malloc/calloc/realloc/free, wrapped at link time to the
// adapter's heap) and two functions of parts rto5s does not build (WPS, SoftAP).
#include <cstddef>
#include <cstdint>

#include "rtos/port/esp32s3/wifi/osi_funcs.hpp"

using rtos::port::esp32s3::wifi::wifi_osi_funcs_t;

extern "C" {

extern wifi_osi_funcs_t g_wifi_osi_funcs;  // RTOS_ESP32S3_WIFI_BIND

// adapter heap (RTOS_ESP32S3_WIFI_BIND)
void* rtos_esp32s3_wifi_malloc(std::size_t n) noexcept;
void* rtos_esp32s3_wifi_calloc(std::size_t n, std::size_t size) noexcept;
void* rtos_esp32s3_wifi_realloc(void* p, std::size_t n) noexcept;

void* __wrap_malloc(std::size_t n) { return rtos_esp32s3_wifi_malloc(n); }
void* __wrap_calloc(std::size_t n, std::size_t size) { return rtos_esp32s3_wifi_calloc(n, size); }
void* __wrap_realloc(void* p, std::size_t n) { return rtos_esp32s3_wifi_realloc(p, n); }

// utils/os.h: struct os_time { os_time_t sec; suseconds_t usec; } (long, long)
struct os_time;
int os_get_time(os_time* t) { return g_wifi_osi_funcs._get_time(t); }

int os_get_random(unsigned char* buf, std::size_t len) { return g_wifi_osi_funcs._get_random(buf, len); }

void vTaskDelay(std::uint32_t ticks) { g_wifi_osi_funcs._task_delay(ticks); }

void os_sleep(long sec, long usec) {
    vTaskDelay(static_cast<std::uint32_t>(sec * 1000 + (usec + 999) / 1000));  // 1 ms ticks
}

// ESP-IDF's wifi_init.c (not built): without the roaming app, esp_wifi_connect is the libraries'.
int esp_wifi_connect_internal();
int esp_wifi_connect() { return esp_wifi_connect_internal(); }

// WPS (esp_wps.c, not built): no WPS state machine to notify on a deauthentication.
void* wps_get_wps_sm_cb() { return nullptr; }

// SoftAP authenticator (src/ap/wpa_auth.c, not built): reached only with a SoftAP running.
void wpa_receive(void*, void*, std::uint8_t*, std::size_t) { __builtin_trap(); }
}
