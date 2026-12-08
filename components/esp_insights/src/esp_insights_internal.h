/*
 * SPDX-FileCopyrightText: 2021-2022 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <esp_err.h>

#ifdef CONFIG_ESP_INSIGHTS_TRANSPORT_MQTT
#include <esp_rmaker_mqtt_glue.h>

/* Default configurations for rmaker mqtt glue lib */
extern esp_insights_transport_config_t g_default_insights_transport_mqtt;

/* other functions for more granularity */
esp_err_t esp_insights_mqtt_publish(const char *topic, void *data, size_t data_len, uint8_t qos, int *msg_id);
esp_err_t esp_insights_mqtt_subscribe(const char *topic, esp_rmaker_mqtt_subscribe_cb_t cb, uint8_t qos, void *priv_data);
#else
/* Default configurations for https */
extern esp_insights_transport_config_t g_default_insights_transport_https;
#endif

/**
 * @brief Perform transport connect
 *
 * @return ESP_OK on success, otherwise appropriate error code
 */
esp_err_t esp_insights_transport_connect(void);

/**
 * @brief Perform transport disconnect
 */
void esp_insights_transport_disconnect(void);

/**
 * @brief Send data using the transport
 *
 * @paran[in] data Data to send
 * @param[in] len  Length of data
 *
 * @return msg_id  Message_id of the sent data.
 *                 On failure, -1
 *                 On success, 0 if data send happens synchronously.
 *                 On success, message-id(positive integer) if data send happened asynchronously.
 */
int esp_insights_transport_data_send(void *data, size_t len);

/**
 * @brief Send update to the cloud about new state
 */
void esp_insights_report_config_update(void);

/**
 * @brief Get node id
 *
 * For MQTT transports if node id is present in factory partition then it is returned,
 * otherwise mac address string is returned.
 *
 * @return node_id
 */
const char *esp_insights_get_node_id(void);

#ifdef CONFIG_ESP_INSIGHTS_CMD_RESP_ENABLED
typedef esp_err_t (*esp_insights_cmd_cb_t)(const void *data, size_t data_len, const void *priv);

/**
 * @brief Register a command-response command
 *
 * @param[in] cb        Called when a config entry with this path is received
 * @param[in] prv_data  Passed to cb
 * @param[in] cmd_depth Number of path elements that follow (1 to 10)
 *
 * @return ESP_OK on success, ESP_ERR_INVALID_ARG on a bad depth, ESP_ERR_NO_MEM if the store is full
 */
esp_err_t esp_insights_cmd_resp_register_cmd(esp_insights_cmd_cb_t cb, void *prv_data, int cmd_depth, ...);

/**
 * @brief Run the command-response handler on a raw CBOR payload (used by the unit tests)
 *
 * @param[in]  data Payload
 * @param[in]  len  Payload length
 * @param[out] resp Response JSON string (static buffer), may be NULL
 *
 * @return ESP_OK if the payload was parsed, otherwise an error
 */
esp_err_t esp_insights_cmd_resp_handle_payload(const void *data, size_t len, const char **resp);
#endif /* CONFIG_ESP_INSIGHTS_CMD_RESP_ENABLED */
