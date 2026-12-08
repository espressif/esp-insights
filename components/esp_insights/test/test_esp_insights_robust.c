/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include <esp_err.h>
#include <unity.h>
#include <esp_insights.h>
#include <esp_diagnostics.h>
#include "esp_insights_encoder.h"

static int dummy_send(void *data, size_t len)
{
    return 0;
}

static esp_err_t failing_init(void *userdata)
{
    return ESP_ERR_NO_MEM;
}

static esp_err_t invalid_state_init(void *userdata)
{
    return ESP_ERR_INVALID_STATE;
}

TEST_CASE("insights transport: a failed transport init is reported", "[esp_insights][robust]")
{
    esp_insights_transport_config_t bad = {
        .callbacks = { .init = failing_init, .data_send = dummy_send },
    };
    esp_insights_transport_config_t good = {
        .callbacks = { .data_send = dummy_send },
    };
    TEST_ASSERT_EQUAL(ESP_ERR_NO_MEM, esp_insights_transport_register(&bad));
    /* the failed register leaves nothing registered */
    TEST_ASSERT_EQUAL(ESP_OK, esp_insights_transport_register(&good));
    esp_insights_transport_unregister();
}

TEST_CASE("insights transport: an init INVALID_STATE does not look like already registered", "[esp_insights][robust]")
{
    esp_insights_transport_config_t bad = {
        .callbacks = { .init = invalid_state_init, .data_send = dummy_send },
    };
    /* esp_insights_init() ignores ESP_ERR_INVALID_STATE, which means "already registered" */
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_insights_transport_register(&bad));
}

#ifdef CONFIG_DIAG_LOG_MSG_ARG_FORMAT_TLV
static uint8_t s_out[2048];

/* One critical record as the store hands it out: a meta index byte, then the log */
static struct __attribute__((packed)) {
    uint8_t meta_idx;
    esp_diag_log_data_t log;
} s_rec;

TEST_CASE("insights encoder: corrupt log record is encoded safely", "[esp_insights][robust]")
{
    memset(&s_rec, 0, sizeof(s_rec));
    s_rec.log.type = ESP_DIAG_LOG_TYPE_ERROR;
    memset(s_rec.log.tag, 'T', sizeof(s_rec.log.tag));              /* no NUL */
    memset(s_rec.log.task_name, 'N', sizeof(s_rec.log.task_name));  /* no NUL */
    /* an INT argument whose length is far beyond the argument value size */
    s_rec.log.msg_args[0] = ARG_TYPE_INT;
    s_rec.log.msg_args[1] = 200;
    s_rec.log.msg_args_len = 255;   /* beyond the msg_args array */

    TEST_ASSERT_EQUAL(ESP_OK, esp_insights_encode_data_begin(s_out, sizeof(s_out)));
    size_t consumed = esp_insights_encode_critical_data(&s_rec, sizeof(s_rec));
    size_t len = esp_insights_encode_data_end(s_out);
    TEST_ASSERT_EQUAL(sizeof(s_rec), consumed);
    TEST_ASSERT_GREATER_THAN(0, len);
    /* The tag has no NUL, so it is encoded as exactly its 16 bytes: CBOR text of length 16 (0x70) */
    uint8_t want_tag[1 + sizeof(s_rec.log.tag)];
    want_tag[0] = 0x60 | sizeof(s_rec.log.tag);
    memset(want_tag + 1, 'T', sizeof(s_rec.log.tag));
    TEST_ASSERT_NOT_NULL_MESSAGE(memmem(s_out, len, want_tag, sizeof(want_tag)), "tag not encoded as 16 bytes");
    /* The argument with a bad length is dropped: the argument list is empty (indefinite 0x9F, break 0xFF) */
    const uint8_t empty_args[] = {0x62, 'a', 'v', 0x9F, 0xFF};
    TEST_ASSERT_NOT_NULL_MESSAGE(memmem(s_out, len, empty_args, sizeof(empty_args)), "bad argument was encoded");
}

TEST_CASE("insights encoder: argument longer than any value is skipped", "[esp_insights][robust]")
{
    /* The length fits in msg_args but is larger than the value union, so a copy would overflow it */
    memset(&s_rec, 0, sizeof(s_rec));
    s_rec.log.type = ESP_DIAG_LOG_TYPE_ERROR;
    strcpy(s_rec.log.tag, "t");
    s_rec.log.msg_args[0] = ARG_TYPE_INT;
    s_rec.log.msg_args[1] = sizeof(esp_diag_arg_value_t) + 4;
    memset(&s_rec.log.msg_args[2], 0xA5, sizeof(esp_diag_arg_value_t) + 4);
    s_rec.log.msg_args_len = 2 + sizeof(esp_diag_arg_value_t) + 4;

    TEST_ASSERT_EQUAL(ESP_OK, esp_insights_encode_data_begin(s_out, sizeof(s_out)));
    TEST_ASSERT_EQUAL(sizeof(s_rec), esp_insights_encode_critical_data(&s_rec, sizeof(s_rec)));
    TEST_ASSERT_GREATER_THAN(0, esp_insights_encode_data_end(s_out));
}

TEST_CASE("insights encoder: INT_MIN log argument", "[esp_insights][robust]")
{
    int v = INT32_MIN;
    memset(&s_rec, 0, sizeof(s_rec));
    s_rec.log.type = ESP_DIAG_LOG_TYPE_ERROR;
    strcpy(s_rec.log.tag, "t");
    s_rec.log.msg_args[0] = ARG_TYPE_INT;
    s_rec.log.msg_args[1] = sizeof(v);
    memcpy(&s_rec.log.msg_args[2], &v, sizeof(v));
    s_rec.log.msg_args_len = 2 + sizeof(v);

    TEST_ASSERT_EQUAL(ESP_OK, esp_insights_encode_data_begin(s_out, sizeof(s_out)));
    TEST_ASSERT_EQUAL(sizeof(s_rec), esp_insights_encode_critical_data(&s_rec, sizeof(s_rec)));
    size_t len = esp_insights_encode_data_end(s_out);
    TEST_ASSERT_GREATER_THAN(0, len);
    /* CBOR negative int for -2147483648 is 0x3A 0x7F 0xFF 0xFF 0xFF */
    const uint8_t want[] = {0x3A, 0x7F, 0xFF, 0xFF, 0xFF};
    bool found = false;
    for (size_t i = 0; i + sizeof(want) <= len; i++) {
        if (memcmp(s_out + i, want, sizeof(want)) == 0) {
            found = true;
        }
    }
    TEST_ASSERT_TRUE_MESSAGE(found, "INT_MIN not encoded as CBOR -2147483648");
}
#endif /* CONFIG_DIAG_LOG_MSG_ARG_FORMAT_TLV */
