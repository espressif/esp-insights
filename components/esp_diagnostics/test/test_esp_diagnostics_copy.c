/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include <esp_err.h>
#include <esp_log.h>
#include <esp_event.h>
#include <esp_netif.h>
#include <esp_wifi_types.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <unity.h>
#include <esp_diagnostics.h>
#include <esp_diagnostics_metrics.h>
#include <esp_diagnostics_variables.h>
#include <esp_diagnostics_network_variables.h>

/* Watches the log output for the long key warning */
static vprintf_like_t s_prev_vprintf;
static volatile bool s_warned;

static int watch_vprintf(const char *fmt, va_list args)
{
    if (strstr(fmt, "should be at most")) {
        s_warned = true;
    }
    return s_prev_vprintf(fmt, args);
}

static void log_watch_start(void)
{
    s_warned = false;
    s_prev_vprintf = esp_log_set_vprintf(watch_vprintf);
}

static bool log_watch_stop(void)
{
    esp_log_set_vprintf(s_prev_vprintf);
    return s_warned;
}

#define T_TAG   "copy_tag"
#define T_KEY   "copy_key"

static struct {
    int count;
    int ssid_count;
    esp_diag_str_data_pt_t last;
    esp_diag_str_data_pt_t last_ssid;
} s_cap;

static esp_err_t copy_write_cb(const char *tag, void *data, size_t len, void *cb_arg)
{
    esp_diag_str_data_pt_t pt = {0};
    memcpy(&pt, data, len < sizeof(pt) ? len : sizeof(pt));
    s_cap.count++;
    s_cap.last = pt;
    if (strcmp(pt.key, "ssid") == 0) {
        s_cap.ssid_count++;
        s_cap.last_ssid = pt;
    }
    return ESP_OK;
}

#if CONFIG_DIAG_ENABLE_VARIABLES
static void vars_start(esp_diag_data_type_t type)
{
    esp_diag_variable_config_t cfg = { .write_cb = copy_write_cb };
    esp_diag_variables_deinit();
    TEST_ASSERT_EQUAL(ESP_OK, esp_diag_variable_init(&cfg));
    TEST_ASSERT_EQUAL(ESP_OK, esp_diag_variable_register(T_TAG, T_KEY, "label", "a.b", type));
    memset(&s_cap, 0, sizeof(s_cap));
}

static void vars_stop(void)
{
    esp_diag_variable_unregister_all();
    TEST_ASSERT_EQUAL(ESP_OK, esp_diag_variables_deinit());
}

/* Hide the meta-version API split */
#ifdef CONFIG_ESP_INSIGHTS_META_VERSION_10
#define VAR_REPORT(type, val, sz)   esp_diag_variable_add(type, T_KEY, val, sz, 0)
#define VAR_REPORT_STR(str)         esp_diag_variable_add_str(T_KEY, str)
#else
#define VAR_REPORT(type, val, sz)   esp_diag_variable_report(type, T_TAG, T_KEY, val, sz, 0)
#define VAR_REPORT_STR(str)         esp_diag_variable_report_str(T_TAG, T_KEY, str)
#endif

TEST_CASE("diag copy: non-string value larger than the field is rejected", "[esp_diagnostics][copy]")
{
    uint8_t big[64];
    memset(big, 0xAB, sizeof(big));
    vars_start(ESP_DIAG_DATA_TYPE_MAC);
    esp_err_t err = VAR_REPORT(ESP_DIAG_DATA_TYPE_MAC, big, sizeof(big));
    vars_stop();
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, err);
    TEST_ASSERT_EQUAL(0, s_cap.count);
}

TEST_CASE("diag copy: string copy stops at val_sz", "[esp_diagnostics][copy]")
{
    /* no NUL anywhere in the buffer */
    char buf[48];
    memset(buf, 'z', sizeof(buf));
    vars_start(ESP_DIAG_DATA_TYPE_STR);
    TEST_ASSERT_EQUAL(ESP_OK, VAR_REPORT(ESP_DIAG_DATA_TYPE_STR, buf, 5));
    vars_stop();
    TEST_ASSERT_EQUAL(1, s_cap.count);
    TEST_ASSERT_EQUAL_STRING("zzzzz", s_cap.last.value.str);
}

TEST_CASE("diag copy: NULL string is rejected", "[esp_diagnostics][copy]")
{
    vars_start(ESP_DIAG_DATA_TYPE_STR);
    esp_err_t err = VAR_REPORT_STR(NULL);
    vars_stop();
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, err);
}

#if CONFIG_DIAG_ENABLE_NETWORK_VARIABLES
static void post_connected(const char *ssid, size_t len)
{
    wifi_event_sta_connected_t evt = {0};
    memcpy(evt.ssid, ssid, len);
    evt.ssid_len = len;
    evt.channel = 6;
    TEST_ASSERT_EQUAL(ESP_OK, esp_event_post(WIFI_EVENT, WIFI_EVENT_STA_CONNECTED, &evt, sizeof(evt), portMAX_DELAY));
    vTaskDelay(pdMS_TO_TICKS(50));   /* let the event task run the handler */
}

static void net_start(void)
{
    esp_netif_init();
    esp_err_t err = esp_event_loop_create_default();
    TEST_ASSERT_TRUE(err == ESP_OK || err == ESP_ERR_INVALID_STATE);
    esp_diag_variable_config_t cfg = { .write_cb = copy_write_cb };
    esp_diag_variables_deinit();
    TEST_ASSERT_EQUAL(ESP_OK, esp_diag_variable_init(&cfg));
    TEST_ASSERT_EQUAL(ESP_OK, esp_diag_network_variables_init());
    memset(&s_cap, 0, sizeof(s_cap));
}

static void net_stop(void)
{
    esp_diag_network_variables_deinit();
    esp_diag_variable_unregister_all();
    esp_diag_variables_deinit();
}

TEST_CASE("diag copy: 32-byte SSID is not read past its field", "[esp_diagnostics][copy]")
{
    char ssid[32];
    memset(ssid, 'S', sizeof(ssid));
    net_start();
    post_connected(ssid, sizeof(ssid));
    net_stop();
    TEST_ASSERT_EQUAL(1, s_cap.ssid_count);
    /* the value field holds 31 characters plus the NUL */
    TEST_ASSERT_EQUAL(31, strlen(s_cap.last_ssid.value.str));
    for (int i = 0; i < 31; i++) {
        TEST_ASSERT_EQUAL_CHAR('S', s_cap.last_ssid.value.str[i]);
    }
}

TEST_CASE("diag copy: SSID change to a prefix is reported", "[esp_diagnostics][copy]")
{
    net_start();
    post_connected("HomeNet5G", 9);
    post_connected("HomeNet", 7);
    post_connected("HomeNet", 7);   /* same SSID again: not reported */
    net_stop();
    TEST_ASSERT_EQUAL(2, s_cap.ssid_count);
    TEST_ASSERT_EQUAL_STRING("HomeNet", s_cap.last_ssid.value.str);
}

TEST_CASE("diag copy: SSID with ssid_len 0 is reported empty", "[esp_diagnostics][copy]")
{
    wifi_event_sta_connected_t evt = {0};
    net_start();
    post_connected("HomeNet", 7);
    /* old bytes left in ssid[], but ssid_len 0 */
    memcpy(evt.ssid, "Stale", 5);
    evt.ssid_len = 0;
    TEST_ASSERT_EQUAL(ESP_OK, esp_event_post(WIFI_EVENT, WIFI_EVENT_STA_CONNECTED, &evt, sizeof(evt), portMAX_DELAY));
    vTaskDelay(pdMS_TO_TICKS(50));
    net_stop();
    TEST_ASSERT_EQUAL(2, s_cap.ssid_count);
    TEST_ASSERT_EQUAL_STRING("", s_cap.last_ssid.value.str);
}
#endif /* CONFIG_DIAG_ENABLE_NETWORK_VARIABLES */

TEST_CASE("diag copy: long variable key warns", "[esp_diagnostics][copy]")
{
    esp_diag_variable_config_t cfg = { .write_cb = copy_write_cb };
    esp_diag_variables_deinit();
    TEST_ASSERT_EQUAL(ESP_OK, esp_diag_variable_init(&cfg));
    log_watch_start();
    TEST_ASSERT_EQUAL(ESP_OK, esp_diag_variable_register(T_TAG, "key_of_16_chars_", "label", "a.b",
                                                         ESP_DIAG_DATA_TYPE_UINT));
    TEST_ASSERT_TRUE_MESSAGE(log_watch_stop(), "a 16-character key did not warn");
    vars_stop();
}
#endif /* CONFIG_DIAG_ENABLE_VARIABLES */

#if CONFIG_DIAG_ENABLE_METRICS
static void metrics_start(esp_diag_data_type_t type)
{
    esp_diag_metrics_config_t cfg = { .write_cb = copy_write_cb };
    esp_diag_metrics_deinit();
    TEST_ASSERT_EQUAL(ESP_OK, esp_diag_metrics_init(&cfg));
    TEST_ASSERT_EQUAL(ESP_OK, esp_diag_metrics_register(T_TAG, T_KEY, "label", "a.b", type));
    memset(&s_cap, 0, sizeof(s_cap));
}

static void metrics_stop(void)
{
    esp_diag_metrics_unregister_all();
    TEST_ASSERT_EQUAL(ESP_OK, esp_diag_metrics_deinit());
}

#ifdef CONFIG_ESP_INSIGHTS_META_VERSION_10
#define MET_REPORT(type, val, sz)   esp_diag_metrics_add(type, T_KEY, val, sz, 0)
#define MET_REPORT_STR(str)         esp_diag_metrics_add_str(T_KEY, str)
#else
#define MET_REPORT(type, val, sz)   esp_diag_metrics_report(type, T_TAG, T_KEY, val, sz, 0)
#define MET_REPORT_STR(str)         esp_diag_metrics_report_str(T_TAG, T_KEY, str)
#endif

TEST_CASE("diag copy: metric non-string value larger than the field is rejected", "[esp_diagnostics][copy]")
{
    uint8_t big[64];
    memset(big, 0xAB, sizeof(big));
    metrics_start(ESP_DIAG_DATA_TYPE_MAC);
    esp_err_t err = MET_REPORT(ESP_DIAG_DATA_TYPE_MAC, big, sizeof(big));
    metrics_stop();
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, err);
    TEST_ASSERT_EQUAL(0, s_cap.count);
}

TEST_CASE("diag copy: metric string copy stops at val_sz", "[esp_diagnostics][copy]")
{
    char buf[48];
    memset(buf, 'm', sizeof(buf));
    metrics_start(ESP_DIAG_DATA_TYPE_STR);
    TEST_ASSERT_EQUAL(ESP_OK, MET_REPORT(ESP_DIAG_DATA_TYPE_STR, buf, 6));
    metrics_stop();
    TEST_ASSERT_EQUAL(1, s_cap.count);
    TEST_ASSERT_EQUAL_STRING("mmmmmm", s_cap.last.value.str);
}

TEST_CASE("diag copy: metric string longer than the field is cut", "[esp_diagnostics][copy]")
{
    char buf[48];
    memset(buf, 'L', sizeof(buf));
    metrics_start(ESP_DIAG_DATA_TYPE_STR);
    TEST_ASSERT_EQUAL(ESP_OK, MET_REPORT(ESP_DIAG_DATA_TYPE_STR, buf, sizeof(buf)));
    metrics_stop();
    TEST_ASSERT_EQUAL(1, s_cap.count);
    TEST_ASSERT_EQUAL(sizeof(s_cap.last.value.str) - 1, strlen(s_cap.last.value.str));
}

TEST_CASE("diag copy: metric NULL string is rejected", "[esp_diagnostics][copy]")
{
    metrics_start(ESP_DIAG_DATA_TYPE_STR);
    esp_err_t err = MET_REPORT_STR(NULL);
    metrics_stop();
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, err);
}

TEST_CASE("diag copy: metric string with val_sz 0 is copied whole", "[esp_diagnostics][copy]")
{
    metrics_start(ESP_DIAG_DATA_TYPE_STR);
    TEST_ASSERT_EQUAL(ESP_OK, MET_REPORT(ESP_DIAG_DATA_TYPE_STR, "whole", 0));
    metrics_stop();
    TEST_ASSERT_EQUAL(1, s_cap.count);
    TEST_ASSERT_EQUAL_STRING("whole", s_cap.last.value.str);
}

TEST_CASE("diag copy: long metric key warns", "[esp_diagnostics][copy]")
{
    esp_diag_metrics_config_t cfg = { .write_cb = copy_write_cb };
    esp_diag_metrics_deinit();
    TEST_ASSERT_EQUAL(ESP_OK, esp_diag_metrics_init(&cfg));
    log_watch_start();
    TEST_ASSERT_EQUAL(ESP_OK, esp_diag_metrics_register(T_TAG, "key_of_15_chars", "label", "a.b",
                                                        ESP_DIAG_DATA_TYPE_UINT));
    TEST_ASSERT_FALSE_MESSAGE(log_watch_stop(), "a 15-character key warned");
    log_watch_start();
    /* 16 characters: a warning is logged, the register still succeeds */
    TEST_ASSERT_EQUAL(ESP_OK, esp_diag_metrics_register(T_TAG, "key_of_16_chars_", "label", "a.b",
                                                        ESP_DIAG_DATA_TYPE_UINT));
    TEST_ASSERT_TRUE_MESSAGE(log_watch_stop(), "a 16-character key did not warn");
#ifndef CONFIG_ESP_INSIGHTS_META_VERSION_10
    /* with metadata 2.0 the tag is cut too */
    log_watch_start();
    TEST_ASSERT_EQUAL(ESP_OK, esp_diag_metrics_register("tag_of_16_chars_", "k", "label", "a.b",
                                                        ESP_DIAG_DATA_TYPE_UINT));
    TEST_ASSERT_TRUE_MESSAGE(log_watch_stop(), "a 16-character tag did not warn");
#endif
    metrics_stop();
}
#endif /* CONFIG_DIAG_ENABLE_METRICS */
