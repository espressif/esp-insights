/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Command-response parser tests: malformed config payloads must be rejected or
 * skipped without crashing (tinycbor asserts on misuse), and valid entries must
 * still run. */

#include <string.h>
#include <esp_err.h>
#include <unity.h>
#include <cbor.h>
#include <esp_insights.h>
#include "esp_insights_internal.h"
#include "esp_insights_cbor_decoder.h"

#define TEST_MAX_DEPTH 10   /* MAX_CMD_DEPTH in esp_insights_cmd_resp.c */

static const char *s_cmd_path[] = {"test", "cmd"};
static const char *s_deep_path[] = {"d0", "d1", "d2", "d3", "d4", "d5", "d6", "d7", "d8", "d9", "d10"};

static int s_cmd_calls;
static int s_deep_calls;

static uint8_t s_buf[512];

static esp_err_t count_cb(const void *data, size_t data_len, const void *priv)
{
    (*(int *) priv)++;
    return ESP_OK;
}

static void setup(void)
{
    static bool registered;
    if (!registered) {
        TEST_ASSERT_EQUAL(ESP_OK, esp_insights_cmd_resp_register_cmd(count_cb, &s_cmd_calls, 2, "test", "cmd"));
        TEST_ASSERT_EQUAL(ESP_OK, esp_insights_cmd_resp_register_cmd(count_cb, &s_deep_calls, TEST_MAX_DEPTH,
                          "d0", "d1", "d2", "d3", "d4", "d5", "d6", "d7", "d8", "d9"));
        registered = true;
    }
    s_cmd_calls = 0;
    s_deep_calls = 0;
}

/* {"n": [path...], "v": true} */
static void add_entry(CborEncoder *arr, const char **path, int depth)
{
    CborEncoder entry, n;
    cbor_encoder_create_map(arr, &entry, 2);
    cbor_encode_text_stringz(&entry, "n");
    cbor_encoder_create_array(&entry, &n, depth);
    for (int i = 0; i < depth; i++) {
        cbor_encode_text_stringz(&n, path[i]);
    }
    cbor_encoder_close_container(&entry, &n);
    cbor_encode_text_stringz(&entry, "v");
    cbor_encode_boolean(&entry, true);
    cbor_encoder_close_container(arr, &entry);
}

typedef void (*fill_config_t)(CborEncoder *map);

/* {"ver": "2.0", "config": <fill>} */
static size_t build(fill_config_t fill)
{
    CborEncoder enc, map;
    cbor_encoder_init(&enc, s_buf, sizeof(s_buf), 0);
    cbor_encoder_create_map(&enc, &map, 2);
    cbor_encode_text_stringz(&map, "ver");
    cbor_encode_text_stringz(&map, "2.0");
    cbor_encode_text_stringz(&map, "config");
    fill(&map);
    TEST_ASSERT_EQUAL(CborNoError, cbor_encoder_close_container(&enc, &map));
    return cbor_encoder_get_buffer_size(&enc, s_buf);
}

static const char *handle(size_t len, esp_err_t expected)
{
    const char *resp = NULL;
    TEST_ASSERT_EQUAL(expected, esp_insights_cmd_resp_handle_payload(s_buf, len, &resp));
    TEST_ASSERT_NOT_NULL(resp);
    return resp;
}

static void fill_valid(CborEncoder *map)
{
    CborEncoder arr;
    cbor_encoder_create_array(map, &arr, 1);
    add_entry(&arr, s_cmd_path, 2);
    cbor_encoder_close_container(map, &arr);
}

TEST_CASE("cmd_resp: valid command is executed", "[cmd_resp]")
{
    setup();
    TEST_ASSERT_EQUAL_STRING("{\"status\":\"success\"}", handle(build(fill_valid), ESP_OK));
    TEST_ASSERT_EQUAL(1, s_cmd_calls);
}

static void fill_max_depth(CborEncoder *map)
{
    CborEncoder arr;
    cbor_encoder_create_array(map, &arr, 1);
    add_entry(&arr, s_deep_path, TEST_MAX_DEPTH);
    cbor_encoder_close_container(map, &arr);
}

TEST_CASE("cmd_resp: path at max depth is executed", "[cmd_resp]")
{
    setup();
    handle(build(fill_max_depth), ESP_OK);
    TEST_ASSERT_EQUAL(1, s_deep_calls);
}

static void fill_too_deep(CborEncoder *map)
{
    CborEncoder arr;
    cbor_encoder_create_array(map, &arr, 2);
    add_entry(&arr, s_deep_path, TEST_MAX_DEPTH + 1);
    add_entry(&arr, s_cmd_path, 2);
    cbor_encoder_close_container(map, &arr);
}

TEST_CASE("cmd_resp: path deeper than max is ignored, next entry runs", "[cmd_resp]")
{
    setup();
    TEST_ASSERT_EQUAL_STRING("{\"status\":\"success\"}", handle(build(fill_too_deep), ESP_OK));
    TEST_ASSERT_EQUAL(0, s_deep_calls);
    TEST_ASSERT_EQUAL(1, s_cmd_calls);
}

/* {"n": ["test", 5, "cmd"]}, then a valid entry */
static void fill_number_in_path(CborEncoder *map)
{
    CborEncoder arr, entry, n;
    cbor_encoder_create_array(map, &arr, 2);
    cbor_encoder_create_map(&arr, &entry, 1);
    cbor_encode_text_stringz(&entry, "n");
    cbor_encoder_create_array(&entry, &n, 3);
    cbor_encode_text_stringz(&n, "test");
    cbor_encode_uint(&n, 5);
    cbor_encode_text_stringz(&n, "cmd");
    cbor_encoder_close_container(&entry, &n);
    cbor_encoder_close_container(&arr, &entry);
    add_entry(&arr, s_cmd_path, 2);
    cbor_encoder_close_container(map, &arr);
}

TEST_CASE("cmd_resp: non-string path element is ignored, next entry runs", "[cmd_resp]")
{
    setup();
    handle(build(fill_number_in_path), ESP_OK);
    TEST_ASSERT_EQUAL(1, s_cmd_calls);
}

/* {1: 2, "n": "test", "v": "on"}, {"n": [], "v": null}, then a valid entry */
static void fill_bad_types_in_entry(CborEncoder *map)
{
    CborEncoder arr, entry, n;
    cbor_encoder_create_array(map, &arr, 3);
    cbor_encoder_create_map(&arr, &entry, 3);
    cbor_encode_uint(&entry, 1);
    cbor_encode_uint(&entry, 2);
    cbor_encode_text_stringz(&entry, "n");
    cbor_encode_text_stringz(&entry, "test");
    cbor_encode_text_stringz(&entry, "v");
    cbor_encode_text_stringz(&entry, "on");
    cbor_encoder_close_container(&arr, &entry);
    cbor_encoder_create_map(&arr, &entry, 2);
    cbor_encode_text_stringz(&entry, "n");
    cbor_encoder_create_array(&entry, &n, 0);
    cbor_encoder_close_container(&entry, &n);
    cbor_encode_text_stringz(&entry, "v");
    cbor_encode_null(&entry);
    cbor_encoder_close_container(&arr, &entry);
    add_entry(&arr, s_cmd_path, 2);
    cbor_encoder_close_container(map, &arr);
}

TEST_CASE("cmd_resp: wrong key and value types are skipped, next entry runs", "[cmd_resp]")
{
    setup();
    handle(build(fill_bad_types_in_entry), ESP_OK);
    TEST_ASSERT_EQUAL(1, s_cmd_calls);
}

/* [5, {}, "x", <valid entry>] */
static void fill_bad_entries(CborEncoder *map)
{
    CborEncoder arr, entry;
    cbor_encoder_create_array(map, &arr, 4);
    cbor_encode_uint(&arr, 5);
    cbor_encoder_create_map(&arr, &entry, 0);
    cbor_encoder_close_container(&arr, &entry);
    cbor_encode_text_stringz(&arr, "x");
    add_entry(&arr, s_cmd_path, 2);
    cbor_encoder_close_container(map, &arr);
}

TEST_CASE("cmd_resp: non-map config entries are skipped, next entry runs", "[cmd_resp]")
{
    setup();
    handle(build(fill_bad_entries), ESP_OK);
    TEST_ASSERT_EQUAL(1, s_cmd_calls);
}

static void fill_config_not_array(CborEncoder *map)
{
    cbor_encode_uint(map, 5);
}

static void fill_config_empty(CborEncoder *map)
{
    CborEncoder arr;
    cbor_encoder_create_array(map, &arr, 0);
    cbor_encoder_close_container(map, &arr);
}

TEST_CASE("cmd_resp: config that is not an array is rejected", "[cmd_resp]")
{
    setup();
    TEST_ASSERT_EQUAL_STRING("{\"status\":\"payload error\"}", handle(build(fill_config_not_array), ESP_FAIL));
    TEST_ASSERT_EQUAL_STRING("{\"status\":\"success\"}", handle(build(fill_config_empty), ESP_OK));
    TEST_ASSERT_EQUAL(0, s_cmd_calls);
}

TEST_CASE("cmd_resp: path string running past the payload end is rejected", "[cmd_resp]")
{
    setup();
    /* {"config": [{"n": ["test", <text string of length 20 with only 3 bytes left>]}]} */
    const uint8_t truncated[] = {
        0xA1, 0x66, 'c', 'o', 'n', 'f', 'i', 'g',
        0x81, 0xA1, 0x61, 'n', 0x82, 0x64, 't', 'e', 's', 't',
        0x74, 'c', 'm', 'd',
    };
    /* The nesting pre-check rejects it, before the parser's string guards are reached */
    TEST_ASSERT_FALSE(esp_insights_cbor_nesting_ok(truncated, sizeof(truncated), ESP_INSIGHTS_CBOR_MAX_NESTING));
    memcpy(s_buf, truncated, sizeof(truncated));
    TEST_ASSERT_EQUAL_STRING("{\"status\":\"payload error\"}", handle(sizeof(truncated), ESP_FAIL));
    TEST_ASSERT_EQUAL(0, s_cmd_calls);
}

/* test_buf1 nests 12 levels, so the nesting pre-check rejects it before the parser */
TEST_CASE("cmd_resp: built-in test vectors parse", "[cmd_resp]")
{
    setup();
    esp_insights_test_cmd_handler();
}

static void handle_raw(const uint8_t *payload, size_t len, const char *expected_resp, esp_err_t expected)
{
    memcpy(s_buf, payload, len);
    TEST_ASSERT_EQUAL_STRING(expected_resp, handle(len, expected));
}

TEST_CASE("cmd_resp: non-string top-level key is skipped with its value", "[cmd_resp]")
{
    setup();
    /* {0: "a"} */
    const uint8_t key_value[] = {0xA1, 0x00, 0x61, 'a'};
    /* {0: <value missing>} */
    const uint8_t value_missing[] = {0xA1, 0x00};
    /* {0: 1, "config": []} */
    const uint8_t before_config[] = {0xA2, 0x00, 0x01, 0x66, 'c', 'o', 'n', 'f', 'i', 'g', 0x80};

    handle_raw(key_value, sizeof(key_value), "{\"status\":\"payload error\"}", ESP_FAIL);
    handle_raw(value_missing, sizeof(value_missing), "{\"status\":\"payload error\"}", ESP_FAIL);
    handle_raw(before_config, sizeof(before_config), "{\"status\":\"payload error\"}", ESP_FAIL);
    TEST_ASSERT_EQUAL(0, s_cmd_calls);
}

/* n nested arrays around an integer */
static size_t build_nested(uint8_t *buf, size_t size, int n)
{
    TEST_ASSERT_LESS_THAN(size, (size_t) n + 1);
    memset(buf, 0x81, n);   /* array of one item */
    buf[n] = 0x01;          /* the integer 1 */
    return n + 1;
}

TEST_CASE("cmd_resp: CBOR nesting check", "[cmd_resp]")
{
    static uint8_t buf[400];
    size_t len = build_nested(buf, sizeof(buf), ESP_INSIGHTS_CBOR_MAX_NESTING);
    TEST_ASSERT_TRUE(esp_insights_cbor_nesting_ok(buf, len, ESP_INSIGHTS_CBOR_MAX_NESTING));
    len = build_nested(buf, sizeof(buf), ESP_INSIGHTS_CBOR_MAX_NESTING + 1);
    TEST_ASSERT_FALSE(esp_insights_cbor_nesting_ok(buf, len, ESP_INSIGHTS_CBOR_MAX_NESTING));
    /* a container that ends early */
    len = build_nested(buf, sizeof(buf), 3);
    TEST_ASSERT_FALSE(esp_insights_cbor_nesting_ok(buf, len - 1, ESP_INSIGHTS_CBOR_MAX_NESTING));
    /* a map whose value is missing */
    const uint8_t no_value[] = {0xA1, 0x00};
    TEST_ASSERT_FALSE(esp_insights_cbor_nesting_ok(no_value, sizeof(no_value), ESP_INSIGHTS_CBOR_MAX_NESTING));
    /* a tag, and a chain of 2000 tags: the pretty printer recurses once per tag */
    const uint8_t one_tag[] = {0xA1, 0x61, 'a', 0xC6, 0x01};
    TEST_ASSERT_FALSE(esp_insights_cbor_nesting_ok(one_tag, sizeof(one_tag), ESP_INSIGHTS_CBOR_MAX_NESTING));
    static uint8_t tags[2001];
    memset(tags, 0xC6, 2000);   /* tag 6 */
    tags[2000] = 0x01;
    TEST_ASSERT_FALSE(esp_insights_cbor_nesting_ok(tags, sizeof(tags), ESP_INSIGHTS_CBOR_MAX_NESTING));
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_insights_cbor_decode_dump(tags, sizeof(tags)));
}

TEST_CASE("cmd_resp: deeply nested payload is rejected", "[cmd_resp]")
{
    setup();
    /* {"config": [[[ ... 300 levels ... ]]]}: tinycbor would recurse 300 times */
    const uint8_t head[] = {0xA1, 0x66, 'c', 'o', 'n', 'f', 'i', 'g'};
    memcpy(s_buf, head, sizeof(head));
    size_t len = sizeof(head) + build_nested(s_buf + sizeof(head), sizeof(s_buf) - sizeof(head), 300);
    TEST_ASSERT_EQUAL_STRING("{\"status\":\"payload error\"}", handle(len, ESP_FAIL));
    TEST_ASSERT_EQUAL(0, s_cmd_calls);
}

TEST_CASE("cmd_resp: one-byte map payload is rejected", "[cmd_resp]")
{
    /* With the debug dump on, this used to free the same iterator twice */
    setup();
    s_buf[0] = 0xA1;
    TEST_ASSERT_EQUAL_STRING("{\"status\":\"payload error\"}", handle(1, ESP_FAIL));
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_insights_cbor_decode_dump(s_buf, 1));
}
