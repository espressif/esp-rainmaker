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

/** Low-level UART console helpers used by the console provision host. */
int app_provision_console_read_int(const char *prompt);
esp_err_t app_provision_console_read_line(const char *prompt, char *buf, size_t buf_len,
                                          const char *default_val, bool allow_empty, bool echo);
esp_err_t app_provision_console_read_secret(const char *prompt, char *buf, size_t buf_len,
                                            const char *default_val, bool allow_empty);

#ifdef __cplusplus
}
#endif
