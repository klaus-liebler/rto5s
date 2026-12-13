/* SPDX-License-Identifier: EUPL-1.2
 *
 * rto5s has no FreeRTOS. ESP-IDF's Wi-Fi headers and the WPA supplicant name a few of its types
 * and constants; the supplicant reaches the OS only through the Wi-Fi OS table (os.h) and
 * vTaskDelay (port/esp32s3/wifi/src/supplicant_os.cpp). One tick is 1 ms, as in rto5s.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>
typedef uint32_t TickType_t;
typedef int32_t BaseType_t;
typedef uint32_t UBaseType_t;
typedef void* TaskHandle_t;
typedef void* QueueHandle_t;
typedef void* SemaphoreHandle_t;
typedef void* EventGroupHandle_t;
typedef void* TimerHandle_t;
typedef uint32_t EventBits_t;
typedef struct {
    uint32_t owner;
    uint32_t count;
} portMUX_TYPE;
#define portMAX_DELAY ((TickType_t)0xffffffffUL)
#define portTICK_PERIOD_MS 1
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
#define pdTRUE 1
#define pdFALSE 0
#define pdPASS 1
#define pdFAIL 0
#define configMAX_PRIORITIES 25
