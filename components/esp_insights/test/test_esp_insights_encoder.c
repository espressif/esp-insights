/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include <esp_err.h>
#include <unity.h>
#include <esp_diagnostics.h>
#include "esp_insights_encoder.h"

#define TLV_HDR_LEN  3
#define GUARD_LEN    32
#define GUARD_BYTE   0xA5

/* A zeroed SHA256 (32 raw bytes, encoded as hex by the encoder). */
static char s_sha256[32];

/* Output buffer followed by guard bytes, to catch writes past the end. */
static uint8_t s_buf[1024 + GUARD_LEN];

static void fill_guard(size_t out_size)
{
    memset(s_buf, 0, sizeof(s_buf));
    memset(s_buf + out_size, GUARD_BYTE, sizeof(s_buf) - out_size);
}

static void assert_guard(size_t out_size)
{
    for (size_t i = out_size; i < sizeof(s_buf); i++) {
        TEST_ASSERT_EQUAL_HEX8_MESSAGE(GUARD_BYTE, s_buf[i], "write past the output buffer");
    }
}

static void assert_tlv(size_t total_len, uint8_t type)
{
    uint16_t hdr_len;
    TEST_ASSERT_GREATER_THAN(TLV_HDR_LEN, total_len);
    TEST_ASSERT_EQUAL_HEX8(type, s_buf[0]);
    memcpy(&hdr_len, &s_buf[1], sizeof(hdr_len));
    TEST_ASSERT_EQUAL(total_len - TLV_HDR_LEN, hdr_len);
}

TEST_CASE("insights encoder: meta fits in a large buffer", "[esp_insights][encoder]")
{
    const size_t out_size = 1024;
    fill_guard(out_size);
    size_t len = esp_insights_encode_meta(s_buf, out_size, s_sha256);
    assert_tlv(len, 0x03);
    TEST_ASSERT_LESS_OR_EQUAL(out_size, len);
    assert_guard(out_size);
}

TEST_CASE("insights encoder: meta overflow returns 0", "[esp_insights][encoder]")
{
    const size_t out_size = 40;
    fill_guard(out_size);
    TEST_ASSERT_EQUAL(0, esp_insights_encode_meta(s_buf, out_size, s_sha256));
    assert_guard(out_size);
}

TEST_CASE("insights encoder: conf meta overflow returns 0", "[esp_insights][encoder]")
{
    const size_t out_size = 40;
    fill_guard(out_size);
    TEST_ASSERT_EQUAL(0, esp_insights_encode_conf_meta(s_buf, out_size, s_sha256));
    assert_guard(out_size);
}

TEST_CASE("insights encoder: data fits in a large buffer", "[esp_insights][encoder]")
{
    const size_t out_size = 1024;
    fill_guard(out_size);
    TEST_ASSERT_EQUAL(ESP_OK, esp_insights_encode_data_begin(s_buf, out_size));
    esp_insights_encode_boottime_data();
    size_t len = esp_insights_encode_data_end(s_buf);
    assert_tlv(len, 0x02);
    TEST_ASSERT_LESS_OR_EQUAL(out_size, len);
    assert_guard(out_size);
}

TEST_CASE("insights encoder: data overflow returns 0", "[esp_insights][encoder]")
{
    const size_t out_size = 48;
    fill_guard(out_size);
    TEST_ASSERT_EQUAL(ESP_OK, esp_insights_encode_data_begin(s_buf, out_size));
    esp_insights_encode_boottime_data();
    TEST_ASSERT_EQUAL(0, esp_insights_encode_data_end(s_buf));
    assert_guard(out_size);
}

TEST_CASE("insights encoder: buffer smaller than the TLV header is rejected", "[esp_insights][encoder]")
{
    TEST_ASSERT_EQUAL(0, esp_insights_encode_meta(s_buf, TLV_HDR_LEN, s_sha256));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_insights_encode_data_begin(s_buf, TLV_HDR_LEN));
}

/* Every buffer size either fits the whole message or returns 0, never more than the buffer.
 * Once a size fits, every larger size fits too.
 */
TEST_CASE("insights encoder: data size sweep", "[esp_insights][encoder]")
{
    bool fitted = false;
    for (size_t out_size = TLV_HDR_LEN + 1; out_size <= 400; out_size++) {
        fill_guard(out_size);
        TEST_ASSERT_EQUAL(ESP_OK, esp_insights_encode_data_begin(s_buf, out_size));
        esp_insights_encode_boottime_data();
        size_t len = esp_insights_encode_data_end(s_buf);
        assert_guard(out_size);
        if (len == 0) {
            TEST_ASSERT_FALSE_MESSAGE(fitted, "a larger buffer failed after a smaller one fitted");
        } else {
            fitted = true;
            assert_tlv(len, 0x02);
            TEST_ASSERT_LESS_OR_EQUAL(out_size, len);
        }
    }
    TEST_ASSERT_TRUE(fitted);
}

TEST_CASE("insights encoder: meta size sweep", "[esp_insights][encoder]")
{
    bool fitted = false;
    for (size_t out_size = TLV_HDR_LEN + 1; out_size <= 1024; out_size += 7) {
        fill_guard(out_size);
        size_t len = esp_insights_encode_meta(s_buf, out_size, s_sha256);
        assert_guard(out_size);
        if (len == 0) {
            TEST_ASSERT_FALSE_MESSAGE(fitted, "a larger buffer failed after a smaller one fitted");
        } else {
            fitted = true;
            assert_tlv(len, 0x03);
            TEST_ASSERT_LESS_OR_EQUAL(out_size, len);
        }
    }
    TEST_ASSERT_TRUE(fitted);
}

/* One critical record as the store hands it out: a meta index byte, then the log */
static struct __attribute__((packed)) {
    uint8_t meta_idx;
    esp_diag_log_data_t log;
} s_crit;

static void make_critical_record(void)
{
    memset(&s_crit, 0, sizeof(s_crit));
    s_crit.log.type = ESP_DIAG_LOG_TYPE_ERROR;
    strcpy(s_crit.log.tag, "enc_test");
    strcpy(s_crit.log.task_name, "main");
}

TEST_CASE("insights encoder: critical log that overflows returns 0", "[esp_insights][encoder]")
{
    make_critical_record();

    /* a buffer large enough */
    fill_guard(1024);
    TEST_ASSERT_EQUAL(ESP_OK, esp_insights_encode_data_begin(s_buf, 1024));
    TEST_ASSERT_EQUAL(sizeof(s_crit), esp_insights_encode_critical_data(&s_crit, sizeof(s_crit)));
    size_t len = esp_insights_encode_data_end(s_buf);
    assert_tlv(len, 0x02);
    assert_guard(1024);

    /* every smaller buffer fails cleanly */
    for (size_t out_size = TLV_HDR_LEN + 1; out_size < len; out_size++) {
        fill_guard(out_size);
        TEST_ASSERT_EQUAL(ESP_OK, esp_insights_encode_data_begin(s_buf, out_size));
        esp_insights_encode_critical_data(&s_crit, sizeof(s_crit));
        TEST_ASSERT_EQUAL(0, esp_insights_encode_data_end(s_buf));
        assert_guard(out_size);
    }
}
