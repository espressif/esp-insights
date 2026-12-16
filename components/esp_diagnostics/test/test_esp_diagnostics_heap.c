/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include <stdlib.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <unity.h>
#include <esp_rmaker_work_queue.h>
#include <esp_diagnostics.h>
#include <esp_diagnostics_metrics.h>
#include <esp_diagnostics_system_metrics.h>
#include <freertos/semphr.h>
#include "esp_diagnostics_internal.h"

TEST_CASE("diag: seconds to ticks does not overflow", "[esp_diagnostics][heap]")
{
    TEST_ASSERT_EQUAL(1, diag_sec_to_ticks(0));
    TEST_ASSERT_EQUAL(1000 / portTICK_PERIOD_MS, diag_sec_to_ticks(1));
    TEST_ASSERT_EQUAL(3600 * 1000 / portTICK_PERIOD_MS, diag_sec_to_ticks(3600));
    /* 4294967 s * 1000 does not fit in 32 bits */
    TEST_ASSERT_EQUAL((TickType_t)(4294967ULL * 1000 / portTICK_PERIOD_MS), diag_sec_to_ticks(4294967));
    /* 536870912 s * 1000 wraps a 32-bit value to 0. The result is the longest period. */
    TEST_ASSERT_EQUAL(portMAX_DELAY - 1, diag_sec_to_ticks(536870912));
    TEST_ASSERT_EQUAL(portMAX_DELAY - 1, diag_sec_to_ticks(UINT32_MAX));
}

#if CONFIG_DIAG_ENABLE_HEAP_METRICS

static int s_alloc_fail_reports;
/* When set, the write callback takes this lock, as a data store write does */
static SemaphoreHandle_t s_store_lock;
static int s_lock_timeouts;
static TaskHandle_t s_report_task;

static esp_err_t heap_write_cb(const char *tag, void *data, size_t len, void *cb_arg)
{
    const esp_diag_data_pt_t *pt = data;
    if (strcmp(pt->key, "alloc_fail") == 0) {
        if (s_store_lock) {
            if (xSemaphoreTake(s_store_lock, pdMS_TO_TICKS(200)) != pdTRUE) {
                s_lock_timeouts++;
                return ESP_FAIL;
            }
            xSemaphoreGive(s_store_lock);
        }
        s_report_task = xTaskGetCurrentTaskHandle();
        s_alloc_fail_reports++;
    }
    return ESP_OK;
}

static void heap_start(void)
{
    static bool queue_started;
    if (!queue_started) {
        TEST_ASSERT_EQUAL(ESP_OK, esp_rmaker_work_queue_init());
        TEST_ASSERT_EQUAL(ESP_OK, esp_rmaker_work_queue_start());
        queue_started = true;
    }
    esp_diag_metrics_config_t cfg = { .write_cb = heap_write_cb };
    esp_diag_metrics_deinit();
    TEST_ASSERT_EQUAL(ESP_OK, esp_diag_metrics_init(&cfg));
    TEST_ASSERT_EQUAL(ESP_OK, esp_diag_heap_metrics_init());
    s_alloc_fail_reports = 0;
}

static void heap_stop(void)
{
    TEST_ASSERT_EQUAL(ESP_OK, esp_diag_heap_metrics_deinit());
    esp_diag_metrics_unregister_all();
    esp_diag_metrics_deinit();
}

TEST_CASE("diag heap: a very long interval does not overflow to 0 ticks", "[esp_diagnostics][heap]")
{
    heap_start();
    /* 536870912 s * 1000 wraps a 32-bit value to 0 */
    esp_diag_heap_metrics_reset_interval(536870912);
    vTaskDelay(pdMS_TO_TICKS(100));     /* the timer task applies the new period */
    esp_diag_heap_metrics_reset_interval(30);
    heap_stop();
}

TEST_CASE("diag heap: heap metrics can be initialised again", "[esp_diagnostics][heap]")
{
    for (int i = 0; i < 3; i++) {
        heap_start();
        heap_stop();
    }
}

TEST_CASE("diag heap: allocation failure is reported from the work queue", "[esp_diagnostics][heap]")
{
    heap_start();
    void *p = malloc(64 * 1024 * 1024);     /* cannot succeed */
    TEST_ASSERT_NULL(p);
    vTaskDelay(pdMS_TO_TICKS(100));
    TEST_ASSERT_EQUAL(1, s_alloc_fail_reports);
    heap_stop();

    /* nothing is reported once heap metrics are deinitialised */
    p = malloc(64 * 1024 * 1024);
    TEST_ASSERT_NULL(p);
    vTaskDelay(pdMS_TO_TICKS(100));
    TEST_ASSERT_EQUAL(1, s_alloc_fail_reports);
}
TEST_CASE("diag heap: allocation failure with the store lock held does not deadlock", "[esp_diagnostics][heap]")
{
    /* The failing task holds the lock that the report needs, as the data store
     * does when it allocates while posting an event. A report made inside the
     * failed allocation would wait on the lock that its own task holds.
     */
    s_store_lock = xSemaphoreCreateMutex();
    TEST_ASSERT_NOT_NULL(s_store_lock);
    s_lock_timeouts = 0;
    s_report_task = NULL;
    heap_start();

    TEST_ASSERT_EQUAL(pdTRUE, xSemaphoreTake(s_store_lock, 0));
    void *p = malloc(64 * 1024 * 1024);     /* cannot succeed */
    TEST_ASSERT_NULL(p);
    xSemaphoreGive(s_store_lock);
    vTaskDelay(pdMS_TO_TICKS(300));

    TEST_ASSERT_EQUAL(0, s_lock_timeouts);
    TEST_ASSERT_EQUAL(1, s_alloc_fail_reports);
    /* the report ran in another task, after the lock was released */
    TEST_ASSERT_NOT_EQUAL(xTaskGetCurrentTaskHandle(), s_report_task);

    heap_stop();
    vSemaphoreDelete(s_store_lock);
    s_store_lock = NULL;
}
#endif /* CONFIG_DIAG_ENABLE_HEAP_METRICS */
