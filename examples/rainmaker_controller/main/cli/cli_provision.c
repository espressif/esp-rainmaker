/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 *
 * Thin UART CLI adapter around app_provision_* — no business logic here.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include <argtable3/argtable3.h>
#include <cJSON.h>
#include <esp_console.h>
#include <esp_log.h>
#include <sdkconfig.h>

#include "app_provision.h"
#include "cli_provision.h"
#include "provision_host.h"
#include "provision_host_console.h"

static const char *TAG = "cli_provision";

#define QR_JSON_MAX 384

static char s_qr_name[32];
static char s_qr_username[64];
static char s_qr_pop[64];
static bool s_qr_has_username;
static bool s_qr_has_pop;

static bool json_copy_str(const cJSON *root, const char *key, char *out, size_t out_len)
{
    const cJSON *j = cJSON_GetObjectItem(root, key);
    if (!cJSON_IsString(j) || !j->valuestring || !j->valuestring[0]) {
        return false;
    }
    strncpy(out, j->valuestring, out_len - 1);
    out[out_len - 1] = '\0';
    return true;
}

static const char *normalize_qr_json(const char *in, char *scratch, size_t scratch_len)
{
    if (!in || !in[0] || !scratch || scratch_len < 2) {
        return in;
    }
    size_t len = strlen(in);
    char q = 0;
    if ((in[0] == '\'' || in[0] == '"') && len >= 2 && in[len - 1] == in[0]) {
        q = in[0];
    }
    if (!q) {
        return in;
    }
    size_t copy = len - 2;
    if (copy >= scratch_len) {
        copy = scratch_len - 1;
    }
    memcpy(scratch, in + 1, copy);
    scratch[copy] = '\0';
    return scratch;
}

static esp_err_t parse_provision_qr(const char *json)
{
    cJSON *root = cJSON_Parse(json);
    if (!root) {
        ESP_LOGE(TAG, "Invalid QR JSON");
        return ESP_ERR_INVALID_ARG;
    }

    const cJSON *transport = cJSON_GetObjectItem(root, "transport");
    if (!cJSON_IsString(transport) || !transport->valuestring ||
            strcasecmp(transport->valuestring, "ble") != 0) {
        ESP_LOGE(TAG, "QR transport must be ble");
        cJSON_Delete(root);
        return ESP_ERR_NOT_SUPPORTED;
    }

    s_qr_has_username = false;
    s_qr_has_pop = false;
    s_qr_name[0] = s_qr_username[0] = s_qr_pop[0] = '\0';

    if (!json_copy_str(root, "name", s_qr_name, sizeof(s_qr_name))) {
        ESP_LOGE(TAG, "QR missing name");
        cJSON_Delete(root);
        return ESP_ERR_INVALID_ARG;
    }
    s_qr_has_username = json_copy_str(root, "username", s_qr_username, sizeof(s_qr_username));
    s_qr_has_pop = json_copy_str(root, "pop", s_qr_pop, sizeof(s_qr_pop));
    cJSON_Delete(root);

    if (s_qr_has_username && s_qr_has_pop) {
        printf("QR: name=%s  creds=Sec2 (username+pop)\n", s_qr_name);
    } else if (s_qr_has_pop) {
        printf("QR: name=%s  creds=Sec1 (pop, no username)\n", s_qr_name);
    } else {
        printf("QR: name=%s  creds=Sec0/Sec1 no_pop (no pop)\n", s_qr_name);
    }
    return ESP_OK;
}

static struct {
    struct arg_str *qrcode;
    struct arg_str *prefix;
    struct arg_str *addr;
    struct arg_int *timeout_ms;
    struct arg_str *pop;
    struct arg_lit *scan;
    struct arg_end *end;
} provision_args;

static int provision_command_handler(int argc, char **argv)
{
    int nerrors = arg_parse(argc, argv, (void **)&provision_args);
    if (nerrors != 0) {
        arg_print_errors(stderr, provision_args.end, argv[0]);
        return 1;
    }

    const char *addr = provision_args.addr->count > 0 ? provision_args.addr->sval[0] : NULL;
    if (provision_args.timeout_ms->count && provision_args.timeout_ms->ival[0] <= 0) {
        ESP_LOGE(TAG, "Scan timeout must be positive");
        return 1;
    }
    uint32_t timeout_ms = provision_args.timeout_ms->count > 0 ?
                          (uint32_t)provision_args.timeout_ms->ival[0] : 0;
    if (timeout_ms == 0) {
        timeout_ms = CONFIG_EXAMPLE_RM_PROVISION_SCAN_TIMEOUT_MS;
    }
    const char *cli_pop = provision_args.pop->count > 0 ? provision_args.pop->sval[0] : NULL;
    const char *prefix = provision_args.prefix->count > 0 ?
                         provision_args.prefix->sval[0] : CONFIG_EXAMPLE_RM_PROVISION_NAME_PREFIX;
    if (provision_args.scan->count) {
        if (addr || cli_pop || provision_args.qrcode->count) {
            ESP_LOGE(TAG, "--scan accepts --prefix and --timeout_ms");
            return 1;
        }
        app_provision_peer_t peers[APP_PROVISION_SCAN_MAX];
        size_t count;
        esp_err_t err = app_provision_scan(prefix, timeout_ms, peers, APP_PROVISION_SCAN_MAX, &count);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Scan failed: %s", esp_err_to_name(err));
            return 1;
        }
        for (size_t i = 0; i < count; i++) {
            printf("%s %s (address type %u)\n", peers[i].name, peers[i].addr, peers[i].addr_type);
        }
        printf("BLE scan complete: %zu peer(s)\n", count);
        return 0;
    }

    app_provision_host_console_register();

    char qr_line[QR_JSON_MAX];
    char qr_strip[QR_JSON_MAX];
    bool have_qr = false;

    if (provision_args.qrcode->count > 0) {
        const char *qr_in = provision_args.qrcode->sval[0];
        if (qr_in && strcmp(qr_in, "-") == 0) {
            if (app_provision_console_read_line("Paste QR JSON: ", qr_line, sizeof(qr_line),
                                                NULL, false, true) != ESP_OK) {
                return 1;
            }
            qr_in = qr_line;
        }
        qr_in = normalize_qr_json(qr_in, qr_strip, sizeof(qr_strip));
        if (parse_provision_qr(qr_in) != ESP_OK) {
            return 1;
        }
        have_qr = true;
    }

    app_provision_params_t params = {
        .addr_filter = addr,
        .scan_timeout_ms = timeout_ms,
        .no_prompt = have_qr,
    };

    if (have_qr) {
        params.name_filter = s_qr_name;
        params.name_exact = true;
        params.username = s_qr_has_username ? s_qr_username : NULL;
        params.pop = cli_pop ? cli_pop : (s_qr_has_pop ? s_qr_pop : NULL);
    } else {
        params.name_filter = prefix;
        params.name_exact = false;
        params.pop = cli_pop;
        params.username = NULL;
    }

    app_provision_result_t result = {0};
    esp_err_t err = app_provision_run(&params, &result);
    free(result.node_id);
    return err == ESP_OK ? 0 : 1;
}

void app_cli_provision_register(void)
{
    provision_args.qrcode = arg_str0(NULL, "qrcode", "<json>",
                                     "Provisioning QR JSON (transport=ble). Use '-' to paste a line");
    provision_args.prefix = arg_str0(NULL, "prefix", "<name>", "BLE name prefix filter");
    provision_args.addr = arg_str0(NULL, "addr", "<AA:BB:...>", "Exact BLE address");
    provision_args.timeout_ms = arg_int0(NULL, "timeout_ms", "<ms>", "BLE scan timeout");
    provision_args.pop = arg_str0(NULL, "pop", "<pop>", "Sec1 PoP / Sec2 password");
    provision_args.scan = arg_lit0(NULL, "scan", "Scan without connecting");
    provision_args.end = arg_end(7);

    const esp_console_cmd_t cmd = {
        .command = "provision",
        .help = "BLE-provision another RainMaker device (Assisted Claim + bind + Wi-Fi).\n"
                "  provision --scan [--prefix PROV_] [--timeout_ms 5000]\n"
                "  provision --qrcode \"{\\\"ver\\\":\\\"v1\\\",\\\"name\\\":\\\"PROV_xxxx\\\",\\\"username\\\":\\\"wifiprov\\\",\\\"pop\\\":\\\"...\\\",\\\"transport\\\":\\\"ble\\\"}\"\n"
                "  provision --qrcode -   (then paste QR JSON)\n"
                "  provision [--prefix PROV_] [--addr AA:BB:...] [--timeout_ms 5000] [--pop POP]",
        .hint = NULL,
        .func = &provision_command_handler,
        .argtable = &provision_args,
    };
    ESP_ERROR_CHECK(esp_console_cmd_register(&cmd));
    ESP_LOGI(TAG, "Registered provision CLI");
}
