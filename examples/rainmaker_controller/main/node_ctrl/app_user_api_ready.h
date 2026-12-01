/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Ensure RainMaker User API is initialized (refresh token + base URL).
 * Shared by CLI, provision, and future UI code paths.
 */
esp_err_t app_user_api_ensure_ready(void);

#ifdef __cplusplus
}
#endif
