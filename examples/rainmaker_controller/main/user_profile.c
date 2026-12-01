/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <string.h>

#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include "user_profile.h"
#include "app_rmaker_user_helper_api.h"
#include "rmaker_data.h"

static const char *TAG = "user_profile";

static SemaphoreHandle_t s_lock = NULL;
static app_rmaker_user_info_t s_info;
static bool s_valid = false;

static user_profile_change_cb_t s_change_cb = NULL;
static void                    *s_change_userdata = NULL;

/* Runs on rmaker_data's worker task, before the node fetch. Calls
 * GET /v1/user (which internally triggers login if no access_token is
 * cached, then makes the GET). Caches the result. The access token sits
 * in app_rmaker_user_api's global slot afterwards, ready for the node
 * fetch that follows. */
static esp_err_t pre_fetch_user_info(void)
{
    app_rmaker_user_info_t fresh = {0};
    esp_err_t err = app_rmaker_user_helper_api_get_user_info(&fresh);
    if (err != ESP_OK) {
        app_rmaker_user_helper_api_user_info_free(&fresh);
        return err;
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    app_rmaker_user_helper_api_user_info_free(&s_info);
    s_info  = fresh;
    s_valid = true;
    xSemaphoreGive(s_lock);

    ESP_LOGI(TAG, "profile: name='%s' picture=%s",
             s_info.name        ? s_info.name        : "(unset)",
             s_info.picture_url ? "yes" : "no");
    ESP_LOGD(TAG, "profile: user_name='%s'",
             s_info.user_name ? s_info.user_name : "(unset)");

    if (s_change_cb) s_change_cb(s_change_userdata);
    return ESP_OK;
}

void user_profile_init(void)
{
    if (s_lock) return;
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) {
        ESP_LOGE(TAG, "init: mutex alloc failed");
        return;
    }
    rmaker_data_register_pre_fetch(pre_fetch_user_info);
}

void user_profile_get(user_profile_snapshot_t *out)
{
    if (!out) return;
    memset(out, 0, sizeof(*out));
    if (!s_lock) return;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_valid) {
        out->user_id     = s_info.user_id;
        out->user_name   = s_info.user_name;
        out->name        = s_info.name;
        out->picture_url = s_info.picture_url;
        out->valid       = true;
    }
    xSemaphoreGive(s_lock);
}

void user_profile_subscribe(user_profile_change_cb_t cb, void *user_data)
{
    s_change_cb       = cb;
    s_change_userdata = user_data;
}
