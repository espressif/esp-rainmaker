/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

/**
 * @file app_node_ctrl.h
 * @brief UI/CLI-facing node control API (LAN local_ctrl preferred, cloud fallback).
 *
 * Front-ends should call these helpers instead of talking to User API /
 * local_ctrl directly. Keep transport selection here so a future UI can reuse
 * the same path as the UART CLI.
 */

#include <stdbool.h>
#include <stdint.h>
#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t app_node_ctrl_init(const char *refresh_token, const char *base_url);

/* Start the background task that opens LAN sessions for online nodes.
 * Idempotent. No-op when local control is not built. */
void app_node_ctrl_start_local_warm(void);

/* Ask the warm task to open LAN sessions for these nodes. Copies the ids
 * and returns immediately. The 180 s idle close still applies. */
void app_node_ctrl_warm_nodes(const char *const *node_ids, size_t count);

esp_err_t app_node_ctrl_get_nodes_list(char **nodes_list, uint16_t *nodes_count);

esp_err_t app_node_ctrl_get_node_details(char **node_details, int *status_code);

esp_err_t app_node_ctrl_get_node_params(const char *node_id, char **node_params);

/* Cloud only, still under the same node-ctrl lock. Local params sometimes
 * omit the Schedule service, and a direct helper call would race a write. */
esp_err_t app_node_ctrl_get_node_params_cloud(const char *node_id, char **node_params);

esp_err_t app_node_ctrl_set_node_params(const char *node_id, const char *payload, char **response_data);

esp_err_t app_node_ctrl_get_node_config(const char *node_id, char **node_config);

esp_err_t app_node_ctrl_get_node_connection_status(const char *node_id, bool *connection_status);

esp_err_t app_node_ctrl_remove_node(const char *node_id, char **response_data);

#ifdef __cplusplus
}
#endif
