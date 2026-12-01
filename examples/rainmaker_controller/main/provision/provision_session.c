/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <cJSON.h>
#include <esp_check.h>
#include <esp_log.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <host/ble_hs.h>
#include <host/util/util.h>

#include "provision_host.h"
#include "provision_session.h"

static const char *TAG = "app_prov_session";

#define BLE_SCAN_SELECT_MAX 32
/* First attempt plus two retries. A single radio glitch must not drop the device. */
#define BLE_CONNECT_RETRIES 2

static bool json_cap_has(const cJSON *caps, const char *token)
{
    if (!cJSON_IsArray(caps) || !token) {
        return false;
    }
    const cJSON *item = NULL;
    cJSON_ArrayForEach(item, caps) {
        if (cJSON_IsString(item) && item->valuestring &&
                strcmp(item->valuestring, token) == 0) {
            return true;
        }
    }
    return false;
}

static esp_err_t parse_rmaker_caps(const char *version_json, app_provision_rmaker_caps_t *out)
{
    memset(out, 0, sizeof(*out));
    cJSON *root = cJSON_Parse(version_json);
    if (!root) {
        return ESP_ERR_INVALID_RESPONSE;
    }

    const cJSON *rmaker = cJSON_GetObjectItem(root, "rmaker");
    if (cJSON_IsObject(rmaker)) {
        const cJSON *cap = cJSON_GetObjectItem(rmaker, "cap");
        out->has_claim = json_cap_has(cap, "claim");
        out->has_camera_claim = json_cap_has(cap, "camera_claim");
        if (out->has_camera_claim) {
            out->has_claim = true;
        }
    }

    const cJSON *extra = cJSON_GetObjectItem(root, "rmaker_extra");
    if (cJSON_IsObject(extra)) {
        const cJSON *cap = cJSON_GetObjectItem(extra, "cap");
        out->has_ch_resp = json_cap_has(cap, "ch_resp");
    }

    cJSON_Delete(root);
    return ESP_OK;
}

static esp_err_t register_rmaker_endpoints(app_provision_session_t *session)
{
    /*
     * RainMaker NETWORK_PROV_INIT registration order drives UUID assignment
     * (starting at 0xFF54 after the built-in 0xFF4F..0xFF53 endpoints):
     * - MQTT mapping (when !CHAL_RESP): registered before claim → cloud_user_assoc first
     * - Assisted claim: during mqtt_conn_params_init
     * - ch_resp: after mqtt init when CHAL_RESP enabled (user mapping skipped)
     *
     * Mirror the peer: do not register cloud_user_assoc if the peer omitted it
     * (e.g. CONFIG_ESP_RMAKER_DISABLE_USER_MAPPING_PROV), so claim UUID stays aligned.
     */
    const app_provision_rmaker_caps_t *caps = &session->rmaker_caps;
    network_provisioner_t *np = session->np;
    uint16_t uuid = 0xFF54;
    if (caps->has_ch_resp) {
        if (caps->has_claim) {
            ESP_RETURN_ON_ERROR(network_provisioner_add_endpoint(np, "rmaker_claim", uuid++),
                                TAG, "claim ep");
        }
        ESP_RETURN_ON_ERROR(network_provisioner_add_endpoint(np, "ch_resp", uuid++),
                            TAG, "ch_resp ep");
    } else {
        if (app_provision_session_has_endpoint(session, "cloud_user_assoc")) {
            ESP_RETURN_ON_ERROR(network_provisioner_add_endpoint(np, "cloud_user_assoc", uuid++),
                                TAG, "user_assoc ep");
        }
        if (caps->has_claim) {
            ESP_RETURN_ON_ERROR(network_provisioner_add_endpoint(np, "rmaker_claim", uuid++),
                                TAG, "claim ep");
        }
    }
    return ESP_OK;
}

static bool parse_ble_addr(const char *text, uint8_t out[6])
{
    if (!text || !out) {
        return false;
    }
    unsigned int b[6];
    if (sscanf(text, "%02x:%02x:%02x:%02x:%02x:%02x",
               &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6) {
        return false;
    }
    for (int i = 0; i < 6; i++) {
        out[i] = (uint8_t)b[i];
    }
    return true;
}

static esp_err_t ble_pick_device(network_provisioner_t *np, const char *name_filter, bool name_exact,
                                 const uint8_t *addr_filter, uint32_t scan_timeout_ms,
                                 uint8_t out_addr[6], uint8_t *out_addr_type,
                                 char *out_name, size_t out_name_len)
{
    network_provisioner_ble_device_t found[BLE_SCAN_SELECT_MAX];
    size_t count = 0;
    ESP_LOGI(TAG, "Scanning BLE (%s '%s')...",
             name_exact ? "name" : "prefix", name_filter ? name_filter : "");
    ESP_RETURN_ON_ERROR(network_provisioner_ble_scan(np, scan_timeout_ms, name_filter, name_exact,
                                                     addr_filter, found, BLE_SCAN_SELECT_MAX, &count),
                        TAG, "scan");

    if (count == 0) {
        ESP_LOGE(TAG, "No matching BLE devices");
        return ESP_ERR_NOT_FOUND;
    }

    printf("\n=== BLE scan results ===\n");
    for (size_t i = 0; i < count; i++) {
        const network_provisioner_ble_device_t *peer = &found[i];
        printf("  %zu) %-20s  %02x:%02x:%02x:%02x:%02x:%02x\n",
               i + 1, peer->name[0] ? peer->name : "(no name)",
               peer->addr[0], peer->addr[1], peer->addr[2], peer->addr[3], peer->addr[4], peer->addr[5]);
    }

    int choice = 1;
    if (count > 1 && !addr_filter) {
        choice = app_provision_host_read_int("Select BLE device (0=cancel): ");
        if (choice <= 0 || (size_t)choice > count) {
            return ESP_ERR_INVALID_ARG;
        }
    } else {
        printf("Selecting '%s'.\n", found[0].name);
    }

    const network_provisioner_ble_device_t *peer = &found[choice - 1];
    memcpy(out_addr, peer->addr, sizeof(peer->addr));
    *out_addr_type = peer->addr_type;
    snprintf(out_name, out_name_len, "%s", peer->name);
    return ESP_OK;
}

static bool cred_nonempty(const char *s)
{
    return s && s[0];
}

static esp_err_t fill_secret(char *dst, size_t dst_len, const char *from_arg,
                             bool no_prompt, const char *prompt, const char *missing_err)
{
    memset(dst, 0, dst_len);
    if (cred_nonempty(from_arg)) {
        strncpy(dst, from_arg, dst_len - 1);
        return ESP_OK;
    }
    if (no_prompt) {
        ESP_LOGE(TAG, "%s", missing_err);
        return ESP_ERR_INVALID_ARG;
    }
    return app_provision_host_read_secret(prompt, dst, dst_len, NULL, false);
}

static esp_err_t configure_security(network_provisioner_t *np,
                                    const network_provisioner_capabilities_t *caps,
                                    const app_provision_session_start_args_t *args)
{
    int sec_ver = caps->sec_ver;
    if (sec_ver < 0 || sec_ver > 2) {
        return ESP_ERR_NOT_SUPPORTED;
    }

    printf("\nPeer security: Sec%d%s\n", sec_ver, caps->no_pop ? " (no_pop)" : "");

    const char *pop = args ? args->pop : NULL;
    const char *username = args ? args->username : NULL;
    bool no_prompt = args && args->no_prompt;
    char sec1_pop[64] = {0};
    char sec2_user[64] = {0};
    char sec2_pass[64] = {0};
    network_provisioner_security_t sec = {
        .sec_ver = sec_ver,
        .no_pop = caps->no_pop,
    };

    if (sec_ver == 0) {
        if (cred_nonempty(pop) || cred_nonempty(username)) {
            ESP_LOGI(TAG, "Peer is Sec0; ignoring QR username/pop");
        }
    } else if (sec_ver == 1) {
        if (!caps->no_pop) {
            if (cred_nonempty(username)) {
                ESP_LOGI(TAG, "Peer is Sec1; ignoring QR username, using pop as PoP");
            }
            if (cred_nonempty(pop)) {
                strncpy(sec1_pop, pop, sizeof(sec1_pop) - 1);
            } else if (!no_prompt) {
                /* Bare Enter = empty PoP (allowed). */
                ESP_RETURN_ON_ERROR(app_provision_host_read_secret(
                                        "Enter Proof of Possession (Enter=empty): ",
                                        sec1_pop, sizeof(sec1_pop), NULL, true),
                                    TAG, "pop");
            }
            if (sec1_pop[0]) {
                sec.pop = sec1_pop;
            }
        }
    } else {
        if (cred_nonempty(username)) {
            strncpy(sec2_user, username, sizeof(sec2_user) - 1);
        } else if (no_prompt) {
            ESP_LOGE(TAG, "Peer is Sec2 but QR/args have no username");
            return ESP_ERR_INVALID_ARG;
        } else {
            ESP_RETURN_ON_ERROR(app_provision_host_read_line(
                                    "Enter Sec2 username: ",
                                    sec2_user, sizeof(sec2_user), "wifiprov", false, true),
                                TAG, "username");
        }
        ESP_RETURN_ON_ERROR(fill_secret(sec2_pass, sizeof(sec2_pass), pop, no_prompt,
                                        "Enter Sec2 password: ",
                                        "Peer is Sec2 but QR/args have no pop/password"),
                            TAG, "password");
        sec.username = sec2_user;
        sec.pop = sec2_pass;
    }

    return network_provisioner_set_security(np, &sec);
}

void app_provision_session_stop(app_provision_session_t *session)
{
    if (!session) {
        return;
    }
    if (session->np) {
        if (session->session_open) {
            network_provisioner_stop_session(session->np);
            session->session_open = false;
            /* Peer often drops BLE right after Wi-Fi apply (esp. QR/ch_resp
             * path with no cloud wait). Let GAP disconnect finish first. */
            vTaskDelay(pdMS_TO_TICKS(200));
        }
        network_provisioner_delete(session->np);
        session->np = NULL;
    }
}

esp_err_t app_provision_session_send(app_provision_session_t *session, const char *ep_name,
                                     const uint8_t *in, size_t in_len,
                                     uint8_t **out, size_t *out_len)
{
    if (!session || !session->np || !ep_name || !out || !out_len) {
        return ESP_ERR_INVALID_ARG;
    }
    return network_provisioner_send(session->np, ep_name, in, in_len, out, out_len);
}

/*
 * RainMaker / network_prov put the 16-bit endpoint UUID in bytes 12–13 of a
 * 128-bit GATT UUID. Try the common service bases used by RainMaker examples
 * and the network_provisioning default.
 */
static bool peer_has_short_uuid(network_provisioner_t *np, uint16_t short_uuid)
{
    /* RainMaker app_network custom service UUID (LSB first). */
    static const uint8_t rmaker_svc_base[16] = {
        0xb4, 0xdf, 0x5a, 0x1c, 0x3f, 0x6b, 0xf4, 0xbf,
        0xea, 0x4a, 0x82, 0x03, 0x04, 0x90, 0x1a, 0x02,
    };
    /* network_provisioning default service UUID (LSB first). */
    static const uint8_t default_svc_base[16] = {
        0x07, 0xed, 0x9b, 0x2d, 0x0f, 0x06, 0x7c, 0x87,
        0x9b, 0x43, 0x43, 0x6b, 0x4d, 0x24, 0x75, 0x17,
    };

    const uint8_t *bases[] = { rmaker_svc_base, default_svc_base };
    for (size_t i = 0; i < sizeof(bases) / sizeof(bases[0]); i++) {
        if (network_provisioner_ble_has_char(np, bases[i], short_uuid) == ESP_OK) {
            return true;
        }
    }
    return false;
}

/**
 * Device registration order (NETWORK_PROV_INIT, starting at 0xFF54):
 * - !CHAL_RESP + mapping: cloud_user_assoc @ 0xFF54, then claim @ 0xFF55
 * - !CHAL_RESP + mapping disabled: claim @ 0xFF54 (if claim)
 * - CHAL_RESP: claim @ 0xFF54, ch_resp @ 0xFF55 (no MQTT mapping)
 */
static bool peer_has_mqtt_mapping(app_provision_session_t *session)
{
    if (session->rmaker_caps.has_ch_resp) {
        return false;
    }
    if (session->rmaker_caps.has_claim) {
        /* Claim alone occupies 0xFF54; mapping is present only if claim moved to 0xFF55. */
        return peer_has_short_uuid(session->np, 0xFF55);
    }
    return peer_has_short_uuid(session->np, 0xFF54);
}

bool app_provision_session_has_endpoint(app_provision_session_t *session, const char *ep_name)
{
    if (!session || !session->np || !ep_name) {
        return false;
    }

    if (strcmp(ep_name, "cloud_user_assoc") == 0) {
        return peer_has_mqtt_mapping(session);
    }

    uint16_t short_uuid = 0;
    if (strcmp(ep_name, "rmaker_claim") == 0) {
        if (session->rmaker_caps.has_ch_resp) {
            short_uuid = 0xFF54;
        } else if (peer_has_mqtt_mapping(session)) {
            short_uuid = 0xFF55;
        } else {
            short_uuid = 0xFF54;
        }
    } else if (strcmp(ep_name, "ch_resp") == 0) {
        short_uuid = session->rmaker_caps.has_claim ? 0xFF55 : 0xFF54;
    } else {
        return false;
    }

    return peer_has_short_uuid(session->np, short_uuid);
}

/* GAP connect failed or timed out, or the link died on the first exchange.
 * A rejected capability document is not a connection failure. */
static bool ble_link_failure(esp_err_t err)
{
    return err == ESP_FAIL || err == ESP_ERR_TIMEOUT || err == ESP_ERR_INVALID_STATE;
}

static esp_err_t connect_peer(app_provision_session_t *session)
{
    /* network_provisioner 2.0.1 waits for host sync during scan. The
     * selected-peer and reconnect paths need the wait before connecting. */
    for (int i = 0; i < 100; i++) {
        if (ble_hs_synced() && ble_hs_util_ensure_addr(0) == 0) {
            return network_provisioner_fetch_capabilities(session->np, session->peer_cfg);
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    return ESP_ERR_TIMEOUT;
}

/* Failed connects leave the NimBLE host unusable until it is torn down. */
static esp_err_t recreate_transport(app_provision_session_t *session)
{
    session->np = network_provisioner_create_ble();
    if (!session->np) {
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t app_provision_session_start(app_provision_session_t *session,
                                      const app_provision_session_start_args_t *args)
{
    if (!session || !args || (args->selected_peer && args->addr_filter)) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(session, 0, sizeof(*session));

    session->np = network_provisioner_create_ble();
    ESP_RETURN_ON_FALSE(session->np, ESP_FAIL, TAG, "create_ble");

    uint8_t filter_addr[6] = {0};
    const uint8_t *filter_ptr = NULL;
    if (args->addr_filter && args->addr_filter[0]) {
        if (!parse_ble_addr(args->addr_filter, filter_addr)) {
            ESP_LOGE(TAG, "Invalid --addr (expected AA:BB:CC:DD:EE:FF)");
            app_provision_session_stop(session);
            return ESP_ERR_INVALID_ARG;
        }
        filter_ptr = filter_addr;
    }

    uint32_t scan_ms = args->scan_timeout_ms ? args->scan_timeout_ms : 5000;
    esp_err_t err;
    if (args->selected_peer) {
        const app_provision_peer_t *peer = args->selected_peer;
        if (!parse_ble_addr(peer->addr, session->peer_addr)) {
            app_provision_session_stop(session);
            return ESP_ERR_INVALID_ARG;
        }
        session->peer_addr_type = peer->addr_type;
        snprintf(session->peer_name, sizeof(session->peer_name), "%s", peer->name);
        ESP_LOGI(TAG, "Connecting to selected peer %s (address type %u)", peer->name, peer->addr_type);
        err = ESP_OK;
    } else {
        err = ble_pick_device(session->np, args->name_filter, args->name_exact, filter_ptr,
                              scan_ms, session->peer_addr, &session->peer_addr_type,
                              session->peer_name, sizeof(session->peer_name));
    }
    if (err != ESP_OK) {
        app_provision_session_stop(session);
        return err;
    }

    err = network_provisioner_ble_connect_cfg(session->peer_addr, session->peer_addr_type,
                                              session->peer_cfg, sizeof(session->peer_cfg));
    if (err != ESP_OK) {
        app_provision_session_stop(session);
        return err;
    }

    err = connect_peer(session);
    for (int retry = 1; ble_link_failure(err) && retry <= BLE_CONNECT_RETRIES; retry++) {
        ESP_LOGW(TAG, "BLE connect failed (%s), retry %d/%d",
                 esp_err_to_name(err), retry, BLE_CONNECT_RETRIES);
        app_provision_host_notify("BLE connection failed, retrying...");
        /* peer_addr stays; stop() only drops the transport. */
        app_provision_session_stop(session);
        vTaskDelay(pdMS_TO_TICKS(1000));
        err = recreate_transport(session);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "BLE reconnect setup failed");
            return err;
        }
        err = connect_peer(session);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "fetch_capabilities: %s", esp_err_to_name(err));
        if (ble_link_failure(err)) {
            app_provision_host_notify("BLE connection failed");
        }
        app_provision_session_stop(session);
        return err;
    }
    session->session_open = true;

    const char *ver = NULL;
    err = network_provisioner_get_version(session->np, &ver);
    if (err != ESP_OK || !ver) {
        ESP_LOGE(TAG, "get_version failed");
        app_provision_session_stop(session);
        return err != ESP_OK ? err : ESP_FAIL;
    }
    strncpy(session->version_json, ver, sizeof(session->version_json) - 1);

    network_provisioner_get_capabilities(session->np, &session->prov_caps);
    parse_rmaker_caps(session->version_json, &session->rmaker_caps);
    ESP_LOGI(TAG, "rmaker caps: claim=%d ch_resp=%d",
             session->rmaker_caps.has_claim, session->rmaker_caps.has_ch_resp);

    err = register_rmaker_endpoints(session);
    if (err != ESP_OK) {
        app_provision_session_stop(session);
        return err;
    }

    err = configure_security(session->np, &session->prov_caps, args);
    if (err != ESP_OK) {
        app_provision_session_stop(session);
        return err;
    }

    err = network_provisioner_establish_security(session->np);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "establish_security: %s", esp_err_to_name(err));
        app_provision_session_stop(session);
        return err;
    }

    printf("Session established with '%s'\n", session->peer_name);
    return ESP_OK;
}

/* RainMaker advertisement payload is 12 bytes and starts with company id
 * 0xE5 0x02, app id "Nov". NimBLE's mfg_data includes that company id, so
 * the signature is at offset 0. A stack that prepends another company id
 * shifts it by 2; accept either. Device type is big-endian at +8. */
static bool parse_mfg_device_type(const uint8_t *data, size_t len,
                                  uint16_t *type, uint8_t *subtype)
{
    if (!data || !type || !subtype) {
        return false;
    }
    for (size_t off = 0; off + 12 <= len && off <= 4; off++) {
        if (data[off] == 0xe5 && data[off + 1] == 0x02 &&
                data[off + 2] == 'N' && data[off + 3] == 'o' && data[off + 4] == 'v') {
            *type = ((uint16_t)data[off + 8] << 8) | data[off + 9];
            *subtype = data[off + 10];
            return true;
        }
    }
    return false;
}

esp_err_t app_provision_ble_scan(const char *name_filter, uint32_t scan_timeout_ms,
                                 app_provision_peer_t *out, size_t cap, size_t *out_count)
{
    if (!out_count) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_count = 0;
    if (!out || cap == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    if (scan_timeout_ms == 0) {
        scan_timeout_ms = 5000;
    }

    network_provisioner_t *np = network_provisioner_create_ble();
    ESP_RETURN_ON_FALSE(np, ESP_FAIL, TAG, "create_ble");

    network_provisioner_ble_device_t *found = calloc(cap, sizeof(*found));
    if (!found) {
        network_provisioner_delete(np);
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "Scanning BLE (prefix '%s')...", name_filter ? name_filter : "");
    size_t count = 0;
    esp_err_t err = network_provisioner_ble_scan(np, scan_timeout_ms, name_filter, false,
                                                 NULL, found, cap, &count);
    if (err != ESP_OK) {
        free(found);
        network_provisioner_delete(np);
        return err;
    }

    for (size_t i = 0; i < count; i++) {
        app_provision_peer_t *peer = &out[i];
        memset(peer, 0, sizeof(*peer));
        strncpy(peer->name, found[i].name, sizeof(peer->name) - 1);
        snprintf(peer->addr, sizeof(peer->addr), "%02x:%02x:%02x:%02x:%02x:%02x",
                 found[i].addr[0], found[i].addr[1], found[i].addr[2],
                 found[i].addr[3], found[i].addr[4], found[i].addr[5]);
        peer->addr_type = found[i].addr_type;
        if (parse_mfg_device_type(found[i].mfg_data, found[i].mfg_data_len,
                                  &peer->device_type, &peer->device_subtype)) {
            peer->has_device_type = true;
        }
        ESP_LOGI(TAG, "peer %s type=%s 0x%04x",
                 peer->name[0] ? peer->name : peer->addr,
                 peer->has_device_type ? "yes" : "no",
                 peer->has_device_type ? peer->device_type : 0);
    }

    *out_count = count;
    free(found);
    network_provisioner_delete(np);
    return ESP_OK;
}
