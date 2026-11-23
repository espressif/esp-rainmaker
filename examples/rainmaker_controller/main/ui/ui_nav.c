/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "ui_nav.h"

#include "sdkconfig.h"

/* Tag value stored in the screen's user_data slot. Address of a static
 * makes it unique without colliding with any other use of user_data on
 * screen objects (none today, but cheap insurance). */
static const char persist_tag_storage;
#define PERSIST_TAG ((void *)&persist_tag_storage)

void ui_nav_mark_persistent(lv_obj_t *scr)
{
#if CONFIG_EXAMPLE_RM_UI_PERSIST_SCREENS
    if (scr) lv_obj_set_user_data(scr, PERSIST_TAG);
#else
    (void)scr;
#endif
}

void ui_nav_load(lv_obj_t *new_scr)
{
    if (!new_scr) return;

    lv_obj_t *cur = lv_screen_active();
    if (cur == new_scr) return;     /* nothing to do — already on it */

    bool auto_del = true;
#if CONFIG_EXAMPLE_RM_UI_PERSIST_SCREENS
    if (cur && lv_obj_get_user_data(cur) == PERSIST_TAG) {
        auto_del = false;
    }
#endif

    /* Loading invalidates the new screen. Let the regular 16 ms LVGL
     * refresh tick render it instead of blocking the UI task while a
     * full 1280 x 720 rotated frame is drawn synchronously. */
    lv_screen_load_anim(new_scr, LV_SCR_LOAD_ANIM_NONE, 0, 0, auto_del);
}
