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
#include <esp_wifi.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "provision_host.h"
#include "provision_wifi.h"

static const char *TAG = "app_prov_wifi";

#define WIFI_SCAN_LIST_MAX 32
#define WIFI_SCAN_BATCH    8

static const char *auth_mode_str(int auth)
{
    switch (auth) {
    case WIFI_AUTH_OPEN:
        return "OPEN";
    case WIFI_AUTH_WEP:
        return "WEP";
    case WIFI_AUTH_WPA_PSK:
        return "WPA";
    case WIFI_AUTH_WPA2_PSK:
        return "WPA2";
    case WIFI_AUTH_WPA_WPA2_PSK:
        return "WPA/WPA2";
    case WIFI_AUTH_WPA3_PSK:
        return "WPA3";
    case WIFI_AUTH_WPA2_WPA3_PSK:
        return "WPA2/WPA3";
    default:
        return "OTHER";
    }
}

static esp_err_t scan_and_fetch(network_provisioner_t *np,
                                network_provisioner_wifi_ap_t **out_aps,
                                int *out_listed)
{
    *out_aps = NULL;
    *out_listed = 0;

    ESP_LOGI(TAG, "Starting Wi-Fi scan on peer...");
    esp_err_t err = network_provisioner_wifi_scan_start(np, true, false, 0, 120);
    if (err != ESP_OK) {
        return err;
    }

    bool finished = false;
    uint32_t result_count = 0;
    for (int i = 0; i < 60; i++) {
        err = network_provisioner_wifi_scan_status(np, &finished, &result_count);
        if (err != ESP_OK) {
            return err;
        }
        if (finished) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(500));
    }
    if (!finished) {
        return ESP_ERR_TIMEOUT;
    }
    if (result_count == 0) {
        return ESP_ERR_NOT_FOUND;
    }
    if (result_count > WIFI_SCAN_LIST_MAX) {
        result_count = WIFI_SCAN_LIST_MAX;
    }

    network_provisioner_wifi_ap_t *aps = calloc(result_count, sizeof(*aps));
    ESP_RETURN_ON_FALSE(aps, ESP_ERR_NO_MEM, TAG, "ap list");

    uint32_t got = 0;
    while (got < result_count) {
        uint32_t batch = result_count - got;
        if (batch > WIFI_SCAN_BATCH) {
            batch = WIFI_SCAN_BATCH;
        }
        uint32_t n = 0;
        err = network_provisioner_wifi_scan_result(np, got, batch, &aps[got], &n);
        if (err != ESP_OK) {
            free(aps);
            return err;
        }
        if (n == 0) {
            break;
        }
        got += n;
    }

    int listed = 0;
    for (uint32_t i = 0; i < got; i++) {
        if (aps[i].ssid_len == 0) {
            continue;
        }
        if ((uint32_t)listed != i) {
            aps[listed] = aps[i];
        }
        listed++;
    }
    if (listed == 0) {
        free(aps);
        return ESP_ERR_NOT_FOUND;
    }

    *out_aps = aps;
    *out_listed = listed;
    return ESP_OK;
}

static bool try_get_controller_sta(wifi_ap_record_t *ap_info, wifi_config_t *wifi_cfg)
{
    if (!ap_info || !wifi_cfg) {
        return false;
    }
    memset(ap_info, 0, sizeof(*ap_info));
    memset(wifi_cfg, 0, sizeof(*wifi_cfg));
    if (esp_wifi_sta_get_ap_info(ap_info) != ESP_OK || ap_info->ssid[0] == '\0') {
        return false;
    }
    if (esp_wifi_get_config(WIFI_IF_STA, wifi_cfg) != ESP_OK) {
        return false;
    }
    return true;
}

static esp_err_t fill_sel_from_controller_sta(app_provision_wifi_selection_t *out_sel,
                                              const wifi_ap_record_t *ap_info,
                                              const wifi_config_t *wifi_cfg)
{
    size_t ssid_len = strnlen((const char *)ap_info->ssid, sizeof(ap_info->ssid));
    memcpy(out_sel->ssid, ap_info->ssid, ssid_len);
    out_sel->ssid_len = (uint8_t)ssid_len;
    /* Do not pin BSSID: peer may join a different AP of the same SSID. */
    out_sel->has_bssid = false;
    out_sel->channel = (int32_t)ap_info->primary;
    out_sel->auth_mode = ap_info->authmode;

    size_t pass_len = strnlen((const char *)wifi_cfg->sta.password, sizeof(wifi_cfg->sta.password));
    if (pass_len >= sizeof(out_sel->password)) {
        pass_len = sizeof(out_sel->password) - 1;
    }
    memcpy(out_sel->password, wifi_cfg->sta.password, pass_len);
    out_sel->password[pass_len] = '\0';

    printf("Selected SSID: %s (controller's current AP)\n", (const char *)out_sel->ssid);
    if (out_sel->auth_mode != WIFI_AUTH_OPEN && out_sel->password[0] == '\0') {
        ESP_RETURN_ON_ERROR(app_provision_host_read_secret(
                                "Enter Wi-Fi password (Enter=empty): ",
                                out_sel->password, sizeof(out_sel->password), NULL, true),
                            TAG, "password");
    }
    return ESP_OK;
}

esp_err_t app_provision_wifi_select(app_provision_session_t *session,
                                    app_provision_wifi_selection_t *out_sel,
                                    bool use_controller_wifi)
{
    if (!session || !session->np || !out_sel) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out_sel, 0, sizeof(*out_sel));

    wifi_ap_record_t ap_info = {0};
    wifi_config_t wifi_cfg = {0};
    if (try_get_controller_sta(&ap_info, &wifi_cfg)) {
        printf("\nController is connected to Wi-Fi: %s\n", (const char *)ap_info.ssid);
        if (use_controller_wifi) {
            return fill_sel_from_controller_sta(out_sel, &ap_info, &wifi_cfg);
        }
        char yn[8] = {0};
        esp_err_t yn_err = app_provision_host_read_line(
                               "Provision peer to this AP? [Y/n]: ",
                               yn, sizeof(yn), "Y", true, true);
        if (yn_err != ESP_OK) {
            return yn_err;
        }
        if (yn[0] != 'n' && yn[0] != 'N') {
            return fill_sel_from_controller_sta(out_sel, &ap_info, &wifi_cfg);
        }
        printf("Scanning peer Wi-Fi instead...\n");
    } else if (use_controller_wifi) {
        ESP_LOGE(TAG, "Controller is not connected to Wi-Fi");
        return ESP_ERR_INVALID_STATE;
    }

    if (!session->prov_caps.wifi_scan) {
        ESP_LOGE(TAG, "Peer does not support Wi-Fi scan");
        return ESP_ERR_NOT_SUPPORTED;
    }

    network_provisioner_wifi_ap_t *aps = NULL;
    int listed = 0;
    bool selected = false;

    while (!selected) {
        free(aps);
        aps = NULL;
        listed = 0;

        esp_err_t err = scan_and_fetch(session->np, &aps, &listed);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Wi-Fi scan failed: %s", esp_err_to_name(err));
            return err;
        }

        printf("\n=== Wi-Fi APs seen by peer (%d) ===\n", listed);
        printf("  r) rescan\n");
        for (int i = 0; i < listed; i++) {
            char ssid_z[33] = {0};
            memcpy(ssid_z, aps[i].ssid, aps[i].ssid_len);
            printf("  %d) %-32s  rssi=%d  ch=%lu  auth=%s\n",
                   i + 1, ssid_z, (int)aps[i].rssi,
                   (unsigned long)aps[i].channel, auth_mode_str(aps[i].auth_mode));
        }

        char choice_buf[8] = {0};
        err = app_provision_host_read_line("Select AP number (or r to rescan, 0=cancel): ",
                                              choice_buf, sizeof(choice_buf), NULL, false, true);
        if (err != ESP_OK) {
            free(aps);
            return err;
        }
        if (choice_buf[0] == 'r' || choice_buf[0] == 'R') {
            continue;
        }
        int choice = atoi(choice_buf);
        if (choice <= 0 || choice > listed) {
            free(aps);
            return ESP_ERR_INVALID_ARG;
        }

        network_provisioner_wifi_ap_t *sel = &aps[choice - 1];
        memcpy(out_sel->ssid, sel->ssid, sel->ssid_len);
        out_sel->ssid_len = sel->ssid_len;
        memcpy(out_sel->bssid, sel->bssid, 6);
        static const uint8_t zero_bssid[6] = {0};
        out_sel->has_bssid = memcmp(sel->bssid, zero_bssid, 6) != 0;
        out_sel->channel = (int32_t)sel->channel;
        out_sel->auth_mode = sel->auth_mode;
        selected = true;
    }
    free(aps);

    char ssid_z[33] = {0};
    memcpy(ssid_z, out_sel->ssid, out_sel->ssid_len);
    printf("Selected SSID: %s\n", ssid_z);

    if (out_sel->auth_mode != WIFI_AUTH_OPEN) {
        ESP_RETURN_ON_ERROR(app_provision_host_read_secret(
                                "Enter Wi-Fi password (Enter=empty): ",
                                out_sel->password, sizeof(out_sel->password), NULL, true),
                            TAG, "password");
    }
    return ESP_OK;
}

esp_err_t app_provision_wifi_apply(app_provision_session_t *session,
                                   const app_provision_wifi_selection_t *sel,
                                   network_provisioner_wifi_status_t *out_status)
{
    if (!session || !session->np || !sel) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!session->prov_caps.wifi_prov) {
        return ESP_ERR_NOT_SUPPORTED;
    }

    network_provisioner_wifi_creds_t creds = {
        .ssid = sel->ssid,
        .ssid_len = sel->ssid_len,
        .passphrase = (const uint8_t *)sel->password,
        .passphrase_len = strlen(sel->password),
        .bssid = sel->has_bssid ? sel->bssid : NULL,
        .channel = sel->channel,
        .poll_timeout_ms = 60000,
        .poll_interval_ms = 1000,
    };
    network_provisioner_wifi_status_t st = {0};
    esp_err_t err = network_provisioner_provision_wifi(session->np, &creds, &st);
    if (out_status) {
        *out_status = st;
    }
    ESP_LOGI(TAG, "provision_wifi -> %s state=%d ip=%s",
             esp_err_to_name(err), st.state, st.ip4_addr);
    return err;
}
