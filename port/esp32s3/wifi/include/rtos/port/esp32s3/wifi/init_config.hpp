// SPDX-License-Identifier: MIT
//
// The configuration record esp_wifi_init_internal() takes (ESP-IDF v6.0 esp_wifi.h
// wifi_init_config_t, esp_wifi_crypto_types.h wpa_crypto_funcs_t): same members, same C types, so
// the same layout as the one the Wi-Fi libraries were built against. Defaults are ESP-IDF's
// WIFI_INIT_CONFIG_DEFAULT with the Kconfig defaults of the ESP32-S3 (esp_wifi/Kconfig), except
// nvs_enable = 0: rto5s keeps no Wi-Fi state in flash (the adapter's NVS answers "not found").
#pragma once

#include <cstddef>
#include <cstdint>

#include "rtos/port/esp32s3/wifi/osi_funcs.hpp"

namespace rtos::port::esp32s3::wifi {

extern "C" {

struct wpa_crypto_funcs_t {
    std::uint32_t size;
    std::uint32_t version;
    int (*hmac_sha256_vector)(const std::uint8_t* key, std::size_t key_len, std::size_t num_elem,
                              const std::uint8_t* addr[], const std::size_t* len, std::uint8_t* mac) = nullptr;
    int (*pbkdf2_sha1)(const char* passphrase, const std::uint8_t* ssid, std::size_t ssid_len, int iterations,
                       std::uint8_t* buf, std::size_t buflen) = nullptr;
    int (*aes_128_encrypt)(const std::uint8_t* key, const std::uint8_t* iv, std::uint8_t* data, int data_len) = nullptr;
    int (*aes_128_decrypt)(const std::uint8_t* key, const std::uint8_t* iv, std::uint8_t* data, int data_len) = nullptr;
    int (*omac1_aes_128)(const std::uint8_t* key, const std::uint8_t* data, std::size_t data_len, std::uint8_t* mic) = nullptr;
    std::uint8_t* (*ccmp_decrypt)(const std::uint8_t* tk, const std::uint8_t* ieee80211_hdr, const std::uint8_t* data,
                                  std::size_t data_len, std::size_t* decrypted_len, bool espnow_pkt) = nullptr;
    std::uint8_t* (*ccmp_encrypt)(const std::uint8_t* tk, std::uint8_t* frame, std::size_t len, std::size_t hdrlen,
                                  std::uint8_t* pn, int keyid, std::size_t* encrypted_len) = nullptr;
    int (*aes_gmac)(const std::uint8_t* key, std::size_t keylen, const std::uint8_t* iv, std::size_t iv_len,
                    const std::uint8_t* aad, std::size_t aad_len, std::uint8_t* mic) = nullptr;
    int (*sha256_vector)(std::size_t num_elem, const std::uint8_t* addr[], const std::size_t* len, std::uint8_t* buf) = nullptr;
};

struct wifi_init_config_t {
    wifi_osi_funcs_t* osi_funcs;
    wpa_crypto_funcs_t wpa_crypto_funcs;
    int static_rx_buf_num;
    int dynamic_rx_buf_num;
    int tx_buf_type;
    int static_tx_buf_num;
    int dynamic_tx_buf_num;
    int rx_mgmt_buf_type;
    int rx_mgmt_buf_num;
    int cache_tx_buf_num;
    int csi_enable;
    int ampdu_rx_enable;
    int ampdu_tx_enable;
    int amsdu_tx_enable;
    int nvs_enable;
    int nano_enable;
    int rx_ba_win;
    int wifi_task_core_id;
    int beacon_max_len;
    int mgmt_sbuf_num;
    std::uint64_t feature_caps;
    bool sta_disconnected_pm;
    int espnow_max_encrypt_num;
    int tx_hetb_queue_num;
    bool dump_hesigb_enable;
    int magic;
};

/// Returns ESP_OK (0) or an esp_err_t. The libraries' entry point (libnet80211).
int esp_wifi_init_internal(const wifi_init_config_t* config);
int esp_wifi_deinit_internal();

/// ESP-IDF's WPA supplicant (esp_supplicant_init, esp_wpa_main.c): registers its callbacks with
/// the libraries; after esp_wifi_init_internal, as esp_wifi_init does.
int esp_supplicant_init();

/// The libraries' own log filter (wifi_log_level_t: 0 none .. 5 verbose); esp_wifi_init sets it
/// from CONFIG_LOG_MAXIMUM_LEVEL, the adapter's log_write filters again with Config::log_level.
int esp_wifi_internal_set_log_level(int level);

// The libraries' public API (esp_wifi.h) as far as rto5s uses it.
int esp_wifi_set_mode(int mode);  // wifi_mode_t
int esp_wifi_start();
int esp_wifi_stop();
int esp_wifi_scan_start(const void* config, bool block);  // wifi_scan_config_t*, nullptr: defaults
int esp_wifi_scan_get_ap_num(std::uint16_t* number);
int esp_wifi_scan_get_ap_record(void* record);  // wifi_ap_record_t*: pops the strongest
}

inline constexpr int wifi_mode_sta = 1;  // WIFI_MODE_STA
inline constexpr int wifi_if_sta = 0;    // WIFI_IF_STA

extern "C" {
int esp_wifi_set_config(int interface, void* config);  // wifi_interface_t, wifi_config_t*
int esp_wifi_connect();                                // supplicant_os.cpp (ESP-IDF: wifi_init.c)
int esp_wifi_disconnect_internal();
}

/// wifi_config_t (esp_wifi_types_generic.h): a union of the AP, station and NAN configurations,
/// 184 bytes on the ESP32-S3 (sizeof checked by a C compile against the v6.0 headers). Zero is
/// ESP-IDF's default for every station member rto5s does not set: fast scan, RSSI sort, threshold
/// WPA2 when the password has 8 characters or more, PMF capable.
struct alignas(4) StaConfig {
    std::uint8_t ssid[32];
    std::uint8_t password[64];
    std::uint8_t rest[184 - 96];
};
static_assert(sizeof(StaConfig) == 184);

/// WIFI_EVENT ids (wifi_event_t) and the payloads rto5s reads.
enum WifiEvent : std::int32_t {
    wifi_event_sta_start = 2,
    wifi_event_sta_connected = 4,
    wifi_event_sta_disconnected = 5,
};
/// wifi_event_sta_disconnected_t: reason at offset 39 (wifi_err_reason_t, low byte).
struct StaDisconnected {
    std::uint8_t ssid[32];
    std::uint8_t ssid_len;
    std::uint8_t bssid[6];
    std::uint8_t reason;
    std::int8_t rssi;
};
static_assert(offsetof(StaDisconnected, reason) == 39 && sizeof(StaDisconnected) == 41);
/// wifi_event_sta_connected_t: ssid[32], ssid_len, bssid[6], channel, authmode (48 bytes).
struct StaConnectedHead {
    std::uint8_t ssid[32];
    std::uint8_t ssid_len;
    std::uint8_t bssid[6];
    std::uint8_t channel;
    std::int32_t authmode;
};
static_assert(offsetof(StaConnectedHead, authmode) == 40);

/// The leading members of wifi_ap_record_t (esp_wifi_types_generic.h); the record is larger.
struct ApRecordHead {
    std::uint8_t bssid[6];
    std::uint8_t ssid[33];
    std::uint8_t primary;
    int second;  // wifi_second_chan_t
    std::int8_t rssi;
};
static_assert(offsetof(ApRecordHead, rssi) == 44);
inline constexpr std::size_t ap_record_capacity = 256;  // > sizeof(wifi_ap_record_t)

inline constexpr std::uint32_t crypto_version = 0x00000001;  // ESP_WIFI_CRYPTO_VERSION
inline constexpr int init_config_magic = 0x1F2F3F4F;           // WIFI_INIT_CONFIG_MAGIC
inline constexpr std::uint64_t feature_wpa3_sae = 1u << 0;     // CONFIG_FEATURE_WPA3_SAE_BIT

/// WIFI_INIT_CONFIG_DEFAULT() for the ESP32-S3 with Kconfig defaults (see the file comment).
[[nodiscard]] constexpr wifi_init_config_t default_init_config(wifi_osi_funcs_t* osi,
                                                               const wpa_crypto_funcs_t& crypto) noexcept {
    return {
        .osi_funcs = osi,
        .wpa_crypto_funcs = crypto,
        .static_rx_buf_num = 10,
        .dynamic_rx_buf_num = 32,
        .tx_buf_type = 1,  // dynamic
        .static_tx_buf_num = 0,
        .dynamic_tx_buf_num = 32,
        .rx_mgmt_buf_type = 0,  // static
        .rx_mgmt_buf_num = 5,
        .cache_tx_buf_num = 0,
        .csi_enable = 0,
        .ampdu_rx_enable = 1,
        .ampdu_tx_enable = 1,
        .amsdu_tx_enable = 0,
        .nvs_enable = 0,
        .nano_enable = 0,
        .rx_ba_win = 6,
        .wifi_task_core_id = 0,
        .beacon_max_len = 752,
        .mgmt_sbuf_num = 32,
        .feature_caps = feature_wpa3_sae,
        .sta_disconnected_pm = true,
        .espnow_max_encrypt_num = 7,
        .tx_hetb_queue_num = 1,
        .dump_hesigb_enable = false,
        .magic = init_config_magic,
    };
}

}  // namespace rtos::port::esp32s3::wifi
