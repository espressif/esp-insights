/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <esp_err.h>
#include <unity.h>
#include <esp_insights.h>
#include "esp_insights_internal.h"

#ifndef CONFIG_ESP_INSIGHTS_TRANSPORT_MQTT
TEST_CASE("insights https: send errors are not msg ids", "[esp_insights][transport]")
{
    /* Callers read any positive return as an in-flight msg id, so errors must be negative */
    uint8_t data[4] = {0};
    esp_insights_transport_data_send_t send = g_default_insights_transport_https.callbacks.data_send;
    TEST_ASSERT_NOT_NULL(send);
    TEST_ASSERT_LESS_THAN(0, send(NULL, sizeof(data)));
    /* not initialised: there is no auth key */
    TEST_ASSERT_LESS_THAN(0, send(data, sizeof(data)));
}
#endif /* !CONFIG_ESP_INSIGHTS_TRANSPORT_MQTT */
