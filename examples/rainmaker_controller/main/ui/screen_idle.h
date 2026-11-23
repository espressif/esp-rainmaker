/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Screen idle / tap-to-wake.
 *
 * After `timeout_s` seconds with no touch activity, fades the backlight
 * off and parks an invisible top-layer overlay. The next tap on the
 * overlay restores the user's saved brightness and removes the overlay.
 * The first wake tap is "swallowed" — it doesn't activate any UI widget
 * underneath, so the user doesn't accidentally toggle a device tile.
 *
 * Setting the timeout to 0 disables the feature (always-on). */

#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/** @brief One-time init: load saved timeout from NVS and start the
 *         LVGL idle-watch timer. Default: 60 s (1 min) — energy-efficient
 *         out of the box; users can disable from Settings if they want
 *         the screen always on (e.g. wall-mounted controllers). */
void screen_idle_init(void);

/** @brief Current timeout in seconds. 0 = off (always on). */
uint32_t screen_idle_get_timeout(void);

/** @brief Persist + apply. If `seconds` is 0 and the screen is currently
 *         asleep, wakes it immediately. */
void screen_idle_set_timeout(uint32_t seconds);

/** @brief Pause the idle countdown. The screen stays awake until release. */
void screen_idle_hold(void);

/** @brief Resume the countdown from this moment. Call when the operation
 *         that held the screen has succeeded or failed. */
void screen_idle_release(void);

#ifdef __cplusplus
}
#endif
