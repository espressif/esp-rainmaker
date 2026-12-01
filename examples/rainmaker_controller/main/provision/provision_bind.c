/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <esp_check.h>
#include <esp_log.h>
#include <esp_random.h>
#include <sdkconfig.h>

#include "esp_rmaker_user_mapping.pb-c.h"
#include "esp_rmaker_chal_resp.pb-c.h"
#include "provision_bind.h"
#include "app_rmaker_user_helper_api.h"

static const char *TAG = "app_prov_bind";

static void bin_to_hex(const uint8_t *bin, size_t bin_len, char *hex, size_t hex_len)
{
    static const char *digits = "0123456789abcdef";
    size_t need = bin_len * 2 + 1;
    if (hex_len < need) {
        if (hex_len > 0) {
            hex[0] = '\0';
        }
        return;
    }
    for (size_t i = 0; i < bin_len; i++) {
        hex[2 * i] = digits[(bin[i] >> 4) & 0xF];
        hex[2 * i + 1] = digits[bin[i] & 0xF];
    }
    hex[bin_len * 2] = '\0';
}

static void random_secret_key(char *out, size_t out_len)
{
    /* 16 random bytes → 32 hex chars + NUL */
    if (out_len < 33) {
        if (out_len) {
            out[0] = '\0';
        }
        return;
    }
    uint8_t buf[16];
    esp_fill_random(buf, sizeof(buf));
    bin_to_hex(buf, sizeof(buf), out, out_len);
}

static esp_err_t bind_challenge_response(app_provision_session_t *session, char **out_node_id)
{
    char *challenge = NULL;
    char *request_id = NULL;
    ESP_LOGI(TAG, "POST user/nodes/mapping/initiate");
    esp_err_t err = app_rmaker_user_helper_api_mapping_initiate(&challenge, &request_id);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mapping/initiate failed");
        return err;
    }
    ESP_LOGI(TAG, "Got challenge (len=%u) request_id=%s",
             (unsigned)strlen(challenge), request_id);

    RmakerChResp__CmdCRPayload cmd = RMAKER_CH_RESP__CMD_CRPAYLOAD__INIT;
    cmd.payload.data = (uint8_t *)challenge;
    cmd.payload.len = strlen(challenge);

    RmakerChResp__RMakerChRespPayload req = RMAKER_CH_RESP__RMAKER_CH_RESP_PAYLOAD__INIT;
    req.msg = RMAKER_CH_RESP__RMAKER_CH_RESP_MSG_TYPE__TypeCmdChallengeResponse;
    req.status = RMAKER_CH_RESP__RMAKER_CH_RESP_STATUS__Success;
    req.payload_case = RMAKER_CH_RESP__RMAKER_CH_RESP_PAYLOAD__PAYLOAD_CMD_CHALLENGE_RESPONSE_PAYLOAD;
    req.cmdchallengeresponsepayload = &cmd;

    size_t packed_len = rmaker_ch_resp__rmaker_ch_resp_payload__get_packed_size(&req);
    uint8_t *packed = calloc(1, packed_len);
    if (!packed) {
        free(challenge);
        free(request_id);
        return ESP_ERR_NO_MEM;
    }
    rmaker_ch_resp__rmaker_ch_resp_payload__pack(&req, packed);
    free(challenge);
    challenge = NULL;

    uint8_t *out = NULL;
    size_t out_len = 0;
    err = app_provision_session_send(session, "ch_resp", packed, packed_len, &out, &out_len);
    free(packed);
    if (err != ESP_OK) {
        free(request_id);
        return err;
    }

    RmakerChResp__RMakerChRespPayload *resp =
        rmaker_ch_resp__rmaker_ch_resp_payload__unpack(NULL, out_len, out);
    free(out);
    if (!resp || resp->status != RMAKER_CH_RESP__RMAKER_CH_RESP_STATUS__Success ||
            !resp->respchallengeresponsepayload ||
            !resp->respchallengeresponsepayload->payload.data ||
            !resp->respchallengeresponsepayload->node_id) {
        ESP_LOGE(TAG, "Invalid ch_resp device response");
        if (resp) {
            rmaker_ch_resp__rmaker_ch_resp_payload__free_unpacked(resp, NULL);
        }
        free(request_id);
        return ESP_FAIL;
    }

    RmakerChResp__RespCRPayload *cr = resp->respchallengeresponsepayload;
    size_t hex_len = cr->payload.len * 2 + 1;
    char *sig_hex = calloc(1, hex_len);
    if (!sig_hex) {
        rmaker_ch_resp__rmaker_ch_resp_payload__free_unpacked(resp, NULL);
        free(request_id);
        return ESP_ERR_NO_MEM;
    }
    bin_to_hex(cr->payload.data, cr->payload.len, sig_hex, hex_len);
    char *node_id = strdup(cr->node_id);
    rmaker_ch_resp__rmaker_ch_resp_payload__free_unpacked(resp, NULL);
    if (!node_id) {
        free(sig_hex);
        free(request_id);
        return ESP_ERR_NO_MEM;
    }

    err = app_rmaker_user_helper_api_mapping_verify(request_id, sig_hex, node_id);
    free(sig_hex);
    free(request_id);
    if (err != ESP_OK) {
        free(node_id);
        ESP_LOGE(TAG, "mapping/verify failed");
        return err;
    }

    *out_node_id = node_id;
    printf("CR bind success, node_id=%s\n", node_id);
    return ESP_OK;
}

static esp_err_t bind_mqtt_mapping(app_provision_session_t *session, char **out_node_id,
                                   char **out_mapping_request_id)
{
    char *user_id = NULL;
    esp_err_t err = app_rmaker_user_helper_api_get_user_id(&user_id);
    if (err != ESP_OK || !user_id) {
        ESP_LOGE(TAG, "Failed to get user_id");
        return err != ESP_OK ? err : ESP_FAIL;
    }

    char secret_key[33];
    random_secret_key(secret_key, sizeof(secret_key));

    Rainmaker__CmdSetUserMapping cmd = RAINMAKER__CMD_SET_USER_MAPPING__INIT;
    cmd.userid = user_id;
    cmd.secretkey = secret_key;

    Rainmaker__RMakerConfigPayload req = RAINMAKER__RMAKER_CONFIG_PAYLOAD__INIT;
    req.msg = RAINMAKER__RMAKER_CONFIG_MSG_TYPE__TypeCmdSetUserMapping;
    req.payload_case = RAINMAKER__RMAKER_CONFIG_PAYLOAD__PAYLOAD_CMD_SET_USER_MAPPING;
    req.cmd_set_user_mapping = &cmd;

    size_t packed_len = rainmaker__rmaker_config_payload__get_packed_size(&req);
    uint8_t *packed = calloc(1, packed_len);
    if (!packed) {
        free(user_id);
        return ESP_ERR_NO_MEM;
    }
    rainmaker__rmaker_config_payload__pack(&req, packed);

    uint8_t *out = NULL;
    size_t out_len = 0;
    err = app_provision_session_send(session, "cloud_user_assoc", packed, packed_len, &out, &out_len);
    free(packed);
    free(user_id);
    if (err != ESP_OK) {
        return err;
    }

    Rainmaker__RMakerConfigPayload *resp =
        rainmaker__rmaker_config_payload__unpack(NULL, out_len, out);
    free(out);
    if (!resp || !resp->resp_set_user_mapping ||
            resp->resp_set_user_mapping->status != RAINMAKER__RMAKER_CONFIG_STATUS__Success ||
            !resp->resp_set_user_mapping->nodeid) {
        ESP_LOGE(TAG, "cloud_user_assoc failed");
        if (resp) {
            rainmaker__rmaker_config_payload__free_unpacked(resp, NULL);
        }
        return ESP_FAIL;
    }

    char *node_id = strdup(resp->resp_set_user_mapping->nodeid);
    rainmaker__rmaker_config_payload__free_unpacked(resp, NULL);
    if (!node_id) {
        return ESP_ERR_NO_MEM;
    }

    char *request_id = NULL;
    err = app_rmaker_user_helper_api_set_node_mapping(
              secret_key, node_id,
              APP_RMAKER_USER_HELPER_API_ADD_NODE_MAPPING, &request_id);
    memset(secret_key, 0, sizeof(secret_key));
    if (err != ESP_OK || !request_id) {
        free(node_id);
        free(request_id);
        return err != ESP_OK ? err : ESP_FAIL;
    }
    *out_node_id = node_id;
    *out_mapping_request_id = request_id;
    printf("MQTT bind requested, node_id=%s request_id=%s\n", node_id, request_id);
    return ESP_OK;
}

esp_err_t app_provision_bind_perform(app_provision_session_t *session, char **out_node_id,
                                     char **out_mapping_request_id)
{
    if (!session || !out_node_id || !out_mapping_request_id) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_node_id = NULL;
    *out_mapping_request_id = NULL;

    if (session->rmaker_caps.has_ch_resp) {
        printf("Binding via challenge-response (ch_resp)...\n");
        return bind_challenge_response(session, out_node_id);
    }

    if (!app_provision_session_has_endpoint(session, "cloud_user_assoc")) {
        printf("Peer has no cloud_user_assoc (mapping during provisioning disabled); skipping bind\n");
        return ESP_OK;
    }

    printf("Binding via MQTT user mapping (cloud_user_assoc)...\n");
    return bind_mqtt_mapping(session, out_node_id, out_mapping_request_id);
}
