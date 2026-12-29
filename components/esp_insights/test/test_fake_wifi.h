/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */
#pragma once

#include <stdbool.h>

/* Insights sends only while Wi-Fi is connected. esp_wifi_sta_get_ap_info() is wrapped
 * (see CMakeLists.txt). While up is true, it reports a connected AP. Otherwise it calls
 * the real function.
 */
void test_fake_wifi_set(bool up);
