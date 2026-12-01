/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* User-API client init helpers:
 *  - rmaker_user_api_auto_init_register(): event-driven init on fresh token receives.
 *  - rmaker_user_api_ensure_initialized(): lazy init on demand from cached NVS token.
 */

#include <stdbool.h>
#include <stdatomic.h>
#include <stdlib.h>

#include <esp_err.h>
#include <esp_event.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>

#include "rainmaker_cli_handler.h"
#include "rmaker_user_api_auto_init.h"
#include "app_rmaker_user_api.h"
#include "app_rmaker_user_api_util.h"
#include "esp_rmaker_auth_service.h"

static const char *TAG = "rmaker_auto_init";
static atomic_bool s_registered;
static atomic_bool s_registering;

/* Read token + base URL from auth service and call cli_handler_init.
 * Returns ESP_ERR_NOT_FOUND if the auth service doesn't have a token yet
 * (e.g. very early boot before rmaker is fully up). */
static esp_err_t do_init_from_auth_service(void)
{
    char *token = NULL;
    if (esp_rmaker_auth_service_get_user_token(&token) != ESP_OK || !token) {
        free(token);
        return ESP_ERR_NOT_FOUND;
    }
    char *base_url = NULL;
    if (esp_rmaker_auth_service_get_base_url(&base_url) != ESP_OK || !base_url) {
        free(token);
        free(base_url);
        return ESP_ERR_NOT_FOUND;
    }
    esp_err_t err = rainmaker_cli_handler_init(token, base_url);
    free(token);
    free(base_url);
    return err;
}

static void update_auth_credentials(void)
{
    esp_err_t err = app_rmaker_user_api_is_initialized() ? ESP_ERR_INVALID_STATE : do_init_from_auth_service();
    if (err == ESP_ERR_INVALID_STATE && app_rmaker_user_api_is_initialized()) {
        /* Lazy initialization may have raced the token notification. */
        char *token = NULL;
        if (esp_rmaker_auth_service_get_user_token(&token) == ESP_OK && token) {
            esp_err_t update_err = app_rmaker_user_api_set_refresh_token(token);
            if (update_err != ESP_OK) {
                ESP_LOGW(TAG, "Unable to update refresh token: %s", esp_err_to_name(update_err));
            }
        }
        free(token);
        return;
    }
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "User-API client initialised on token event");
    } else if (err == ESP_ERR_NOT_FOUND) {
        ESP_LOGW(TAG, "token event fired but auth service has no token cached");
    } else {
        ESP_LOGE(TAG, "rainmaker_cli_handler_init failed: 0x%x", (unsigned)err);
    }
}

static void auth_worker(void *arg)
{
    (void)arg;
    for (;;) {
        ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        update_auth_credentials();
    }
}

static void on_auth_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)base;
    (void)id;
    (void)data;
    /* The default event loop must keep draining while HTTP is in flight. */
    xTaskNotifyGive((TaskHandle_t)arg);
}

esp_err_t rmaker_user_api_auto_init_register(void)
{
    if (atomic_load(&s_registered)) {
        return ESP_OK;
    }
    if (atomic_exchange(&s_registering, true)) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = ESP_OK;
    if (!atomic_load(&s_registered)) {
        TaskHandle_t worker = NULL;
        if (xTaskCreate(auth_worker, "rmaker_auth", 3072, NULL, 3, &worker) != pdPASS) {
            err = ESP_ERR_NO_MEM;
        } else {
            err = esp_event_handler_register(RMAKER_AUTH_SERVICE_EVENT,
                                             RMAKER_AUTH_SERVICE_EVENT_TOKEN_RECEIVED,
                                             on_auth_event, worker);
            if (err == ESP_OK) {
                atomic_store(&s_registered, true);
            } else {
                vTaskDelete(worker);
            }
        }
    }
    atomic_store(&s_registering, false);
    return err;
}

esp_err_t rmaker_user_api_ensure_initialized(void)
{
    if (app_rmaker_user_api_is_initialized()) {
        return ESP_OK;
    }
    esp_err_t err = do_init_from_auth_service();
    if (err == ESP_ERR_INVALID_STATE && app_rmaker_user_api_is_initialized()) {
        return ESP_OK;
    }
    return err;
}
