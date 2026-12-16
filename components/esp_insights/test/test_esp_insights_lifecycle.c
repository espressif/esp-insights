/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include <esp_err.h>
#include <esp_log.h>
#include <esp_heap_caps.h>
#include <esp_event.h>
#include <esp_netif.h>
#include <nvs_flash.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>
#include <unity.h>
#include <esp_rmaker_work_queue.h>
#include <esp_diagnostics.h>
#include <esp_diag_data_store.h>
#include <esp_insights.h>

#if CONFIG_ESP_INSIGHTS_ENABLED

#define LC_TAG "insights_lc"

static esp_insights_config_t s_config = {
    .log_type = ESP_DIAG_LOG_TYPE_ERROR,
    .node_id = "lifecycle_test",
};

/* The work queue, event loop and netif are shared and never torn down */
static void lifecycle_setup(void)
{
    static bool done;
    if (done) {
        return;
    }
    esp_err_t err = nvs_flash_init();
    TEST_ASSERT_TRUE(err == ESP_OK || err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND);
    esp_netif_init();
    err = esp_event_loop_create_default();
    TEST_ASSERT_TRUE(err == ESP_OK || err == ESP_ERR_INVALID_STATE);
    TEST_ASSERT_EQUAL(ESP_OK, esp_rmaker_work_queue_init());
    TEST_ASSERT_EQUAL(ESP_OK, esp_rmaker_work_queue_start());
    done = true;
}

/* Drops the test logs: the RTC store keeps them across a soft reset, and
 * the data store tests expect an empty store.
 */
static void insights_disable(void)
{
    esp_diag_data_discard_data();
    esp_insights_disable();
}

/* Lets the work queue run the cleanup that disable queues */
static void settle(void)
{
    vTaskDelay(pdMS_TO_TICKS(200));
}

static uint8_t s_read_buf[2048];

/* Logs one error and checks that it reached the critical store */
static void assert_error_log_captured(void)
{
    int before = esp_diag_data_store_critical_read(s_read_buf, sizeof(s_read_buf));
    /* esp_log_write() is wrapped on every IDF version. ESP_LOGE needs the IDF v5.5+ wrapper. */
    esp_log_write(ESP_LOG_ERROR, LC_TAG, "lifecycle test error %d\n", 1);
    int after = esp_diag_data_store_critical_read(s_read_buf, sizeof(s_read_buf));
    TEST_ASSERT_GREATER_THAN_MESSAGE(before, after, "error log was not captured");
}

TEST_CASE("insights lifecycle: enable, disable and enable again", "[esp_insights][lifecycle]")
{
    lifecycle_setup();
    TEST_ASSERT_EQUAL(ESP_OK, esp_insights_enable(&s_config));
    assert_error_log_captured();
    insights_disable();
    settle();

    TEST_ASSERT_EQUAL(ESP_OK, esp_insights_enable(&s_config));
    assert_error_log_captured();
    insights_disable();
    settle();
}

TEST_CASE("insights lifecycle: the node id is kept until deinit", "[esp_insights][lifecycle]")
{
    lifecycle_setup();
    TEST_ASSERT_EQUAL(ESP_OK, esp_insights_enable(&s_config));
    char kept[64];
    strlcpy(kept, esp_insights_get_node_id(), sizeof(kept));
    insights_disable();
    settle();

    /* the transport still uses the old id, so a new one is ignored with a warning */
    esp_insights_config_t other = s_config;
    other.node_id = "another_node";
    TEST_ASSERT_EQUAL(ESP_OK, esp_insights_enable(&other));
    TEST_ASSERT_EQUAL_STRING(kept, esp_insights_get_node_id());
    insights_disable();
    settle();
}

TEST_CASE("insights lifecycle: disable then enable at once", "[esp_insights][lifecycle]")
{
    lifecycle_setup();
    TEST_ASSERT_EQUAL(ESP_OK, esp_insights_enable(&s_config));
    insights_disable();
    /* no settle: the queued cleanup must not free what this enable uses */
    TEST_ASSERT_EQUAL(ESP_OK, esp_insights_enable(&s_config));
    settle();
    assert_error_log_captured();
    insights_disable();
    settle();
}

static esp_err_t dummy_write_cb(void *data, size_t len, void *priv)
{
    return ESP_OK;
}

TEST_CASE("insights lifecycle: enable works after a failed enable", "[esp_insights][lifecycle]")
{
    lifecycle_setup();
    /* Make enable fail: the log hook is already taken */
    esp_diag_log_config_t hook = { .write_cb = dummy_write_cb };
    TEST_ASSERT_EQUAL(ESP_OK, esp_diag_log_hook_init(&hook));
    TEST_ASSERT_NOT_EQUAL(ESP_OK, esp_insights_enable(&s_config));
    settle();
    TEST_ASSERT_EQUAL(ESP_OK, esp_diag_log_hook_deinit());

    TEST_ASSERT_EQUAL(ESP_OK, esp_insights_enable(&s_config));
    assert_error_log_captured();
    insights_disable();
    settle();
}

TEST_CASE("insights lifecycle: enable and disable do not leak", "[esp_insights][lifecycle]")
{
    lifecycle_setup();
    /* one cycle first, for allocations that are kept on purpose (lock, node id) */
    TEST_ASSERT_EQUAL(ESP_OK, esp_insights_enable(&s_config));
    insights_disable();
    settle();

    size_t free_before = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    for (int i = 0; i < 5; i++) {
        TEST_ASSERT_EQUAL(ESP_OK, esp_insights_enable(&s_config));
        insights_disable();
        settle();
    }
    size_t free_after = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    printf("heap before %u, after %u\n", (unsigned) free_before, (unsigned) free_after);
    TEST_ASSERT_LESS_THAN_MESSAGE(512, (int) free_before - (int) free_after, "enable/disable leaks memory");
}

/* Holds the work queue: work queued after this runs only once it is released */
static SemaphoreHandle_t s_hold;

static void hold_work(void *arg)
{
    xSemaphoreTake(s_hold, portMAX_DELAY);
}

static void hold_queue(void)
{
    s_hold = xSemaphoreCreateBinary();
    TEST_ASSERT_NOT_NULL(s_hold);
    TEST_ASSERT_EQUAL(ESP_OK, esp_rmaker_work_queue_add_task(hold_work, NULL));
    vTaskDelay(pdMS_TO_TICKS(20));  /* let the queue task start it */
}

static void release_queue(int holders)
{
    for (int i = 0; i < holders; i++) {
        xSemaphoreGive(s_hold);
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    settle();
    vSemaphoreDelete(s_hold);
    s_hold = NULL;
}

TEST_CASE("insights lifecycle: cleanups queued before an enable skip", "[esp_insights][lifecycle]")
{
    lifecycle_setup();
    TEST_ASSERT_EQUAL(ESP_OK, esp_insights_enable(&s_config));
    hold_queue();
    insights_disable();     /* its cleanup waits behind the held work */
    TEST_ASSERT_EQUAL(ESP_OK, esp_insights_enable(&s_config));
    insights_disable();
    TEST_ASSERT_EQUAL(ESP_OK, esp_insights_enable(&s_config));

    /* both queued cleanups now run. Neither may free what this enable uses. */
    size_t free_before = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    release_queue(1);
    size_t free_after = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    printf("heap before %u, after %u\n", (unsigned) free_before, (unsigned) free_after);
    TEST_ASSERT_LESS_THAN_MESSAGE(512, (int) free_after - (int) free_before, "a stale cleanup freed the buffers");
    assert_error_log_captured();
    insights_disable();
    settle();
}

TEST_CASE("insights lifecycle: disable with a full work queue keeps the buffers", "[esp_insights][lifecycle]")
{
    lifecycle_setup();
    TEST_ASSERT_EQUAL(ESP_OK, esp_insights_enable(&s_config));
    /* Hold the queue, then fill it, as if Insights work were running */
    hold_queue();
    int holders = 1;
    while (esp_rmaker_work_queue_add_task(hold_work, NULL) == ESP_OK) {
        holders++;
        TEST_ASSERT_LESS_THAN(64, holders);
    }

    size_t free_before = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    insights_disable();     /* its cleanup cannot be queued */
    size_t free_after = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    printf("heap before %u, after %u\n", (unsigned) free_before, (unsigned) free_after);
    /* freeing now would pull the buffers from under the running work */
    TEST_ASSERT_LESS_THAN_MESSAGE(512, (int) free_after - (int) free_before, "buffers freed while work may run");

    release_queue(holders);
    /* the kept buffers are reused */
    TEST_ASSERT_EQUAL(ESP_OK, esp_insights_enable(&s_config));
    assert_error_log_captured();
    insights_disable();
    settle();
}

TEST_CASE("insights lifecycle: data logged before a disable is kept", "[esp_insights][lifecycle]")
{
    lifecycle_setup();
    TEST_ASSERT_EQUAL(ESP_OK, esp_insights_enable(&s_config));
    esp_diag_data_discard_data();
    esp_log_write(ESP_LOG_ERROR, LC_TAG, "kept across re-enable %d\n", 2);
    int before = esp_diag_data_store_critical_read(s_read_buf, sizeof(s_read_buf));
    TEST_ASSERT_GREATER_THAN(0, before);
    esp_insights_disable();     /* not insights_disable(): keep the data */
    settle();

    /* the data store init in this enable must not run the boot-time checks again */
    TEST_ASSERT_EQUAL(ESP_OK, esp_insights_enable(&s_config));
    int after = esp_diag_data_store_critical_read(s_read_buf, sizeof(s_read_buf));
    TEST_ASSERT_EQUAL_MESSAGE(before, after, "re-enable discarded the stored data");
    insights_disable();
    settle();
}

#endif /* CONFIG_ESP_INSIGHTS_ENABLED */
