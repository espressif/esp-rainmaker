/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* RainMaker User API helper layer (user, nodes, groups, node mapping, etc.) */

#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <stdbool.h>
#include <esp_log.h>
#include <cJSON.h>
#include "app_rmaker_user_api.h"
#include "app_rmaker_user_helper_api.h"
#include "app_rmaker_user_api_util.h"

static const char *TAG = "rmaker_user_helper_api";
static const char *app_rmaker_user_api_info_url = "user2";
static const char *app_rmaker_user_api_nodes_url = "user/nodes";
static const char *app_rmaker_user_api_nodes_params_url = "user/nodes/params";
static const char *app_rmaker_user_api_nodes_config_url = "user/nodes/config";
static const char *app_rmaker_user_api_nodes_group_url = "user/node_group";
static const char *app_rmaker_user_api_nodes_mapping_url = "user/nodes/mapping";
static const char *app_rmaker_user_api_mapping_initiate_url = "user/nodes/mapping/initiate";
static const char *app_rmaker_user_api_mapping_verify_url = "user/nodes/mapping/verify";
static const char *app_rmaker_user_api_node_mapping_add_payload = "{\"secret_key\":\"%s\",\"node_id\":\"%s\",\"operation\":\"add\"}";
static const char *app_rmaker_user_api_node_mapping_remove_payload = "{\"node_id\":\"%s\",\"operation\":\"remove\"}";

/**
 * @brief Parse user info response
 */
static esp_err_t app_rmaker_user_api_parse_user_info_response(const char *response_data, char **user_id)
{
    esp_err_t err = ESP_FAIL;
    cJSON *response = cJSON_Parse(response_data);
    if (response) {
        cJSON *user_id_json = cJSON_GetObjectItem(response, "user_id");
        if (user_id_json && user_id_json->valuestring) {
            *user_id = app_rmaker_user_api_safe_strdup(user_id_json->valuestring);
            err = ESP_OK;
        } else {
            ESP_LOGE(TAG, "No user ID found in response");
        }
        cJSON_Delete(response);
    } else {
        ESP_LOGE(TAG, "Failed to parse user info response");
    }
    return err;
}

/**
 * @brief Parse nodes list response
 */
static esp_err_t app_rmaker_user_api_parse_nodes_list_response(const char *response_data, char **nodes_list, uint16_t *nodes_count)
{
    esp_err_t err = ESP_FAIL;
    *nodes_list = NULL;
    *nodes_count = 0;
    cJSON *response = cJSON_Parse(response_data);
    if (!response) {
        ESP_LOGE(TAG, "Failed to parse nodes list response JSON");
        return err;
    }

    /* Get nodes array */
    cJSON *nodes_json = cJSON_GetObjectItem(response, "nodes");
    if (nodes_json && cJSON_IsArray(nodes_json)) {
        /* Convert nodes array to JSON string */
        char *nodes_array_str = cJSON_PrintUnformatted(nodes_json);
        if (nodes_array_str) {
            *nodes_list = nodes_array_str; /* Caller must free this */
            /* Get total count */
            cJSON *total_json = cJSON_GetObjectItem(response, "total");
            if (total_json && cJSON_IsNumber(total_json)) {
                *nodes_count = (uint16_t)total_json->valueint;
                err = ESP_OK;
            } else {
                ESP_LOGE(TAG, "No total field found in response");
                app_rmaker_user_api_safe_free(nodes_list);
                *nodes_list = NULL;
            }
        } else {
            ESP_LOGE(TAG, "Failed to convert nodes array to string");
        }
    } else {
        ESP_LOGE(TAG, "No nodes array found in response");
    }

    cJSON_Delete(response);
    return err;
}

/**
 * @brief Parse node config response
 */
static esp_err_t app_rmaker_user_api_parse_node_config_response(const char *response_data, char **node_config)
{
    esp_err_t err = ESP_FAIL;
    *node_config = NULL;
    cJSON *response = cJSON_Parse(response_data);
    if (response) {
        char *node_config_str = cJSON_PrintUnformatted(response);
        if (node_config_str) {
            *node_config = node_config_str;
            err = ESP_OK;
        } else {
            ESP_LOGE(TAG, "Failed to convert node config to string");
        }
        cJSON_Delete(response);
    } else {
        ESP_LOGE(TAG, "Failed to parse node config response");
    }
    return err;
}

/**
 * @brief Parse node params response
 */
static esp_err_t app_rmaker_user_api_parse_node_params_response(const char *response_data, char **node_params)
{
    esp_err_t err = ESP_FAIL;
    *node_params = NULL;
    cJSON *response = cJSON_Parse(response_data);
    if (response) {
        char *node_params_str = cJSON_PrintUnformatted(response);
        if (node_params_str) {
            *node_params = node_params_str;
            err = ESP_OK;
        } else {
            ESP_LOGE(TAG, "Failed to convert node params to string");
        }
        cJSON_Delete(response);
    } else {
        ESP_LOGE(TAG, "Failed to parse node params response");
    }
    return err;
}

/**
 * @brief Parse group response
 */
static esp_err_t app_rmaker_user_api_parse_group_response(const char *response_data, char **groups)
{
    esp_err_t err = ESP_FAIL;
    *groups = NULL;
    cJSON *response = cJSON_Parse(response_data);
    if (response) {
        char *group_str = cJSON_PrintUnformatted(response);
        if (group_str) {
            *groups = group_str;
            err = ESP_OK;
        } else {
            ESP_LOGE(TAG, "Failed to convert groups to string");
        }
        cJSON_Delete(response);
    } else {
        ESP_LOGE(TAG, "Failed to parse groups response");
    }
    return err;
}

/**
 * @brief Parse node mapping response
 */
static esp_err_t app_rmaker_user_api_parse_node_mapping_response(const char *response_data, char **request_id, app_rmaker_user_helper_api_node_mapping_operation_type_t operation_type)
{
    esp_err_t err = ESP_FAIL;
    cJSON *response = cJSON_Parse(response_data);
    if (response) {
        cJSON *status_json = cJSON_GetObjectItem(response, "status");
        if (status_json && status_json->valuestring) {
            if (strcmp(status_json->valuestring, "success") == 0) {
                if (operation_type == APP_RMAKER_USER_HELPER_API_ADD_NODE_MAPPING) {
                    cJSON *request_id_json = cJSON_GetObjectItem(response, "request_id");
                    if (request_id_json && request_id_json->valuestring) {
                        *request_id = app_rmaker_user_api_safe_strdup(request_id_json->valuestring);
                        err = ESP_OK;
                    }
                } else if (operation_type == APP_RMAKER_USER_HELPER_API_REMOVE_NODE_MAPPING) {
                    err = ESP_OK;
                }
            } else {
                ESP_LOGE(TAG, "Failed to set node mapping, status: %s", status_json->valuestring);
            }
        }
        cJSON_Delete(response);
    } else {
        ESP_LOGE(TAG, "Failed to parse node mapping response");
    }
    return err;
}

/**
 * @brief Parse node mapping status response
 */
static esp_err_t app_rmaker_user_api_parse_node_mapping_status_response(const char *response_data, app_rmaker_user_helper_api_node_mapping_status_type_t *status)
{
    esp_err_t err = ESP_FAIL;
    *status = APP_RMAKER_USER_HELPER_API_NODE_MAPPING_STATUS_INTERNAL_ERROR;
    cJSON *response = cJSON_Parse(response_data);
    if (response) {
        cJSON *status_json = cJSON_GetObjectItem(response, "request_status");
        if (status_json && status_json->valuestring) {
            if (strcmp(status_json->valuestring, "requested") == 0) {
                *status = APP_RMAKER_USER_HELPER_API_NODE_MAPPING_STATUS_REQUESTED;
            } else if (strcmp(status_json->valuestring, "confirmed") == 0) {
                *status = APP_RMAKER_USER_HELPER_API_NODE_MAPPING_STATUS_CONFIRMED;
            } else if (strcmp(status_json->valuestring, "timeout") == 0) {
                *status = APP_RMAKER_USER_HELPER_API_NODE_MAPPING_STATUS_TIMEOUT;
            } else if (strcmp(status_json->valuestring, "discarded") == 0) {
                *status = APP_RMAKER_USER_HELPER_API_NODE_MAPPING_STATUS_DISCARDED;
            } else {
                ESP_LOGE(TAG, "Unknown node mapping status: %s", status_json->valuestring);
            }
            err = ESP_OK;
        }
        cJSON_Delete(response);
    } else {
        ESP_LOGE(TAG, "Failed to parse node mapping status response");
    }
    return err;
}

/**
 * @brief Parse node connection status response
 */
static esp_err_t app_rmaker_user_api_parse_node_connection_status_response(const char *response_data, bool *connection_status)
{
    *connection_status = false;
    cJSON *response = cJSON_Parse(response_data);
    if (!response) {
        ESP_LOGE(TAG, "Failed to parse node connection status response");
        return ESP_FAIL;
    }

    /*
     * After MQTT user mapping, the node may not appear under the user yet.
     * Missing / empty node_details simply means "not online / not visible".
     */
    cJSON *node_details = cJSON_GetObjectItem(response, "node_details");
    if (!node_details || !cJSON_IsArray(node_details) || cJSON_GetArraySize(node_details) == 0) {
        ESP_LOGD(TAG, "Node not listed yet (no node_details); treating as offline");
        cJSON_Delete(response);
        return ESP_OK;
    }

    cJSON *node = cJSON_GetArrayItem(node_details, 0);
    cJSON *status = node ? cJSON_GetObjectItem(node, "status") : NULL;
    cJSON *connectivity = status ? cJSON_GetObjectItem(status, "connectivity") : NULL;
    cJSON *connected = connectivity ? cJSON_GetObjectItem(connectivity, "connected") : NULL;
    if (!connected || !cJSON_IsBool(connected)) {
        ESP_LOGD(TAG, "Node listed but connectivity missing; treating as offline");
        cJSON_Delete(response);
        return ESP_OK;
    }

    *connection_status = cJSON_IsTrue(connected);
    cJSON_Delete(response);
    return ESP_OK;
}

/* GET /{version}/user2 */
esp_err_t app_rmaker_user_helper_api_get_user_id(char **user_id)
{
    if (!user_id) {
        ESP_LOGE(TAG, "User ID is NULL");
        return ESP_ERR_INVALID_ARG;
    }

    *user_id = NULL;
    char *response_data = NULL;
    int status_code = 0;

    app_rmaker_user_api_request_config_t request_config = {
        .reuse_session = true,
        .api_type = APP_RMAKER_USER_API_TYPE_GET,
        .api_name = app_rmaker_user_api_info_url,
        .api_query_params = NULL,
        .api_payload = NULL,
    };

    esp_err_t err = app_rmaker_user_api_generic(&request_config, &status_code, &response_data);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to execute get user ID request");
        return err;
    }

    /* Parse response and update user id */
    err = app_rmaker_user_api_parse_user_info_response(response_data, user_id);
    app_rmaker_user_api_safe_free(&response_data);
    return err;
}

esp_err_t app_rmaker_user_helper_api_get_user_info(app_rmaker_user_info_t *out)
{
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));

    char *response_data = NULL;
    int status_code = 0;
    app_rmaker_user_api_request_config_t request_config = {
        .reuse_session = true,
        .api_type = APP_RMAKER_USER_API_TYPE_GET,
        .api_name = app_rmaker_user_api_info_url,
        .api_query_params = NULL,
        .api_payload = NULL,
    };

    esp_err_t err = app_rmaker_user_api_generic(&request_config, &status_code, &response_data);
    if (err != ESP_OK || !response_data) {
        ESP_LOGE(TAG, "get_user_info: HTTP failed err=0x%x status=%d", (unsigned)err, status_code);
        app_rmaker_user_api_safe_free(&response_data);
        return err == ESP_OK ? ESP_FAIL : err;
    }

    cJSON *response = cJSON_Parse(response_data);
    app_rmaker_user_api_safe_free(&response_data);
    if (!response) {
        ESP_LOGE(TAG, "get_user_info: bad JSON");
        return ESP_FAIL;
    }

    cJSON *uid = cJSON_GetObjectItem(response, "user_id");
    cJSON *uname = cJSON_GetObjectItem(response, "user_name");
    cJSON *name = cJSON_GetObjectItem(response, "name");
    cJSON *pic = cJSON_GetObjectItem(response, "picture_url");

    if (!uid || !cJSON_IsString(uid) || !uid->valuestring) {
        ESP_LOGE(TAG, "get_user_info: missing user_id");
        cJSON_Delete(response);
        return ESP_FAIL;
    }

    out->user_id = app_rmaker_user_api_safe_strdup(uid->valuestring);
    if (uname && cJSON_IsString(uname) && uname->valuestring) {
        out->user_name = app_rmaker_user_api_safe_strdup(uname->valuestring);
    }
    if (name && cJSON_IsString(name) && name->valuestring) {
        out->name = app_rmaker_user_api_safe_strdup(name->valuestring);
    }
    if (pic && cJSON_IsString(pic) && pic->valuestring) {
        out->picture_url = app_rmaker_user_api_safe_strdup(pic->valuestring);
    }

    cJSON_Delete(response);
    if (!out->user_id) {
        app_rmaker_user_helper_api_user_info_free(out);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void app_rmaker_user_helper_api_user_info_free(app_rmaker_user_info_t *info)
{
    if (!info) {
        return;
    }
    free(info->user_id);
    free(info->user_name);
    free(info->name);
    free(info->picture_url);
    memset(info, 0, sizeof(*info));
}

/* GET /{version}/user/nodes */
esp_err_t app_rmaker_user_helper_api_get_nodes_list(char **nodes_list, uint16_t *nodes_count)
{
    if (!nodes_list || !nodes_count) {
        ESP_LOGE(TAG, "Nodes list or nodes count is NULL");
        return ESP_ERR_INVALID_ARG;
    }

    *nodes_list = NULL;
    *nodes_count = 0;
    char *response_data = NULL;
    int status_code = 0;

    app_rmaker_user_api_request_config_t request_config = {
        .reuse_session = true,
        .api_type = APP_RMAKER_USER_API_TYPE_GET,
        .api_name = app_rmaker_user_api_nodes_url,
        .api_query_params = "node_details=false&status=false&config=false&params=false&show_tags=false&is_matter=false",
        .api_payload = NULL,
    };

    esp_err_t err = app_rmaker_user_api_generic(&request_config, &status_code, &response_data);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to execute get nodes list request");
        return err;
    }

    err = app_rmaker_user_api_parse_nodes_list_response(response_data, nodes_list, nodes_count);
    app_rmaker_user_api_safe_free(&response_data);
    return err;
}

/* GET /{version}/user/nodes/config */
esp_err_t app_rmaker_user_helper_api_get_node_config(const char *node_id, char **node_config)
{
    if (!node_id || !node_config) {
        ESP_LOGE(TAG, "Node ID or node config is NULL");
        return ESP_ERR_INVALID_ARG;
    }

    *node_config = NULL;
    char *response_data = NULL;
    int status_code = 0;

    char query_params[64] = {0};
    snprintf(query_params, sizeof(query_params), "node_id=%s", node_id);
    app_rmaker_user_api_request_config_t request_config = {
        .reuse_session = true,
        .api_type = APP_RMAKER_USER_API_TYPE_GET,
        .api_name = app_rmaker_user_api_nodes_config_url,
        .api_query_params = query_params,
        .api_payload = NULL,
    };

    esp_err_t err = app_rmaker_user_api_generic(&request_config, &status_code, &response_data);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to execute get node config request");
        return err;
    }

    err = app_rmaker_user_api_parse_node_config_response(response_data, node_config);
    app_rmaker_user_api_safe_free(&response_data);
    return err;
}

/* PUT /{version}/user/nodes/params */
esp_err_t app_rmaker_user_helper_api_set_node_params(const char *node_id, const char *payload, char **response_data)
{
    if (!payload || !response_data) {
        ESP_LOGE(TAG, "Payload or response data is NULL");
        return ESP_ERR_INVALID_ARG;
    }

    *response_data = NULL;
    int status_code = 0;

    char query_params[64] = {0};
    if (node_id) {
        snprintf(query_params, sizeof(query_params), "node_id=%s", node_id);
    }
    app_rmaker_user_api_request_config_t request_config = {
        .reuse_session = true,
        .payload_is_json = true,
        .api_type = APP_RMAKER_USER_API_TYPE_PUT,
        .api_name = app_rmaker_user_api_nodes_params_url,
        .api_query_params = strlen(query_params) > 0 ? query_params : NULL,
        .api_payload = payload,
    };

    esp_err_t err = app_rmaker_user_api_generic(&request_config, &status_code, response_data);
    if (err != ESP_OK) {
        return err;
    }
    /* generic() returns ESP_OK for any body it managed to read, including
     * HTTP 4xx and {"status":"failure"}. A GroupID write must not look
     * successful in that case. */
    if (status_code < 200 || status_code >= 300) {
        ESP_LOGE(TAG, "set node params HTTP %d: %s", status_code,
                 (response_data && *response_data) ? *response_data : "");
        return ESP_FAIL;
    }
    if (response_data && *response_data) {
        cJSON *root = cJSON_Parse(*response_data);
        cJSON *st = root ? cJSON_GetObjectItem(root, "status") : NULL;
        bool failed = cJSON_IsString(st) && st->valuestring && strcmp(st->valuestring, "failure") == 0;
        cJSON_Delete(root);
        if (failed) {
            ESP_LOGE(TAG, "set node params rejected: %s", *response_data);
            return ESP_FAIL;
        }
    }
    return ESP_OK;
}

/* GET /{version}/user/nodes/params */
esp_err_t app_rmaker_user_helper_api_get_node_params(const char *node_id, char **node_params)
{
    if (!node_id || !node_params) {
        ESP_LOGE(TAG, "Node ID or node params is NULL");
        return ESP_ERR_INVALID_ARG;
    }

    *node_params = NULL;
    char *response_data = NULL;
    int status_code = 0;

    char query_params[64] = {0};
    snprintf(query_params, sizeof(query_params), "node_id=%s", node_id);
    app_rmaker_user_api_request_config_t request_config = {
        .reuse_session = true,
        .api_type = APP_RMAKER_USER_API_TYPE_GET,
        .api_name = app_rmaker_user_api_nodes_params_url,
        .api_query_params = query_params,
        .api_payload = NULL,
    };

    esp_err_t err = app_rmaker_user_api_generic(&request_config, &status_code, &response_data);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to execute get node params request");
        return err;
    }

    /* Parse response and update node params */
    err = app_rmaker_user_api_parse_node_params_response(response_data, node_params);
    app_rmaker_user_api_safe_free(&response_data);
    return err;
}

/* GET /{version}/user/node_group */
esp_err_t app_rmaker_user_helper_api_get_groups(const char *group_id, char **groups)
{
    if (!groups) {
        ESP_LOGE(TAG, "Groups is NULL");
        return ESP_ERR_INVALID_ARG;
    }

    *groups = NULL;
    char *response_data = NULL;
    int status_code = 0;

    char query_params[96] = {0};
    if (group_id) {
        snprintf(query_params, sizeof(query_params), "group_id=%s&node_list=true", group_id);
    } else {
        snprintf(query_params, sizeof(query_params), "node_list=true&is_matter=true");
    }
    app_rmaker_user_api_request_config_t request_config = {
        .reuse_session = true,
        .api_type = APP_RMAKER_USER_API_TYPE_GET,
        .api_name = app_rmaker_user_api_nodes_group_url,
        .api_query_params = query_params,
        .api_payload = NULL,
    };
    esp_err_t err = app_rmaker_user_api_generic(&request_config, &status_code, &response_data);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to execute get group request");
        return err;
    }

    /* Parse response and update group */
    err = app_rmaker_user_api_parse_group_response(response_data, groups);
    app_rmaker_user_api_safe_free(&response_data);
    return err;
}

/* generic() returns ESP_OK once the body is read, including HTTP 4xx.
 * A group call is success only on 2xx and a body that is not status=failure. */
static esp_err_t group_http_result(const char *what, const char *payload,
                                   int status_code, const char *body, esp_err_t transport)
{
    (void)payload;
    if (transport != ESP_OK) {
        ESP_LOGE(TAG, "%s failed: %s", what, esp_err_to_name(transport));
        return transport;
    }
    if (status_code < 200 || status_code >= 300) {
        ESP_LOGE(TAG, "%s HTTP %d: %s", what, status_code, body ? body : "");
        return ESP_FAIL;
    }
    if (!body || !body[0]) return ESP_OK;
    cJSON *root = cJSON_Parse(body);
    if (!root) return ESP_OK;
    cJSON *st = cJSON_GetObjectItemCaseSensitive(root, "status");
    bool failed = cJSON_IsString(st) && st->valuestring &&
                  strcmp(st->valuestring, "success") != 0;
    cJSON_Delete(root);
    if (failed) {
        ESP_LOGE(TAG, "%s rejected: %s", what, body);
        return ESP_FAIL;
    }
    return ESP_OK;
}

/* POST /{version}/user/node_group */
esp_err_t app_rmaker_user_helper_api_create_group(const char *group_payload, char **response_data)
{
    if (!group_payload || !response_data) {
        ESP_LOGE(TAG, "Group payload or response data is NULL");
        return ESP_ERR_INVALID_ARG;
    }

    *response_data = NULL;
    int status_code = 0;

    app_rmaker_user_api_request_config_t request_config = {
        .reuse_session = true,
        .payload_is_json = true,
        .api_type = APP_RMAKER_USER_API_TYPE_POST,
        .api_name = app_rmaker_user_api_nodes_group_url,
        .api_query_params = NULL,
        .api_payload = group_payload,
    };

    esp_err_t err = app_rmaker_user_api_generic(&request_config, &status_code, response_data);
    return group_http_result("create group", group_payload, status_code,
                             response_data ? *response_data : NULL, err);
}

/* DELETE /{version}/user/node_group */
esp_err_t app_rmaker_user_helper_api_delete_group(const char *group_id, char **response_data)
{
    if (!group_id || !response_data) {
        ESP_LOGE(TAG, "Group ID or response data is NULL");
        return ESP_ERR_INVALID_ARG;
    }

    *response_data = NULL;
    int status_code = 0;

    char query_params[64] = {0};
    snprintf(query_params, sizeof(query_params), "group_id=%s", group_id);
    app_rmaker_user_api_request_config_t request_config = {
        .reuse_session = true,
        .api_type = APP_RMAKER_USER_API_TYPE_DELETE,
        .api_name = app_rmaker_user_api_nodes_group_url,
        .api_query_params = query_params,
        .api_payload = NULL,
    };

    esp_err_t err = app_rmaker_user_api_generic(&request_config, &status_code, response_data);
    return group_http_result("delete group", group_id, status_code,
                             response_data ? *response_data : NULL, err);
}

/* POST /{version}/user/node_group (operate nodes) */
esp_err_t app_rmaker_user_helper_api_operate_node_to_group(const char *group_id, const char *group_payload, char **response_data)
{
    if (!group_id || !group_payload || !response_data) {
        ESP_LOGE(TAG, "Group ID or Group payload or response data is NULL");
        return ESP_ERR_INVALID_ARG;
    }

    *response_data = NULL;
    char query_params[64] = {0};
    int status_code = 0;
    snprintf(query_params, sizeof(query_params), "group_id=%s", group_id);
    app_rmaker_user_api_request_config_t request_config = {
        .reuse_session = true,
        .payload_is_json = true,
        .api_type = APP_RMAKER_USER_API_TYPE_PUT,
        .api_name = app_rmaker_user_api_nodes_group_url,
        .api_query_params = query_params,
        .api_payload = group_payload,
    };

    esp_err_t err = app_rmaker_user_api_generic(&request_config, &status_code, response_data);
    return group_http_result("operate group", group_payload, status_code,
                             response_data ? *response_data : NULL, err);
}

/* POST /{version}/user/nodes/mapping */
esp_err_t app_rmaker_user_helper_api_set_node_mapping(const char *secret_key, const char *node_id, app_rmaker_user_helper_api_node_mapping_operation_type_t operation_type, char **request_id)
{
    char payload[256] = {0};
    if (operation_type == APP_RMAKER_USER_HELPER_API_REMOVE_NODE_MAPPING) {
        if (!node_id) {
            ESP_LOGE(TAG, "Node ID is required for remove node mapping");
            return ESP_ERR_INVALID_ARG;
        }
        snprintf(payload, sizeof(payload), app_rmaker_user_api_node_mapping_remove_payload, node_id);
    } else if (operation_type == APP_RMAKER_USER_HELPER_API_ADD_NODE_MAPPING) {
        if (!secret_key || !node_id || !request_id) {
            ESP_LOGE(TAG, "Secret key, node ID or request ID is required for add node mapping");
            return ESP_ERR_INVALID_ARG;
        }
        snprintf(payload, sizeof(payload), app_rmaker_user_api_node_mapping_add_payload, secret_key, node_id);
        *request_id = NULL;
    } else {
        ESP_LOGE(TAG, "Invalid operation type");
        return ESP_ERR_INVALID_ARG;
    }

    int status_code = 0;
    char *response_data = NULL;

    app_rmaker_user_api_request_config_t request_config = {
        .reuse_session = true,
        .payload_is_json = true,
        .api_type = APP_RMAKER_USER_API_TYPE_PUT,
        .api_name = app_rmaker_user_api_nodes_mapping_url,
        .api_query_params = NULL,
        .api_payload = payload,
    };

    esp_err_t err = app_rmaker_user_api_generic(&request_config, &status_code, &response_data);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to execute set node mapping request");
        return err;
    }

    err = app_rmaker_user_api_parse_node_mapping_response(response_data, request_id, operation_type);
    app_rmaker_user_api_safe_free(&response_data);
    return err;
}

/* GET /{version}/user/nodes/mapping (status) */
esp_err_t app_rmaker_user_helper_api_get_node_mapping_status(const char *request_id, app_rmaker_user_helper_api_node_mapping_status_type_t *status)
{
    *status = APP_RMAKER_USER_HELPER_API_NODE_MAPPING_STATUS_INTERNAL_ERROR;
    if (!request_id) {
        ESP_LOGE(TAG, "Request ID is NULL");
        return ESP_ERR_INVALID_ARG;
    }

    char query_params[64] = {0};
    int status_code = 0;
    char *response_data = NULL;

    snprintf(query_params, sizeof(query_params), "request_id=%s", request_id);
    app_rmaker_user_api_request_config_t request_config = {
        .reuse_session = true,
        .api_type = APP_RMAKER_USER_API_TYPE_GET,
        .api_name = app_rmaker_user_api_nodes_mapping_url,
        .api_query_params = query_params,
        .api_payload = NULL,
    };

    esp_err_t err = app_rmaker_user_api_generic(&request_config, &status_code, &response_data);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to execute get node mapping status request");
        return err;
    }

    /* Parse response and update status */
    err = app_rmaker_user_api_parse_node_mapping_status_response(response_data, status);
    app_rmaker_user_api_safe_free(&response_data);
    return err;
}

/* GET /{version}/user/nodes (connection status) */
esp_err_t app_rmaker_user_helper_api_get_node_connection_status(const char *node_id, bool *connection_status)
{
    if (!node_id || !connection_status) {
        ESP_LOGE(TAG, "Node ID or connection_status is NULL");
        return ESP_ERR_INVALID_ARG;
    }

    *connection_status = false;
    int status_code = 0;
    char *response_data = NULL;

    char query_params[128] = {0};
    /* node_details=true is required for status.connectivity in the response body. */
    snprintf(query_params, sizeof(query_params),
             "node_id=%s&node_details=true&status=true&config=false&params=false&show_tags=false&is_matter=false",
             node_id);
    app_rmaker_user_api_request_config_t request_config = {
        .reuse_session = true,
        .api_type = APP_RMAKER_USER_API_TYPE_GET,
        .api_name = app_rmaker_user_api_nodes_url,
        .api_query_params = query_params,
        .api_payload = NULL,
    };

    esp_err_t err = app_rmaker_user_api_generic(&request_config, &status_code, &response_data);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to execute get node connection status request");
        return err;
    }

    /* Parse response and update connection status */
    err = app_rmaker_user_api_parse_node_connection_status_response(response_data, connection_status);
    app_rmaker_user_api_safe_free(&response_data);
    return err;
}

esp_err_t app_rmaker_user_helper_api_mapping_initiate(char **challenge, char **request_id)
{
    if (!challenge || !request_id) {
        return ESP_ERR_INVALID_ARG;
    }
    *challenge = NULL;
    *request_id = NULL;

    int status_code = 0;
    char *response_data = NULL;
    app_rmaker_user_api_request_config_t request_config = {
        .reuse_session = true,
        .payload_is_json = true,
        .api_type = APP_RMAKER_USER_API_TYPE_POST,
        .api_name = app_rmaker_user_api_mapping_initiate_url,
        .api_payload = "{}",
    };

    esp_err_t err = app_rmaker_user_api_generic(&request_config, &status_code, &response_data);
    if (err != ESP_OK || !response_data) {
        ESP_LOGE(TAG, "mapping/initiate failed err=%s status=%d", esp_err_to_name(err), status_code);
        app_rmaker_user_api_safe_free(&response_data);
        return err != ESP_OK ? err : ESP_FAIL;
    }
    if (status_code < 200 || status_code >= 300) {
        ESP_LOGE(TAG, "mapping/initiate HTTP %d: %s", status_code, response_data);
        app_rmaker_user_api_safe_free(&response_data);
        return ESP_FAIL;
    }

    cJSON *root = cJSON_Parse(response_data);
    app_rmaker_user_api_safe_free(&response_data);
    if (!root) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    cJSON *chal = cJSON_GetObjectItem(root, "challenge");
    cJSON *rid = cJSON_GetObjectItem(root, "request_id");
    if (!cJSON_IsString(chal) || !chal->valuestring ||
            !cJSON_IsString(rid) || !rid->valuestring) {
        cJSON_Delete(root);
        return ESP_ERR_INVALID_RESPONSE;
    }
    *challenge = app_rmaker_user_api_safe_strdup(chal->valuestring);
    *request_id = app_rmaker_user_api_safe_strdup(rid->valuestring);
    cJSON_Delete(root);
    if (!*challenge || !*request_id) {
        app_rmaker_user_api_safe_free(challenge);
        app_rmaker_user_api_safe_free(request_id);
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t app_rmaker_user_helper_api_mapping_verify(const char *request_id,
                                                    const char *challenge_response,
                                                    const char *node_id)
{
    if (!request_id || !challenge_response || !node_id) {
        return ESP_ERR_INVALID_ARG;
    }

    cJSON *body = cJSON_CreateObject();
    if (!body) {
        return ESP_ERR_NO_MEM;
    }
    cJSON_AddStringToObject(body, "request_id", request_id);
    cJSON_AddStringToObject(body, "challenge_response", challenge_response);
    cJSON_AddStringToObject(body, "node_id", node_id);
    char *payload = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    if (!payload) {
        return ESP_ERR_NO_MEM;
    }

    int status_code = 0;
    char *response_data = NULL;
    app_rmaker_user_api_request_config_t request_config = {
        .reuse_session = true,
        .payload_is_json = true,
        .api_type = APP_RMAKER_USER_API_TYPE_POST,
        .api_name = app_rmaker_user_api_mapping_verify_url,
        .api_payload = payload,
    };

    esp_err_t err = app_rmaker_user_api_generic(&request_config, &status_code, &response_data);
    free(payload);
    if (err != ESP_OK) {
        app_rmaker_user_api_safe_free(&response_data);
        return err;
    }
    if (status_code < 200 || status_code >= 300) {
        ESP_LOGE(TAG, "mapping/verify HTTP %d: %s", status_code, response_data ? response_data : "");
        app_rmaker_user_api_safe_free(&response_data);
        return ESP_FAIL;
    }
    app_rmaker_user_api_safe_free(&response_data);
    return ESP_OK;
}
