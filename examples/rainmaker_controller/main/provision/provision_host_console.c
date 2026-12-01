/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <esp_err.h>

#include "provision_host.h"
#include "provision_host_console.h"

int app_provision_console_read_int(const char *prompt)
{
    char line[32];
    for (;;) {
        if (app_provision_console_read_line(prompt, line, sizeof(line), NULL, false, true) != ESP_OK) {
            return -1;
        }
        char *end = NULL;
        long v = strtol(line, &end, 10);
        if (end != line && (*end == '\0' || isspace((unsigned char)*end))) {
            return (int)v;
        }
        printf("Invalid number, try again\n");
    }
}

esp_err_t app_provision_console_read_line(const char *prompt, char *buf, size_t buf_len,
                                          const char *default_val, bool allow_empty, bool echo)
{
    if (!buf || buf_len < 2) {
        return ESP_ERR_INVALID_ARG;
    }
    if (prompt) {
        printf("%s", prompt);
        fflush(stdout);
    }

    size_t n = 0;
    buf[0] = '\0';
    for (;;) {
        int c = getchar();
        if (c == EOF) {
            return ESP_FAIL;
        }
        if (c == '\r') {
            continue;
        }
        if (c == '\n') {
            printf("\n");
            break;
        }
        if (c == 0x7f || c == '\b') {
            if (n > 0) {
                n--;
                buf[n] = '\0';
                if (echo) {
                    printf("\b \b");
                    fflush(stdout);
                }
            }
            continue;
        }
        if (n + 1 >= buf_len) {
            continue;
        }
        buf[n++] = (char)c;
        buf[n] = '\0';
        if (echo) {
            putchar(c);
        } else {
            putchar('*');
        }
        fflush(stdout);
    }

    if (n == 0) {
        if (default_val) {
            strncpy(buf, default_val, buf_len - 1);
            buf[buf_len - 1] = '\0';
            return ESP_OK;
        }
        if (allow_empty) {
            return ESP_OK;
        }
        return ESP_ERR_INVALID_RESPONSE;
    }
    return ESP_OK;
}

esp_err_t app_provision_console_read_secret(const char *prompt, char *buf, size_t buf_len,
                                            const char *default_val, bool allow_empty)
{
    return app_provision_console_read_line(prompt, buf, buf_len, default_val, allow_empty, false);
}

static int console_read_int(const char *prompt, void *ctx)
{
    (void)ctx;
    return app_provision_console_read_int(prompt);
}

static esp_err_t console_read_line(const char *prompt, char *buf, size_t buf_len,
                                   const char *default_val, bool allow_empty, bool echo, void *ctx)
{
    (void)ctx;
    return app_provision_console_read_line(prompt, buf, buf_len, default_val, allow_empty, echo);
}

static esp_err_t console_read_secret(const char *prompt, char *buf, size_t buf_len,
                                     const char *default_val, bool allow_empty, void *ctx)
{
    (void)ctx;
    return app_provision_console_read_secret(prompt, buf, buf_len, default_val, allow_empty);
}

static void console_notify(const char *msg, void *ctx)
{
    (void)ctx;
    if (msg) {
        printf("%s\n", msg);
    }
}

void app_provision_host_console_register(void)
{
    static const app_provision_host_t host = {
        .read_int = console_read_int,
        .read_line = console_read_line,
        .read_secret = console_read_secret,
        .notify = console_notify,
        .ctx = NULL,
    };
    app_provision_host_set(&host);
}
