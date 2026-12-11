/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>
#include <esp_err.h>
#include <unity.h>
#include <esp_diagnostics.h>

#define TEST_HOOK_TAG "diag_hook_test"

/* Log records seen by the write callback since the last setup. */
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
static void hook_setup(void)
{
    esp_diag_log_hook_deinit();
    esp_diag_log_config_t config = {
        .write_cb = log_write_cb,
    };
    TEST_ASSERT_EQUAL(ESP_OK, esp_diag_log_hook_init(&config));
    esp_diag_log_hook_enable(ESP_DIAG_LOG_TYPE_EVENT);
    memset(&s_logs, 0, sizeof(s_logs));
}

static void hook_teardown(void)
{
    TEST_ASSERT_EQUAL(ESP_OK, esp_diag_log_hook_deinit());
}

TEST_CASE("diag hook: init rejects a NULL config or callback", "[esp_diagnostics][hook]")
{
    esp_diag_log_config_t config = {0};
    esp_diag_log_hook_deinit();
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_diag_log_hook_init(NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, esp_diag_log_hook_init(&config));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, esp_diag_log_hook_deinit());
}

TEST_CASE("diag hook: second init fails until deinit", "[esp_diagnostics][hook]")
{
    esp_diag_log_config_t config = {
        .write_cb = log_write_cb,
    };
    hook_setup();
    TEST_ASSERT_EQUAL(ESP_FAIL, esp_diag_log_hook_init(&config));
    hook_teardown();
    TEST_ASSERT_EQUAL(ESP_OK, esp_diag_log_hook_init(&config));
    hook_teardown();
}

TEST_CASE("diag hook: hook can be initialised again after deinit", "[esp_diagnostics][hook]")
{
    hook_setup();
    hook_teardown();
    hook_setup();
    esp_diag_log_event(TEST_HOOK_TAG, "after re-init");
    hook_teardown();
    TEST_ASSERT_EQUAL(1, s_logs.count);

    /* nothing is recorded once deinitialised */
    esp_diag_log_event(TEST_HOOK_TAG, "after deinit");
    TEST_ASSERT_EQUAL(1, s_logs.count);
}

#ifdef CONFIG_DIAG_LOG_MSG_ARG_FORMAT_TLV
/* One decoded TLV argument */
typedef struct {
    uint8_t type;
    uint8_t len;
    const uint8_t *value;
} tlv_arg_t;

/* Decodes the recorded log arguments. Returns the count. */
static int decode_args(tlv_arg_t *args, int max)
{
    int n = 0;
    const uint8_t *p = s_logs.last.msg_args;
    const uint8_t *end = p + s_logs.last.msg_args_len;
    while (p + 2 <= end && n < max) {
        args[n].type = p[0];
        args[n].len = p[1];
        args[n].value = p + 2;
        TEST_ASSERT_TRUE_MESSAGE(p + 2 + p[1] <= end, "TLV runs past msg_args_len");
        p += 2 + p[1];
        n++;
    }
    return n;
}

static void assert_str_arg(const tlv_arg_t *arg, const char *expected)
{
    TEST_ASSERT_EQUAL(ARG_TYPE_STR, arg->type);
    TEST_ASSERT_EQUAL(strlen(expected), arg->len);
    TEST_ASSERT_EQUAL_MEMORY(expected, arg->value, arg->len);
}

static void assert_int_arg(const tlv_arg_t *arg, int expected)
{
    int v;
    TEST_ASSERT_EQUAL(ARG_TYPE_INT, arg->type);
    TEST_ASSERT_EQUAL(sizeof(int), arg->len);
    memcpy(&v, arg->value, sizeof(v));
    TEST_ASSERT_EQUAL(expected, v);
}

static void assert_ll_arg(const tlv_arg_t *arg, uint8_t type, long long expected)
{
    long long v;
    TEST_ASSERT_EQUAL(type, arg->type);
    TEST_ASSERT_EQUAL(sizeof(long long), arg->len);
    memcpy(&v, arg->value, sizeof(v));
    TEST_ASSERT_TRUE(expected == v);
}

TEST_CASE("diag hook tlv: %% takes no argument", "[esp_diagnostics][hook]")
{
    tlv_arg_t args[4];
    hook_setup();
    esp_diag_log_event(TEST_HOOK_TAG, "100%% done, %s %d", "next", 7);
    hook_teardown();
    TEST_ASSERT_EQUAL(1, s_logs.count);
    TEST_ASSERT_EQUAL(2, decode_args(args, 4));
    assert_str_arg(&args[0], "next");
    assert_int_arg(&args[1], 7);
}

TEST_CASE("diag hook tlv: * width and precision take an argument", "[esp_diagnostics][hook]")
{
    tlv_arg_t args[4];
    const char not_terminated[4] = {'a', 'b', 'c', 'd'};
    hook_setup();
    esp_diag_log_event(TEST_HOOK_TAG, "%*d|%.*s|%s", 6, 42, 3, not_terminated, "end");
    hook_teardown();
    TEST_ASSERT_EQUAL(1, s_logs.count);
    TEST_ASSERT_EQUAL(3, decode_args(args, 4));
    assert_int_arg(&args[0], 42);
    assert_str_arg(&args[1], "abc");
    assert_str_arg(&args[2], "end");
}

TEST_CASE("diag hook tlv: mixed argument types keep their order", "[esp_diagnostics][hook]")
{
    tlv_arg_t args[6];
    hook_setup();
    esp_diag_log_event(TEST_HOOK_TAG, "%d %lld %s %c %u", -3, -5000000000LL, "mid", 'z', 9u);
    hook_teardown();
    TEST_ASSERT_EQUAL(1, s_logs.count);
    TEST_ASSERT_EQUAL(5, decode_args(args, 6));
    assert_int_arg(&args[0], -3);
    assert_ll_arg(&args[1], ARG_TYPE_LL, -5000000000LL);
    assert_str_arg(&args[2], "mid");
    TEST_ASSERT_EQUAL(ARG_TYPE_CHAR, args[3].type);
    TEST_ASSERT_EQUAL('z', args[3].value[0]);
    TEST_ASSERT_EQUAL(ARG_TYPE_UINT, args[4].type);
}

TEST_CASE("diag hook tlv: %Ld and %qd are read as long long", "[esp_diagnostics][hook]")
{
    tlv_arg_t args[4];
    /* non-literal formats, so the compiler does not reject the BSD modifiers */
    static const char *volatile fmt = "%Ld %qd %s";
    hook_setup();
    esp_diag_log_event(TEST_HOOK_TAG, fmt, 6000000000LL, -7000000000LL, "end");
    hook_teardown();
    TEST_ASSERT_EQUAL(1, s_logs.count);
    TEST_ASSERT_EQUAL(3, decode_args(args, 4));
    assert_ll_arg(&args[0], ARG_TYPE_LL, 6000000000LL);
    assert_ll_arg(&args[1], ARG_TYPE_LL, -7000000000LL);
    assert_str_arg(&args[2], "end");
}

TEST_CASE("diag hook tlv: %hf is read as double", "[esp_diagnostics][hook]")
{
    tlv_arg_t args[4];
    static const char *volatile fmt = "%hf %s";
    hook_setup();
    esp_diag_log_event(TEST_HOOK_TAG, fmt, 1.5, "end");
    hook_teardown();
    TEST_ASSERT_EQUAL(1, s_logs.count);
    TEST_ASSERT_EQUAL(2, decode_args(args, 4));
    TEST_ASSERT_EQUAL(ARG_TYPE_DOUBLE, args[0].type);
    assert_str_arg(&args[1], "end");
}

TEST_CASE("diag hook tlv: long string is cut to fit", "[esp_diagnostics][hook]")
{
    tlv_arg_t args[4];
    static char long_str[300];
    memset(long_str, 'x', sizeof(long_str) - 1);
    long_str[sizeof(long_str) - 1] = '\0';
    hook_setup();
    esp_diag_log_event(TEST_HOOK_TAG, "%s", long_str);
    hook_teardown();
    TEST_ASSERT_EQUAL(1, s_logs.count);
    TEST_ASSERT_EQUAL(1, decode_args(args, 4));
    TEST_ASSERT_EQUAL(ARG_TYPE_STR, args[0].type);
    TEST_ASSERT_EQUAL(sizeof(s_logs.last.msg_args) - 2, args[0].len);
}

TEST_CASE("diag hook tlv: buffer filled exactly holds every argument", "[esp_diagnostics][hook]")
{
    tlv_arg_t args[4];
    /* two ints take 2 * (2 + sizeof(int)) bytes. The string fills the rest. */
    static char fill[CONFIG_DIAG_LOG_MSG_ARG_MAX_SIZE];
    size_t fill_len = sizeof(s_logs.last.msg_args) - 3 * 2 - 2 * sizeof(int);
    memset(fill, 'y', fill_len);
    fill[fill_len] = '\0';
    hook_setup();
    esp_diag_log_event(TEST_HOOK_TAG, "%d %d %s", 1, 2, fill);
    hook_teardown();
    TEST_ASSERT_EQUAL(1, s_logs.count);
    TEST_ASSERT_EQUAL(3, decode_args(args, 4));
    assert_int_arg(&args[0], 1);
    assert_int_arg(&args[1], 2);
    TEST_ASSERT_EQUAL(fill_len, args[2].len);
    TEST_ASSERT_EQUAL(sizeof(s_logs.last.msg_args), s_logs.last.msg_args_len);
}

TEST_CASE("diag hook tlv: format is not read past a trailing %", "[esp_diagnostics][hook]")
{
    tlv_arg_t args[4];
    /* The '%' is the last character before the NUL. A "%s" sits after the NUL.
     * A parser that reads past the NUL records the extra string.
     */
    static const char fmt_buf[] = "v %d %\0%s";
    static const char *volatile fmt = fmt_buf;
    hook_setup();
    esp_diag_log_event(TEST_HOOK_TAG, fmt, 5, "past the end");
    hook_teardown();
    TEST_ASSERT_EQUAL(1, s_logs.count);
    TEST_ASSERT_EQUAL(1, decode_args(args, 4));
    assert_int_arg(&args[0], 5);
}

TEST_CASE("diag hook tlv: a huge precision is capped", "[esp_diagnostics][hook]")
{
    tlv_arg_t args[4];
    /* a precision that overflows int when accumulated digit by digit */
    static const char *volatile fmt = "%.99999999999s %d";
    hook_setup();
    esp_diag_log_event(TEST_HOOK_TAG, fmt, "abc", 4);
    hook_teardown();
    TEST_ASSERT_EQUAL(1, s_logs.count);
    TEST_ASSERT_EQUAL(2, decode_args(args, 4));
    assert_str_arg(&args[0], "abc");
    assert_int_arg(&args[1], 4);
}

TEST_CASE("diag hook tlv: digits after a negative * precision are not accumulated", "[esp_diagnostics][hook]")
{
    tlv_arg_t args[4];
    /* Not valid printf. A negative precision means none, so the whole string is kept. */
    static const char *volatile fmt = "%.*99999999999s %d";
    hook_setup();
    esp_diag_log_event(TEST_HOOK_TAG, fmt, -5, "abc", 4);
    hook_teardown();
    TEST_ASSERT_EQUAL(1, s_logs.count);
    TEST_ASSERT_EQUAL(2, decode_args(args, 4));
    assert_str_arg(&args[0], "abc");
    assert_int_arg(&args[1], 4);
}
#endif /* CONFIG_DIAG_LOG_MSG_ARG_FORMAT_TLV */
