/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdio.h>
#include <string.h>

#include <esp_log.h>

#include "provision_host.h"

static const char *TAG = "prov_host";
static _Thread_local app_provision_host_t s_host;
static _Thread_local bool s_host_set;

void app_provision_host_set(const app_provision_host_t *host)
{
    if (!host) {
        s_host_set = false;
        memset(&s_host, 0, sizeof(s_host));
        return;
    }
    s_host = *host;
    s_host_set = true;
}

const app_provision_host_t *app_provision_host_get(void)
{
    return s_host_set ? &s_host : NULL;
}

int app_provision_host_read_int(const char *prompt)
{
    if (!s_host_set || !s_host.read_int) {
        ESP_LOGE(TAG, "provision host read_int not set");
        return -1;
    }
    return s_host.read_int(prompt, s_host.ctx);
}

esp_err_t app_provision_host_read_line(const char *prompt, char *buf, size_t buf_len,
                                       const char *default_val, bool allow_empty, bool echo)
{
    if (!s_host_set || !s_host.read_line) {
        ESP_LOGE(TAG, "provision host read_line not set");
        return ESP_ERR_INVALID_STATE;
    }
    return s_host.read_line(prompt, buf, buf_len, default_val, allow_empty, echo, s_host.ctx);
}

esp_err_t app_provision_host_read_secret(const char *prompt, char *buf, size_t buf_len,
                                         const char *default_val, bool allow_empty)
{
    if (!s_host_set || !s_host.read_secret) {
        ESP_LOGE(TAG, "provision host read_secret not set");
        return ESP_ERR_INVALID_STATE;
    }
    return s_host.read_secret(prompt, buf, buf_len, default_val, allow_empty, s_host.ctx);
}

void app_provision_host_notify(const char *msg)
{
    if (!msg) {
        return;
    }
    if (s_host_set && s_host.notify) {
        s_host.notify(msg, s_host.ctx);
    } else {
        printf("%s\n", msg);
    }
}
