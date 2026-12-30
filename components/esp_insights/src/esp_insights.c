/*
 * SPDX-FileCopyrightText: 2021-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <freertos/FreeRTOS.h>
#include <freertos/timers.h>
#include <freertos/semphr.h>

#include <string.h>
#include <esp_log.h>
#include <esp_wifi.h>
#if CONFIG_ESP_COREDUMP_ENABLE
#include <esp_core_dump.h>
#endif

#include <nvs.h>
#include <esp_crc.h>
#include <esp_diag_data_store.h>
#include <esp_diagnostics.h>
#include <esp_diagnostics_metrics.h>
#include <esp_diagnostics_variables.h>
#include <esp_diagnostics_system_metrics.h>
#include <esp_diagnostics_network_variables.h>
#include <esp_rmaker_utils.h>
#include <esp_rmaker_factory.h>
#include <esp_rmaker_work_queue.h>
#include <esp_rmaker_common_events.h>
#include <esp_insights.h>
#include <esp_insights_internal.h>

#include "esp_insights_client_data.h"
#include "esp_insights_encoder.h"
#include "esp_insights_cbor_encoder.h"
#include "esp_insights_cbor_decoder.h"

#ifdef CONFIG_ESP_INSIGHTS_CMD_RESP_ENABLED
#define INSIGHTS_CMD_RESP 1
#endif

#include <esp_mac.h>

#define INSIGHTS_DEBUG_ENABLED      CONFIG_ESP_INSIGHTS_DEBUG_ENABLED

#if CONFIG_ESP_INSIGHTS_CLOUD_POST_MIN_INTERVAL_SEC > CONFIG_ESP_INSIGHTS_CLOUD_POST_MAX_INTERVAL_SEC
#error "CONFIG_ESP_INSIGHTS_CLOUD_POST_MIN_INTERVAL_SEC must be less than or equal to CONFIG_ESP_INSIGHTS_CLOUD_POST_MAX_INTERVAL_SEC"
#endif

#define CLOUD_REPORTING_PERIOD_MIN_SEC    CONFIG_ESP_INSIGHTS_CLOUD_POST_MIN_INTERVAL_SEC
#define CLOUD_REPORTING_PERIOD_MAX_SEC    CONFIG_ESP_INSIGHTS_CLOUD_POST_MAX_INTERVAL_SEC
#define CLOUD_REPORTING_TIMEOUT_TICKS     ((30 * 1000) / portTICK_PERIOD_MS)

#if defined(CONFIG_DIAG_DATA_STORE_RTC) || defined(CONFIG_DIAG_DATA_STORE_RAM)

#if CONFIG_DIAG_DATA_STORE_RTC
#define DATA_STORE_SIZE CONFIG_RTC_STORE_DATA_SIZE
#else
#define DATA_STORE_SIZE CONFIG_RAM_STORE_DATA_SIZE
#endif

#if DATA_STORE_SIZE > (1024 * 4)
#define INSIGHTS_DATA_MAX_SIZE  (DATA_STORE_SIZE - 1024)
#else
#define INSIGHTS_DATA_MAX_SIZE  DATA_STORE_SIZE
#endif

#else /* defined(CONFIG_DIAG_DATA_STORE_RTC) || defined(CONFIG_DIAG_DATA_STORE_RAM) */
/* TODO: Hardcoding it to 6K but needs to think about clearer way to define this */
#define INSIGHTS_DATA_MAX_SIZE (1024 * 6)
#endif /* defined(CONFIG_DIAG_DATA_STORE_RTC) || defined(CONFIG_DIAG_DATA_STORE_RAM) */

#define INSIGHTS_READ_BUF_SIZE  (1024)  // read this much data from data store in one go

#define SEND_INSIGHTS_META (CONFIG_DIAG_ENABLE_METRICS || CONFIG_DIAG_ENABLE_VARIABLES)

/* TAG for reporting generic miscellaneous insights. Different from ESP_LOGx tag */
#define TAG_DIAG            "diag"
#define KEY_LOG_WR_FAIL     "log_wr_fail"

#define DIAG_DATA_STORE_CRC_KEY "rtc_buf_sha"
#define INSIGHTS_NVS_NAMESPACE  "storage"

ESP_EVENT_DEFINE_BASE(INSIGHTS_EVENT);

#ifdef CONFIG_ESP_INSIGHTS_ENABLED

static const char *TAG = "esp_insights"; /* tag for ESP_LOGx */

typedef struct esp_insights_entry {
    esp_rmaker_work_fn_t work_fn;
    TimerHandle_t timer;
    uint32_t min_seconds;
    uint32_t max_seconds;
    uint32_t cur_seconds;
    void *priv_data;
} esp_insights_entry_t;

typedef struct {
    uint8_t *scratch_buf;
    uint8_t *read_buf;      // buffer to hold data read from RTC buf
    int data_msg_id;
    TickType_t data_msg_tick;   /* when data_msg_id was sent */
    uint32_t data_msg_len;
    SemaphoreHandle_t data_lock;
    char app_sha256[DIAG_HEX_SHA_SIZE + 1];
    bool data_sent;
#if SEND_INSIGHTS_META
    bool meta_msg_pending;
    uint32_t meta_msg_id;
    TickType_t meta_msg_tick;   /* when meta_msg_id was sent */
    uint32_t meta_crc;
#endif /* SEND_INSIGHTS_META */
    bool data_send_inprogress;
    bool send_again;    /* a send was requested while one was in progress */
    uint32_t log_write_fail_cnt; /* Count of failed log write */
    TimerHandle_t data_send_timer; /* timer to reset data_send_inprogress flag on timeout */
    char *node_id;
    int boot_msg_id;   /* To track whether first message is sent or not, -1:failed, 0:success, >0:inprogress */
    TickType_t boot_msg_tick;   /* when boot_msg_id was sent */
#if INSIGHTS_CMD_RESP
    int conf_msg_id;
    TickType_t conf_msg_tick;   /* when conf_msg_id was sent */
#endif
    bool init_done;     /* esp_insights_init() done, until esp_insights_deinit() */
    bool first_call_queued; /* an esp_insights_first_call() is queued and has not run */
    bool send_queued;   /* a send from queue_send() is queued and has not started */
    TickType_t send_queued_tick;    /* when send_queued was set */
    bool send_failed;   /* the transport did not take the last message */
    bool enabled;       /* insights enable is done */
    bool log_hook_init; /* the log hook was initialised by insights */
    uint32_t cleanup_gen;   /* a queued cleanup runs only if this has not changed since */
} esp_insights_data_t;

static esp_insights_data_t s_insights_data;
/* Static, so a timer callback that fires late never touches freed memory */
static esp_insights_entry_t s_periodic_entry;
static esp_insights_entry_t *s_periodic_insights_entry;

static void insights_periodic_handler(void *priv_data);

/* Runs the send that queue_send() queued */
static void queued_send_handler(void *priv_data)
{
    xSemaphoreTake(s_insights_data.data_lock, portMAX_DELAY);
    s_insights_data.send_queued = false;
    xSemaphoreGive(s_insights_data.data_lock);
    insights_periodic_handler(priv_data);
}

/* Queues a send for an event. Events that come before it starts share it,
 * so a burst of events adds at most one entry to the work queue.
 * Whoever deletes the work queue drops the queued send. RainMaker can delete it
 * without an Insights deinit, so a send queued a timeout ago counts as lost.
 */
static esp_err_t queue_send(void)
{
    xSemaphoreTake(s_insights_data.data_lock, portMAX_DELAY);
    TickType_t now = xTaskGetTickCount();
    bool queue = !s_insights_data.send_queued ||
                 now - s_insights_data.send_queued_tick > CLOUD_REPORTING_TIMEOUT_TICKS;
    if (queue) {
        s_insights_data.send_queued = true;
        s_insights_data.send_queued_tick = now;
    }
    xSemaphoreGive(s_insights_data.data_lock);
    if (!queue) {
        return ESP_OK;
    }
    esp_err_t err = esp_rmaker_work_queue_add_task(queued_send_handler, NULL);
    if (err != ESP_OK) {
        xSemaphoreTake(s_insights_data.data_lock, portMAX_DELAY);
        s_insights_data.send_queued = false;
        xSemaphoreGive(s_insights_data.data_lock);
    }
    return err;
}

/* Ends the data send in progress. Must be called with data_lock held.
 * A send requested meanwhile, such as on a low memory event, runs now.
 */
static void data_send_done(void)
{
    s_insights_data.data_send_inprogress = false;
    if (s_insights_data.send_again) {
        s_insights_data.send_again = false;
        esp_rmaker_work_queue_add_task(insights_periodic_handler, NULL);
    }
}

/* Sends a message, and notes whether the transport took it */
static int transport_send(void *data, size_t len)
{
    int msg_id = esp_insights_transport_data_send(data, len);
    xSemaphoreTake(s_insights_data.data_lock, portMAX_DELAY);
    s_insights_data.send_failed = msg_id < 0;
    xSemaphoreGive(s_insights_data.data_lock);
    return msg_id;
}

extern esp_err_t esp_insights_cmd_resp_init(void);

static void esp_insights_first_call(void *priv_data)
{
    if (!priv_data) {
        return;
    }
    esp_insights_entry_t *entry = (esp_insights_entry_t *)priv_data;
    /* Disable clears `enabled` under this lock before it deletes the timer */
    xSemaphoreTake(s_insights_data.data_lock, portMAX_DELAY);
    s_insights_data.first_call_queued = false;
    if (s_insights_data.enabled && entry == s_periodic_insights_entry && entry->timer) {
        esp_rmaker_work_queue_add_task(entry->work_fn, entry->priv_data);
        /* Start timer here so that the function is called periodically */
        ESP_LOGI(TAG, "Scheduling Insights timer for %" PRIu32 " seconds.", entry->cur_seconds);
        xTimerStart(entry->timer, 0);
    }
    xSemaphoreGive(s_insights_data.data_lock);
}

/* Returns true if wifi is connected and insights is enabled, false otherwise */
static bool is_insights_active(void)
{
    wifi_ap_record_t ap_info;
    bool wifi_connected = esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK;
    return wifi_connected && s_insights_data.enabled;
}

/* Returns true if wifi is connected, false otherwise */
static bool is_wifi_connected(void)
{
    wifi_ap_record_t ap_info;
    bool wifi_connected = esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK;
    return wifi_connected;
}

/* This executes in the context of timer task.
 *
 * There is a dynamic logic to decide the next instance when the insights
 * data will be reported. Depending on whether data was sent or not during
 * the previous timeout, we double or halve the time period.
 * This ensures that data generally gets reported quick enough,
 * but if there's very frequent data being generated, it won't result
 * into too frequent publishes.
 * The period will keep changing between CLOUD_REPORTING_PERIOD_MIN_SEC and
 * CLOUD_REPORTING_PERIOD_MAX_SEC
 */
static void esp_insights_common_cb(TimerHandle_t handle)
{
    esp_insights_entry_t *entry = (esp_insights_entry_t *)pvTimerGetTimerID(handle);
    /* Check if any data was sent during the previous time out */
    xSemaphoreTake(s_insights_data.data_lock, portMAX_DELAY);
    bool l_data_sent = s_insights_data.data_sent;
    s_insights_data.data_sent = false;
    /* Disable clears `enabled` and the entry's timer under this lock before it
     * deletes the timer. A callback can run late, after a disable and the next
     * enable: then `handle` is the old timer, which is being deleted. Never
     * re-arm it.
     */
    if (!s_insights_data.enabled || !entry || handle != entry->timer) {
        xSemaphoreGive(s_insights_data.data_lock);
        return;
    }

    if (entry) {
        if (is_insights_active() == true) {
            esp_rmaker_work_queue_add_task(entry->work_fn, entry->priv_data);
        }
        /* If data was sent during previous timer interval, double the period */
        if (l_data_sent) {
            entry->cur_seconds <<= 1; /* Double the period */
            if (entry->cur_seconds > entry->max_seconds) {
                entry->cur_seconds = entry->max_seconds;
            }
        } else {
            /* If no data was sent during previous timer interval, halve the period */
            entry->cur_seconds >>= 1; /* Halve the period */
            if (entry->cur_seconds < entry->min_seconds) {
                entry->cur_seconds = entry->min_seconds;
            }
        }
        /* this runs in the timer task, so it must not block on the timer queue */
        xTimerChangePeriod(handle, (entry->cur_seconds * 1000)/ portTICK_PERIOD_MS, 0);
        xTimerStart(handle, 0);
    }
    xSemaphoreGive(s_insights_data.data_lock);
}

static esp_err_t esp_insights_unregister_periodic_handler(void)
{
    /* nothing is registered before enable creates the lock */
    if (!s_insights_data.data_lock) {
        return ESP_OK;
    }
    /* Clear the entry's timer under the lock, so a late callback sees that its
     * handle is no longer the current timer.
     */
    xSemaphoreTake(s_insights_data.data_lock, portMAX_DELAY);
    TimerHandle_t timer = s_periodic_insights_entry ? s_periodic_insights_entry->timer : NULL;
    if (s_periodic_insights_entry) {
        s_periodic_insights_entry->timer = NULL;
        s_periodic_insights_entry = NULL;
    }
    xSemaphoreGive(s_insights_data.data_lock);
    if (timer) {
        ESP_LOGI(TAG, "Stopping the periodic timer");
        if (xTimerIsTimerActive(timer) == pdTRUE) {
            xTimerStop(timer, portMAX_DELAY);
        }
        ESP_LOGI(TAG, "Deleting the periodic timer");
        xTimerDelete(timer, portMAX_DELAY);
    }
    return ESP_OK;
}

static esp_err_t esp_insights_register_periodic_handler(esp_rmaker_work_fn_t work_fn,
                                                        uint32_t min_seconds, uint32_t max_seconds,
                                                        void *priv_data)
{
    if (s_periodic_insights_entry) {
        ESP_LOGI(TAG, "s_periodic_insights_entry already registered");
        return ESP_OK;
    }

    if (!work_fn || (min_seconds == 0) || (max_seconds == 0)) {
        ESP_LOGI(TAG, "invalid params register_periodic_handler");
        return ESP_ERR_INVALID_ARG;
    }

    TimerHandle_t timer = xTimerCreate("test", (min_seconds * 1000) / portTICK_PERIOD_MS,
                                       pdFALSE, (void *)&s_periodic_entry, esp_insights_common_cb);
    if (!timer) {
        ESP_LOGI(TAG, "timer creation failed, line %d", __LINE__);
        return ESP_FAIL;
    }
    /* A late callback of an old timer reads the entry under this lock */
    xSemaphoreTake(s_insights_data.data_lock, portMAX_DELAY);
    memset(&s_periodic_entry, 0, sizeof(s_periodic_entry));
    s_periodic_insights_entry = &s_periodic_entry;
    s_periodic_insights_entry->work_fn = work_fn;
    s_periodic_insights_entry->priv_data = priv_data;
    s_periodic_insights_entry->min_seconds = min_seconds;
    s_periodic_insights_entry->max_seconds = max_seconds;
    s_periodic_insights_entry->cur_seconds = min_seconds;
    s_periodic_insights_entry->timer = timer;
    /* A first call queued by an earlier enable has not run yet. It serves this
     * entry too, so a disable and enable before the queue starts adds no second one.
     */
    bool queued = s_insights_data.first_call_queued;
    s_insights_data.first_call_queued = true;
    xSemaphoreGive(s_insights_data.data_lock);
    if (queued) {
        return ESP_OK;
    }
    /* esp_insights_first_call() adds work_fn to the queue and starts the periodic
     * timer. The work queue can run it before MQTT connects, as in RainMaker apps.
     * A send that MQTT drops then goes out when MQTT connects.
     */
    esp_err_t ret = esp_rmaker_work_queue_add_task(esp_insights_first_call, s_periodic_insights_entry);
    if (ret != ESP_OK) {
        ESP_LOGI(TAG, "failed to enqueue insights_first_call, line %d", __LINE__);
        xSemaphoreTake(s_insights_data.data_lock, portMAX_DELAY);
        s_insights_data.first_call_queued = false;
        xSemaphoreGive(s_insights_data.data_lock);
    }
    return ret;
}

static void data_send_timeout_cb(TimerHandle_t handle)
{
    xSemaphoreTake(s_insights_data.data_lock, portMAX_DELAY);
    /* The timer task can run this late. By then the message may be acked and the
     * next one sent. Act only if the message in flight was sent a full timeout ago.
     */
    if (s_insights_data.data_msg_id <= 0 ||
            xTaskGetTickCount() - s_insights_data.data_msg_tick < CLOUD_REPORTING_TIMEOUT_TICKS) {
        xSemaphoreGive(s_insights_data.data_lock);
        return;
    }
    data_send_done();
    /* The next send reads these records again. Forget this message, so a
     * late ack for it cannot release records that the next send has not sent.
     */
    s_insights_data.data_msg_id = 0;
    s_insights_data.data_msg_len = 0;
    if (s_insights_data.boot_msg_id > 0) {
        s_insights_data.boot_msg_id = -1;
    }
#if INSIGHTS_CMD_RESP
    if (s_insights_data.conf_msg_id > 0) {
        s_insights_data.conf_msg_id = -1;
    }
#endif
    xSemaphoreGive(s_insights_data.data_lock);
}

/* This executes in the context of default event loop task */
static void insights_event_handler(void* arg, esp_event_base_t event_base,
                                   int32_t event_id, void* event_data)
{
    esp_insights_transport_event_data_t *data = event_data;
    if (event_base != INSIGHTS_EVENT) {
        return;
    }
    switch(event_id) {
        case INSIGHTS_EVENT_TRANSPORT_SEND_SUCCESS:
            if (data && data->msg_id) {
                xSemaphoreTake(s_insights_data.data_lock, portMAX_DELAY);
                if (data->msg_id == s_insights_data.data_msg_id) {
#if INSIGHTS_DEBUG_ENABLED
                    ESP_LOGI(TAG, "Data message send success, msg_id:%d.", data ? data->msg_id : 0);
#endif
                    esp_diag_data_store_critical_release(s_insights_data.data_msg_len);
                    /* msg ids are reused, so release only once per send */
                    s_insights_data.data_msg_id = 0;
                    s_insights_data.data_msg_len = 0;
                    s_insights_data.data_sent = true;
                    if (s_insights_data.data_send_timer &&
                            xTimerIsTimerActive(s_insights_data.data_send_timer) == pdTRUE) {
                        xTimerStop(s_insights_data.data_send_timer, portMAX_DELAY);
                    }
                    data_send_done();
#if SEND_INSIGHTS_META
                } else if (s_insights_data.meta_msg_pending && data->msg_id == s_insights_data.meta_msg_id) {
#if INSIGHTS_DEBUG_ENABLED
                    ESP_LOGI(TAG, "Meta message send success, msg_id:%d.", data ? data->msg_id : 0);
#endif
                    esp_insights_meta_nvs_crc_set(s_insights_data.meta_crc);
                    s_insights_data.meta_msg_pending = false;
                    s_insights_data.data_sent = true;
#endif /* SEND_INSIGHTS_META */
                } else if (s_insights_data.boot_msg_id > 0 && s_insights_data.boot_msg_id == data->msg_id) {
#if INSIGHTS_DEBUG_ENABLED
                    ESP_LOGI(TAG, "Boot message send success, msg_id:%d.", data ? data->msg_id : 0);
#endif
#if CONFIG_ESP_INSIGHTS_COREDUMP_ENABLE
                    esp_core_dump_image_erase();
#endif // CONFIG_ESP_INSIGHTS_COREDUMP_ENABLE
                    s_insights_data.boot_msg_id = 0;
                }
#if INSIGHTS_CMD_RESP
                else if (s_insights_data.conf_msg_id > 0 && s_insights_data.conf_msg_id == data->msg_id) {
#if INSIGHTS_DEBUG_ENABLED
                    ESP_LOGI(TAG, "Conf message send success, msg_id:%d.", data ? data->msg_id : 0);
#endif
                    s_insights_data.conf_msg_id = 0;
                }
#endif

                xSemaphoreGive(s_insights_data.data_lock);
            }
            break;
        case INSIGHTS_EVENT_TRANSPORT_SEND_FAILED:
            xSemaphoreTake(s_insights_data.data_lock, portMAX_DELAY);
            if (!data) {
                /* A synchronous transport (HTTPS) posts this without a msg id, for any failed
                 * send. Its send call already returned the error, and the sender handled it.
                 */
            } else if (s_insights_data.data_msg_id > 0 && data->msg_id == s_insights_data.data_msg_id) {
                /* the handler is registered before enable creates the timer */
                if (s_insights_data.data_send_timer &&
                        xTimerIsTimerActive(s_insights_data.data_send_timer) == pdTRUE) {
                    xTimerStop(s_insights_data.data_send_timer, portMAX_DELAY);
                }
                /* the next send reads the same records again */
                s_insights_data.data_msg_id = 0;
                s_insights_data.data_msg_len = 0;
                data_send_done();
            } else if (s_insights_data.boot_msg_id > 0 && data->msg_id == s_insights_data.boot_msg_id) {
                s_insights_data.boot_msg_id = -1;
            }
#if INSIGHTS_CMD_RESP
            else if (s_insights_data.conf_msg_id > 0 && data->msg_id == s_insights_data.conf_msg_id) {
                s_insights_data.conf_msg_id = -1;
            }
#endif
            xSemaphoreGive(s_insights_data.data_lock);
            break;
        default:
            break;
    }
}

#if INSIGHTS_DEBUG_ENABLED
#ifndef CONFIG_ESP_INSIGHTS_DEBUG_PRINT_JSON
static void hex_dump(uint8_t *data, uint32_t len)
{
    int index;
    for (index = 0; index < len; index++) {
        if ((index % 16) == 0) {
            printf("\n");
        }
        printf("0x%02x ", s_insights_data.scratch_buf[index]);
    }
    printf("\n");
}
#endif

static void insights_dbg_dump(uint8_t *data, uint32_t len)
{
#if CONFIG_ESP_INSIGHTS_DEBUG_PRINT_JSON
    esp_insights_cbor_decode_dump((const uint8_t *) (s_insights_data.scratch_buf + 3), len - 3);
#else
    hex_dump(data, len);
#endif
}
#endif /* INSIGHTS_DEBUG_ENABLED */

static void send_boottime_data(void)
{
    uint16_t len = 0;
    esp_insights_encode_data_begin(s_insights_data.scratch_buf, INSIGHTS_DATA_MAX_SIZE);
    esp_insights_encode_boottime_data();
    len = esp_insights_encode_data_end(s_insights_data.scratch_buf);
#if CONFIG_ESP_INSIGHTS_COREDUMP_ENABLE
    if (len == 0 && esp_core_dump_image_check() == ESP_OK) {
        /* The core dump summary does not fit the send buffer, and never will.
         * Erase it and send the boot info alone, so the reset reason is kept.
         */
        ESP_LOGW(TAG, "Core dump summary does not fit the send buffer. It is not sent.");
        esp_core_dump_image_erase();
        esp_insights_encode_data_begin(s_insights_data.scratch_buf, INSIGHTS_DATA_MAX_SIZE);
        esp_insights_encode_boottime_data();
        len = esp_insights_encode_data_end(s_insights_data.scratch_buf);
    }
#endif /* CONFIG_ESP_INSIGHTS_COREDUMP_ENABLE */
    if (len == 0) {
        ESP_LOGE(TAG, "No boottime data to send");
        s_insights_data.boot_msg_id = 0; // mark it sent
        return;
    }
#if INSIGHTS_DEBUG_ENABLED
    ESP_LOGI(TAG, "Sending boottime data of length: %d", len);
    insights_dbg_dump(s_insights_data.scratch_buf, len);
#endif
    int msg_id = transport_send(s_insights_data.scratch_buf, len);
    s_insights_data.boot_msg_id = msg_id;
    s_insights_data.boot_msg_tick = xTaskGetTickCount();
    if (msg_id > 0) {
        return;
    } else if (msg_id == 0) {
#if CONFIG_ESP_INSIGHTS_COREDUMP_ENABLE
        esp_core_dump_image_erase();
#endif // CONFIG_ESP_INSIGHTS_COREDUMP_ENABLE
    } else {
#if INSIGHTS_DEBUG_ENABLED
        ESP_LOGI(TAG, "boottime_data message send failed");
#endif
    }
}

#if INSIGHTS_CMD_RESP
static void send_insights_conf_meta(void);
static void send_insights_config(void)
{
    send_insights_conf_meta();
}
#endif

#if SEND_INSIGHTS_META
/* Returns true if ESP Insights metadata CRC is changed */
static bool insights_meta_changed(void)
{
    uint32_t nvs_crc;
    uint32_t meta_crc = esp_diag_meta_crc_get();
    esp_err_t err = esp_insights_meta_nvs_crc_get(&nvs_crc);
    if (err == ESP_OK && nvs_crc == meta_crc) {
        /* crc found and matched, no need to send insights meta */
        return false;
    }
    ESP_LOGI(TAG, "Insights metadata changed");
    s_insights_data.meta_crc = meta_crc;
    return true;
}

static void send_insights_meta(void)
{
    uint16_t len = 0;

    memset(s_insights_data.scratch_buf, 0, INSIGHTS_DATA_MAX_SIZE);
    len = esp_insights_encode_meta(s_insights_data.scratch_buf, INSIGHTS_DATA_MAX_SIZE, s_insights_data.app_sha256);
    if (len == 0) {
        /* Warn once per boot and metadata version: it is encoded again every period */
        static bool s_too_big_warned;
        static uint32_t s_too_big_crc;
        if (!s_too_big_warned || s_too_big_crc != s_insights_data.meta_crc) {
            /* The send buffer follows the data store size */
            ESP_LOGW(TAG, "Metadata needs %u more bytes than the %u-byte send buffer, so it is not sent. "
                     "Raise CONFIG_RTC_STORE_DATA_SIZE or CONFIG_RAM_STORE_DATA_SIZE.",
                     (unsigned) esp_insights_cbor_encoder_last_extra_bytes(), (unsigned) INSIGHTS_DATA_MAX_SIZE);
            s_too_big_warned = true;
            s_too_big_crc = s_insights_data.meta_crc;
        }
        return;
    }
#if INSIGHTS_DEBUG_ENABLED
    ESP_LOGI(TAG, "Insights meta data length %d", len);
    insights_dbg_dump(s_insights_data.scratch_buf, len);
#endif
    int msg_id = transport_send(s_insights_data.scratch_buf, len);
    if (msg_id > 0) {
        xSemaphoreTake(s_insights_data.data_lock, portMAX_DELAY);
        s_insights_data.meta_msg_pending = true;
        s_insights_data.meta_msg_id = msg_id;
        s_insights_data.meta_msg_tick = xTaskGetTickCount();
        xSemaphoreGive(s_insights_data.data_lock);
    } else if (msg_id == 0) {
        esp_insights_meta_nvs_crc_set(s_insights_data.meta_crc);
    } else {
#if INSIGHTS_DEBUG_ENABLED
        ESP_LOGI(TAG, "meta message send failed");
#endif
    }
}
#endif /* SEND_INSIGHTS_META */

#if INSIGHTS_CMD_RESP
static void send_insights_conf_meta(void)
{
    uint16_t len = 0;

    memset(s_insights_data.scratch_buf, 0, INSIGHTS_DATA_MAX_SIZE);
    len = esp_insights_encode_conf_meta(s_insights_data.scratch_buf, INSIGHTS_DATA_MAX_SIZE, s_insights_data.app_sha256);
    if (len == 0) {
#if INSIGHTS_DEBUG_ENABLED
        ESP_LOGI(TAG, "No conf metadata to send");
#endif
        return;
    }
#if INSIGHTS_DEBUG_ENABLED
    ESP_LOGI(TAG, "Insights conf meta data length %d", len);
    insights_dbg_dump(s_insights_data.scratch_buf, len);
#endif
    int msg_id = transport_send(s_insights_data.scratch_buf, len);
    xSemaphoreTake(s_insights_data.data_lock, portMAX_DELAY);
    /* > 0: in flight, the ack sets it to 0. 0: sent. -1: failed, sent again next period */
    s_insights_data.conf_msg_id = (msg_id >= 0) ? msg_id : -1;
    s_insights_data.conf_msg_tick = xTaskGetTickCount();
    xSemaphoreGive(s_insights_data.data_lock);
}
#endif

/* Consider 100 bytes are published and received on cloud but RMAKER_MQTT_EVENT_PUBLISHED
 * event is not received for 100 bytes. In a mean time 50 bytes are added to the buffer.
 * When the next time timer expires then old 100 bytes plus new 50 bytes will be published
 * and if RMAKER_MQTT_EVENT_PUBLISHED event is receive for the new message then 150 bytes
 * will be removed from the buffers.
 *
 * In short, there is the possibility of data duplication, so cloud should be able to handle it.
 */

/* This encodes and sends insights data */
static void send_insights_data(void)
{
    uint16_t len = 0;
    int critical_data_size = 0;
    int non_critical_data_size = 0;
    size_t critical_consumed = 0;
    size_t non_critical_consumed = 0;

    memset(s_insights_data.scratch_buf, 0, INSIGHTS_DATA_MAX_SIZE);

#if CONFIG_DIAG_ENABLE_VARIABLES
    static uint32_t prev_log_write_fail_cnt = 0;
    if (s_insights_data.log_write_fail_cnt > prev_log_write_fail_cnt) {
        prev_log_write_fail_cnt = s_insights_data.log_write_fail_cnt;
#ifdef CONFIG_ESP_INSIGHTS_META_VERSION_10
        esp_diag_variable_add_uint(KEY_LOG_WR_FAIL, prev_log_write_fail_cnt);
#else
        esp_diag_variable_report_uint(TAG_DIAG, KEY_LOG_WR_FAIL, prev_log_write_fail_cnt);
#endif
    }
#endif /* CONFIG_DIAG_ENABLE_VARIABLES */

    esp_insights_encode_data_begin(s_insights_data.scratch_buf, INSIGHTS_DATA_MAX_SIZE);

    critical_data_size = esp_diag_data_store_critical_read(s_insights_data.read_buf, INSIGHTS_READ_BUF_SIZE);
    if (critical_data_size > 0) {
        critical_consumed = esp_insights_encode_critical_data(s_insights_data.read_buf, critical_data_size);
    }

    non_critical_data_size = esp_diag_data_store_non_critical_read(s_insights_data.read_buf, INSIGHTS_READ_BUF_SIZE);
    if (non_critical_data_size > 0) {
        non_critical_consumed = esp_insights_encode_non_critical_data(s_insights_data.read_buf, non_critical_data_size);
        esp_diag_data_store_non_critical_release(non_critical_consumed);
    }
    len = esp_insights_encode_data_end(s_insights_data.scratch_buf);
    if (len == 0 && critical_consumed && non_critical_consumed) {
        /* The non-critical data may be what overflowed. It is already released,
         * so encode the critical data again, alone.
         */
#if INSIGHTS_DEBUG_ENABLED
        ESP_LOGI(TAG, "Data does not fit the send buffer. Sending the critical data alone.");
#endif
        esp_insights_encode_data_begin(s_insights_data.scratch_buf, INSIGHTS_DATA_MAX_SIZE);
        critical_data_size = esp_diag_data_store_critical_read(s_insights_data.read_buf, INSIGHTS_READ_BUF_SIZE);
        critical_consumed = 0;
        if (critical_data_size > 0) {
            critical_consumed = esp_insights_encode_critical_data(s_insights_data.read_buf, critical_data_size);
        }
        len = esp_insights_encode_data_end(s_insights_data.scratch_buf);
    }
    if (!critical_consumed && !non_critical_consumed) {
        len = 0; // just ignore the encoded data
    } else if (len == 0 && critical_consumed) {
        /* The critical records alone do not fit the send buffer. They would not
         * fit next time either, so drop them instead of blocking all later data.
         */
        ESP_LOGW(TAG, "Dropping %u bytes of critical data that do not fit the send buffer",
                 (unsigned) critical_consumed);
        esp_diag_data_store_critical_release(critical_consumed);
    }

    if (len == 0) {
#if INSIGHTS_DEBUG_ENABLED
        ESP_LOGI(TAG, "No data to send");
#endif
        goto data_send_end;
    }
#if INSIGHTS_DEBUG_ENABLED
    ESP_LOGI(TAG, "Sending data of length: %d", len);
    insights_dbg_dump(s_insights_data.scratch_buf, len);
#endif
    int msg_id = transport_send(s_insights_data.scratch_buf, len);
    if (msg_id > 0) {
        xSemaphoreTake(s_insights_data.data_lock, portMAX_DELAY);
        s_insights_data.data_msg_len = critical_consumed;
        s_insights_data.data_msg_id = msg_id;
        s_insights_data.data_msg_tick = xTaskGetTickCount();
        xTimerReset(s_insights_data.data_send_timer, portMAX_DELAY);
        xSemaphoreGive(s_insights_data.data_lock);
        return;
    } else if (msg_id == 0) {
        esp_diag_data_store_critical_release(critical_consumed);
        s_insights_data.data_sent = true;
    } else {
#if INSIGHTS_DEBUG_ENABLED
        ESP_LOGI(TAG, "insights_data message send failed");
#endif
    }
data_send_end:
    xSemaphoreTake(s_insights_data.data_lock, portMAX_DELAY);
    data_send_done();
    xSemaphoreGive(s_insights_data.data_lock);
}

#if INSIGHTS_CMD_RESP
static void __insights_report_config_update(void *priv_data)
{
    /* a command can arrive after disable, when the buffers are gone */
    if (!s_insights_data.enabled || !s_insights_data.scratch_buf) {
        return;
    }
    send_insights_config();
}
#endif

static void insights_periodic_handler(void *priv_data)
{
    xSemaphoreTake(s_insights_data.data_lock, portMAX_DELAY);
    /* Return if wifi is disconnected, or insights was disabled after this work was queued */
    if (is_insights_active() == false || !s_insights_data.scratch_buf) {
        s_insights_data.data_send_inprogress = false;
        xSemaphoreGive(s_insights_data.data_lock);
        return;
    }
    if (s_insights_data.data_send_inprogress) {
        /* run again when the send in progress ends, so a low memory event is not lost */
        s_insights_data.send_again = true;
        xSemaphoreGive(s_insights_data.data_lock);
        return;
    }
    s_insights_data.data_send_inprogress = true;
    /* An ack can be lost. A message still unacked after the send timeout is sent again. */
    TickType_t now = xTaskGetTickCount();
    if (s_insights_data.boot_msg_id > 0 &&
            now - s_insights_data.boot_msg_tick > CLOUD_REPORTING_TIMEOUT_TICKS) {
        s_insights_data.boot_msg_id = -1;
    }
#if INSIGHTS_CMD_RESP
    if (s_insights_data.conf_msg_id > 0 &&
            now - s_insights_data.conf_msg_tick > CLOUD_REPORTING_TIMEOUT_TICKS) {
        s_insights_data.conf_msg_id = -1;
    }
#endif
#if SEND_INSIGHTS_META
    if (s_insights_data.meta_msg_pending &&
            now - s_insights_data.meta_msg_tick > CLOUD_REPORTING_TIMEOUT_TICKS) {
        s_insights_data.meta_msg_pending = false;
    }
    /* The ack of the metadata in flight stores its CRC. Until then the metadata
     * still reads as changed, so a send back to back would send it again.
     */
    bool meta_in_flight = s_insights_data.meta_msg_pending;
#endif
    xSemaphoreGive(s_insights_data.data_lock);
#if SEND_INSIGHTS_META
    if (!meta_in_flight && insights_meta_changed()) {
        send_insights_meta();
#if INSIGHTS_CMD_RESP
        send_insights_conf_meta();
#endif
    }
#endif /* SEND_INSIGHTS_META */

#if INSIGHTS_CMD_RESP
    xSemaphoreTake(s_insights_data.data_lock, portMAX_DELAY);
    if (s_insights_data.conf_msg_id == -1) {
        xSemaphoreGive(s_insights_data.data_lock);
        send_insights_config();
    } else {
        xSemaphoreGive(s_insights_data.data_lock);
    }
#endif
    xSemaphoreTake(s_insights_data.data_lock, portMAX_DELAY);
    if (s_insights_data.boot_msg_id == -1) {
        xSemaphoreGive(s_insights_data.data_lock);
        send_boottime_data();
    } else {
        xSemaphoreGive(s_insights_data.data_lock);
    }
    send_insights_data();
}

/* The MQTT glue in rmaker_common drops a publish while it connects. This covers
 * every transport that publishes through it, such as the built-in MQTT transport
 * and the one in RainMaker apps.
 */
static void mqtt_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    if (event_base != RMAKER_COMMON_EVENT || event_id != RMAKER_MQTT_EVENT_CONNECTED) {
        return;
    }
    /* Send only what a dropped publish left behind. A reconnect alone keeps the
     * periodic interval.
     */
    xSemaphoreTake(s_insights_data.data_lock, portMAX_DELAY);
    bool owed = s_insights_data.enabled &&
                (s_insights_data.boot_msg_id == -1 || s_insights_data.send_failed);
    xSemaphoreGive(s_insights_data.data_lock);
    /* One queued send at most, shared with the low memory events */
    if (owed && queue_send() != ESP_OK) {
        /* Not a warning: the log hook would store it */
        ESP_LOGI(TAG, "Work queue full. The data goes out with the next periodic send.");
    }
}

esp_err_t esp_insights_send_data(void)
{
    if (!s_insights_data.enabled) {
        ESP_LOGW(TAG, "Insights is not enabled");
        return ESP_ERR_INVALID_STATE;
    }
    if (is_wifi_connected() == true) {
        ESP_LOGI(TAG, "Sending data to cloud");
        return esp_rmaker_work_queue_add_task(insights_periodic_handler, NULL);
    }
    ESP_LOGW(TAG, "Wi-Fi not in connected state");
    return ESP_FAIL;
}

#if INSIGHTS_CMD_RESP
void esp_insights_report_config_update(void)
{
    s_insights_data.conf_msg_id = -1;
    if (is_wifi_connected() == true) {
        /* if wifi is connected, immediately send the report */
        /* if not, this will be reported from periodic handler */
        esp_rmaker_work_queue_add_task(__insights_report_config_update, NULL);
    }
}
#else
void esp_insights_report_config_update(void)
{
    ESP_LOGI(TAG, "Not reporting config when cmd_resp is not enabled");
}
#endif

static void data_store_event_handler(void* arg, esp_event_base_t event_base,
                                    int32_t event_id, void* event_data)
{
    if (event_base != ESP_DIAG_DATA_STORE_EVENT) {
        return;
    }
    switch(event_id) {
        case ESP_DIAG_DATA_STORE_EVENT_CRITICAL_DATA_LOW_MEM:
        case ESP_DIAG_DATA_STORE_EVENT_NON_CRITICAL_DATA_LOW_MEM:
        {
#if INSIGHTS_DEBUG_ENABLED
            ESP_LOGI(TAG, "ESP_DIAG_DATA_STORE_EVENT_%sCRITICAL_DATA_LOW_MEM",
                    event_id == ESP_DIAG_DATA_STORE_EVENT_CRITICAL_DATA_LOW_MEM ? "" : "NON_");
#endif
            /* After a failed send, the next periodic send or an MQTT connect sends
             * again. Each publish the MQTT glue drops logs a warning. With a full
             * store, that log posts this event again, so sending now would loop.
             */
            xSemaphoreTake(s_insights_data.data_lock, portMAX_DELAY);
            bool send_failed = s_insights_data.send_failed;
            xSemaphoreGive(s_insights_data.data_lock);
            if (is_insights_active() == true && !send_failed) {
                queue_send();
            }
            break;
        }

        case ESP_DIAG_DATA_STORE_EVENT_CRITICAL_DATA_WRITE_FAIL:
            s_insights_data.log_write_fail_cnt++;
#if INSIGHTS_DEBUG_ENABLED
            ESP_LOGI(TAG, "Log write fail count: %" PRIu32, s_insights_data.log_write_fail_cnt);
#endif
            break;

        case ESP_DIAG_DATA_STORE_EVENT_NON_CRITICAL_DATA_WRITE_FAIL:
#if INSIGHTS_DEBUG_ENABLED
            ESP_LOGI(TAG, "Non critical data write failed");
#endif
            break;

        default:
            break;
    }
}

static esp_err_t log_write_cb(void *data, size_t len, void *priv_data)
{
    esp_err_t ret_val = esp_diag_data_store_critical_write(data, len);
#if INSIGHTS_DEBUG_ENABLED
    if (ret_val != ESP_OK) {
        ESP_LOGI(TAG, "esp_diag_data_store_critical_write failed len %d, err 0x%04x", len, ret_val);
    }
#endif
    return ret_val;
}

#if CONFIG_DIAG_ENABLE_METRICS
static esp_err_t metrics_write_cb(const char *group, void *data, size_t len, void *cb_arg)
{
    esp_err_t ret_val = esp_diag_data_store_non_critical_write(group, data, len);
#if INSIGHTS_DEBUG_ENABLED
    if (ret_val != ESP_OK) {
        ESP_LOGI(TAG, "esp_diag_data_store_non_critical_write failed group %s, len %d, err 0x%04x", group, len, ret_val);
    }
#endif
    return ret_val;
}

static void metrics_init(void)
{
    /* Initialize and enable metrics */
    esp_diag_metrics_config_t metrics_config = {
        .write_cb = metrics_write_cb,
        .cb_arg = NULL,
    };
    esp_err_t ret = esp_diag_metrics_init(&metrics_config);
    if (ret == ESP_OK) {
#if CONFIG_DIAG_ENABLE_HEAP_METRICS
        ret = esp_diag_heap_metrics_init();
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Failed to initialize heap metrics");
        }
#endif /* CONFIG_DIAG_ENABLE_HEAP_METRICS */
#if CONFIG_DIAG_ENABLE_WIFI_METRICS
        ret = esp_diag_wifi_metrics_init();
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Failed to initialize wifi metrics");
        }
#endif /* CONFIG_DIAG_ENABLE_WIFI_METRICS */
        return;
    }
    ESP_LOGE(TAG, "Failed to initialize metrics.");
}

static void metrics_deinit(void)
{
#if CONFIG_DIAG_ENABLE_HEAP_METRICS
    esp_diag_heap_metrics_deinit();
#endif
#if CONFIG_DIAG_ENABLE_WIFI_METRICS
    esp_diag_wifi_metrics_deinit();
#endif
    esp_diag_metrics_deinit();
}
#endif /* CONFIG_DIAG_ENABLE_METRICS */

#if CONFIG_DIAG_ENABLE_VARIABLES
static esp_err_t variables_write_cb(const char *group, void *data, size_t len, void *cb_arg)
{
    return esp_diag_data_store_non_critical_write(group, data, len);
}

static void variables_init(void)
{
    /* Initialize and enable variables */
    esp_diag_variable_config_t variable_config = {
        .write_cb = variables_write_cb,
        .cb_arg = NULL,
    };
    esp_err_t ret = esp_diag_variable_init(&variable_config);
    if (ret == ESP_OK) {
#if CONFIG_DIAG_ENABLE_NETWORK_VARIABLES
        ret = esp_diag_network_variables_init();
        if (ret != ESP_OK) {
            ESP_LOGW(TAG, "Failed to initialize network variables");
        }
#endif /* CONFIG_DIAG_ENABLE_NETWORK_VARIABLES */
        esp_diag_variable_register(TAG_DIAG, KEY_LOG_WR_FAIL, "Log write fail count", "Diagnostics.Log", ESP_DIAG_DATA_TYPE_UINT);
        return;
    }
    ESP_LOGE(TAG, "Failed to initialize param-values.");
}

static void variables_deinit(void)
{
#if CONFIG_DIAG_ENABLE_NETWORK_VARIABLES
    esp_diag_network_variables_deinit();
#endif
    esp_diag_variables_deinit();
}
#endif /* CONFIG_DIAG_ENABLE_VARIABLES */

/* Frees what the queued Insights work uses. It runs on the work queue, after
 * the work queued before it, or directly when the queue does not run.
 * It is safe to call more than once. data_lock and node_id are kept:
 * timer callbacks may still take the lock, and transports keep the node id.
 */
static void esp_insights_disable_internal(void *priv_data)
{
    uint32_t gen = (uint32_t)(uintptr_t) priv_data;
    TimerHandle_t timer;
    uint8_t *scratch_buf, *read_buf;

    if (s_insights_data.data_lock) {
        xSemaphoreTake(s_insights_data.data_lock, portMAX_DELAY);
    }
    if (s_insights_data.enabled || gen != s_insights_data.cleanup_gen) {
        /* An enable started after this was queued. It reuses the buffers and the timer. */
        if (s_insights_data.data_lock) {
            xSemaphoreGive(s_insights_data.data_lock);
        }
        return;
    }
    timer = s_insights_data.data_send_timer;
    scratch_buf = s_insights_data.scratch_buf;
    read_buf = s_insights_data.read_buf;
    s_insights_data.data_send_timer = NULL;
    s_insights_data.scratch_buf = NULL;
    s_insights_data.read_buf = NULL;
    if (s_insights_data.data_lock) {
        xSemaphoreGive(s_insights_data.data_lock);
    }

    /* outside the lock: the timer callback takes it */
    if (timer) {
        xTimerDelete(timer, portMAX_DELAY);
    }
    free(scratch_buf);
    free(read_buf);
    ESP_LOGI(TAG, "Deinit done");
}

/* Undo everything esp_insights_enable() may have set up. Each step copes with
 * a part that was never set up, so this also serves the enable error path.
 */
static void esp_insights_teardown(void)
{
    TimerHandle_t send_timer = NULL;
    if (s_insights_data.data_lock) {
        xSemaphoreTake(s_insights_data.data_lock, portMAX_DELAY);
        s_insights_data.enabled = false;
        send_timer = s_insights_data.data_send_timer;
        xSemaphoreGive(s_insights_data.data_lock);
    }
    s_insights_data.enabled = false;
    /* A send in flight is not completed. Its timeout must not fire in the next session.
     * The timer is deleted only by the cleanup, which runs after this.
     */
    if (send_timer) {
        xTimerStop(send_timer, portMAX_DELAY);
    }

    esp_insights_unregister_periodic_handler();
#ifdef CONFIG_DIAG_ENABLE_VARIABLES
    variables_deinit();
#endif
#ifdef CONFIG_DIAG_ENABLE_METRICS
    metrics_deinit();
#endif
    if (s_insights_data.log_hook_init) {
        esp_diag_log_hook_disable(ESP_DIAG_LOG_TYPE_ERROR | ESP_DIAG_LOG_TYPE_WARNING | ESP_DIAG_LOG_TYPE_EVENT);
        esp_diag_log_hook_deinit();
        s_insights_data.log_hook_init = false;
    }
    /* Unregister returns only after a running handler has finished */
    esp_event_handler_unregister(INSIGHTS_EVENT, ESP_EVENT_ANY_ID, insights_event_handler);
    esp_event_handler_unregister(ESP_DIAG_DATA_STORE_EVENT, ESP_EVENT_ANY_ID, data_store_event_handler);
    esp_event_handler_unregister(RMAKER_COMMON_EVENT, RMAKER_MQTT_EVENT_CONNECTED, mqtt_event_handler);
    esp_diag_data_store_deinit();
}

/* Queues the cleanup after the Insights work already queued. If the queue is full,
 * the buffers are kept: freeing them now could pull them from under running work.
 * The next enable reuses them, and deinit frees them.
 */
static void esp_insights_queue_cleanup(void)
{
    uint32_t gen;
    xSemaphoreTake(s_insights_data.data_lock, portMAX_DELAY);
    gen = ++s_insights_data.cleanup_gen;
    xSemaphoreGive(s_insights_data.data_lock);
    if (esp_rmaker_work_queue_add_task(esp_insights_disable_internal, (void *)(uintptr_t) gen) != ESP_OK) {
        ESP_LOGW(TAG, "Work queue full. Buffers are kept until the next enable or deinit.");
    }
}

void esp_insights_disable(void)
{
    if (!s_insights_data.enabled) {
        ESP_LOGI(TAG, "Insights is already disabled");
        return;
    }
    esp_insights_teardown();

    /* Let the existing Insights work complete, then free the buffers */
    ESP_LOGI(TAG, "Adding task to free the buffers");
    esp_insights_queue_cleanup();
}

void esp_insights_deinit(void)
{
    esp_insights_transport_disconnect();
    esp_insights_disable();
    esp_insights_transport_unregister();
    esp_rmaker_work_queue_deinit();
    /* The cleanup did not run if the work queue never started, or if it could not be
     * queued. Free the buffers here. If it ran, this finds nothing to free.
     */
    if (s_insights_data.data_lock) {
        esp_insights_disable_internal((void *)(uintptr_t) s_insights_data.cleanup_gen);
    }
    if (s_insights_data.node_id) {
        free(s_insights_data.node_id);
        s_insights_data.node_id = NULL;
    }
    /* The work queue is gone, and so are a first call and a send queued on it */
    s_insights_data.first_call_queued = false;
    s_insights_data.send_queued = false;
    s_insights_data.init_done = false;
}

/* Use the node id provided by user, if it is NULL and transport is set to MQTT then
 * try to find node id in factory partition. If not found in factory partition or in case
 * of HTTPS transport generate one using mac address
 */
static esp_err_t esp_insights_set_node_id(const char *node_id)
{
    if (node_id) {
        s_insights_data.node_id = strdup(node_id);
        if (!s_insights_data.node_id) {
            return ESP_ERR_NO_MEM;
        }
        return ESP_OK;
    }
#ifdef CONFIG_ESP_INSIGHTS_TRANSPORT_MQTT
    if (esp_rmaker_factory_init() == ESP_OK) {
        s_insights_data.node_id = esp_rmaker_factory_get("node_id");
    }
#endif
    if (!s_insights_data.node_id) {
        uint8_t eth_mac[6];
        if (esp_read_mac(eth_mac, ESP_MAC_WIFI_STA) != ESP_OK) {
            ESP_LOGE(TAG, "Could not fetch MAC address.");
            return ESP_FAIL;
        }
        s_insights_data.node_id = calloc(1, 13); /* 12 bytes for mac + 1 for NULL terminatation */
        if (!s_insights_data.node_id) {
            return ESP_ERR_NO_MEM;
        }
        snprintf(s_insights_data.node_id, 13, "%02X%02X%02X%02X%02X%02X",
                  eth_mac[0], eth_mac[1], eth_mac[2], eth_mac[3], eth_mac[4], eth_mac[5]);
    }
    return ESP_OK;
}

/* A node id kept from before a disable is reused until deinit: the transports point to it */
static esp_err_t esp_insights_node_id_setup(const char *node_id)
{
    if (!s_insights_data.node_id) {
        return esp_insights_set_node_id(node_id);
    }
    if (node_id && strcmp(node_id, s_insights_data.node_id) != 0) {
        ESP_LOGW(TAG, "Node id %s is kept until esp_insights_deinit(). Ignoring %s.",
                 s_insights_data.node_id, node_id);
    }
    return ESP_OK;
}

const char *esp_insights_get_node_id(void)
{
    return s_insights_data.node_id;
}

static esp_err_t esp_insights_read_diag_data_store_crc_from_nvs(uint32_t *crc)
{
    if (!crc) {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t handle;
    esp_err_t err = nvs_open(INSIGHTS_NVS_NAMESPACE, NVS_READONLY, &handle);
    if (err != ESP_OK) {
        return err;
    }
    err = nvs_get_u32(handle, DIAG_DATA_STORE_CRC_KEY, crc);
    nvs_close(handle);
    return err;
}

static esp_err_t esp_insights_set_rtc_crc_in_nvs(uint32_t crc)
{
    if (!crc) {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t handle;
    esp_err_t err = nvs_open(INSIGHTS_NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }
err = nvs_set_u32(handle, DIAG_DATA_STORE_CRC_KEY, crc);
    nvs_commit(handle);
    nvs_close(handle);
    return err;
}

esp_err_t esp_insights_enable(esp_insights_config_t *config)
{
    esp_err_t err = ESP_OK;
    if (!config) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_insights_data.enabled) {
        ESP_LOGW(TAG, "Insights already enabled");
        return ESP_OK;
    }
    /* Created once and never deleted: timer callbacks may still take it after disable */
    if (!s_insights_data.data_lock) {
        s_insights_data.data_lock = xSemaphoreCreateMutex();
    }
    if (!s_insights_data.data_lock) {
        ESP_LOGE(TAG, "Failed to create data lock.");
        return ESP_ERR_NO_MEM;
    }
    xSemaphoreTake(s_insights_data.data_lock, portMAX_DELAY);
    /* A cleanup queued by an earlier disable now skips: this enable reuses what it would free */
    s_insights_data.cleanup_gen++;
    /* A send that was in flight at disable never completes. Start clean. */
    s_insights_data.data_send_inprogress = false;
    s_insights_data.send_again = false;
    s_insights_data.send_failed = false;
#if SEND_INSIGHTS_META
    s_insights_data.meta_msg_pending = false;
#endif
    s_insights_data.data_msg_id = 0;
    s_insights_data.data_msg_len = 0;
    xSemaphoreGive(s_insights_data.data_lock);
    err = esp_insights_node_id_setup(config->node_id);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to set node id");
        goto enable_err;
    }
    /* A disable whose cleanup has not run yet leaves the buffers and the
     * timer in place. Reuse them: the cleanup sees `enabled` and skips.
     */
    if (!s_insights_data.scratch_buf) {
        s_insights_data.scratch_buf = config->alloc_ext_ram ? MEM_ALLOC_EXTRAM(INSIGHTS_DATA_MAX_SIZE)
                                                            : malloc(INSIGHTS_DATA_MAX_SIZE);
    }
    if (!s_insights_data.read_buf) {
        s_insights_data.read_buf = config->alloc_ext_ram ? MEM_ALLOC_EXTRAM(INSIGHTS_READ_BUF_SIZE)
                                                         : malloc(INSIGHTS_READ_BUF_SIZE);
    }
    if (!s_insights_data.scratch_buf) {
        ESP_LOGE(TAG, "Failed to allocate memory for scratch buffer.");
        err = ESP_ERR_NO_MEM;
        goto enable_err;
    }
    if (!s_insights_data.read_buf) {
        ESP_LOGE(TAG, "Failed to allocate memory for read_buf");
        err = ESP_ERR_NO_MEM;
        goto enable_err;
    }

    /* Get sha256 */
    esp_diag_device_info_t device_info;
    memset(&device_info, 0, sizeof(device_info));
    err = esp_diag_device_info_get(&device_info);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to get device info");
        goto enable_err;
    }
    memcpy((uint8_t *) s_insights_data.app_sha256, (uint8_t *) device_info.app_elf_sha256, sizeof(s_insights_data.app_sha256));
    err = esp_event_handler_register(INSIGHTS_EVENT, ESP_EVENT_ANY_ID, insights_event_handler, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to register event handler for INSIGHTS_EVENTS");
        goto enable_err;
    }
    /* Register event handler for data store events */
    err = esp_event_handler_register(ESP_DIAG_DATA_STORE_EVENT, ESP_EVENT_ANY_ID, data_store_event_handler, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to register event handler for DIAG_DATA_STORE_EVENT");
        goto enable_err;
    }
    err = esp_event_handler_register(RMAKER_COMMON_EVENT, RMAKER_MQTT_EVENT_CONNECTED, mqtt_event_handler, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to register event handler for RMAKER_COMMON_EVENT");
        goto enable_err;
    }
    err = esp_diag_data_store_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialise RTC store.");
        goto enable_err;
    }
    uint32_t new_crc, previous_crc;
    new_crc = esp_diag_data_store_get_crc();
    new_crc = esp_crc32_le(esp_diag_data_size_get_crc(), (const unsigned char *)&new_crc, sizeof(new_crc));
    err = esp_insights_read_diag_data_store_crc_from_nvs(&previous_crc);
    if ((err != ESP_OK) || (new_crc != previous_crc)) {
        ESP_LOGI(TAG, "RTC Store configuration changed. Discarding previous data from RTC buffers");
        esp_diag_data_discard_data();
        err = esp_insights_set_rtc_crc_in_nvs(new_crc);
        if (err != ESP_OK) {
            ESP_LOGI(TAG, "Failed to set RTC Store CRC in nvs.");
        }
    }
    esp_diag_log_config_t log_config = {
        .write_cb = log_write_cb,
        .cb_arg = NULL,
    };
    err = esp_diag_log_hook_init(&log_config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialise Log hook.");
        goto enable_err;
    }
    s_insights_data.log_hook_init = true;
    esp_diag_log_hook_enable(config->log_type);

#if CONFIG_DIAG_ENABLE_METRICS
    metrics_init();
#endif /* CONFIG_DIAG_ENABLE_METRICS */
#if CONFIG_DIAG_ENABLE_VARIABLES
    variables_init();
#endif /* CONFIG_DIAG_ENABLE_VARIABLES */

    s_insights_data.boot_msg_id = -1;
#if INSIGHTS_CMD_RESP
    s_insights_data.conf_msg_id = -1;
#endif
    if (!s_insights_data.data_send_timer) {
        s_insights_data.data_send_timer = xTimerCreate("data_send_timer", CLOUD_REPORTING_TIMEOUT_TICKS,
                                                       pdFALSE, NULL, data_send_timeout_cb);
    }
    if (!s_insights_data.data_send_timer) {
        ESP_LOGE(TAG, "Failed to create data_send_timer.");
        err = ESP_ERR_NO_MEM;
        goto enable_err;
    }

    /* Set before the periodic handler is registered: its first call checks it */
    xSemaphoreTake(s_insights_data.data_lock, portMAX_DELAY);
    s_insights_data.enabled = true;
    xSemaphoreGive(s_insights_data.data_lock);
    err = esp_insights_register_periodic_handler(insights_periodic_handler,
                CLOUD_REPORTING_PERIOD_MIN_SEC, CLOUD_REPORTING_PERIOD_MAX_SEC, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to register insights_periodic_handler.");
        goto enable_err;
    }

    ESP_LOGI(TAG, "=========================================");
    ESP_LOGI(TAG, "Insights enabled for Node ID %s", s_insights_data.node_id);
    ESP_LOGI(TAG, "=========================================");
    return ESP_OK;
enable_err:
    esp_insights_teardown();
    /* Work from an earlier enable may still run, so free the buffers after it */
    esp_insights_queue_cleanup();
    return err;
}

esp_err_t esp_insights_init(esp_insights_config_t *config)
{
    esp_err_t err;
    if (s_insights_data.enabled) {
        ESP_LOGW(TAG, "ESP Insights already initialized");
        return ESP_OK;
    }
    if (!config) {
        return ESP_ERR_INVALID_ARG;
    }
    /* After a disable, the transport and the work queue are still set up */
    if (s_insights_data.init_done) {
        return esp_insights_enable(config);
    }
    /* set node id, or keep the one from before a disable */
    err = esp_insights_node_id_setup(config->node_id);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to set node id");
        return err;
    }
#ifdef CONFIG_ESP_INSIGHTS_TRANSPORT_MQTT
    err = esp_insights_transport_register(&g_default_insights_transport_mqtt);
#else
    g_default_insights_transport_https.userdata = (void *)config->auth_key;
    err = esp_insights_transport_register(&g_default_insights_transport_https);
#endif
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "Failed to register transport");
        goto init_err;
    }
    err = esp_rmaker_work_queue_init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialise Work Queue.");
        goto init_err;
    }
    err = esp_insights_enable(config);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to enable ESP Insights.");
        goto init_err;
    }
    err = esp_insights_transport_connect();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to connect to transport.");
        goto init_err;
    }
    err = esp_rmaker_work_queue_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to start Work Queue.");
        goto init_err;
    }

    s_insights_data.init_done = true;

    err = esp_insights_cmd_resp_init();
    if (err == ESP_OK) {
        err = esp_insights_cmd_resp_enable();
    }
    /* ESP_ERR_NOT_SUPPORTED: command-response is not built in */
    if (err != ESP_OK && err != ESP_ERR_NOT_SUPPORTED) { /* device can keep working nevertheless */
        ESP_LOGE(TAG, "Failed to enable insights_cmd_resp: %s", esp_err_to_name(err));
    }
    return ESP_OK;
init_err:
    esp_insights_deinit();
    return err;
}

#endif /* CONFIG_ESP_INSIGHTS_ENABLED */
