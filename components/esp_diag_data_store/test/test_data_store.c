/*
 * SPDX-FileCopyrightText: 2021-2022 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include <esp_err.h>
#include <esp_log.h>
#include <nvs_flash.h>
#include <unity.h>
#include <rtc_store.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <esp_random.h>
#include <esp_event.h>
#include <esp_diag_data_store.h>

#if CONFIG_APP_TEST_DATA_STORE

#define TAG              "diag_data_store_UT"
#define NVS_KEY_B1_CHARS "b1_chars"
#define NVS_KEY_B2_CHARS "b2_chars"
#define INSIGHTS_NVS_NAMESPACE  "nvs"

#ifdef CONFIG_DIAG_DATA_STORE_RTC
#define READ_DATA_SIZE  CONFIG_RTC_STORE_DATA_SIZE
#define CRITICAL_DATA_SIZE  CONFIG_RTC_STORE_CRITICAL_DATA_SIZE

#elifdef CONFIG_DIAG_DATA_STORE_RAM
#define READ_DATA_SIZE  CONFIG_RAM_STORE_DATA_SIZE
#define CRITICAL_DATA_SIZE  CONFIG_RAM_STORE_CRITICAL_DATA_SIZE
#endif

static uint8_t data[READ_DATA_SIZE];

typedef struct {
    uint16_t alphabet;  /* Store the ascii of the character which is stored in buf */
    uint16_t len;       /* Length of buf */
    char buf[12];       /* Buffer to store data */
} test_data_t;

static void write_random_critical_data(uint32_t records, char *char_list)
{
    test_data_t data;
    uint32_t i = 0;
    for (i = 0; i < records; i++) {
        data.alphabet = char_list[i] = 'a' + (esp_random() % 26);
        data.len = sizeof(data.buf);
        memset(data.buf, data.alphabet, data.len);

        TEST_ASSERT(rtc_store_critical_data_write(&data, sizeof(data)) == ESP_OK);
        vTaskDelay(100 / portTICK_PERIOD_MS);
    }
}

#ifdef CONFIG_DIAG_DATA_STORE_FLASH
    static uint32_t s_sha_off = 16; // flash data starts with 16 byte shasum
#else
    static uint32_t s_sha_off = 0;
#endif

static void validate_critical_data(const void *data, size_t len,
                                   uint32_t records, const char *char_list)
{
    uint32_t i, j;
    test_data_t _read_data;
    for (i = 0; i < records; i++) {
        data++; // skip meta_idx byte
        memcpy(&_read_data, data, sizeof(_read_data));
        TEST_ASSERT(_read_data.alphabet == char_list[i]);
        for (j = 0; j < sizeof(_read_data.buf); j++) {
            TEST_ASSERT(_read_data.buf[j] == char_list[i]);
        }
        data += sizeof(test_data_t);
    }
}

static void init_nvs_flash(void)
{
#if CONFIG_IDF_TARGET_LINUX
    /* Linux NVS state persists across test runs via the file-backed
     * emulator; wipe it so each test starts clean. On ESP targets the
     * NVS partition is re-initialised every test binary flash, so we
     * only pay for the erase on the host. */
    nvs_flash_erase();
#endif
    esp_err_t err = nvs_flash_init();
    TEST_ASSERT(err == ESP_OK);
}

static int s_low_mem_events;

static void low_mem_handler(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id == ESP_DIAG_DATA_STORE_EVENT_CRITICAL_DATA_LOW_MEM) {
        s_low_mem_events++;
    }
}

/* Writes records until free space is below the watermark, plus `extra` more */
static void fill_past_watermark(int extra)
{
    test_data_t rec = { .alphabet = 'w', .len = sizeof(rec.buf) };
    memset(rec.buf, 'w', sizeof(rec.buf));
    /* records are sizeof(rec) + 1 meta byte; the watermark is at most 90% full */
    int needed = (CRITICAL_DATA_SIZE * 9) / (10 * (sizeof(rec) + 1)) + 1 + extra;
    for (int i = 0; i < needed; i++) {
        if (rtc_store_critical_data_write(&rec, sizeof(rec)) != ESP_OK) {
            break;  /* full: further writes fail, which must not post LOW_MEM again either */
        }
    }
}

TEST_CASE("data store low memory event is posted once per crossing", "[data-store][data-store-rtc]")
{
    esp_err_t err = esp_event_loop_create_default();
    TEST_ASSERT(err == ESP_OK || err == ESP_ERR_INVALID_STATE);
    TEST_ASSERT(esp_event_handler_register(ESP_DIAG_DATA_STORE_EVENT, ESP_EVENT_ANY_ID, low_mem_handler, NULL) == ESP_OK);
    init_nvs_flash();
    TEST_ASSERT(rtc_store_init() == ESP_OK);
    TEST_ASSERT(rtc_store_discard_data() == ESP_OK);
    s_low_mem_events = 0;

    /* cross the watermark without filling the store: one event */
    fill_past_watermark(0);
    vTaskDelay(pdMS_TO_TICKS(100));     /* let the event task deliver */
    TEST_ASSERT_EQUAL(1, s_low_mem_events);

    /* more writes below the watermark that still fit: no more events */
    test_data_t rec = { .alphabet = 'w', .len = sizeof(rec.buf) };
    memset(rec.buf, 'w', sizeof(rec.buf));
    int fails = 0;
    for (int i = 0; i < 64 && fails < 2; i++) {
        if (rtc_store_critical_data_write(&rec, sizeof(rec)) != ESP_OK) {
            fails++;    /* full: each failed write posts the event again */
        }
    }
    vTaskDelay(pdMS_TO_TICKS(100));
    TEST_ASSERT_EQUAL(2, fails);
    TEST_ASSERT_EQUAL(1 + fails, s_low_mem_events);

    /* a drain that leaves the store below the watermark arms the event:
     * the next write posts it once, so the consumer drains again */
    TEST_ASSERT(rtc_store_critical_data_release(2 * (sizeof(rec) + 1)) == ESP_OK);
    int before_drain = s_low_mem_events;
    TEST_ASSERT(rtc_store_critical_data_write(&rec, sizeof(rec)) == ESP_OK);
    TEST_ASSERT(rtc_store_critical_data_write(&rec, sizeof(rec)) == ESP_OK);
    vTaskDelay(pdMS_TO_TICKS(100));
    TEST_ASSERT_EQUAL(before_drain + 1, s_low_mem_events);

    /* free the space: the next crossing is reported again */
    int len = rtc_store_critical_data_read(data, READ_DATA_SIZE);
    TEST_ASSERT(len > 0);
    TEST_ASSERT(rtc_store_critical_data_release(len) == ESP_OK);
    TEST_ASSERT(rtc_store_discard_data() == ESP_OK);
    int before = s_low_mem_events;
    fill_past_watermark(0);
    vTaskDelay(pdMS_TO_TICKS(100));
    TEST_ASSERT_EQUAL(before + 1, s_low_mem_events);

    TEST_ASSERT(rtc_store_discard_data() == ESP_OK);
    esp_event_handler_unregister(ESP_DIAG_DATA_STORE_EVENT, ESP_EVENT_ANY_ID, low_mem_handler);
    rtc_store_deinit();
    nvs_flash_deinit();
}

TEST_CASE("data store init deinit", "[data-store][data-store-rtc]")
{
    init_nvs_flash();
    TEST_ASSERT(rtc_store_init() == ESP_OK);
    rtc_store_deinit();
    nvs_flash_deinit();
}

TEST_CASE("data store write", "[data-store][data-store-rtc]")
{
    uint32_t data = 0x1234;

    /* diag data store init */
    init_nvs_flash();
    assert(rtc_store_init() == ESP_OK);

    ESP_LOGI(TAG, "Write invalid arguments");
    assert(rtc_store_critical_data_write(NULL, 1000) == ESP_ERR_INVALID_ARG);
    assert(rtc_store_critical_data_write(NULL, 0) == ESP_ERR_INVALID_ARG);
    assert(rtc_store_critical_data_write(&data, 0) == ESP_ERR_INVALID_ARG);

    ESP_LOGI(TAG, "Write 100KB to test no memory error");
    assert(rtc_store_critical_data_write(&data, 1024 * 100) == ESP_FAIL);

    /* data store deinit */
    rtc_store_deinit();
    nvs_flash_deinit();
}

TEST_CASE("data store write read release_all", "[data-store][data-store-rtc]")
{
    size_t len = 0;
    uint32_t count = 10;
    char char_list[count];

    /* diag data store init */
    init_nvs_flash();
    assert(rtc_store_init() == ESP_OK);

    /* Write critical data */
    write_random_critical_data(count, char_list);

    /* Read critical data and validate */
    len = rtc_store_critical_data_read(data, READ_DATA_SIZE);
    TEST_ASSERT(((len - count) == (count * sizeof(test_data_t) + s_sha_off)));
    validate_critical_data(data + s_sha_off, len - s_sha_off, count, char_list);

    /* Release all the data */
    TEST_ASSERT(rtc_store_critical_data_release(len) == ESP_OK);

    /* Read again, should return NULL and zero length */
    len = 0;
    len = rtc_store_critical_data_read(data, READ_DATA_SIZE);
    TEST_ASSERT((len == 0));

    /* Data store deinit */
    rtc_store_deinit();
    nvs_flash_deinit();
}

TEST_CASE("data store wrapped_read write_till_exact_full", "[data-store][data-store-rtc]")
{
    size_t len = 0;
    uint32_t count = 15;
    char char_list[count];

    /* diag data store init */
    init_nvs_flash();
    assert(rtc_store_init() == ESP_OK);

    // fill the buffer completely
    memset(data, 0, CRITICAL_DATA_SIZE);
    rtc_store_critical_data_write(data, CRITICAL_DATA_SIZE - 1);
    len = rtc_store_critical_data_read(data, READ_DATA_SIZE);
    // actual data written was 1 byte more than length provided
    TEST_ASSERT((len == CRITICAL_DATA_SIZE));
    /* Release all data */
    TEST_ASSERT(rtc_store_critical_data_release(len) == ESP_OK);

    // fill half the buffer, (this also makes sure if we are cool with prev edge case)
    memset(data, 0, CRITICAL_DATA_SIZE);
    rtc_store_critical_data_write(data, CRITICAL_DATA_SIZE - 4);
    len = rtc_store_critical_data_read(data, READ_DATA_SIZE);
    // actual data written was 1 byte more than length provided
    TEST_ASSERT((len == CRITICAL_DATA_SIZE - 4 + 1));
    /* Release all data */
    TEST_ASSERT(rtc_store_critical_data_release(len) == ESP_OK);

    /* Write critical data: wrap-around read test */
    write_random_critical_data(count, char_list);

    /* Read critical data and validate */
    len = rtc_store_critical_data_read(data, READ_DATA_SIZE);
    TEST_ASSERT((data != NULL) && ((len - count) == (count * sizeof(test_data_t) + s_sha_off)));
    validate_critical_data(data + s_sha_off, len - s_sha_off, count, char_list);

    vTaskDelay(pdMS_TO_TICKS(10));

    /* Release all data */
    TEST_ASSERT(rtc_store_critical_data_release(len) == ESP_OK);

    /* data store deinit */
    rtc_store_deinit();
    nvs_flash_deinit();
}

TEST_CASE("data store write read release_zero read release_zero release_all", "[data-store][data-store-rtc]")
{
    size_t len = 0;
    uint32_t count = 15;
    char char_list[count];

    /* diag data store init */
    init_nvs_flash();
    assert(rtc_store_init() == ESP_OK);

    /* Write critical data */
    write_random_critical_data(count, char_list);

    /* Read critical data and validate */
    len = rtc_store_critical_data_read(data, READ_DATA_SIZE);
    TEST_ASSERT((data != NULL) && ((len - count) == (count * sizeof(test_data_t) + s_sha_off)));
    validate_critical_data(data + s_sha_off, len - s_sha_off, count, char_list);

    /* Read critical data and validate again */
    len = 0;
    len = rtc_store_critical_data_read(data, READ_DATA_SIZE);
    TEST_ASSERT((data != NULL) && ((len - count) == (count * sizeof(test_data_t) + s_sha_off)));
    validate_critical_data(data + s_sha_off, len - s_sha_off, count, char_list);

    vTaskDelay(2000 / portTICK_PERIOD_MS);

    /* Release all data */
    TEST_ASSERT(rtc_store_critical_data_release(len) == ESP_OK);

    /* data store deinit */
    rtc_store_deinit();
    nvs_flash_deinit();
}

TEST_CASE("data store double init", "[data-store][data-store-rtc]")
{
    init_nvs_flash();
    TEST_ASSERT(rtc_store_init() == ESP_OK);
    /* Second init should return invalid state */
    TEST_ASSERT(rtc_store_init() == ESP_ERR_INVALID_STATE);
    rtc_store_deinit();
    nvs_flash_deinit();
}

TEST_CASE("data store non-critical write read", "[data-store][data-store-rtc]")
{
    /* Use a string literal for data group — must be in rodata for esp_ptr_in_drom check */
    static const char dg[] = "test_nc";

    init_nvs_flash();
    TEST_ASSERT(rtc_store_init() == ESP_OK);

    uint32_t test_val = 0xDEADBEEF;
    esp_err_t err = rtc_store_non_critical_data_write(dg, &test_val, sizeof(test_val));
    TEST_ASSERT(err == ESP_OK);

    int len = rtc_store_non_critical_data_read(data, READ_DATA_SIZE);
    TEST_ASSERT(len > 0);

    TEST_ASSERT(rtc_store_non_critical_data_release(len) == ESP_OK);

    len = rtc_store_non_critical_data_read(data, READ_DATA_SIZE);
    TEST_ASSERT(len == 0);

    rtc_store_deinit();
    nvs_flash_deinit();
}

TEST_CASE("data store discard", "[data-store][data-store-rtc]")
{
    init_nvs_flash();
    TEST_ASSERT(rtc_store_init() == ESP_OK);

    uint32_t test_val = 0x12345678;
    TEST_ASSERT(rtc_store_critical_data_write(&test_val, sizeof(test_val)) == ESP_OK);

    /* Verify data was written */
    int len = rtc_store_critical_data_read(data, READ_DATA_SIZE);
    TEST_ASSERT(len > 0);
    TEST_ASSERT(rtc_store_critical_data_release(len) == ESP_OK);

    /* Discard all data */
    TEST_ASSERT(rtc_store_discard_data() == ESP_OK);

    /* Read should return 0 after discard */
    len = rtc_store_critical_data_read(data, READ_DATA_SIZE);
    TEST_ASSERT(len == 0);

    rtc_store_deinit();
    nvs_flash_deinit();
}

TEST_CASE("data store read and release combined", "[data-store][data-store-rtc]")
{
    init_nvs_flash();
    TEST_ASSERT(rtc_store_init() == ESP_OK);

    /* Only the first init in a boot resets the store, so start from an empty one */
    TEST_ASSERT(rtc_store_discard_data() == ESP_OK);

    uint32_t test_val = 0xABCD1234;
    TEST_ASSERT(rtc_store_critical_data_write(&test_val, sizeof(test_val)) == ESP_OK);

    /* read_and_release releases the bytes it read, not the buffer size */
    int len = rtc_store_critical_data_read_and_release(data, READ_DATA_SIZE);
    TEST_ASSERT(len > 0);
    TEST_ASSERT_EQUAL(0, rtc_store_critical_data_read(data, READ_DATA_SIZE));

    rtc_store_deinit();
    nvs_flash_deinit();
}

static char *nvs_read_chars(size_t *len, uint32_t bank)
{
    nvs_handle_t handle;
    const char *key = (bank == 1) ? NVS_KEY_B1_CHARS : NVS_KEY_B2_CHARS ;
    TEST_ASSERT(nvs_open(INSIGHTS_NVS_NAMESPACE, NVS_READWRITE, &handle) == ESP_OK);
    TEST_ASSERT(nvs_get_blob(handle, key, NULL, len) == ESP_OK);

    char *chars = calloc(1, *len);
    TEST_ASSERT(chars != NULL);
    TEST_ASSERT(nvs_get_blob(handle, key, chars, len) == ESP_OK);
    nvs_close(handle);
    return chars;
}

static void nvs_write_chars(char *chars, size_t len, uint32_t bank)
{
    nvs_handle_t handle;
    const char *key = (bank == 1) ? NVS_KEY_B1_CHARS : NVS_KEY_B2_CHARS ;
    TEST_ASSERT(nvs_open(INSIGHTS_NVS_NAMESPACE, NVS_READWRITE, &handle) == ESP_OK);
    TEST_ASSERT(nvs_set_blob(handle, key, chars, len) == ESP_OK);
    nvs_commit(handle);
    nvs_close(handle);
}

static void write_critical_data_and_reset(uint32_t bank)
{
    uint32_t count = 8;
    char char_list[count];

    /* diag data store init */
    init_nvs_flash();
    TEST_ASSERT(rtc_store_init() == ESP_OK);

    /* Write critical data records to bank 1 */
    write_random_critical_data(count, char_list);
    nvs_write_chars(char_list, count, bank);

    /* diag data store deinit */
    rtc_store_deinit();

#if CONFIG_DIAG_DATA_STORE_FLASH
    /* reset the device */
    ESP_LOGW(TAG, "Resetting the device");
    esp_restart();
#else
    /* Using RTC store, crash the device, and check data after crash */
    ESP_LOGW(TAG, "Crashing intentionally");
    *(int *)10 = 0;
#endif
}

static void read_critical_data(uint32_t bank)
{
    size_t count = 0;
    char *char_list = NULL;
    size_t len = 0;

    /* diag data store init */
    init_nvs_flash();
    TEST_ASSERT(rtc_store_init() == ESP_OK);

    /* read saved char list from nvs */
    char_list = nvs_read_chars(&count, bank);
    TEST_ASSERT(char_list != NULL && count != 0);

    /* read data and validate */
    len = rtc_store_critical_data_read(data, READ_DATA_SIZE);
    TEST_ASSERT(((len - count) == (count * sizeof(test_data_t) + s_sha_off)));
    validate_critical_data(data + s_sha_off, len - s_sha_off, count, char_list);
    free(char_list);

    /* Release all data */
    TEST_ASSERT(rtc_store_critical_data_release(len) == ESP_OK);

    /* diag data store deinit */
    rtc_store_deinit();
    nvs_flash_deinit();
}

#if CONFIG_DIAG_DATA_STORE_FLASH
static void write_critical_data_in_b1_and_reset(void)
{
    write_critical_data_and_reset(1);
}

static void write_critical_data_in_b2_and_reset(void)
{
    write_critical_data_and_reset(2);
}

static void read_critical_data_in_b1(void)
{
    read_critical_data(1);
}

static void read_critical_data_in_b2(void)
{
    read_critical_data(2);
}

static void write_critical_data_in_b1_b2_and_reset(void)
{
    uint32_t count_1 = 9;
    uint32_t count_2 = 11;
    char char_list_1[count_1];
    char char_list_2[count_2];
    size_t len = 0;

    /* diag data store init */
    init_nvs_flash();
    TEST_ASSERT(rtc_store_init() == ESP_OK);

    /* Write critical data records to bank 1 */
    write_random_critical_data(count_1, char_list_1);
    nvs_write_chars(char_list_1, count_1, 1);

    /* Read data, validate and release zero bytes */
    len = rtc_store_critical_data_read(data, READ_DATA_SIZE);
    TEST_ASSERT(((len + count_1) == (count_1 * sizeof(test_data_t) + s_sha_off)));
    validate_critical_data(data + s_sha_off, len - s_sha_off, count_1, char_list_1);

    /* Write critical data records to bank 2 */
    write_random_critical_data(count_2, char_list_2);
    nvs_write_chars(char_list_2, count_2, 2);

    /* diag data store deinit */
    rtc_store_deinit();
    nvs_flash_deinit();

    /* reset the device */
    esp_restart();
}

static void read_stale_critical_data_in_b1_b2(void)
{
    size_t count_1 = 0;
    size_t count_2 = 0;
    char *char_list_1 = NULL;
    char *char_list_2 = NULL;
    size_t len = 0;

    /* diag data store init */
    init_nvs_flash();
    TEST_ASSERT(rtc_store_init() == ESP_OK);

    /* read saved char list for bank_1 from nvs */
    char_list_1 = nvs_read_chars(&count_1, 1);
    TEST_ASSERT(char_list_1 != NULL && count_1 != 0);

    /* read data from bank_1 and validate and release all */
    len = rtc_store_critical_data_read(data, READ_DATA_SIZE);
    TEST_ASSERT(((len + count_1) == (count_1 * sizeof(test_data_t) + s_sha_off)));
    validate_critical_data(data + s_sha_off, len - s_sha_off, count_1, char_list_1);
    free(char_list_1);
    TEST_ASSERT(rtc_store_critical_data_release(len) == ESP_OK);

    /* read saved char list for bank_2 from nvs */
    char_list_2 = nvs_read_chars(&count_2, 2);
    TEST_ASSERT(char_list_2 != NULL && count_2 != 0);

    /* read data from bank_1 and validate and release all */
    len = rtc_store_critical_data_read(data, READ_DATA_SIZE);
    TEST_ASSERT(((len + count_2) == (count_2 * sizeof(test_data_t) + s_sha_off)));
    validate_critical_data(data + s_sha_off, len - s_sha_off, count_2, char_list_1);
    free(char_list_2);
    TEST_ASSERT(rtc_store_critical_data_release(len) == ESP_OK);

    /* diag data store deinit */
    rtc_store_deinit();
    nvs_flash_deinit();
}

TEST_CASE_MULTIPLE_STAGES("data store validate data in bank_1 after reset", "[data-store][data-store-flash]",
                          write_critical_data_in_b1_and_reset, read_critical_data_in_b1);

TEST_CASE_MULTIPLE_STAGES("data store validate data in bank_2 after reset", "[data-store][data-store-flash]",
                          write_critical_data_in_b2_and_reset, read_critical_data_in_b2);

TEST_CASE_MULTIPLE_STAGES("data store validate data in bank_1_2 after reset", "[data-store][data-store-flash]",
                          write_critical_data_in_b1_b2_and_reset, read_stale_critical_data_in_b1_b2);

#else /* CONFIG_DIAG_DATA_STORE_FLASH */

#ifndef CONFIG_DIAG_DATA_STORE_RAM

static void write_critical_data_in_rtc_and_reset(void)
{
    write_critical_data_and_reset(1);
}

static void read_critical_data_in_rtc(void)
{
    read_critical_data(1);
}

TEST_CASE_MULTIPLE_STAGES("data store validate data in RTC after crash", "[data-store][data-store-rtc]",
                          write_critical_data_in_rtc_and_reset, read_critical_data_in_rtc);

#endif /* CONFIG_DIAG_DATA_STORE_RAM */

#endif /* CONFIG_DIAG_DATA_STORE_FLASH */


#endif /* CONFIG_APP_TEST_DATA_STORE */
