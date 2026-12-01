/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* RainMaker User API core (init, login, execute request, token/URL config) */

#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdatomic.h>
#include <esp_log.h>
#include <cJSON.h>
#include <esp_http_client.h>
#include <esp_crt_bundle.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include "app_rmaker_user_api.h"
#include "app_rmaker_user_api_util.h"

/**
 * @brief RainMaker User API context structure
 */
typedef struct {
    bool            api_version_checked; /**< Whether the API version has been checked */
    char           *api_version;         /**< API version string */
    char           *access_token;        /**< Current access token */
    char           *refresh_token;       /**< Stored refresh token */
    char           *base_url;            /**< Base URL for RainMaker User API */
    char           *username;           /**< Username for login */
    char           *password;            /**< Password for login */
    esp_http_client_handle_t http_client; /**< HTTP client handle (persistent connection) */
    app_rmaker_user_api_login_failure_callback_t login_failure_callback; /**< Login failure callback */
    app_rmaker_user_api_login_success_callback_t login_success_callback;  /**< Login success callback */
} app_rmaker_user_api_context_t;

/* Global context */
static const char *TAG = "rmaker_user_api";
static const char *rmaker_user_api_versions_url = "apiversions";
static const char *rmaker_user_api_login_url = "login2";

static app_rmaker_user_api_context_t g_rmaker_user_api_ctx = {0};
static atomic_bool s_api_initialized;

typedef struct {
    app_rmaker_user_api_login_success_callback_t success;
    app_rmaker_user_api_login_failure_callback_t failure;
    cJSON *error;
} login_notice_t;

/* A request can log in before sending and once more on a 401. */
typedef struct {
    login_notice_t items[2];
    size_t count;
} login_notices_t;

static void dispatch_login_notices(login_notices_t *notices)
{
    for (size_t i = 0; i < notices->count; i++) {
        login_notice_t *notice = &notices->items[i];
        if (notice->success) {
            notice->success();
        } else if (notice->failure) {
            cJSON *error = cJSON_GetObjectItem(notice->error, "error_code");
            cJSON *description = cJSON_GetObjectItem(notice->error, "description");
            if (cJSON_IsNumber(error) && cJSON_IsString(description)) {
                notice->failure(error->valueint, description->valuestring);
            }
        }
        cJSON_Delete(notice->error);
    }
}

#define APP_RMAKER_USER_API_URL_LEN                 256
#define APP_RMAKER_USER_API_HTTP_TX_BUFFER_SIZE     CONFIG_RM_USER_HTTP_TX_BUFFER_SIZE
#define APP_RMAKER_USER_API_MAX_RESPONSE_SIZE (1024 * 1024)
#define APP_RMAKER_USER_API_DEFAULT_BASE_URL        "https://api.rainmaker.espressif.com"
static StaticSemaphore_t s_api_lock_buffer;
static SemaphoreHandle_t s_api_lock;

/* Setters and callback registration are valid before the first init(). */
static void __attribute__((constructor)) api_lock_init(void)
{
    s_api_lock = xSemaphoreCreateRecursiveMutexStatic(&s_api_lock_buffer);
}

#define APP_RMAKER_USER_API_LOCK()                  xSemaphoreTakeRecursive(s_api_lock, portMAX_DELAY)
#define APP_RMAKER_USER_API_UNLOCK()                xSemaphoreGiveRecursive(s_api_lock)

bool app_rmaker_user_api_is_initialized(void)
{
    return atomic_load(&s_api_initialized);
}

/**
 * @brief Safe string copy helper
 */
char *app_rmaker_user_api_safe_strdup(const char *str)
{
    if (!str) {
        return NULL;
    }
    return strdup(str);
}

/**
 * @brief Safe string free helper
 */
void app_rmaker_user_api_safe_free(char **ptr)
{
    if (ptr && *ptr) {
        free(*ptr);
        *ptr = NULL;
    }
}

/**
 * @brief Get HTTP method
 */
static esp_http_client_method_t app_rmaker_user_api_get_http_method(app_rmaker_user_api_type_t api_type)
{
    switch (api_type) {
        case APP_RMAKER_USER_API_TYPE_GET:
            return HTTP_METHOD_GET;
        case APP_RMAKER_USER_API_TYPE_POST:
            return HTTP_METHOD_POST;
        case APP_RMAKER_USER_API_TYPE_PUT:
            return HTTP_METHOD_PUT;
        case APP_RMAKER_USER_API_TYPE_DELETE:
            return HTTP_METHOD_DELETE;
        default:
            return HTTP_METHOD_GET;
    }
    return HTTP_METHOD_GET;
}

/**
 * @brief Check whether base URL and (username/password or refresh token) are set
 */
static bool app_rmaker_user_api_credentials_check(void)
{
    if (!g_rmaker_user_api_ctx.base_url) {
        ESP_LOGE(TAG, "Base URL is not set, please use app_rmaker_user_api_set_base_url to set it");
        return false;
    }
    if (!g_rmaker_user_api_ctx.username || !g_rmaker_user_api_ctx.password) {
        if (!g_rmaker_user_api_ctx.refresh_token) {
            ESP_LOGE(TAG,
                     "Username and password or refresh token is not set, please use "
                     "app_rmaker_user_api_set_username_password or app_rmaker_user_api_set_refresh_token to set it");
            return false;
        }
    }
    return true;
}

/**
 * @brief Clear user info when the user account or base URL is changed
 */
static void app_rmaker_user_api_clear_user_info(void)
{
    app_rmaker_user_api_safe_free(&g_rmaker_user_api_ctx.access_token);
}

/**
 * @brief Set common HTTP headers
 */
static void app_rmaker_user_api_set_http_headers(esp_http_client_handle_t client, bool payload_is_json, bool need_authorize)
{
    if (need_authorize) {
        if (g_rmaker_user_api_ctx.access_token) {
            esp_http_client_set_header(client, "Authorization", g_rmaker_user_api_ctx.access_token);
        }
    }
    if (!need_authorize) {
        esp_http_client_delete_header(client, "Authorization");
    }
    if (payload_is_json) {
        esp_http_client_set_header(client, "Content-Type", "application/json");
    } else {
        esp_http_client_set_header(client, "Content-Type", "application/x-www-form-urlencoded");
    }
    esp_http_client_set_header(client, "accept", "application/json");
}

/**
 * @brief Make HTTP request
 */
static esp_err_t app_rmaker_user_api_make_http_request(esp_http_client_handle_t client, const char *post_data)
{
    if (!client) {
        ESP_LOGE(TAG, "Client is NULL");
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = esp_http_client_open(client, post_data ? strlen(post_data) : 0);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to open HTTP connection: %s", esp_err_to_name(err));
        return err;
    }

    if (post_data) {
        int wlen = esp_http_client_write(client, post_data, strlen(post_data));
        if (wlen != strlen(post_data)) {
            ESP_LOGE(TAG, "Write failed, returned len: %d, need write len: %d", wlen, strlen(post_data));
            return ESP_ERR_HTTP_WRITE_DATA;
        }
    }

    ESP_LOGD(TAG, "HTTP request sent successfully");
    return ESP_OK;
}

/**
 * @brief Read HTTP response
 */
static esp_err_t app_rmaker_user_api_read_http_response(esp_http_client_handle_t client, char **response_data, int *status_code)
{
    *response_data = NULL;
    int64_t content_length = esp_http_client_fetch_headers(client);
    if (content_length < 0) {
        ESP_LOGE(TAG, "Failed to fetch headers");
        return ESP_ERR_HTTP_FETCH_HEADER;
    }
    bool chunked = esp_http_client_is_chunked_response(client);
    if (content_length > APP_RMAKER_USER_API_MAX_RESPONSE_SIZE) {
        return ESP_ERR_INVALID_SIZE;
    }
    size_t expected = (size_t)content_length;
    size_t capacity = chunked ? 1024 : expected + 1;
    char *buffer = MEM_ALLOC_EXTRAM(capacity);
    if (!buffer) {
        return ESP_ERR_NO_MEM;
    }

    size_t used = 0;
    bool retry_read = true;
    while (chunked || used < expected) {
        if (used + 1 == capacity) {
            size_t new_capacity = capacity * 2;
            /* Reserve one byte for NUL and one to detect an oversized body. */
            if (new_capacity > APP_RMAKER_USER_API_MAX_RESPONSE_SIZE + 2) {
                new_capacity = APP_RMAKER_USER_API_MAX_RESPONSE_SIZE + 2;
            }
            char *grown = MEM_REALLOC_EXTRAM(buffer, new_capacity);
            if (!grown) {
                free(buffer);
                return ESP_ERR_NO_MEM;
            }
            buffer = grown;
            capacity = new_capacity;
        }

        int to_read = (int)(capacity - used - 1);
        int count = esp_http_client_read(client, buffer + used, to_read);
        if (count == -ESP_ERR_HTTP_EAGAIN && retry_read) {
            retry_read = false;
            continue;
        }
        if (count < 0) {
            free(buffer);
            return ESP_FAIL;
        }
        if (count == 0) {
            break;
        }
        used += (size_t)count;
        if (used > APP_RMAKER_USER_API_MAX_RESPONSE_SIZE) {
            free(buffer);
            return ESP_ERR_INVALID_SIZE;
        }
    }

    if (!esp_http_client_is_complete_data_received(client)) {
        free(buffer);
        return ESP_FAIL;
    }
    buffer[used] = '\0';
    *response_data = buffer;
    *status_code = esp_http_client_get_status_code(client);
    return ESP_OK;
}

/**
 * @brief Create JSON payload with refresh token
 */
static char *app_rmaker_user_api_create_login_payload(void)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        ESP_LOGE(TAG, "Failed to create JSON object");
        return NULL;
    }

    /* If username and password are set, use them to login */
    bool ok;
    if (g_rmaker_user_api_ctx.username && g_rmaker_user_api_ctx.password) {
        ok = cJSON_AddStringToObject(root, "user_name", g_rmaker_user_api_ctx.username) &&
             cJSON_AddStringToObject(root, "password", g_rmaker_user_api_ctx.password);
    } else {
        ok = cJSON_AddStringToObject(root, "refreshtoken", g_rmaker_user_api_ctx.refresh_token) != NULL;
    }
    char *json_string = ok ? cJSON_PrintUnformatted(root) : NULL;
    cJSON_Delete(root);
    return json_string;
}

/**
 * @brief Parse login response
 */
static esp_err_t app_rmaker_user_api_parse_login_response(const char *response_data)
{
    cJSON *response = cJSON_Parse(response_data);
    if (!response) {
        ESP_LOGE(TAG, "Failed to parse response JSON");
        return ESP_FAIL;
    }

    cJSON *status = cJSON_GetObjectItem(response, "status");
    if (!cJSON_IsString(status) || strcmp(status->valuestring, "success") != 0) {
        cJSON *description = cJSON_GetObjectItem(response, "description");
        ESP_LOGE(TAG, "Login failed: %s",
                 description && description->valuestring ? description->valuestring : "Unknown error");
        cJSON_Delete(response);
        return ESP_FAIL;
    }

    cJSON *access_token_json = cJSON_GetObjectItem(response, "accesstoken");
    if (!cJSON_IsString(access_token_json) || !access_token_json->valuestring[0]) {
        ESP_LOGE(TAG, "No access token in response");
        cJSON_Delete(response);
        return ESP_FAIL;
    }

    char *access_token = strdup(access_token_json->valuestring);
    if (!access_token) {
        cJSON_Delete(response);
        return ESP_ERR_NO_MEM;
    }

    /* Username/password login can also yield a new refresh token. */
    const char *refresh = cJSON_GetStringValue(cJSON_GetObjectItem(response, "refreshtoken"));
    if (refresh && refresh[0]) {
        char *refresh_token = strdup(refresh);
        if (!refresh_token) {
            free(access_token);
            cJSON_Delete(response);
            return ESP_ERR_NO_MEM;
        }
        free(g_rmaker_user_api_ctx.refresh_token);
        g_rmaker_user_api_ctx.refresh_token = refresh_token;
    }
    free(g_rmaker_user_api_ctx.access_token);
    g_rmaker_user_api_ctx.access_token = access_token;

    cJSON_Delete(response);
    return ESP_OK;
}

/**
 * @brief Cleanup RainMaker User API context
 */
static void app_rmaker_user_api_cleanup_context(void)
{
    app_rmaker_user_api_clear_user_info();
    app_rmaker_user_api_safe_free(&g_rmaker_user_api_ctx.username);
    app_rmaker_user_api_safe_free(&g_rmaker_user_api_ctx.password);
    app_rmaker_user_api_safe_free(&g_rmaker_user_api_ctx.refresh_token);
    app_rmaker_user_api_safe_free(&g_rmaker_user_api_ctx.base_url);
    app_rmaker_user_api_safe_free(&g_rmaker_user_api_ctx.api_version);
    if (g_rmaker_user_api_ctx.http_client) {
        esp_http_client_cleanup(g_rmaker_user_api_ctx.http_client);
        g_rmaker_user_api_ctx.http_client = NULL;
    }
    g_rmaker_user_api_ctx.api_version_checked = false;
    g_rmaker_user_api_ctx.login_failure_callback = NULL;
    g_rmaker_user_api_ctx.login_success_callback = NULL;
}

/* ---------- Public API implementation ---------- */

esp_err_t app_rmaker_user_api_init(app_rmaker_user_api_config_t *config)
{
    if (!config) {
        ESP_LOGE(TAG, "Configuration is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    APP_RMAKER_USER_API_LOCK();
    if (app_rmaker_user_api_is_initialized()) {
        APP_RMAKER_USER_API_UNLOCK();
        return ESP_ERR_INVALID_STATE;
    }
    free(g_rmaker_user_api_ctx.refresh_token);
    free(g_rmaker_user_api_ctx.base_url);
    free(g_rmaker_user_api_ctx.username);
    free(g_rmaker_user_api_ctx.password);
    g_rmaker_user_api_ctx.refresh_token = app_rmaker_user_api_safe_strdup(config->refresh_token);
    g_rmaker_user_api_ctx.base_url = app_rmaker_user_api_safe_strdup(config->base_url ? config->base_url : APP_RMAKER_USER_API_DEFAULT_BASE_URL);
    g_rmaker_user_api_ctx.username = app_rmaker_user_api_safe_strdup(config->username);
    g_rmaker_user_api_ctx.password = app_rmaker_user_api_safe_strdup(config->password);
    g_rmaker_user_api_ctx.api_version = app_rmaker_user_api_safe_strdup(config->api_version);
    /* If the API version is set, set the API version checked to true, otherwise set it to false */
    g_rmaker_user_api_ctx.api_version_checked = g_rmaker_user_api_ctx.api_version ? true : false;
    if (!g_rmaker_user_api_ctx.base_url ||
            (config->username && !g_rmaker_user_api_ctx.username) ||
            (config->password && !g_rmaker_user_api_ctx.password) ||
            (config->refresh_token && !g_rmaker_user_api_ctx.refresh_token) ||
            (config->api_version && !g_rmaker_user_api_ctx.api_version)) {
        app_rmaker_user_api_cleanup_context();
        APP_RMAKER_USER_API_UNLOCK();
        return ESP_ERR_NO_MEM;
    }
    atomic_store(&s_api_initialized, true);
    APP_RMAKER_USER_API_UNLOCK();
    return ESP_OK;
}

esp_err_t app_rmaker_user_api_deinit(void)
{
    APP_RMAKER_USER_API_LOCK();
    if (!app_rmaker_user_api_is_initialized()) {
        APP_RMAKER_USER_API_UNLOCK();
        return ESP_ERR_INVALID_STATE;
    }

    atomic_store(&s_api_initialized, false);
    app_rmaker_user_api_cleanup_context();
    APP_RMAKER_USER_API_UNLOCK();
    return ESP_OK;
}

esp_err_t app_rmaker_user_api_register_login_failure_callback(app_rmaker_user_api_login_failure_callback_t callback)
{
    if (!callback) {
        ESP_LOGE(TAG, "Callback is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    APP_RMAKER_USER_API_LOCK();
    if (g_rmaker_user_api_ctx.login_failure_callback) {
        ESP_LOGW(TAG, "Login failure callback is already registered, overriding it");
    }
    g_rmaker_user_api_ctx.login_failure_callback = callback;
    APP_RMAKER_USER_API_UNLOCK();
    return ESP_OK;
}

esp_err_t app_rmaker_user_api_register_login_success_callback(app_rmaker_user_api_login_success_callback_t callback)
{
    if (!callback) {
        ESP_LOGE(TAG, "Callback is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    APP_RMAKER_USER_API_LOCK();
    if (g_rmaker_user_api_ctx.login_success_callback) {
        ESP_LOGW(TAG, "Login success callback is already registered, overriding it");
    }
    g_rmaker_user_api_ctx.login_success_callback = callback;
    APP_RMAKER_USER_API_UNLOCK();
    return ESP_OK;
}

/* GET /apiversions */
esp_err_t app_rmaker_user_api_get_api_version(char **api_version)
{
    if (!api_version) {
        ESP_LOGE(TAG, "API version is NULL");
        return ESP_ERR_INVALID_ARG;
    }

    char *response_data = NULL;
    *api_version = NULL;
    int status_code = 0;

    app_rmaker_user_api_request_config_t request_config = {
        .reuse_session = true,
        .no_need_authorize = true,
        .api_type = APP_RMAKER_USER_API_TYPE_GET,
        .api_name = rmaker_user_api_versions_url,
        .api_version = NULL,
        .api_query_params = NULL,
        .api_payload = NULL,
    };

    esp_err_t err = app_rmaker_user_api_generic(&request_config, &status_code, &response_data);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to execute get API version request");
        return err;
    }

    if (status_code != 200) {
        free(response_data);
        return ESP_FAIL;
    }
    cJSON *response = cJSON_Parse(response_data);
    app_rmaker_user_api_safe_free(&response_data);
    if (response) {
        cJSON *supported_versions = cJSON_GetObjectItem(response, "supported_versions");
        if (supported_versions && cJSON_IsArray(supported_versions)) {
            cJSON *version = cJSON_GetArrayItem(supported_versions, 0);
            if (version && cJSON_IsString(version)) {
                *api_version = app_rmaker_user_api_safe_strdup(version->valuestring);
            }
        } else {
            ESP_LOGE(TAG, "No supported versions found in response");
            err = ESP_FAIL;
        }
        cJSON_Delete(response);
    } else {
        ESP_LOGE(TAG, "Failed to parse API version response");
        err = ESP_FAIL;
    }
    return err == ESP_OK && !*api_version ? ESP_ERR_INVALID_RESPONSE : err;
}

static esp_err_t generic_locked(app_rmaker_user_api_request_config_t *request_config,
                                int *status_code, char **response_data, login_notices_t *notices);

/* POST /{version}/login2 */
static esp_err_t login_locked(login_notices_t *notices)
{
    if (!app_rmaker_user_api_credentials_check()) {
        return ESP_ERR_INVALID_STATE;
    }

    const char *payload = app_rmaker_user_api_create_login_payload();
    if (!payload) {
        ESP_LOGE(TAG, "Failed to create login payload");
        return ESP_FAIL;
    }
    app_rmaker_user_api_request_config_t request_config = {
        .reuse_session = true,
        .no_need_authorize = true,
        .payload_is_json = true,
        .api_type = APP_RMAKER_USER_API_TYPE_POST,
        .api_name = rmaker_user_api_login_url,
        .api_version = g_rmaker_user_api_ctx.api_version,
        .api_query_params = NULL,
        .api_payload = payload,
    };

    int status_code = 0;
    char *response_data = NULL;
    esp_err_t err = generic_locked(&request_config, &status_code, &response_data, notices);
    free((char *)payload);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to execute login request");
        return err;
    }

    /* Get response status code */
    if (status_code != 200) {
        ESP_LOGE(TAG, "HTTP POST request failed with status code: %d", status_code);
        if (g_rmaker_user_api_ctx.login_failure_callback) {
            notices->items[notices->count++] = (login_notice_t) {
                .failure = g_rmaker_user_api_ctx.login_failure_callback,
                .error = cJSON_Parse(response_data),
            };
        }
        free(response_data);
        return ESP_FAIL;
    }

    /* Parse response and update access token */
    err = app_rmaker_user_api_parse_login_response(response_data);
    if (err == ESP_OK && g_rmaker_user_api_ctx.login_success_callback) {
        notices->items[notices->count++] = (login_notice_t) {
            .success = g_rmaker_user_api_ctx.login_success_callback,
        };
    }
    app_rmaker_user_api_safe_free(&response_data);
    return err;
}

esp_err_t app_rmaker_user_api_login(void)
{
    login_notices_t notices = {0};
    APP_RMAKER_USER_API_LOCK();
    esp_err_t err = app_rmaker_user_api_is_initialized() ? login_locked(&notices) : ESP_ERR_INVALID_STATE;
    APP_RMAKER_USER_API_UNLOCK();
    dispatch_login_notices(&notices);
    return err;
}

esp_err_t app_rmaker_user_api_set_refresh_token(const char *refresh_token)
{
    if (!refresh_token) {
        ESP_LOGE(TAG, "Refresh token is NULL");
        return ESP_ERR_INVALID_ARG;
    }

    char *copy = strdup(refresh_token);
    if (!copy) {
        return ESP_ERR_NO_MEM;
    }

    APP_RMAKER_USER_API_LOCK();
    free(g_rmaker_user_api_ctx.refresh_token);
    g_rmaker_user_api_ctx.refresh_token = copy;
    app_rmaker_user_api_clear_user_info();
    APP_RMAKER_USER_API_UNLOCK();
    return ESP_OK;
}

esp_err_t app_rmaker_user_api_get_refresh_token(char **refresh_token)
{
    if (!refresh_token) {
        ESP_LOGE(TAG, "Refresh token output is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    APP_RMAKER_USER_API_LOCK();
    const char *token = g_rmaker_user_api_ctx.refresh_token;
    *refresh_token = app_rmaker_user_api_safe_strdup(token);
    esp_err_t err = !token ? ESP_ERR_INVALID_STATE : (*refresh_token ? ESP_OK : ESP_ERR_NO_MEM);
    APP_RMAKER_USER_API_UNLOCK();
    return err;
}

esp_err_t app_rmaker_user_api_copy_access_token(char **access_token)
{
    if (!access_token) {
        ESP_LOGE(TAG, "Access token output is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    *access_token = NULL;
    APP_RMAKER_USER_API_LOCK();
    const char *token = g_rmaker_user_api_ctx.access_token;
    esp_err_t err = ESP_ERR_INVALID_STATE;
    if (token && token[0]) {
        *access_token = strdup(token);
        err = *access_token ? ESP_OK : ESP_ERR_NO_MEM;
    }
    APP_RMAKER_USER_API_UNLOCK();
    return err;
}

esp_err_t app_rmaker_user_api_set_username_password(const char *username, const char *password)
{
    if (!username || !password) {
        ESP_LOGE(TAG, "Username or password is NULL");
        return ESP_ERR_INVALID_ARG;
    }
    char *user_copy = strdup(username);
    char *password_copy = strdup(password);
    if (!user_copy || !password_copy) {
        free(user_copy);
        free(password_copy);
        return ESP_ERR_NO_MEM;
    }
    APP_RMAKER_USER_API_LOCK();
    free(g_rmaker_user_api_ctx.username);
    free(g_rmaker_user_api_ctx.password);
    g_rmaker_user_api_ctx.username = user_copy;
    g_rmaker_user_api_ctx.password = password_copy;
    app_rmaker_user_api_clear_user_info();
    APP_RMAKER_USER_API_UNLOCK();
    return ESP_OK;
}

esp_err_t app_rmaker_user_api_set_base_url(const char *base_url)
{
    if (!base_url) {
        ESP_LOGE(TAG, "Base URL is NULL");
        return ESP_ERR_INVALID_ARG;
    }

    char *copy = strdup(base_url);
    if (!copy) {
        return ESP_ERR_NO_MEM;
    }
    APP_RMAKER_USER_API_LOCK();
    free(g_rmaker_user_api_ctx.base_url);
    g_rmaker_user_api_ctx.base_url = copy;
    app_rmaker_user_api_clear_user_info();
    APP_RMAKER_USER_API_UNLOCK();
    return ESP_OK;
}

esp_err_t app_rmaker_user_api_generic(app_rmaker_user_api_request_config_t *request_config, int *status_code, char **response_data)
{
    if (status_code) {
        *status_code = 0;
    }
    if (response_data) {
        *response_data = NULL;
    }
    if (!request_config || !request_config->api_name || !status_code || !response_data) {
        ESP_LOGE(TAG, "Request config or response data is NULL");
        return ESP_ERR_INVALID_ARG;
    }

    /* Check the api type, query params and api payload */
    if (request_config->api_type == APP_RMAKER_USER_API_TYPE_GET) {
        if (!request_config->api_query_params) {
            ESP_LOGW(TAG, "Query params are empty for GET %s API, please check the API documentation", request_config->api_name);
        }
    } else if (request_config->api_type == APP_RMAKER_USER_API_TYPE_POST) {
        if (!request_config->api_payload) {
            ESP_LOGE(TAG, "API payload is required for POST %s API", request_config->api_name);
            return ESP_ERR_INVALID_ARG;
        }
    } else if (request_config->api_type == APP_RMAKER_USER_API_TYPE_PUT) {
        if (!request_config->api_payload) {
            ESP_LOGE(TAG, "API payload is required for PUT %s API", request_config->api_name);
            return ESP_ERR_INVALID_ARG;
        }
    } else if (request_config->api_type == APP_RMAKER_USER_API_TYPE_DELETE) {
        if (!request_config->api_query_params) {
            ESP_LOGW(TAG, "Query params are required for DELETE %s API", request_config->api_name);
            return ESP_ERR_INVALID_ARG;
        }
    } else {
        ESP_LOGE(TAG, "Invalid API type for %s API", request_config->api_name);
        return ESP_ERR_INVALID_ARG;
    }

    login_notices_t notices = {0};
    APP_RMAKER_USER_API_LOCK();
    esp_err_t err = generic_locked(request_config, status_code, response_data, &notices);
    APP_RMAKER_USER_API_UNLOCK();
    dispatch_login_notices(&notices);
    return err;
}

static esp_err_t generic_locked(app_rmaker_user_api_request_config_t *request_config,
                                int *status_code, char **response_data, login_notices_t *notices)
{
    if (!app_rmaker_user_api_is_initialized()) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err;
    bool version_request = strcmp(request_config->api_name, rmaker_user_api_versions_url) == 0;
    if (!version_request && !request_config->api_version && !g_rmaker_user_api_ctx.api_version &&
            !g_rmaker_user_api_ctx.api_version_checked) {
        g_rmaker_user_api_ctx.api_version_checked = true;
        err = app_rmaker_user_api_get_api_version(&g_rmaker_user_api_ctx.api_version);
        if (err != ESP_OK) {
            g_rmaker_user_api_ctx.api_version_checked = false;
            return err;
        }
    }

    if (!request_config->no_need_authorize && !g_rmaker_user_api_ctx.access_token) {
        err = login_locked(notices);
        if (err != ESP_OK) {
            return err;
        }
    }

    /* Create URL */
    char url[APP_RMAKER_USER_API_URL_LEN];
    int url_len;
    if (version_request) {
        url_len = snprintf(url, sizeof(url), "%s/%s", g_rmaker_user_api_ctx.base_url, request_config->api_name);
    } else {
        const char *version = request_config->api_version ? request_config->api_version : g_rmaker_user_api_ctx.api_version;
        const char *query = request_config->api_query_params;
        url_len = snprintf(url, sizeof(url), "%s/%s/%s%s%s", g_rmaker_user_api_ctx.base_url,
                           version, request_config->api_name, query ? "?" : "", query ? query : "");
    }

    if (url_len < 0 || (size_t)url_len >= sizeof(url)) {
        return ESP_ERR_INVALID_SIZE;
    }

    /* Initialize HTTP client */
#ifdef CONFIG_RM_USER_SUPPORT_REUSE_HTTP_SESSION
    bool reuse_session = request_config->reuse_session;
#else /* !CONFIG_RM_USER_SUPPORT_REUSE_HTTP_SESSION */
    bool reuse_session = false;
#endif /* CONFIG_RM_USER_SUPPORT_REUSE_HTTP_SESSION */
    bool retried_connection = false;
    bool retried_auth = false;

retry:;
    bool reuse_connection = false;
    esp_http_client_handle_t client = NULL;
    esp_http_client_config_t config = {
        .timeout_ms = CONFIG_RM_USER_HTTP_TIMEOUT_MS,
        .buffer_size_tx = APP_RMAKER_USER_API_HTTP_TX_BUFFER_SIZE,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };
    if (reuse_session) {
        if (g_rmaker_user_api_ctx.http_client) {
            ESP_LOGD(TAG, "Using persistent connection");
            reuse_connection = true;
            client = g_rmaker_user_api_ctx.http_client;
            esp_http_client_set_url(client, url);
            esp_http_client_set_method(client, app_rmaker_user_api_get_http_method(request_config->api_type));
        } else {
            config.url = url;
            config.method = app_rmaker_user_api_get_http_method(request_config->api_type);
            config.keep_alive_enable = true;
            config.keep_alive_idle = 10;
            config.keep_alive_interval = 5;
            config.keep_alive_count = 3;
            client = esp_http_client_init(&config);
            if (!client) {
                ESP_LOGE(TAG, "Failed to initialize HTTP client");
                return ESP_FAIL;
            }
        }
    } else {
        ESP_LOGD(TAG, "Using new connection");
        config.url = url;
        config.method = app_rmaker_user_api_get_http_method(request_config->api_type);
        client = esp_http_client_init(&config);
        if (!client) {
            ESP_LOGE(TAG, "Failed to initialize HTTP client");
            return ESP_FAIL;
        }
    }

    /* Set HTTP headers */
    app_rmaker_user_api_set_http_headers(client, request_config->payload_is_json, !request_config->no_need_authorize);

    /* Make HTTP request */
    if (request_config->api_type == APP_RMAKER_USER_API_TYPE_POST
        || request_config->api_type == APP_RMAKER_USER_API_TYPE_PUT) {
        err = app_rmaker_user_api_make_http_request(client, request_config->api_payload);
    } else {
        err = app_rmaker_user_api_make_http_request(client, NULL);
    }
    bool retry_connection = true;
    if (err == ESP_OK) {
        err = app_rmaker_user_api_read_http_response(client, response_data, status_code);
        /* A POST with a complete send may already have taken effect. */
        retry_connection = request_config->api_type != APP_RMAKER_USER_API_TYPE_POST;
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "HTTP %s failed: %s", request_config->api_name, esp_err_to_name(err));
        esp_http_client_cleanup(client);
        if (reuse_connection) {
            g_rmaker_user_api_ctx.http_client = NULL;
        }
        if (reuse_connection && retry_connection && !retried_connection &&
                err != ESP_ERR_INVALID_SIZE && err != ESP_ERR_NO_MEM) {
            retried_connection = true;
            *status_code = 0;
            goto retry;
        }
        return err;
    }

    if (reuse_session) {
        g_rmaker_user_api_ctx.http_client = client;
    } else {
        esp_http_client_cleanup(client);
    }

    if (!request_config->no_need_authorize && *status_code == 401 && !retried_auth) {
        retried_auth = true;
        ESP_LOGW(TAG, "Access token rejected, attempting re-login");
        esp_err_t login_err = login_locked(notices);
        if (login_err != ESP_OK) {
            /* Preserve the original HTTP response for callers handling 401. */
            app_rmaker_user_api_clear_user_info();
            return ESP_OK;
        }
        app_rmaker_user_api_safe_free(response_data);
        *status_code = 0;
        goto retry;
    }

    return ESP_OK;
}
