/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <esp_err.h>
#include <network_provisioner.h>

#include "app_provision.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    bool has_claim;
    bool has_ch_resp;
    bool has_camera_claim;
} app_provision_rmaker_caps_t;

typedef struct {
    /** BLE advertised name prefix, or exact name when name_exact is true. */
    const char *name_filter;
    /** If true, advertised name must equal name_filter (QR `name` field). */
    bool name_exact;
    const char *addr_filter;
    const app_provision_peer_t *selected_peer;
    uint32_t scan_timeout_ms;
    /** Sec1 PoP / Sec2 password; NULL if not provided. */
    const char *pop;
    /** Sec2 username; NULL if not provided. */
    const char *username;
    /**
     * If true, do not prompt for missing username/PoP. Fail when the peer
     * security version requires a field that was not supplied (QR path).
     */
    bool no_prompt;
} app_provision_session_start_args_t;

typedef struct {
    network_provisioner_t *np;
    uint8_t peer_addr[6];
    uint8_t peer_addr_type;
    uint8_t peer_cfg[NETWORK_PROVISIONER_BLE_CONNECT_CFG_MAX];
    char peer_name[32];
    char version_json[1024];
    app_provision_rmaker_caps_t rmaker_caps;
    network_provisioner_capabilities_t prov_caps;
    bool session_open;
} app_provision_session_t;

/**
 * Create a BLE network_provisioner, scan, pick peer, open session,
 * configure security, establish handshake, and parse RainMaker caps from proto-ver.
 */
esp_err_t app_provision_session_start(app_provision_session_t *session,
                                      const app_provision_session_start_args_t *args);

/** Tear down transport and free resources. Safe to call multiple times. */
void app_provision_session_stop(app_provision_session_t *session);

/** True if the connected peer exposes the named BLE endpoint (GATT char). */
bool app_provision_session_has_endpoint(app_provision_session_t *session, const char *ep_name);
esp_err_t app_provision_session_send(app_provision_session_t *session, const char *ep_name,
                                     const uint8_t *in, size_t in_len,
                                     uint8_t **out, size_t *out_len);

/** Scan-only. Creates a temporary transport and tears it down before return. */
esp_err_t app_provision_ble_scan(const char *name_filter, uint32_t scan_timeout_ms,
                                 app_provision_peer_t *out, size_t cap, size_t *out_count);

#ifdef __cplusplus
}
#endif
