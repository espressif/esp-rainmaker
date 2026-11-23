/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cJSON.h>
#include <esp_heap_caps.h>
#include <esp_log.h>
#include <esp_rmaker_time_sync.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <sdkconfig.h>

#include "app_provision.h"
#include "app_rmaker_user_helper_api.h"
#include "app_user_api_ready.h"
#include "provision_bind.h"
#include "provision_claim.h"
#include "provision_host.h"
#include "provision_session.h"
#include "provision_wifi.h"
#include "rmaker_data.h"
#include "rmaker_group_model.h"

static const char *TAG = "app_provision";

static app_provision_session_t s_session;

/* BLE scan and the provision session share the radio with Wi-Fi. TCP sockets
 * abort and mDNS queries miss for a few seconds after NimBLE stops. Hold new
 * local-control handshakes and mDNS lookups across that window so one
 * provision does not knock down sessions that were already up. */
#define WIFI_SETTLE_AFTER_BLE_MS 8000
static portMUX_TYPE s_radio_lock = portMUX_INITIALIZER_UNLOCKED;
static bool s_radio_busy;
static uint32_t s_radio_quiet_until_ms;

static void log_dma_heap(const char *phase)
{
#if CONFIG_IDF_TARGET_ESP32P4
    const uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_DMA | MALLOC_CAP_8BIT;
    multi_heap_info_t dma;
    heap_caps_get_info(&dma, caps);
    ESP_LOGI(TAG, "%s: DMA heap free=%zu largest=%zu minimum=%zu",
             phase, dma.total_free_bytes, dma.largest_free_block, dma.minimum_free_bytes);
#else
    (void)phase;
#endif
}

static bool radio_try_enter(void)
{
    portENTER_CRITICAL(&s_radio_lock);
    bool acquired = !s_radio_busy;
    s_radio_busy = true;
    portEXIT_CRITICAL(&s_radio_lock);
    return acquired;
}

static void radio_leave(void)
{
    uint32_t until = esp_log_timestamp() + WIFI_SETTLE_AFTER_BLE_MS;
    portENTER_CRITICAL(&s_radio_lock);
    s_radio_quiet_until_ms = until;
    s_radio_busy = false;
    portEXIT_CRITICAL(&s_radio_lock);
}

bool app_provision_holds_wifi(void)
{
    portENTER_CRITICAL(&s_radio_lock);
    bool busy = s_radio_busy;
    uint32_t until = s_radio_quiet_until_ms;
    portEXIT_CRITICAL(&s_radio_lock);
    return busy || (until != 0 && (int32_t)(until - esp_log_timestamp()) > 0);
}

esp_err_t app_provision_scan(const char *name_filter, uint32_t scan_timeout_ms,
                             app_provision_peer_t *out, size_t cap, size_t *out_count)
{
    if (!radio_try_enter()) {
        return ESP_ERR_INVALID_STATE;
    }
    log_dma_heap("scan begin");
    esp_err_t err = app_provision_ble_scan(name_filter, scan_timeout_ms, out, cap, out_count);
    log_dma_heap("scan end");
    radio_leave();
    return err;
}

static bool provision_cancelled(const app_provision_params_t *params)
{
    return params->is_cancelled && params->is_cancelled();
}

static esp_err_t provision_phase_result(const app_provision_params_t *params, esp_err_t err)
{
    return provision_cancelled(params) ? ESP_ERR_INVALID_STATE : err;
}

/* Control's current home, copied under the data lock. A room selection
 * still yields that room's parent home id. All Devices has no home id. */
static bool copy_control_home(char *id, size_t id_len, char *name, size_t name_len)
{
    bool found = false;
    rmaker_data_lock();
    rmaker_data_scope_t scope = rmaker_data_get_scope();
    const char *hid = rmaker_data_get_scope_home_id();
    const char *hname = rmaker_data_get_scope_home_name();
    if ((scope == RMAKER_DATA_SCOPE_HOME || scope == RMAKER_DATA_SCOPE_ROOM) &&
            hid && hid[0]) {
        snprintf(id, id_len, "%s", hid);
        snprintf(name, name_len, "%s", (hname && hname[0]) ? hname : "Home");
        found = true;
    }
    rmaker_data_unlock();
    return found;
}

static bool json_has_group_id(const cJSON *node, const char *home_id)
{
    if (!node || !home_id || !home_id[0]) {
        return false;
    }
    if (cJSON_IsObject(node)) {
        const cJSON *groups = cJSON_GetObjectItemCaseSensitive(node, "Groups");
        if (cJSON_IsObject(groups)) {
            const cJSON *id = cJSON_GetObjectItemCaseSensitive(groups, "GroupID");
            if (cJSON_IsString(id) && id->valuestring && strcmp(id->valuestring, home_id) == 0) {
                return true;
            }
        }
    }
    for (const cJSON *child = node->child; child; child = child->next) {
        if (json_has_group_id(child, home_id)) {
            return true;
        }
    }
    return false;
}

static bool json_has_tz(const cJSON *node, const char *tz)
{
    if (!node || !tz || !tz[0]) {
        return false;
    }
    if (cJSON_IsObject(node)) {
        const cJSON *time = cJSON_GetObjectItemCaseSensitive(node, "Time");
        if (cJSON_IsObject(time)) {
            const cJSON *val = cJSON_GetObjectItemCaseSensitive(time, "TZ");
            if (cJSON_IsString(val) && val->valuestring && strcmp(val->valuestring, tz) == 0) {
                return true;
            }
        }
    }
    for (const cJSON *child = node->child; child; child = child->next) {
        if (json_has_tz(child, tz)) {
            return true;
        }
    }
    return false;
}

/* One params read. Missing Time.TZ is reported separately from GroupID. */
static void cloud_read_setup(const char *node_id, const char *home_id, const char *tz,
                             bool *has_group, bool *has_tz)
{
    *has_group = false;
    *has_tz = (tz == NULL || tz[0] == '\0');
    char *params = NULL;
    esp_err_t err = app_rmaker_user_helper_api_get_node_params(node_id, &params);
    if (err == ESP_OK && params) {
        cJSON *root = cJSON_Parse(params);
        *has_group = json_has_group_id(root, home_id);
        if (tz && tz[0]) {
            *has_tz = json_has_tz(root, tz);
        }
        cJSON_Delete(root);
    }
    free(params);
}

/* Controller timezone: the name stored for this panel, else its configured
 * default. POSIX is the string the panel's clock is actually using. */
static void copy_controller_timezone(char *tz, size_t tz_len, char *posix, size_t posix_len)
{
    tz[0] = '\0';
    posix[0] = '\0';

    char *stored = esp_rmaker_time_get_timezone();
    if (stored && stored[0]) {
        snprintf(tz, tz_len, "%s", stored);
    } else if (CONFIG_ESP_RMAKER_DEF_TIMEZONE[0]) {
        snprintf(tz, tz_len, "%s", CONFIG_ESP_RMAKER_DEF_TIMEZONE);
    }
    free(stored);

    char *stored_posix = esp_rmaker_time_get_timezone_posix();
    if (stored_posix && stored_posix[0]) {
        snprintf(posix, posix_len, "%s", stored_posix);
    } else {
        const char *env = getenv("TZ");
        if (env && env[0] && !strchr(env, '/')) {
            snprintf(posix, posix_len, "%s", env);
        }
    }
    free(stored_posix);
}

static bool group_add_is_duplicate(const char *resp)
{
    return resp && strstr(resp, "already") != NULL;
}

/* GroupID is the Control page's current home when one is selected, else
 * the account's first type=home group. The same params write also carries
 * this panel's timezone. Wi-Fi already has an IP. Wait until the cloud
 * reports the node online, write, then re-read. A node with no Time
 * service still counts as set up: *tz_warn is set and GroupID is kept. */
static esp_err_t setup_node_home_group(const char *node_id,
                                       const char *prefer_id, const char *prefer_name,
                                       bool *tz_warn)
{
    if (tz_warn) {
        *tz_warn = false;
    }
    if (!node_id || node_id[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }

    char home_id[96] = {0};
    char home_name[128] = {0};
    const char *source = NULL;
    if (prefer_id && prefer_id[0]) {
        snprintf(home_id, sizeof(home_id), "%s", prefer_id);
        snprintf(home_name, sizeof(home_name), "%s",
                 (prefer_name && prefer_name[0]) ? prefer_name : "Home");
        source = "control";
    } else if (copy_control_home(home_id, sizeof(home_id), home_name, sizeof(home_name))) {
        source = "control";
    }

    esp_err_t err = ESP_OK;
    if (home_id[0] == '\0') {
        rmaker_home_t *homes = NULL;
        size_t count = 0;
        err = rmaker_home_fetch_all(&homes, &count);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Home list fetch failed: %s", esp_err_to_name(err));
            return err;
        }
        for (size_t i = 0; i < count; i++) {
            if (!homes[i].is_home || !homes[i].id || homes[i].id[0] == '\0') {
                continue;
            }
            snprintf(home_id, sizeof(home_id), "%s", homes[i].id);
            snprintf(home_name, sizeof(home_name), "%s",
                     homes[i].name && homes[i].name[0] ? homes[i].name : "Home");
            source = "account home";
            break;
        }
        rmaker_home_array_free(homes, count);
    }
    if (home_id[0] == '\0') {
        ESP_LOGE(TAG, "No Home group for GroupID");
        return ESP_ERR_NOT_FOUND;
    }
    ESP_LOGI(TAG, "GroupID source=%s id=%s name=%s", source, home_id, home_name);

    char tz[64] = {0};
    char tz_posix[160] = {0};
    copy_controller_timezone(tz, sizeof(tz), tz_posix, sizeof(tz_posix));
    if (tz[0]) {
        ESP_LOGI(TAG, "timezone TZ=%s POSIX=%s", tz, tz_posix[0] ? tz_posix : "(none)");
    } else {
        ESP_LOGW(TAG, "controller timezone unknown; GroupID only");
    }

    cJSON *params = cJSON_CreateObject();
    cJSON *groups = params ? cJSON_AddObjectToObject(params, "Groups") : NULL;
    cJSON *time = params ? cJSON_AddObjectToObject(params, "Time") : NULL;
    bool tz_json_ok = true;
    if (tz[0]) {
        tz_json_ok = time && cJSON_AddStringToObject(time, "TZ", tz) &&
                     (!tz_posix[0] || cJSON_AddStringToObject(time, "TZ-POSIX", tz_posix));
    }
    if (!groups || !cJSON_AddStringToObject(groups, "GroupID", home_id) || !tz_json_ok) {
        cJSON_Delete(params);
        return ESP_ERR_NO_MEM;
    }
    if (!tz[0] && time) {
        cJSON_DeleteItemFromObject(params, "Time");
    }
    char *params_txt = cJSON_PrintUnformatted(params);
    cJSON_Delete(params);
    if (!params_txt) {
        return ESP_ERR_NO_MEM;
    }

    /* IP is already assigned. Write only after the cloud shows the node
     * online, then confirm the value is readable. */
    bool online = false;
    for (int attempt = 0; attempt < 30 && !online; attempt++) {
        bool now = false;
        esp_err_t st = app_rmaker_user_helper_api_get_node_connection_status(node_id, &now);
        online = (st == ESP_OK && now);
        if (!online) {
            ESP_LOGI(TAG, "node %s not online yet (%d/30)", node_id, attempt + 1);
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
    }
    if (!online) {
        ESP_LOGE(TAG, "node %s still offline; GroupID not sent", node_id);
        free(params_txt);
        return ESP_ERR_TIMEOUT;
    }

    cJSON *group_only = cJSON_CreateObject();
    cJSON *group_obj = group_only ? cJSON_AddObjectToObject(group_only, "Groups") : NULL;
    char *group_txt = NULL;
    if (group_obj && cJSON_AddStringToObject(group_obj, "GroupID", home_id)) {
        group_txt = cJSON_PrintUnformatted(group_only);
    }
    cJSON_Delete(group_only);

    ESP_LOGI(TAG, "set GroupID and timezone on %s: %s", node_id, params_txt);
    char *resp = NULL;
    bool group_ok = false;
    bool tz_ok = (tz[0] == '\0');
    err = ESP_FAIL;
    for (int attempt = 0; attempt < 5 && !group_ok; attempt++) {
        if (resp) {
            free(resp);
            resp = NULL;
        }
        err = app_rmaker_user_helper_api_set_node_params(node_id, params_txt, &resp);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "set params attempt %d failed: %s", attempt + 1, esp_err_to_name(err));
            if (resp) {
                ESP_LOGW(TAG, "%s", resp);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
        cloud_read_setup(node_id, home_id, tz, &group_ok, &tz_ok);
        if (group_ok && tz_ok) {
            ESP_LOGI(TAG, "GroupID and timezone visible on %s", node_id);
            err = ESP_OK;
            break;
        }
        if (group_ok) {
            ESP_LOGW(TAG, "timezone not visible on %s; GroupID is set", node_id);
            err = ESP_OK;
            break;
        }
        ESP_LOGW(TAG, "GroupID not visible on %s (%d/5)", node_id, attempt + 1);
        err = ESP_FAIL;
    }
    /* A Time object the node does not have can reject the whole params
     * write. GroupID alone still joins the home. */
    if (!group_ok && group_txt) {
        ESP_LOGW(TAG, "retry GroupID without timezone on %s", node_id);
        for (int attempt = 0; attempt < 5 && !group_ok; attempt++) {
            if (resp) {
                free(resp);
                resp = NULL;
            }
            err = app_rmaker_user_helper_api_set_node_params(node_id, group_txt, &resp);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "GroupID-only attempt %d failed: %s", attempt + 1, esp_err_to_name(err));
                if (resp) {
                    ESP_LOGW(TAG, "%s", resp);
                }
            }
            vTaskDelay(pdMS_TO_TICKS(1000));
            cloud_read_setup(node_id, home_id, tz, &group_ok, &tz_ok);
            if (group_ok) {
                ESP_LOGW(TAG, "GroupID visible on %s without timezone", node_id);
                err = ESP_OK;
                break;
            }
            ESP_LOGW(TAG, "GroupID still not visible on %s (%d/5)", node_id, attempt + 1);
            err = ESP_FAIL;
        }
    }
    free(params_txt);
    free(group_txt);
    if (resp) {
        free(resp);
        resp = NULL;
    }
    if (!group_ok) {
        return err != ESP_OK ? err : ESP_FAIL;
    }
    if (tz[0] && !tz_ok && tz_warn) {
        *tz_warn = true;
    }

    cJSON *op = cJSON_CreateObject();
    cJSON *nodes = NULL;
    if (!op ||
            !cJSON_AddStringToObject(op, "group_name", home_name) ||
            !cJSON_AddStringToObject(op, "operation", "add") ||
            !(nodes = cJSON_AddArrayToObject(op, "nodes")) ||
            !cJSON_AddItemToArray(nodes, cJSON_CreateString(node_id))) {
        cJSON_Delete(op);
        return ESP_ERR_NO_MEM;
    }
    char *op_txt = cJSON_PrintUnformatted(op);
    cJSON_Delete(op);
    if (!op_txt) {
        return ESP_ERR_NO_MEM;
    }

    err = ESP_FAIL;
    for (int attempt = 0; attempt < 3; attempt++) {
        if (resp) {
            free(resp);
            resp = NULL;
        }
        err = app_rmaker_user_helper_api_operate_node_to_group(home_id, op_txt, &resp);
        if (err == ESP_OK || group_add_is_duplicate(resp)) {
            if (err != ESP_OK) {
                ESP_LOGI(TAG, "Node %s already in home %s", node_id, home_id);
                err = ESP_OK;
            } else {
                ESP_LOGI(TAG, "Node %s joined home %s", node_id, home_id);
            }
            break;
        }
        ESP_LOGW(TAG, "add to home attempt %d failed: %s", attempt + 1, esp_err_to_name(err));
        if (resp) {
            ESP_LOGW(TAG, "%s", resp);
        }
        vTaskDelay(pdMS_TO_TICKS(1500));
    }
    free(op_txt);
    if (resp) {
        free(resp);
    }
    return err;
}

esp_err_t app_provision_set_home_group(const char *node_id,
                                       const char *home_group_id,
                                       const char *home_group_name)
{
    return setup_node_home_group(node_id, home_group_id, home_group_name, NULL);
}

esp_err_t app_provision_run(const app_provision_params_t *params, app_provision_result_t *result)
{
    if (!params) {
        return ESP_ERR_INVALID_ARG;
    }
    if (result) {
        memset(result, 0, sizeof(*result));
    }

    if (app_user_api_ensure_ready() != ESP_OK) {
        ESP_LOGE(TAG, "User API not ready (login / auth service required)");
        return ESP_ERR_INVALID_STATE;
    }

    if (!app_provision_host_get()) {
        ESP_LOGE(TAG, "Provision host not registered (CLI/UI must call app_provision_host_set)");
        return ESP_ERR_INVALID_STATE;
    }

    if (provision_cancelled(params) || !radio_try_enter()) {
        return ESP_ERR_INVALID_STATE;
    }
    log_dma_heap("provision begin");

    char *node_id = NULL;
    char *mapping_request_id = NULL;
    app_provision_wifi_selection_t wifi_sel = {0};

    app_provision_session_start_args_t args = {
        .name_filter = params->name_filter,
        .name_exact = params->name_exact,
        .addr_filter = params->addr_filter,
        .selected_peer = params->selected_peer,
        .scan_timeout_ms = params->scan_timeout_ms,
        .pop = params->pop,
        .username = params->username,
        .no_prompt = params->no_prompt,
    };

    /* Covers the BLE session and the scan the UI starts after the batch.
     * radio_leave starts the Wi-Fi settle window. */
    esp_err_t err = provision_phase_result(params, app_provision_session_start(&s_session, &args));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Session start failed: %s", esp_err_to_name(err));
        goto out;
    }

    if (s_session.rmaker_caps.has_ch_resp) {
        app_provision_host_notify("Peer bind path: challenge-response (ch_resp)");
    } else if (app_provision_session_has_endpoint(&s_session, "cloud_user_assoc")) {
        app_provision_host_notify("Peer bind path: MQTT cloud_user_assoc");
    } else {
        app_provision_host_notify("Peer bind path: none (no cloud_user_assoc); Wi-Fi only");
    }

    if (s_session.rmaker_caps.has_claim) {
        err = provision_phase_result(params, app_provision_claim_perform(&s_session));
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Assisted Claiming failed: %s", esp_err_to_name(err));
            goto out;
        }
    } else {
        app_provision_host_notify("Peer does not advertise claim capability; skipping Assisted Claiming");
    }

    err = provision_phase_result(params, app_provision_wifi_select(&s_session, &wifi_sel, params->use_controller_wifi));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi select failed: %s", esp_err_to_name(err));
        goto out;
    }

    app_provision_host_notify("provstep:1:run");
    err = provision_phase_result(params, app_provision_bind_perform(&s_session, &node_id, &mapping_request_id));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "User-node bind failed: %s", esp_err_to_name(err));
        app_provision_host_notify("provstep:1:fail");
        goto out;
    }
    app_provision_host_notify("provstep:1:ok");

    app_provision_host_notify("provstep:2:run");
    app_provision_host_notify("Applying Wi-Fi credentials to peer...");
    network_provisioner_wifi_status_t st = {0};
    err = provision_phase_result(params, app_provision_wifi_apply(&s_session, &wifi_sel, &st));
    memset(wifi_sel.password, 0, sizeof(wifi_sel.password));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi provision failed: %s", esp_err_to_name(err));
        app_provision_host_notify("provstep:2:fail");
        goto out;
    }
    app_provision_host_notify("provstep:2:ok");

    if (mapping_request_id) {
        char msg[128];
        snprintf(msg, sizeof(msg), "Waiting for MQTT user mapping to confirm (request_id=%s)...",
                 mapping_request_id);
        app_provision_host_notify(msg);

        bool mapping_ok = false;
        for (int i = 0; i < 20 && !provision_cancelled(params); i++) {
            app_rmaker_user_helper_api_node_mapping_status_type_t map_st =
                APP_RMAKER_USER_HELPER_API_NODE_MAPPING_STATUS_INTERNAL_ERROR;
            err = app_rmaker_user_helper_api_get_node_mapping_status(mapping_request_id, &map_st);
            if (provision_cancelled(params)) {
                break;
            }
            if (err == ESP_OK) {
                if (map_st == APP_RMAKER_USER_HELPER_API_NODE_MAPPING_STATUS_CONFIRMED) {
                    snprintf(msg, sizeof(msg), "MQTT user mapping confirmed, node_id=%s",
                             node_id ? node_id : "(unknown)");
                    app_provision_host_notify(msg);
                    mapping_ok = true;
                    break;
                }
                if (map_st == APP_RMAKER_USER_HELPER_API_NODE_MAPPING_STATUS_TIMEOUT ||
                        map_st == APP_RMAKER_USER_HELPER_API_NODE_MAPPING_STATUS_DISCARDED ||
                        map_st == APP_RMAKER_USER_HELPER_API_NODE_MAPPING_STATUS_INTERNAL_ERROR) {
                    ESP_LOGE(TAG, "MQTT user mapping failed, status=%d", (int)map_st);
                    break;
                }
            }
            vTaskDelay(pdMS_TO_TICKS(2000));
        }
        if (provision_cancelled(params)) {
            err = ESP_ERR_INVALID_STATE;
            goto out;
        }
        if (!mapping_ok) {
            ESP_LOGE(TAG, "MQTT user mapping did not confirm");
            app_provision_host_notify("provstep:3:fail");
            err = ESP_FAIL;
            goto out;
        }
    }

    /* Drop BLE before GroupID. The next device in a batch opens BLE again,
     * and a write made while this session is still up does not survive the
     * node's STA reboot. The batch replays GroupID once every session is done. */
    app_provision_session_stop(&s_session);
    log_dma_heap("BLE stopped");
    if (provision_cancelled(params)) {
        err = ESP_ERR_INVALID_STATE;
        goto out;
    }
    if (node_id) {
        app_provision_host_notify("provstep:3:run");
        app_provision_host_notify("Setting up the node...");
        bool tz_warn = false;
        err = setup_node_home_group(node_id, params->home_group_id, params->home_group_name, &tz_warn);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Node setup failed: %s", esp_err_to_name(err));
            app_provision_host_notify("provstep:3:fail");
            goto out;
        }
        if (tz_warn) {
            ESP_LOGW(TAG, "Node %s added; timezone was not applied", node_id);
            app_provision_host_notify("provstep:3:warn");
            app_provision_host_notify("Timezone setup failed");
            if (result) {
                result->timezone_failed = true;
            }
        } else {
            app_provision_host_notify("provstep:3:ok");
        }
    } else {
        app_provision_host_notify("Peer was provisioned with Wi-Fi only");
        app_provision_host_notify("provstep:3:ok");
    }

    char done[96];
    snprintf(done, sizeof(done), "Provision complete. node_id=%s ip=%s",
             node_id ? node_id : "(unknown)", st.ip4_addr);
    app_provision_host_notify(done);

    if (result) {
        result->node_id = node_id;
        strncpy(result->ip4_addr, st.ip4_addr, sizeof(result->ip4_addr) - 1);
        result->ip4_addr[sizeof(result->ip4_addr) - 1] = '\0';
        node_id = NULL;
    }

out:
    memset(wifi_sel.password, 0, sizeof(wifi_sel.password));
    free(mapping_request_id);
    free(node_id);
    app_provision_session_stop(&s_session);
    log_dma_heap("provision end");
    radio_leave();
    return err;
}
