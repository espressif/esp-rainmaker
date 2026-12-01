/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Automatic RainMaker User-API client initialisation on auth-token events.
 *
 * The headless rainmaker_controller example lazy-inits the User-API client
 * on the first REPL command (rmaker_user_api_console_commands does the
 * handshake inline). UI-driven controllers can't rely on a triggering REPL
 * command — they want the client ready as soon as a token is available so
 * a node cache can warm up before a screen opens.
 *
 * rmaker_user_api_auto_init_register() registers an event handler for
 * RMAKER_AUTH_SERVICE_EVENT_TOKEN_RECEIVED and calls
 * rainmaker_cli_handler_init() with the new token + base URL each time
 * one is received. Idempotent — safe to call once at startup.
 *
 * Requires CONFIG_ENABLE_RM_USER_HELPER_API.
 */

#pragma once

#include <esp_err.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Register an auth-event handler that auto-inits the User-API client.
 *
 * On every RMAKER_AUTH_SERVICE_EVENT_TOKEN_RECEIVED, fetches the latest
 * refresh token + base URL from the auth service and calls
 * rainmaker_cli_handler_init(). Safe to call from anywhere after
 * esp_event_loop_create_default(); idempotent across repeat calls.
 *
 * @return ESP_OK on success, error code otherwise.
 */
esp_err_t rmaker_user_api_auto_init_register(void);

/**
 * @brief Lazily initialise the User-API client from the auth service's
 *        cached refresh token (NVS), if not already initialised.
 *
 * Idempotent — safe to call from multiple modules. The auth-event-driven
 * path covers fresh-token-from-cloud receives; this covers the cached-
 * token-on-boot path where the event won't fire. Both paths share the
 * same initialised state so they can't double-init the User-API client.
 *
 * @return ESP_OK if already initialised or just initialised successfully,
 *         ESP_ERR_NOT_FOUND if no refresh token is cached yet,
 *         other error codes on init failure.
 */
esp_err_t rmaker_user_api_ensure_initialized(void);

#ifdef __cplusplus
}
#endif
