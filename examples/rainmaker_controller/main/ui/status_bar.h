#pragma once

#include "lvgl.h"
#include <stdbool.h>

// Adds a top status strip to `parent`: location/breadcrumb on the left, a
// faint Wi-Fi glyph + clock on the right. Self-updating via lv_timer.
lv_obj_t *ui_status_bar_create(lv_obj_t *parent, const char *location);
/* Same strip, with an add (+) button at the far right. Home uses this
 * to open peer provisioning. */
lv_obj_t *ui_status_bar_create_ex(lv_obj_t *parent, const char *location, bool show_add);
/* Devices page: centre text stays the controller name, even when the
 * shared scope is a home or a room. */
lv_obj_t *ui_status_bar_create_node(lv_obj_t *parent, const char *location);

/* Repaint every live status-bar Wi-Fi icon from the current link state.
 * Home stays on screen across navigation, so its icon is not the one
 * created most recently. */
void ui_status_bar_refresh_net(void);
