/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#include <string.h>
#include <esp_err.h>
#include <esp_wifi.h>
#include "test_fake_wifi.h"

static bool s_fake_wifi_up;

void test_fake_wifi_set(bool up)
{
    s_fake_wifi_up = up;
}

esp_err_t __real_esp_wifi_sta_get_ap_info(wifi_ap_record_t *ap_info);

esp_err_t __wrap_esp_wifi_sta_get_ap_info(wifi_ap_record_t *ap_info)
{
    if (!s_fake_wifi_up) {
        return __real_esp_wifi_sta_get_ap_info(ap_info);
    }
    if (ap_info) {
        memset(ap_info, 0, sizeof(*ap_info));
    }
    return ESP_OK;
}
