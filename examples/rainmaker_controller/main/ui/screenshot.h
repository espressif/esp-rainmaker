/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Screen capture to SD card.
 *
 * Mounts the Tab5 microSD on /sdcard at init time and provides a
 * one-shot capture entry point that snapshots the active LVGL screen.
 * On ESP32-P4 (hardware JPEG) the file is a baseline JPEG (.jpg);
 * on other targets a 24-bit BMP (.bmp) is written instead.
 * Used to grab clean frames for docs / user-guide work. */

#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Mount the SD card and verify the volume is writable.
 *        Idempotent; logs a warning if the SD slot is empty or the card
 *        cannot be mounted (capture becomes a no-op).
 */
void ui_screenshot_init(void);

/**
 * @brief Snapshot the active LVGL screen to /sdcard/scr_*.{jpg|bmp}.
 *        Intended to run on the LVGL task; encoding + write can take
 *        noticeable time for a full-panel capture.
 */
void ui_screenshot_capture(void);

/**
 * @brief True once the SD card mount + write-probe at init time
 *        succeeded. Callers can use this to gate UI affordances
 *        (e.g. only attach the banner-tap handler when there's an SD
 *        card to write to) so users without a card aren't surprised
 *        by an inert-looking tap target.
 */
bool ui_screenshot_is_ready(void);

/**
 * @brief Schedule a capture to fire after `delay_ms`. Lets the user
 *        trigger the screenshot from one screen (e.g. a Settings
 *        button) and then navigate elsewhere — even opening a modal
 *        that would otherwise swallow the banner-tap trigger — before
 *        the snapshot lands.
 *
 *        A live countdown toast appears for the duration. Tapping
 *        the banner during the countdown is harmless (the immediate
 *        capture path runs as usual); back-to-back schedules cancel
 *        the previous one.
 *
 *        No-op when ui_screenshot_is_ready() is false.
 *
 * @param delay_ms Delay before capture, in milliseconds. Values
 *                 below 500 ms are clamped up so the countdown is
 *                 actually visible; >10 s is clamped down.
 */
void ui_screenshot_schedule(uint32_t delay_ms);

/**
 * @brief Register a `screenshot` REPL command on the active console.
 *
 *        Solves two cases the touch triggers can't cover: modals that
 *        load asynchronously (e.g. the home/room picker fetches data
 *        from the cloud, which may exceed the 10 s schedule cap), and
 *        the tap-to-wake hint screen (tapping the screen wakes it,
 *        defeating the trigger). The REPL has no such coupling — type
 *        the command over UART, walk to the device, watch the capture
 *        fire on its own.
 *
 *        Usage: `screenshot [delay_ms]`. With no argument, defaults to
 *        a short delay so the user can shift focus to the screen.
 *
 * @return ESP_OK on success, or the underlying esp_console error.
 */
esp_err_t ui_screenshot_register_console_commands(void);

#ifdef __cplusplus
}
#endif
