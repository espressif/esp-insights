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
#include <nvs_flash.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/semphr.h>
#include <unity.h>
#include <esp_rmaker_work_queue.h>
#include <esp_rmaker_common_events.h>
#include <esp_diagnostics.h>
#include <esp_diag_data_store.h>
#include <esp_insights.h>
#include <esp_insights_internal.h>
#include "esp_insights_client_data.h"
#include "test_fake_wifi.h"

#if CONFIG_ESP_INSIGHTS_ENABLED

static esp_insights_config_t s_config = {
    .log_type = ESP_DIAG_LOG_TYPE_ERROR,
    .node_id = "send_test",
};

static void send_setup(void)
{
    esp_err_t err = nvs_flash_init();
    TEST_ASSERT_TRUE(err == ESP_OK || err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND);
    esp_netif_init();
    err = esp_event_loop_create_default();
    TEST_ASSERT_TRUE(err == ESP_OK || err == ESP_ERR_INVALID_STATE);
    /* both are no-ops when the queue already runs */
    TEST_ASSERT_EQUAL(ESP_OK, esp_rmaker_work_queue_init());
    TEST_ASSERT_EQUAL(ESP_OK, esp_rmaker_work_queue_start());
}

/* Lets the work queue run what was queued */
static void settle(void)
{
    vTaskDelay(pdMS_TO_TICKS(200));
}

/* Ends a test. The data is dropped: the RTC store keeps it across a soft reset. */
static void send_teardown(void)
{
    test_fake_wifi_set(false);
    esp_diag_data_discard_data();
    esp_insights_disable();
    settle();
    esp_insights_transport_unregister();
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

/* Fills the held work queue and returns the number of free entries it had.
 * Release it with release_queue(n + 1).
 */
static int fill_queue(void)
{
    int n = 0;
    while (n < 64 && esp_rmaker_work_queue_add_task(hold_work, NULL) == ESP_OK) {
        n++;
    }
    return n;
}

/* Free entries in the work queue, with nothing else queued */
static int queue_room(void)
{
    hold_queue();
    int room = fill_queue();
    release_queue(room + 1);
    return room;
}

/* A transport that drops every send until s_up is set, like the MQTT glue
 * while it connects
 */
static bool s_up;
static int s_calls;
static int s_boot_sends;

static int s_meta_sends;
static bool s_meta_async; /* metadata is acked later, like over MQTT */

static bool has_text(const void *data, size_t len, const char *text)
{
    size_t n = strlen(text);
    for (size_t i = 0; i + n <= len; i++) {
        if (memcmp((const uint8_t *) data + i, text, n) == 0) {
            return true;
        }
    }
    return false;
}

/* Dropped sends left that log a warning, like the MQTT glue. The limit ends a send
 * loop, so a regression fails the test instead of hanging it.
 */
static int s_drop_warns;

static int fake_data_send(void *data, size_t len)
{
    s_calls++;
    if (!s_up) {
        if (s_drop_warns > 0) {
            s_drop_warns--;
            ESP_LOGW("send_test", "Dropping publish: MQTT connect in progress");
        }
        return -1;
    }
    /* The first byte is the message type. 3 is metadata, and the metadata of
     * the command-response configs. Only the first one lists metrics or params.
     */
    if (len > 0 && ((uint8_t *) data)[0] == 3 &&
            (has_text(data, len, "metrics") || has_text(data, len, "params"))) {
        s_meta_sends++;
        if (s_meta_async) {
            return 7;   /* never acked */
        }
    }
    /* Only the boot message has the chip revision */
    if (has_text(data, len, "chip_rev")) {
        s_boot_sends++;
    }
    return 0;
}

static void enable_with_fake_transport(bool up)
{
    send_setup();
    esp_insights_transport_config_t transport = {
        .callbacks.data_send = fake_data_send,
    };
    s_up = up;
    s_calls = 0;
    s_boot_sends = 0;
    s_meta_sends = 0;
    TEST_ASSERT_EQUAL(ESP_OK, esp_insights_transport_register(&transport));
    test_fake_wifi_set(true);
    TEST_ASSERT_EQUAL(ESP_OK, esp_insights_enable(&s_config));
    settle();
}

TEST_CASE("insights send: a burst of low memory events queues one send", "[esp_insights][send]")
{
    enable_with_fake_transport(true);
    int room = queue_room();

    hold_queue();
    for (int i = 0; i < 16; i++) {
        esp_event_post(ESP_DIAG_DATA_STORE_EVENT, ESP_DIAG_DATA_STORE_EVENT_CRITICAL_DATA_LOW_MEM,
                       NULL, 0, portMAX_DELAY);
    }
    vTaskDelay(pdMS_TO_TICKS(50));
    int left = fill_queue();
    release_queue(left + 1);
    printf("room %d, after the events %d\n", room, left);

    send_teardown();
    TEST_ASSERT_GREATER_THAN(2, room);
    TEST_ASSERT_EQUAL_MESSAGE(room - 1, left, "low memory events queued more than one send");
}

/* Free entries the work queue has left after one low memory event */
static int room_after_low_mem_event(void)
{
    hold_queue();
    esp_event_post(ESP_DIAG_DATA_STORE_EVENT, ESP_DIAG_DATA_STORE_EVENT_CRITICAL_DATA_LOW_MEM,
                   NULL, 0, portMAX_DELAY);
    vTaskDelay(pdMS_TO_TICKS(50));
    int left = fill_queue();
    release_queue(left + 1);
    return left;
}

TEST_CASE("insights send: a send queued before a deinit does not block the next session", "[esp_insights][send]")
{
    /* queue a send on a work queue that has not started */
    send_setup();
    TEST_ASSERT_EQUAL(ESP_OK, esp_rmaker_work_queue_deinit());
    TEST_ASSERT_EQUAL(ESP_OK, esp_rmaker_work_queue_init());
    esp_insights_transport_config_t transport = {
        .callbacks.data_send = fake_data_send,
    };
    s_up = true;
    TEST_ASSERT_EQUAL(ESP_OK, esp_insights_transport_register(&transport));
    test_fake_wifi_set(true);
    TEST_ASSERT_EQUAL(ESP_OK, esp_insights_enable(&s_config));
    esp_event_post(ESP_DIAG_DATA_STORE_EVENT, ESP_DIAG_DATA_STORE_EVENT_CRITICAL_DATA_LOW_MEM,
                   NULL, 0, portMAX_DELAY);
    vTaskDelay(pdMS_TO_TICKS(50));
    /* deletes the work queue and the send queued on it */
    esp_insights_deinit();

    enable_with_fake_transport(true);
    int room = queue_room();
    int left = room_after_low_mem_event();
    printf("room %d, after the event %d\n", room, left);

    send_teardown();
    TEST_ASSERT_EQUAL_MESSAGE(room - 1, left, "a low memory event queued no send after the deinit");
}

/* Posts what the MQTT glue in rmaker_common posts when MQTT connects */
static void post_mqtt_connected(void)
{
    esp_event_post(RMAKER_COMMON_EVENT, RMAKER_MQTT_EVENT_CONNECTED, NULL, 0, portMAX_DELAY);
}

TEST_CASE("insights send: the boot message is sent when MQTT connects", "[esp_insights][send]")
{
    enable_with_fake_transport(false);
    int dropped = s_calls;
    int room = queue_room();

    /* the next periodic send is a minute away */
    hold_queue();
    for (int i = 0; i < 16; i++) {
        post_mqtt_connected();
    }
    vTaskDelay(pdMS_TO_TICKS(50));
    int left = fill_queue();
    s_up = true;
    release_queue(left + 1);
    int boot_sends = s_boot_sends;
    printf("dropped %d, boot sends %d, room %d, after the connects %d\n", dropped, boot_sends, room, left);

    send_teardown();
    TEST_ASSERT_GREATER_THAN_MESSAGE(0, dropped, "enable did not try to send");
    TEST_ASSERT_EQUAL_MESSAGE(1, boot_sends, "the boot message was not sent on connect");
    TEST_ASSERT_EQUAL_MESSAGE(room - 1, left, "connects queued more than one send");
}

TEST_CASE("insights send: an MQTT reconnect with nothing dropped queues no send", "[esp_insights][send]")
{
    enable_with_fake_transport(true);
    int boot_sends = s_boot_sends;
    int room = queue_room();

    hold_queue();
    post_mqtt_connected();
    vTaskDelay(pdMS_TO_TICKS(50));
    int left = fill_queue();
    release_queue(left + 1);
    printf("boot sends %d, room %d, after the connect %d\n", boot_sends, room, left);

    send_teardown();
    TEST_ASSERT_EQUAL_MESSAGE(1, boot_sends, "enable did not send the boot message");
    TEST_ASSERT_EQUAL_MESSAGE(room, left, "a reconnect queued a send with nothing to send");
}

TEST_CASE("insights send: after a failed send, low memory events wait for MQTT to connect", "[esp_insights][send]")
{
    enable_with_fake_transport(true);
    int room = queue_room();

    s_up = false;
    ESP_LOGE("send_test", "a record to send");
    TEST_ASSERT_EQUAL(ESP_OK, esp_insights_send_data());
    settle();
    int after_event = room_after_low_mem_event();

    hold_queue();
    post_mqtt_connected();
    vTaskDelay(pdMS_TO_TICKS(50));
    int after_connect = fill_queue();
    release_queue(after_connect + 1);
    printf("room %d, after the event %d, after the connect %d\n", room, after_event, after_connect);

    send_teardown();
    TEST_ASSERT_EQUAL_MESSAGE(room, after_event, "a low memory event queued a send after a failed send");
    TEST_ASSERT_EQUAL_MESSAGE(room - 1, after_connect, "a connect queued no send after a failed send");
}

TEST_CASE("insights send: dropped sends with a full store do not loop", "[esp_insights][send]")
{
    /* Each drop logs a warning. With a full store, that log fails and posts the
     * low memory event again.
     */
    send_setup();
    esp_insights_transport_config_t transport = {
        .callbacks.data_send = fake_data_send,
    };
    esp_insights_config_t config = s_config;
    config.log_type = ESP_DIAG_LOG_TYPE_ERROR | ESP_DIAG_LOG_TYPE_WARNING;
    s_up = false;
    s_drop_warns = 100;
    TEST_ASSERT_EQUAL(ESP_OK, esp_insights_transport_register(&transport));
    test_fake_wifi_set(true);
    TEST_ASSERT_EQUAL(ESP_OK, esp_insights_enable(&config));
    settle();

    /* fill the critical store */
    for (int i = 0; i < 150; i++) {
        ESP_LOGE("send_test", "a record that fills the critical store, number %d", i);
    }
    /* With the store full, this log fails and posts the low memory event */
    s_calls = 0;
    s_drop_warns = 50;
    ESP_LOGE("send_test", "one more record for the full store");
    vTaskDelay(pdMS_TO_TICKS(2000));
    int calls = s_calls;
    s_drop_warns = 0;
    s_up = true;
    settle();
    printf("sends in 2 s with a full store: %d\n", calls);

    send_teardown();
    TEST_ASSERT_LESS_THAN_MESSAGE(10, calls, "dropped sends kept queuing sends");
}

#if CONFIG_DIAG_ENABLE_METRICS || CONFIG_DIAG_ENABLE_VARIABLES
TEST_CASE("insights send: metadata in flight is not sent again", "[esp_insights][send]")
{
    /* the metadata reads as changed until its ack stores the CRC */
    send_setup();
    TEST_ASSERT_EQUAL(ESP_OK, esp_insights_meta_nvs_crc_set(~esp_diag_meta_crc_get()));
    s_meta_async = true;
    enable_with_fake_transport(true);
    int first = s_meta_sends;
    TEST_ASSERT_EQUAL(ESP_OK, esp_insights_send_data());
    settle();
    int total = s_meta_sends;
    s_meta_async = false;
    printf("metadata sends: enable %d, total %d\n", first, total);

    send_teardown();
    TEST_ASSERT_EQUAL_MESSAGE(1, first, "enable did not send the metadata");
    TEST_ASSERT_EQUAL_MESSAGE(1, total, "the metadata in flight was sent again");
}
#endif

#endif /* CONFIG_ESP_INSIGHTS_ENABLED */
