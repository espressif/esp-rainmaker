/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <esp_check.h>
#include <esp_log.h>
#include <sdkconfig.h>

#include "provision_claim.h"

static const char *TAG = "app_prov_claim";

#include "esp_rmaker_claim.pb-c.h"
#include "app_rmaker_user_helper_api.h"

#define CLAIM_FRAGMENT_SIZE 200
/* Larger than the node's claim payload buffer (3072 bytes) */
#define CLAIM_MAX_DEVICE_PAYLOAD 4096

static esp_err_t claim_send_cmd(app_provision_session_t *session,
                                RmakerClaim__RMakerClaimMsgType msg_type,
                                const uint8_t *payload, size_t payload_len,
                                uint32_t offset, uint32_t total_len,
                                RmakerClaim__RMakerClaimPayload **out_resp)
{
    *out_resp = NULL;
    RmakerClaim__RMakerClaimPayload req = RMAKER_CLAIM__RMAKER_CLAIM_PAYLOAD__INIT;
    req.msg = msg_type;

    RmakerClaim__PayloadBuf cmd = RMAKER_CLAIM__PAYLOAD_BUF__INIT;
    if (payload && payload_len > 0) {
        req.payload_case = RMAKER_CLAIM__RMAKER_CLAIM_PAYLOAD__PAYLOAD_CMD_PAYLOAD;
        cmd.offset = offset;
        cmd.totallen = total_len ? total_len : (uint32_t)payload_len;
        cmd.payload.data = (uint8_t *)payload;
        cmd.payload.len = payload_len;
        req.cmdpayload = &cmd;
    }

    size_t packed_len = rmaker_claim__rmaker_claim_payload__get_packed_size(&req);
    /*
     * TypeCmdClaimStart == 0 is the protobuf3 default, so a payload-less ClaimStart
     * packs to 0 bytes. network_provisioner_send() rejects empty buffers, so force
     * the msg field onto the wire: tag 1 (varint) + value 0 → {0x08, 0x00}.
     */
    uint8_t forced_start[2] = {0x08, 0x00};
    uint8_t *packed = NULL;
    bool packed_owned = false;
    if (packed_len == 0) {
        packed = forced_start;
        packed_len = sizeof(forced_start);
    } else {
        packed = calloc(1, packed_len);
        ESP_RETURN_ON_FALSE(packed, ESP_ERR_NO_MEM, TAG, "pack buf");
        packed_owned = true;
        rmaker_claim__rmaker_claim_payload__pack(&req, packed);
    }

    uint8_t *out = NULL;
    size_t out_len = 0;
    esp_err_t err = app_provision_session_send(session, "rmaker_claim", packed, packed_len, &out, &out_len);
    if (packed_owned) {
        free(packed);
    }
    if (err != ESP_OK) {
        return err;
    }

    RmakerClaim__RMakerClaimPayload *resp =
        rmaker_claim__rmaker_claim_payload__unpack(NULL, out_len, out);
    free(out);
    if (!resp) {
        return ESP_ERR_INVALID_RESPONSE;
    }
    if (!resp->resppayload ||
            resp->resppayload->status != RMAKER_CLAIM__RMAKER_CLAIM_STATUS__Success) {
        ESP_LOGE(TAG, "Claim device status=%d",
                 resp->resppayload ? resp->resppayload->status : -1);
        rmaker_claim__rmaker_claim_payload__free_unpacked(resp, NULL);
        return ESP_FAIL;
    }
    *out_resp = resp;
    return ESP_OK;
}

static esp_err_t collect_device_payload(app_provision_session_t *session,
                                       RmakerClaim__RMakerClaimMsgType first_msg,
                                       const uint8_t *first_payload, size_t first_len,
                                       char **out_json)
{
    *out_json = NULL;
    RmakerClaim__RMakerClaimPayload *resp = NULL;
    esp_err_t err = claim_send_cmd(session, first_msg, first_payload, first_len, 0,
                                   (uint32_t)first_len, &resp);
    if (err != ESP_OK) {
        return err;
    }

    if (!resp->resppayload->buf) {
        rmaker_claim__rmaker_claim_payload__free_unpacked(resp, NULL);
        return ESP_ERR_INVALID_RESPONSE;
    }

    uint32_t total = resp->resppayload->buf->totallen;
    if (total == 0 || total > CLAIM_MAX_DEVICE_PAYLOAD) {
        ESP_LOGE(TAG, "Invalid claim payload length %" PRIu32, total);
        rmaker_claim__rmaker_claim_payload__free_unpacked(resp, NULL);
        return ESP_ERR_INVALID_RESPONSE;
    }
    char *buf = calloc(1, total + 1);
    if (!buf) {
        rmaker_claim__rmaker_claim_payload__free_unpacked(resp, NULL);
        return ESP_ERR_NO_MEM;
    }

    uint32_t got = 0;
    while (1) {
        RmakerClaim__PayloadBuf *pb = resp->resppayload->buf;
        /* Fragments must arrive in order, each one non-empty and within the total. */
        if (!pb || pb->totallen != total || pb->offset != got ||
                pb->payload.len == 0 || pb->payload.len > (total - got)) {
            ESP_LOGE(TAG, "Invalid claim payload fragment");
            free(buf);
            rmaker_claim__rmaker_claim_payload__free_unpacked(resp, NULL);
            return ESP_ERR_INVALID_RESPONSE;
        }
        memcpy(buf + got, pb->payload.data, pb->payload.len);
        got += pb->payload.len;
        rmaker_claim__rmaker_claim_payload__free_unpacked(resp, NULL);
        resp = NULL;

        if (got == total) {
            break;
        }

        if (first_msg == RMAKER_CLAIM__RMAKER_CLAIM_MSG_TYPE__TypeCmdClaimStart) {
            /* ClaimStart returns a small JSON in one shot; do not restart claiming. */
            free(buf);
            return ESP_ERR_INVALID_RESPONSE;
        }

        /* ClaimInit streams CSR JSON fragments on repeated empty ClaimInit. */
        err = claim_send_cmd(session, first_msg, NULL, 0, 0, 0, &resp);
        if (err != ESP_OK) {
            free(buf);
            return err;
        }
    }

    buf[total] = '\0';
    *out_json = buf;
    return ESP_OK;
}

static esp_err_t send_fragmented_verify(app_provision_session_t *session,
                                        const char *json)
{
    uint32_t total = (uint32_t)strlen(json);
    uint32_t offset = 0;
    while (offset < total) {
        uint32_t chunk = total - offset;
        if (chunk > CLAIM_FRAGMENT_SIZE) {
            chunk = CLAIM_FRAGMENT_SIZE;
        }
        RmakerClaim__RMakerClaimPayload *resp = NULL;
        esp_err_t err = claim_send_cmd(session,
                                       RMAKER_CLAIM__RMAKER_CLAIM_MSG_TYPE__TypeCmdClaimVerify,
                                       (const uint8_t *)json + offset, chunk,
                                       offset, total, &resp);
        if (err != ESP_OK) {
            return err;
        }
        rmaker_claim__rmaker_claim_payload__free_unpacked(resp, NULL);
        offset += chunk;
    }
    return ESP_OK;
}

esp_err_t app_provision_claim_perform(app_provision_session_t *session)
{
    if (!session || !session->rmaker_caps.has_claim) {
        return ESP_ERR_INVALID_STATE;
    }

    printf("Assisted Claiming: start...\n");

    char *device_info = NULL;
    esp_err_t err = collect_device_payload(session,
                                 RMAKER_CLAIM__RMAKER_CLAIM_MSG_TYPE__TypeCmdClaimStart,
                                 NULL, 0, &device_info);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ClaimStart failed");
        return err;
    }
    ESP_LOGI(TAG, "ClaimStart device info: %s", device_info);

    printf("Assisted Claiming: initiate with cloud...\n");
    char *initiate_resp = NULL;
    err = app_rmaker_user_helper_api_claim_initiate(device_info, &initiate_resp);
    free(device_info);
    if (err != ESP_OK) {
        return err;
    }
    ESP_LOGI(TAG, "claim/initiate -> %s", initiate_resp);

    /* Send {"node_id":"..."} (or full initiate JSON) to device. */
    char *csr_json = NULL;
    err = collect_device_payload(session,
                                 RMAKER_CLAIM__RMAKER_CLAIM_MSG_TYPE__TypeCmdClaimInit,
                                 (const uint8_t *)initiate_resp, strlen(initiate_resp),
                                 &csr_json);
    free(initiate_resp);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ClaimInit failed");
        return err;
    }
    ESP_LOGI(TAG, "Device CSR payload ready (%u bytes)", (unsigned)strlen(csr_json));

    printf("Assisted Claiming: verify with cloud...\n");
    char *verify_resp = NULL;
    err = app_rmaker_user_helper_api_claim_verify(csr_json, &verify_resp);
    free(csr_json);
    if (err != ESP_OK) {
        return err;
    }

    printf("Assisted Claiming: send certificate to device...\n");
    err = send_fragmented_verify(session, verify_resp);
    free(verify_resp);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "ClaimVerify failed");
        return err;
    }

    printf("Assisted Claiming: success\n");
    return ESP_OK;
}
