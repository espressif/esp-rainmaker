/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdio.h>
#include <string.h>

#include <esp_log.h>
#include <sdkconfig.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#if CONFIG_EXAMPLE_RM_UI_ENABLE && CONFIG_SPIRAM_XIP_FROM_PSRAM
#include <esp_heap_caps.h>
#endif

#include "app_node_ctrl.h"
#include "app_provision.h"
#include "app_rmaker_user_api.h"
#include "app_rmaker_user_helper_api.h"
#include "esp_rmaker_auth_service.h"
#if CONFIG_EXAMPLE_RM_LOCAL_CTRL_ENABLE
#include "app_local_ctrl.h"
#include "esp_rmaker_core.h"
#include "rmaker_data.h"
#endif

static const char *TAG = "app_node_ctrl";

/* Cloud User-API only. A live LAN session does not take this lock: its HTTP
 * write must not wait on another device's POP lookup or mDNS. */
static SemaphoreHandle_t s_api_mu;

static void api_lock(void)
{
    if (!s_api_mu) {
        s_api_mu = xSemaphoreCreateMutex();
    }
    if (s_api_mu) {
        xSemaphoreTake(s_api_mu, portMAX_DELAY);
    }
}

static void api_unlock(void)
{
    if (s_api_mu) {
        xSemaphoreGive(s_api_mu);
    }
}

#if CONFIG_EXAMPLE_RM_LOCAL_CTRL_ENABLE
static void local_ctrl_guard_init(void)
{
    if (!s_api_mu) {
        s_api_mu = xSemaphoreCreateMutex();
    }
    app_local_ctrl_set_api_guard(api_lock, api_unlock);
}

#if CONFIG_EXAMPLE_RM_UI_ENABLE
/* Nodes already in the cache. The list follows the session cap: sessions
 * are the sockets we keep open, not the set of nodes we can control.
 * The 180 s idle close runs from this task so a peer is not held until
 * the next tap. A node closed for idle is not opened again here. */
#define LOCAL_WARM_NODES      CONFIG_EXAMPLE_RM_LOCAL_CTRL_MAX_SESSIONS
#define LOCAL_PAGE_NODES      16
#define LOCAL_WARM_PERIOD_MS  8000

/* Device-page request. The warm task drains this; the UI thread only copies. */
static char s_page_ids[LOCAL_PAGE_NODES][64];
static size_t s_page_n;
static SemaphoreHandle_t s_page_mu;
static TaskHandle_t s_warm_task;

static void local_page_once(void)
{
    char ids[LOCAL_PAGE_NODES][64];
    size_t n = 0;

    if (!s_page_mu) {
        return;
    }
    if (xSemaphoreTake(s_page_mu, pdMS_TO_TICKS(50)) != pdTRUE) {
        return;
    }
    n = s_page_n;
    if (n > LOCAL_PAGE_NODES) {
        n = LOCAL_PAGE_NODES;
    }
    for (size_t i = 0; i < n; i++) {
        memcpy(ids[i], s_page_ids[i], sizeof(ids[i]));
    }
    s_page_n = 0;
    xSemaphoreGive(s_page_mu);
    if (n == 0 || app_provision_holds_wifi()) {
        return;
    }

    ESP_LOGI(TAG, "device page: open local sessions (%u)", (unsigned)n);
    for (size_t i = 0; i < n; i++) {
        bool had = app_local_ctrl_has_session(ids[i]);
        if (!had && app_local_ctrl_session_count() >= CONFIG_EXAMPLE_RM_LOCAL_CTRL_MAX_SESSIONS) {
            continue;
        }
        /* prepare() reuses a live session, and closes one that has been
         * idle for 180 s before opening it again. */
        if (app_local_ctrl_prepare(ids[i]) == ESP_OK && !had) {
            ESP_LOGI(TAG, "local session ready %s", ids[i]);
        }
    }
}

static void local_warm_once(void)
{
    if (app_provision_holds_wifi()) {
        return;
    }
    app_local_ctrl_close_idle();
    /* Refresh the last PTR browse off the user set path. The previous hits
     * stay visible while this query runs. */
    app_local_ctrl_browse_refresh();

    char ids[LOCAL_WARM_NODES][64];
    size_t n = 0;
    const char *self = esp_rmaker_get_node_id();

    rmaker_data_lock();
    size_t count = 0;
    const rmaker_node_t *nodes = rmaker_data_nodes(&count);
    for (size_t i = 0; i < count && n < LOCAL_WARM_NODES; i++) {
        if (!nodes[i].online || !nodes[i].id || !nodes[i].id[0]) {
            continue;
        }
        if (self && strcmp(nodes[i].id, self) == 0) {
            continue;
        }
        /* Node-list params already say this device has no Local Control.
         * Leave it until the next list refresh or an MQTT update. */
        if (nodes[i].local_ctrl_known && !nodes[i].has_local_ctrl) {
            continue;
        }
        strncpy(ids[n], nodes[i].id, sizeof(ids[n]) - 1);
        ids[n][sizeof(ids[n]) - 1] = '\0';
        n++;
    }
    rmaker_data_unlock();

    for (size_t i = 0; i < n; i++) {
        if (app_local_ctrl_has_session(ids[i]) || app_local_ctrl_idle_parked(ids[i])) {
            continue;
        }
        if (app_local_ctrl_session_count() >= CONFIG_EXAMPLE_RM_LOCAL_CTRL_MAX_SESSIONS) {
            continue;
        }
        if (app_local_ctrl_prepare(ids[i]) == ESP_OK) {
            ESP_LOGI(TAG, "local session ready %s", ids[i]);
        }
    }
}

static void local_warm_task(void *arg)
{
    (void)arg;
    for (;;) {
        if (rmaker_data_state() != RMAKER_DATA_STATE_READY) {
            /* Block on the page notify as well, so this is not a 500 ms
             * poll for the life of a build that never fills the cache. */
            ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(LOCAL_WARM_PERIOD_MS));
            continue;
        }
        local_page_once();
        local_warm_once();
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(LOCAL_WARM_PERIOD_MS));
    }
}

static void local_warm_start(void)
{
    static bool started;
    if (started) {
        return;
    }
    local_ctrl_guard_init();
    if (!s_api_mu) {
        return;
    }
    if (!s_page_mu) {
        s_page_mu = xSemaphoreCreateMutex();
    }
#if CONFIG_SPIRAM_XIP_FROM_PSRAM
    BaseType_t created = xTaskCreateWithCaps(local_warm_task, "local_warm", 8192,
                                            NULL, 3, &s_warm_task, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
#else
    BaseType_t created = xTaskCreate(local_warm_task, "local_warm", 8192, NULL, 3, &s_warm_task);
#endif
    if (created == pdPASS) {
        started = true;
        ESP_LOGI(TAG, "local session warm task started");
    }
}

void app_node_ctrl_warm_nodes(const char *const *node_ids, size_t count)
{
    if (!s_page_mu || !s_warm_task || !node_ids || count == 0) {
        return;
    }
    if (xSemaphoreTake(s_page_mu, pdMS_TO_TICKS(50)) != pdTRUE) {
        return;
    }
    s_page_n = 0;
    for (size_t i = 0; i < count && s_page_n < LOCAL_PAGE_NODES; i++) {
        const char *id = node_ids[i];
        if (!id || !id[0]) {
            continue;
        }
        bool dup = false;
        for (size_t j = 0; j < s_page_n; j++) {
            if (strcmp(s_page_ids[j], id) == 0) {
                dup = true;
                break;
            }
        }
        if (dup) {
            continue;
        }
        strncpy(s_page_ids[s_page_n], id, sizeof(s_page_ids[0]) - 1);
        s_page_ids[s_page_n][sizeof(s_page_ids[0]) - 1] = '\0';
        s_page_n++;
    }
    xSemaphoreGive(s_page_mu);
    xTaskNotifyGive(s_warm_task);
}
#endif /* CONFIG_EXAMPLE_RM_UI_ENABLE */
#endif /* CONFIG_EXAMPLE_RM_LOCAL_CTRL_ENABLE */

void app_node_ctrl_start_local_warm(void)
{
#if CONFIG_EXAMPLE_RM_LOCAL_CTRL_ENABLE
    local_ctrl_guard_init();
#if CONFIG_EXAMPLE_RM_UI_ENABLE
    local_warm_start();
#endif
#endif
}

#if !CONFIG_EXAMPLE_RM_LOCAL_CTRL_ENABLE || !CONFIG_EXAMPLE_RM_UI_ENABLE
void app_node_ctrl_warm_nodes(const char *const *node_ids, size_t count)
{
    (void)node_ids;
    (void)count;
}
#endif

static void login_failure_callback(int error_code, const char *failed_reason)
{
    esp_rmaker_user_auth_service_token_status_update(ESP_RMAKER_USER_AUTH_SERVICE_TOKEN_STATUS_EXPIRED_OR_INVALID);
    ESP_LOGE(TAG, "Login failed, error code: %d, reason: %s", error_code, failed_reason);
}

static void login_success_callback(void)
{
    esp_rmaker_user_auth_service_token_status_update(ESP_RMAKER_USER_AUTH_SERVICE_TOKEN_STATUS_VERIFIED);
    ESP_LOGI(TAG, "Login success");
}

esp_err_t app_node_ctrl_init(const char *refresh_token, const char *base_url)
{
    if (refresh_token == NULL || base_url == NULL) {
        ESP_LOGE(TAG, "Refresh token or base URL is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    app_rmaker_user_api_config_t config = {
        .base_url = (char *)base_url,
        .refresh_token = (char *)refresh_token,
    };
    app_rmaker_user_api_register_login_failure_callback(login_failure_callback);
    app_rmaker_user_api_register_login_success_callback(login_success_callback);
    return app_rmaker_user_api_init(&config);
}

esp_err_t app_node_ctrl_get_nodes_list(char **nodes_list, uint16_t *nodes_count)
{
    api_lock();
    esp_err_t err = app_rmaker_user_helper_api_get_nodes_list(nodes_list, nodes_count);
    api_unlock();
    return err;
}

esp_err_t app_node_ctrl_get_node_details(char **node_details, int *status_code)
{
    app_rmaker_user_api_request_config_t request_config = {
        .reuse_session = true,
        .api_type = APP_RMAKER_USER_API_TYPE_GET,
        .api_name = "user/nodes",
        .api_version = "v1",
        .api_query_params = "node_details=true&status=true&config=true&params=true&show_tags=true&is_matter=false",
        .api_payload = NULL,
    };
    api_lock();
    esp_err_t err = app_rmaker_user_api_generic(&request_config, status_code, node_details);
    api_unlock();
    return err;
}

esp_err_t app_node_ctrl_get_node_params(const char *node_id, char **node_params)
{
    esp_err_t err;
#if CONFIG_EXAMPLE_RM_LOCAL_CTRL_ENABLE
    if (app_local_ctrl_get_params(node_id, node_params) == ESP_OK) {
        ESP_LOGI(TAG, "getparams %s via local", node_id);
        return ESP_OK;
    }
    ESP_LOGI(TAG, "getparams %s via cloud", node_id);
#endif
    api_lock();
    err = app_rmaker_user_helper_api_get_node_params(node_id, node_params);
    api_unlock();
    return err;
}

esp_err_t app_node_ctrl_get_node_params_cloud(const char *node_id, char **node_params)
{
    api_lock();
    esp_err_t err = app_rmaker_user_helper_api_get_node_params(node_id, node_params);
    api_unlock();
    return err;
}

esp_err_t app_node_ctrl_set_node_params(const char *node_id, const char *payload, char **response_data)
{
    esp_err_t err;
#if CONFIG_EXAMPLE_RM_LOCAL_CTRL_ENABLE
    /* Multi-node array payloads (node_id == NULL) are scenes and groups.
     * They stay on the cloud in this example. A follow-up can split the
     * array, try app_local_ctrl_set_params() per node, and send only the
     * remainder to the cloud. The 25-node PUT limit does not apply on LAN. */
    if (node_id && app_local_ctrl_set_params(node_id, payload, response_data) == ESP_OK) {
        ESP_LOGI(TAG, "setparams %s via local", node_id);
        return ESP_OK;
    }
    ESP_LOGI(TAG, "setparams %s via cloud", node_id ? node_id : "*");
#endif
    api_lock();
    err = app_rmaker_user_helper_api_set_node_params(node_id, payload, response_data);
    api_unlock();
    return err;
}

esp_err_t app_node_ctrl_get_node_config(const char *node_id, char **node_config)
{
    esp_err_t err;
#if CONFIG_EXAMPLE_RM_LOCAL_CTRL_ENABLE
    if (app_local_ctrl_get_config(node_id, node_config) == ESP_OK) {
        ESP_LOGI(TAG, "getnodeconfig %s via local", node_id);
        return ESP_OK;
    }
    ESP_LOGI(TAG, "getnodeconfig %s via cloud", node_id);
#endif
    api_lock();
    err = app_rmaker_user_helper_api_get_node_config(node_id, node_config);
    api_unlock();
    return err;
}

esp_err_t app_node_ctrl_get_node_connection_status(const char *node_id, bool *connection_status)
{
    api_lock();
    esp_err_t err = app_rmaker_user_helper_api_get_node_connection_status(node_id, connection_status);
    api_unlock();
    return err;
}

esp_err_t app_node_ctrl_remove_node(const char *node_id, char **response_data)
{
    if (node_id == NULL || response_data == NULL) {
        ESP_LOGE(TAG, "Node ID or response data is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    char payload[256] = {0};
    snprintf(payload, sizeof(payload), "{\"node_id\":\"%s\",\"operation\":\"remove\"}", node_id);
    app_rmaker_user_api_request_config_t request_config = {
        .reuse_session = true,
        .payload_is_json = true,
        .api_type = APP_RMAKER_USER_API_TYPE_PUT,
        .api_name = "user/nodes/mapping",
        .api_version = "v1",
        .api_query_params = NULL,
        .api_payload = (char *)payload,
    };
    int status_code = 0;
    api_lock();
    esp_err_t err = app_rmaker_user_api_generic(&request_config, &status_code, response_data);
    api_unlock();
    return err;
}
