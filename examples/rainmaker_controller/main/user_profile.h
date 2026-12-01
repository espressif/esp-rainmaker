/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* User-profile cache.
 *
 * Calls GET /v1/user as a pre-fetch step on rmaker_data's worker task —
 * intentionally piggy-backing on the same task that does the node fetch
 * because hosted/lwIP on Tab5 hangs the next TLS handshake when HTTPS
 * calls alternate between FreeRTOS tasks. Side benefit: triggers the
 * access-token login round-trip in the background so the subsequent
 * /v1/user/nodes fetch (with the same cached token) doesn't pay the
 * login latency. The profile data (name, picture URL) can be displayed
 * by any UI consumer that calls user_profile_get().
 */

#pragma once

#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    const char *user_id;
    const char *user_name;     /* email or phone */
    const char *name;          /* display name */
    const char *picture_url;
    bool        valid;         /* true once at least one fetch has succeeded */
} user_profile_snapshot_t;

/** @brief Subscriber callback for profile updates. Fires from rmaker_data's
 *         worker task; UI consumers must marshal to their own task. */
typedef void (*user_profile_change_cb_t)(void *user_data);

/** @brief One-time init. Registers a pre-fetch hook with rmaker_data.
 *         Call AFTER rmaker_data_init() so the hook is in place before
 *         the worker processes its first refresh. Idempotent. */
void user_profile_init(void);

/** @brief Snapshot the current profile. Pointers remain valid until the
 *         next refresh — copy if you need them for longer. */
void user_profile_get(user_profile_snapshot_t *out);

/** @brief Register a single subscriber. Pass NULL to unregister. */
void user_profile_subscribe(user_profile_change_cb_t cb, void *user_data);

#ifdef __cplusplus
}
#endif
