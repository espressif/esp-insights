/*
 * SPDX-FileCopyrightText: 2021-2022 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <stdint.h>
#include <freertos/FreeRTOS.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RET_ON_ERR_WITH_LOG(x, level, tag, format, ...) {             \
    esp_err_t ret = (x);                                              \
    if (ret != ESP_OK) {                                              \
        ESP_LOG_LEVEL(level, tag, "%s", format, ##__VA_ARGS__);       \
        return ret;                                                   \
    }                                                                 \
}

/* Seconds to ticks, without 32-bit overflow. Kept between 1 tick and the
 * longest timer period, since a timer period of 0 ticks asserts.
 */
static inline TickType_t diag_sec_to_ticks(uint32_t sec)
{
    uint64_t ticks = ((uint64_t) sec * 1000) / portTICK_PERIOD_MS;
    if (ticks == 0) {
        ticks = 1;
    } else if (ticks >= portMAX_DELAY) {
        ticks = portMAX_DELAY - 1;
    }
    return (TickType_t) ticks;
}

#define SEC2TICKS(s) diag_sec_to_ticks(s)

#ifdef __cplusplus
}
#endif
