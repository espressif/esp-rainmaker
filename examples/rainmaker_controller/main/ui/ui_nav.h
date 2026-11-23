/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Navigation helpers shared across screens.
 *
 * The example used to call lv_screen_load_anim(scr, NONE, 0, 0, true)
 * directly from every ui_show_*() — auto_del=true means the previous
 * screen is destroyed on every navigation. That's fine for memory but
 * forces every Back / Reload / Settings tap to rebuild the destination
 * screen's whole object tree from scratch, blocking the LVGL task long
 * enough to be perceived as a click latency.
 *
 * With CONFIG_EXAMPLE_RM_UI_PERSIST_SCREENS enabled, the Home /
 * Devices / Settings screens mark themselves persistent at build time
 * and reuse the same lv_obj_t * on subsequent ui_show_*() calls. The
 * other screens (Scenes / device-detail / scene-detail / splash) stay
 * transient. ui_nav_load() picks auto_del based on the *current*
 * screen's persistence so transient screens still get cleaned up
 * automatically while persistent ones survive.
 *
 * With the option disabled this collapses to the legacy
 * lv_screen_load_anim(... auto_del=true) — every screen rebuilds.
 */

#pragma once

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Mark a screen as persistent. Call once, on the root screen
 *        object, in the screen's build function. With the persist
 *        Kconfig disabled this is a no-op.
 */
void ui_nav_mark_persistent(lv_obj_t *scr);

/**
 * @brief Load a screen with the auto_del decision computed from the
 *        current screen's persistence. Drop-in replacement for
 *        `lv_screen_load_anim(scr, LV_SCR_LOAD_ANIM_NONE, 0, 0, true)`.
 *
 *        No-op when `new_scr` is already the active screen — protects
 *        against re-entrant ui_show_*() calls (e.g. settings-back
 *        registering ui_show_X which is the screen we're already on).
 */
void ui_nav_load(lv_obj_t *new_scr);

#ifdef __cplusplus
}
#endif
