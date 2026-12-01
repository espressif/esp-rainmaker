/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* RainMaker Claiming Service (claim/initiate, claim/verify). Independent HTTP client. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <esp_crt_bundle.h>
#include <esp_http_client.h>
#include <esp_log.h>
#include <sdkconfig.h>

#include "app_rmaker_user_api.h"
#include "app_rmaker_user_api_util.h"
#include "app_rmaker_user_helper_api.h"

static const char *TAG = "rmaker_user_claim_api";

#define CLAIM_HTTP_TIMEOUT_MS 30000
#define CLAIM_URL_MAX_LEN 256

#ifdef CONFIG_RM_USER_CLAIM_SERVICE_BASE_URL
#define CLAIM_DEFAULT_BASE_URL CONFIG_RM_USER_CLAIM_SERVICE_BASE_URL
#else
#define CLAIM_DEFAULT_BASE_URL "https://esp-claiming.rainmaker.espressif.com"
#endif

static char *s_claim_base_url = NULL;

typedef struct {
    char *data;
    size_t len;
} claim_http_resp_buf_t;

static esp_err_t claim_http_event_handler(esp_http_client_event_t *evt)
{
    claim_http_resp_buf_t *resp = (claim_http_resp_buf_t *)evt->user_data;
    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->data_len > 0 && resp) {
        char *n = realloc(resp->data, resp->len + evt->data_len + 1);
        if (!n) {
            return ESP_FAIL;
        }
        resp->data = n;
        memcpy(resp->data + resp->len, evt->data, evt->data_len);
        resp->len += evt->data_len;
        resp->data[resp->len] = '\0';
    }
    return ESP_OK;
}

static const char *claim_get_base_url(void)
{
    if (s_claim_base_url && s_claim_base_url[0]) {
        return s_claim_base_url;
    }
    return CLAIM_DEFAULT_BASE_URL;
}

esp_err_t app_rmaker_user_helper_api_set_claim_base_url(const char *base_url)
{
    app_rmaker_user_api_safe_free(&s_claim_base_url);
    if (!base_url) {
        return ESP_OK;
    }
    s_claim_base_url = app_rmaker_user_api_safe_strdup(base_url);
    return s_claim_base_url ? ESP_OK : ESP_ERR_NO_MEM;
}

static esp_err_t claim_http_post(const char *url, const char *payload,
                                const char *access_token, int *out_status, char **out_body)
{
    *out_body = NULL;
    if (out_status) {
        *out_status = 0;
    }

    claim_http_resp_buf_t resp = {0};
    esp_http_client_config_t cfg = {
        .url = url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = CLAIM_HTTP_TIMEOUT_MS,
        .event_handler = claim_http_event_handler,
        .user_data = &resp,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .buffer_size_tx = CONFIG_RM_USER_HTTP_TX_BUFFER_SIZE,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        return ESP_FAIL;
    }

    if (access_token) {
        esp_http_client_set_header(client, "Authorization", access_token);
    }
    esp_http_client_set_header(client, "Content-Type", "application/json");
    esp_http_client_set_post_field(client, payload, strlen(payload));

    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

    if (out_status) {
        *out_status = status;
    }
    if (err != ESP_OK) {
        app_rmaker_user_api_safe_free(&resp.data);
        return err;
    }
    *out_body = resp.data;
    return ESP_OK;
}

/**
 * Reuse the access token from app_rmaker_user_api_login(). login() already
 * posts to the configured User API host; a second login2 to the default
 * host would send the refresh token to the wrong place.
 */
static esp_err_t claim_fetch_access_token(char **access_token)
{
    *access_token = NULL;

    esp_err_t err = app_rmaker_user_api_login();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "User API login failed");
        return err;
    }
    err = app_rmaker_user_api_copy_access_token(access_token);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "No User API access token for Claiming Service auth");
    }
    return err;
}

static esp_err_t claim_request(const char *path, const char *payload, char **response_data)
{
    if (!path || !payload || !response_data) {
        return ESP_ERR_INVALID_ARG;
    }
    *response_data = NULL;

    char *access_token = NULL;
    esp_err_t err = claim_fetch_access_token(&access_token);
    if (err != ESP_OK) {
        return err;
    }

    const char *base = claim_get_base_url();
    size_t base_len = strlen(base);
    bool need_slash = base_len > 0 && base[base_len - 1] != '/' && path[0] != '/';
    char url[CLAIM_URL_MAX_LEN];
    int len = snprintf(url, sizeof(url), "%s%s%s", base, need_slash ? "/" : "", path);
    if (len < 0 || (size_t)len >= sizeof(url)) {
        free(access_token);
        return ESP_ERR_INVALID_SIZE;
    }

    for (int attempt = 0; attempt < 2; attempt++) {
        int status = 0;
        char *resp = NULL;
        err = claim_http_post(url, payload, access_token, &status, &resp);
        if (err == ESP_OK && status == 401 && attempt == 0) {
            ESP_LOGW(TAG, "Claiming Service returned 401, re-login and retry");
            app_rmaker_user_api_safe_free(&resp);
            app_rmaker_user_api_safe_free(&access_token);
            err = claim_fetch_access_token(&access_token);
            if (err != ESP_OK) {
                return err;
            }
            continue;
        }
        app_rmaker_user_api_safe_free(&access_token);
        if (err != ESP_OK || status < 200 || status >= 300) {
            ESP_LOGE(TAG, "Claim HTTP %s failed: err=%s status=%d",
                     path, esp_err_to_name(err), status);
            app_rmaker_user_api_safe_free(&resp);
            return ESP_FAIL;
        }
        *response_data = resp;
        return ESP_OK;
    }

    app_rmaker_user_api_safe_free(&access_token);
    return ESP_FAIL;
}

esp_err_t app_rmaker_user_helper_api_claim_initiate(const char *payload, char **response_data)
{
    return claim_request("claim/initiate", payload, response_data);
}

esp_err_t app_rmaker_user_helper_api_claim_verify(const char *payload, char **response_data)
{
    return claim_request("claim/verify", payload, response_data);
}
