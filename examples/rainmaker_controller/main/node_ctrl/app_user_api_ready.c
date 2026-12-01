/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdlib.h>

#include <esp_log.h>

#include "app_node_ctrl.h"
#include "app_user_api_ready.h"
#include "esp_rmaker_auth_service.h"
#include "rmaker_user_api_auto_init.h"

static const char *TAG = "app_user_api";
static bool s_ready;

static esp_err_t mark_ready(void)
{
    s_ready = true;
    app_node_ctrl_start_local_warm();
    return ESP_OK;
}

esp_err_t app_user_api_ensure_ready(void)
{
    if (s_ready) {
        return ESP_OK;
    }
    /* Share init with rmaker_data / rainmaker_cli_handler so the User-API
     * client is not double-inited (ESP_ERR_INVALID_STATE). */
    esp_err_t ret = rmaker_user_api_ensure_initialized();
    if (ret == ESP_OK) {
        return mark_ready();
    }
    if (ret != ESP_ERR_NOT_FOUND && ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "Failed to initialize RainMaker User API: 0x%x", (unsigned)ret);
        return ret;
    }
    if (ret == ESP_ERR_INVALID_STATE) {
        /* Already inited by rmaker_data. */
        return mark_ready();
    }

    ESP_LOGD(TAG, "Initializing RainMaker User API...");
    char *refresh_token = NULL;
    if (esp_rmaker_auth_service_get_user_token(&refresh_token) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to get user token");
        return ESP_FAIL;
    }
    char *base_url = NULL;
    if (esp_rmaker_auth_service_get_base_url(&base_url) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to get base URL");
        free(refresh_token);
        return ESP_FAIL;
    }
    ret = app_node_ctrl_init(refresh_token, base_url);
    free(refresh_token);
    free(base_url);
    if (ret != ESP_OK && ret != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "Failed to initialize RainMaker User API");
        return ret;
    }
    return mark_ready();
}
