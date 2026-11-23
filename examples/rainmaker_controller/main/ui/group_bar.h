#pragma once

#include "group_params.h"
#include "lvgl.h"

typedef void (*group_bar_apply_fn)(const group_light_cmd_t *cmd, void *user);

/* Bottom bar: current group name, edit sheet, all-group power and brightness.
 * `apply` runs on the LVGL task. The bar is a child of `screen` and drops
 * its layer-top sheets when that screen is deleted. */
void ui_group_bar_create(lv_obj_t *screen, group_bar_apply_fn apply, void *user);

void ui_group_bar_set_title(const char *name);
