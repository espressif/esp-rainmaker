/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <esp_err.h>
#include "sdkconfig.h"

#ifdef __cplusplus
extern "C" {
#endif

#if CONFIG_EXAMPLE_RM_LOCAL_CTRL_ENABLE

/**
 * @brief Serialize cloud User-API calls made while opening a local session.
 *
 * The POP lookup uses the shared cloud client. The guard is not held for the
 * LAN HTTP write, so a tap on an already-open device is not stuck behind
 * another node's cloud fetch or mDNS query.
 */
void app_local_ctrl_set_api_guard(void (*lock)(void), void (*unlock)(void));

/**
 * @brief Open the LAN session for node_id if it is not already up.
 *
 * mDNS, security handshake and the HTTP client are done here. A later
 * setparams on this node only sends the property write.
 */
esp_err_t app_local_ctrl_prepare(const char *node_id);

/**
 * @brief Refresh the PTR browse cache (warm task only).
 *
 * The user get/set path only reads this cache so a miss does not stall on a
 * multi-second PTR walk before falling back to the cloud.
 */
void app_local_ctrl_browse_refresh(void);

/** @brief Close sessions idle for longer than 180 s.
 *
 * The periodic warm task calls this so the peer's only HTTP socket is
 * released without waiting for the next use of that node. A node closed
 * here stays closed until a user action or the device page opens it.
 */
void app_local_ctrl_close_idle(void);

/** @brief True after close_idle until prepare() is asked to open it again. */
bool app_local_ctrl_idle_parked(const char *node_id);

/** @brief True when this node already has a live local HTTP session. */
bool app_local_ctrl_has_session(const char *node_id);

/** @brief How many local HTTP sessions are currently open. */
int app_local_ctrl_session_count(void);

/**
 * @brief Get node params over LAN (esp_local_ctrl property "params")
 *
 * On success, *out is a heap JSON string; caller must free.
 */
esp_err_t app_local_ctrl_get_params(const char *node_id, char **out);

/**
 * @brief Set node params over LAN (esp_local_ctrl property "params")
 *
 * On success, *response is a heap string (may be "{}"); caller must free.
 */
esp_err_t app_local_ctrl_set_params(const char *node_id, const char *payload, char **response);

/**
 * @brief Get node config over LAN (esp_local_ctrl property "config")
 *
 * On success, *out is a heap JSON string; caller must free.
 */
esp_err_t app_local_ctrl_get_config(const char *node_id, char **out);

#endif /* CONFIG_EXAMPLE_RM_LOCAL_CTRL_ENABLE */

#ifdef __cplusplus
}
#endif
