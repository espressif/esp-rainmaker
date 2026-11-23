/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

/**
 * @file app_provision.h
 * @brief UI/CLI-agnostic BLE provisioning application API.
 *
 * Front-ends should:
 * 1. Register an @ref app_provision_host_t on the provisioning task
 * 2. Fill @ref app_provision_params_t
 * 3. Call @ref app_provision_run
 *
 * Do not drive session/claim/bind/wifi modules from the UI layer directly.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <esp_err.h>
#include "sdkconfig.h"

#ifdef __cplusplus
extern "C" {
#endif

#define APP_PROVISION_SCAN_MAX 16

typedef struct {
    char name[32];
    char addr[18];
    uint16_t device_type;
    uint8_t device_subtype;
    uint8_t addr_type;
    bool has_device_type;
} app_provision_peer_t;

typedef struct {
    /** BLE advertised name prefix, or exact name when name_exact is true. */
    const char *name_filter;
    bool name_exact;
    const char *addr_filter;
    /** Peer selected from app_provision_scan(). Its address and type bypass discovery. */
    const app_provision_peer_t *selected_peer;
    uint32_t scan_timeout_ms;
    /** Sec1 PoP / Sec2 password; NULL if not provided. */
    const char *pop;
    /** Sec2 username; NULL if not provided. */
    const char *username;
    /**
     * If true, do not prompt for missing username/PoP (QR path).
     * Fail when the peer requires a field that was not supplied.
     */
    bool no_prompt;
    /**
     * Skip the "use this AP?" prompt and provision the peer onto the
     * controller's current STA. Fails when the controller has no SSID.
     */
    bool use_controller_wifi;
    /**
     * Home group to write as {"Groups":{"GroupID":"..."}} after mapping.
     * The same params message also carries this panel's Time.TZ.
     * NULL uses the Control page's current home, then the account's
     * first type=home group.
     */
    const char *home_group_id;
    const char *home_group_name;
    /** Optional thread-safe cancellation check, called between blocking operations. */
    bool (*is_cancelled)(void);
} app_provision_params_t;

typedef struct {
    /** Heap string; caller must free. NULL if bind was skipped. */
    char *node_id;
    char ip4_addr[16];
    /** GroupID landed, but this node has no Time service. Still a success. */
    bool timezone_failed;
} app_provision_result_t;

/**
 * Run the full provision flow: scan → sec → claim → wifi select → bind →
 * wifi apply → (MQTT mapping confirm when applicable).
 *
 * Requires a provision host (@ref app_provision_host_set) and a ready User API
 * session when claim/bind need cloud helpers.
 *
 * @param[out] result Optional; on success fills node_id / ip. Caller frees node_id.
 */
esp_err_t app_provision_run(const app_provision_params_t *params, app_provision_result_t *result);

/**
 * Scan for peers in provisioning mode. Does not connect.
 * @p name_filter NULL or empty matches every advertised name.
 * Results are capped at @p cap (use APP_PROVISION_SCAN_MAX).
 */
esp_err_t app_provision_scan(const char *name_filter, uint32_t scan_timeout_ms,
                             app_provision_peer_t *out, size_t cap, size_t *out_count);

/**
 * Write {"Groups":{"GroupID":...},"Time":{"TZ":...}} and add the node to that home.
 * Timezone is this panel's current zone.
 * home_group_id NULL uses the Control page's current home, then the
 * account's first type=home group. Safe to call again after a batch:
 * the cloud copy is what the node keeps once BLE provisioning has stopped.
 */
esp_err_t app_provision_set_home_group(const char *node_id,
                                       const char *home_group_id,
                                       const char *home_group_name);

/** True during a BLE scan or provision session, and for a few seconds after.
 *  Wi-Fi TCP and mDNS are unreliable in that window. Callers must not open
 *  a new local-control session or query mDNS while this is true. */
#if CONFIG_EXAMPLE_RM_PROVISION_ENABLE
bool app_provision_holds_wifi(void);
#else
static inline bool app_provision_holds_wifi(void)
{
    return false;
}
#endif

#ifdef __cplusplus
}
#endif
