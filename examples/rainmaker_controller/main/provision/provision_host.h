/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Host I/O for provision flows (CLI today, UI later).
 *
 * Application logic never talks to the console/display directly; the active
 * host implementation supplies prompts, secrets, and status messages.
 */
typedef struct {
    int (*read_int)(const char *prompt, void *ctx);
    esp_err_t (*read_line)(const char *prompt, char *buf, size_t buf_len,
                           const char *default_val, bool allow_empty, bool echo, void *ctx);
    esp_err_t (*read_secret)(const char *prompt, char *buf, size_t buf_len,
                             const char *default_val, bool allow_empty, void *ctx);
    /** Optional status / progress line for the operator (may be NULL). */
    void (*notify)(const char *msg, void *ctx);
    void *ctx;
} app_provision_host_t;

/** Install the host for the calling task. */
void app_provision_host_set(const app_provision_host_t *host);

/** Calling task's host, or NULL if unset. */
const app_provision_host_t *app_provision_host_get(void);

int app_provision_host_read_int(const char *prompt);
esp_err_t app_provision_host_read_line(const char *prompt, char *buf, size_t buf_len,
                                       const char *default_val, bool allow_empty, bool echo);
esp_err_t app_provision_host_read_secret(const char *prompt, char *buf, size_t buf_len,
                                         const char *default_val, bool allow_empty);
void app_provision_host_notify(const char *msg);

/** Register the UART/console host implementation. */
void app_provision_host_console_register(void);

#ifdef __cplusplus
}
#endif
