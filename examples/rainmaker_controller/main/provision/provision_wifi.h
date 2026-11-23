/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

#include <esp_err.h>
#include <network_provisioner.h>

#include "provision_session.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint8_t ssid[33];
    uint8_t ssid_len;
    uint8_t bssid[6];
    bool has_bssid;
    int32_t channel;
    int auth_mode;
    char password[65];
} app_provision_wifi_selection_t;

/**
 * Interactive Wi-Fi select: offer the controller's current AP first; `n` falls
 * back to peer scan (supports `r` to rescan). Does not apply creds.
 * When @p use_controller_wifi is true, use the controller STA without asking.
 */
esp_err_t app_provision_wifi_select(app_provision_session_t *session,
                                    app_provision_wifi_selection_t *out_sel,
                                    bool use_controller_wifi);

/** Apply previously selected credentials and poll until connected/fail. */
esp_err_t app_provision_wifi_apply(app_provision_session_t *session,
                                   const app_provision_wifi_selection_t *sel,
                                   network_provisioner_wifi_status_t *out_status);

#ifdef __cplusplus
}
#endif
