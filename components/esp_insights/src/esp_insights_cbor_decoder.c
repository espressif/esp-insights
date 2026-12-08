/*
 * SPDX-FileCopyrightText: 2022-2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdlib.h>
#include <esp_log.h>

#include <cbor.h>
#include "esp_insights_cbor_decoder.h"

static const char *TAG = "insight_cbor_dec";

esp_err_t esp_insights_cbor_decode_dump(const uint8_t *buffer, int len)
{
    if (!buffer || len <= 0) {
        return ESP_ERR_INVALID_ARG;
    }
    /* Debug only: check the nesting first, since the pretty printer recurses */
    if (!esp_insights_cbor_nesting_ok(buffer, len, ESP_INSIGHTS_CBOR_MAX_NESTING)) {
        ESP_LOGI(TAG, "cbor dump skipped: malformed or too deeply nested");
        return ESP_FAIL;
    }
    CborParser parser;
    CborValue it;
    if (cbor_parser_init(buffer, len, 0, &parser, &it) != CborNoError) {
        return ESP_FAIL;
    }
    CborError err = cbor_value_to_pretty_advance(stdout, &it);
    printf("\n");
    if (err != CborNoError) {
        ESP_LOGI(TAG, "cbor dump failed: %d", err);
        return ESP_FAIL;
    }
    return ESP_OK;
}

bool esp_insights_cbor_nesting_ok(const uint8_t *buffer, size_t len, int max_depth)
{
    /* Walks the items without recursion. tinycbor's own advance and pretty printer
     * recurse once per nesting level, so a deeply nested payload overflows the stack.
     */
    CborValue stack[ESP_INSIGHTS_CBOR_MAX_NESTING + 1];
    CborParser parser;
    int depth = 0;

    if (!buffer || max_depth < 0 || max_depth > ESP_INSIGHTS_CBOR_MAX_NESTING) {
        return false;
    }
    if (cbor_parser_init(buffer, len, 0, &parser, &stack[0]) != CborNoError) {
        return false;
    }
    while (true) {
        CborValue *it = &stack[depth];
        if (cbor_value_at_end(it)) {
            if (depth == 0) {
                return true;
            }
            if (cbor_value_leave_container(&stack[depth - 1], it) != CborNoError) {
                return false;
            }
            depth--;
            continue;
        }
        /* The pretty printer recurses once per tag, and commands never use tags */
        if (cbor_value_is_tag(it)) {
            return false;
        }
        if (cbor_value_is_container(it)) {
            if (depth == max_depth ||
                    cbor_value_enter_container(it, &stack[depth + 1]) != CborNoError) {
                return false;
            }
            depth++;
            continue;
        }
        /* not a container, so this does not recurse */
        if (cbor_value_advance(it) != CborNoError) {
            return false;
        }
    }
}

bool esp_insights_cbor_decoder_at_end(cbor_parse_ctx_t *ctx)
{
    return cbor_value_at_end(&ctx->it[ctx->curr_itr]);
}

esp_err_t esp_insights_cbor_decoder_advance(cbor_parse_ctx_t *ctx)
{
    if (CborNoError == cbor_value_advance(&ctx->it[ctx->curr_itr])) {
        return ESP_OK;
    }
    return ESP_FAIL;
}

CborType esp_insights_cbor_decode_get_value_type(cbor_parse_ctx_t *ctx)
{
    return cbor_value_get_type(&ctx->it[ctx->curr_itr]);
}

char *esp_insights_cbor_decoder_get_string(CborValue *val)
{
    CborError ret = CborNoError;
    char *buf = NULL;
    size_t n;
    if (cbor_value_get_type(val) != CborTextStringType) {
        return NULL;
    }
    ret = cbor_value_dup_text_string(val, &buf, &n, val);
    if (ret == CborNoError) {
        return (char *) buf;
    }
    return NULL;
}

esp_err_t esp_insights_cbor_decoder_enter_container(cbor_parse_ctx_t *ctx)
{
    CborError ret = CborNoError;
    int curr_itr = ctx->curr_itr;
    if (curr_itr >= INS_CBOR_MAX_DEPTH) {
        ESP_LOGE(TAG, "Cannot parse depth more than %d", INS_CBOR_MAX_DEPTH);
        return ESP_FAIL;
    }
    ret = cbor_value_enter_container(&ctx->it[curr_itr], &ctx->it[curr_itr + 1]);
    if (ret != CborNoError) {
        ESP_LOGE(TAG, "error entering container");
        return ESP_FAIL;
    }
    if (esp_insights_cbor_decoder_at_end(ctx)) {
        return ESP_FAIL;
    }
    ctx->curr_itr++;

    return ESP_OK;
}

esp_err_t esp_insights_cbor_decoder_exit_container(cbor_parse_ctx_t *ctx)
{
    CborError ret = CborNoError;
    if (ctx->curr_itr <= 0) {
        ESP_LOGE(TAG, "cannot exit, already at top");
        return ESP_FAIL;
    }
    ctx->curr_itr--;
    int curr_itr = ctx->curr_itr;
    ret = cbor_value_leave_container(&ctx->it[curr_itr], &ctx->it[curr_itr + 1]);
    if (ret != CborNoError) {
        ESP_LOGE(TAG, "error leaving container");
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t esp_insights_cbor_decoder_done(cbor_parse_ctx_t *ctx)
{
    if (ctx) {
        free(ctx);
    }
    return ESP_OK;
}

cbor_parse_ctx_t *esp_insights_cbor_decoder_start(const uint8_t *buffer, int len)
{
    if (!buffer || len == 0) {
        return NULL;
    }
    cbor_parse_ctx_t *ctx = calloc(1, sizeof(cbor_parse_ctx_t));
    if (!ctx) {
        ESP_LOGE(TAG, "failed to allocate cbor ctx");
        return NULL;
    }
    CborParser *root_parser = &ctx->root_parser;
    CborValue *it = &ctx->it[0];
    if (cbor_parser_init(buffer, len, 0, root_parser, it) != CborNoError) {
        ESP_LOGE(TAG, "Error initializing cbor parser");
        return NULL;
    }
    return ctx;
}
