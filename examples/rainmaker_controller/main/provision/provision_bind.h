/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <esp_err.h>

#include "provision_session.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Bind user to node by device capability (no cross-fallback):
 * - ch_resp → User API mapping initiate/verify + BLE ch_resp
 * - else → BLE cloud_user_assoc + User API PUT mapping
 *   If the peer has no cloud_user_assoc characteristic (user mapping during
 *   provisioning disabled), skip bind and return success with both outputs NULL.
 *
 * @param[out] out_node_id Caller must free on success (may be NULL if bind skipped).
 * @param[out] out_mapping_request_id MQTT mapping request_id to poll after Wi-Fi
 *             apply; NULL for CR bind or skipped bind. Caller must free on success.
 */
esp_err_t app_provision_bind_perform(app_provision_session_t *session,
                                     char **out_node_id,
                                     char **out_mapping_request_id);

#ifdef __cplusplus
}
#endif
