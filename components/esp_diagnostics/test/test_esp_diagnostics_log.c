/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdarg.h>
#include <string.h>
#include <esp_err.h>
#include <esp_log.h>
#include <esp_attr.h>
#include <esp_idf_version.h>
#include <unity.h>
#include <esp_diagnostics.h>

#define TEST_LOG_TAG "diag_log_test"

/* Log records seen by the write callback since the last reset. */
static struct {
    int count;
    esp_diag_log_data_t last;
} s_logs;

static esp_err_t log_write_cb(void *data, size_t len, void *priv)
{
    s_logs.count++;
    if (len > sizeof(s_logs.last)) {
        len = sizeof(s_logs.last);
    }
    memcpy(&s_logs.last, data, len);
    return ESP_OK;
}

/* Another test file may have left the hook initialised, so start from deinit. */
static void log_hook_setup(void)
{
    esp_diag_log_hook_deinit();
    esp_diag_log_config_t config = {
        .write_cb = log_write_cb,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_diag_log_hook_init(&config));
    esp_diag_log_hook_enable(ESP_DIAG_LOG_TYPE_ERROR | ESP_DIAG_LOG_TYPE_WARNING);
    memset(&s_logs, 0, sizeof(s_logs));
}

static void log_hook_teardown(void)
{
    TEST_ASSERT_EQUAL(ESP_OK, esp_diag_log_hook_deinit());
}

TEST_CASE("diag log: ESP_LOGE is captured", "[esp_diagnostics][log]")
{
    log_hook_setup();
    ESP_LOGE(TEST_LOG_TAG, "error %d", 42);
    log_hook_teardown();

    TEST_ASSERT_EQUAL(1, s_logs.count);
    TEST_ASSERT_EQUAL(ESP_DIAG_LOG_TYPE_ERROR, s_logs.last.type);
    TEST_ASSERT_EQUAL_STRING(TEST_LOG_TAG, s_logs.last.tag);
}

TEST_CASE("diag log: ESP_LOGW is captured", "[esp_diagnostics][log]")
{
    log_hook_setup();
    ESP_LOGW(TEST_LOG_TAG, "warning %s", "text");
    log_hook_teardown();

    TEST_ASSERT_EQUAL(1, s_logs.count);
    TEST_ASSERT_EQUAL(ESP_DIAG_LOG_TYPE_WARNING, s_logs.last.type);
    TEST_ASSERT_EQUAL_STRING(TEST_LOG_TAG, s_logs.last.tag);
}

TEST_CASE("diag log: ESP_LOGI is not captured", "[esp_diagnostics][log]")
{
    log_hook_setup();
    ESP_LOGI(TEST_LOG_TAG, "info %d", 1);
    log_hook_teardown();

    TEST_ASSERT_EQUAL(0, s_logs.count);
}

TEST_CASE("diag log: legacy esp_log_write is captured once", "[esp_diagnostics][log]")
{
    log_hook_setup();
    esp_log_write(ESP_LOG_ERROR, TEST_LOG_TAG, "legacy %d\n", 7);
    log_hook_teardown();

    TEST_ASSERT_EQUAL(1, s_logs.count);
    TEST_ASSERT_EQUAL(ESP_DIAG_LOG_TYPE_ERROR, s_logs.last.type);
}

TEST_CASE("diag log: disabled type is not captured", "[esp_diagnostics][log]")
{
    log_hook_setup();
    esp_diag_log_hook_disable(ESP_DIAG_LOG_TYPE_ERROR);
    ESP_LOGE(TEST_LOG_TAG, "dropped");
    log_hook_teardown();

    TEST_ASSERT_EQUAL(0, s_logs.count);
}

static void log_writev(esp_log_level_t level, const char *format, ...)
{
    va_list args;
    va_start(args, format);
    esp_log_writev(level, TEST_LOG_TAG, format, args);
    va_end(args);
}

TEST_CASE("diag log: esp_log_writev is captured once", "[esp_diagnostics][log]")
{
    log_hook_setup();
    log_writev(ESP_LOG_WARN, "writev %d\n", 3);
    log_hook_teardown();

    TEST_ASSERT_EQUAL(1, s_logs.count);
    TEST_ASSERT_EQUAL(ESP_DIAG_LOG_TYPE_WARNING, s_logs.last.type);
    TEST_ASSERT_EQUAL_STRING(TEST_LOG_TAG, s_logs.last.tag);
}

TEST_CASE("diag log: ESP_DRAM_LOGE is not captured", "[esp_diagnostics][log]")
{
    log_hook_setup();
    ESP_DRAM_LOGE(DRAM_STR(TEST_LOG_TAG), "dram %d", 5);
    log_hook_teardown();

    TEST_ASSERT_EQUAL(0, s_logs.count);
}

#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(5, 5, 0) && ESP_LOG_VERSION == 2
TEST_CASE("diag log: NULL tag is captured with an empty tag", "[esp_diagnostics][log]")
{
    log_hook_setup();
    ESP_LOGE(NULL, "null tag %d", 3);
    log_hook_teardown();

    TEST_ASSERT_EQUAL(1, s_logs.count);
    TEST_ASSERT_EQUAL_STRING("", s_logs.last.tag);
}
#endif
