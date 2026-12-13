/* SPDX-License-Identifier: EUPL-1.2
 *
 * The ESP-IDF configuration the Wi-Fi headers and the WPA supplicant (ESP-IDF's
 * components/wpa_supplicant, compiled by port/esp32s3/CMakeLists.txt) are built with on rto5s:
 * the ESP32-S3, station only, WPA/WPA2-Personal with PMF; no SoftAP, WPS, Enterprise, SAE (WPA3)
 * or roaming yet - every CONFIG_ option not defined here is off.
 */
#pragma once
#define CONFIG_IDF_TARGET_ESP32S3 1
#define CONFIG_IDF_TARGET "esp32s3"
#define CONFIG_SOC_WIFI_SUPPORTED 1
#define CONFIG_ESP_WIFI_ENABLED 1
#define CONFIG_LOG_MAXIMUM_LEVEL 3
#define CONFIG_LOG_DEFAULT_LEVEL 3
