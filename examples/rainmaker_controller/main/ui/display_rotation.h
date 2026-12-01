#pragma once

#include "lvgl.h"

// Tab5 mounts as landscape; both supported orientations are landscape
// rotated 180° apart. 90° is the default; 270° is "ceiling-mounted /
// upside-down installation". Persisted to NVS so it survives reboot.
typedef enum {
    DISPLAY_ROT_90  = 0,
    DISPLAY_ROT_270 = 1,
} display_rot_t;

// Read persisted rotation from NVS (defaults to DISPLAY_ROT_90 on first
// boot or NVS read failure) and apply it to `disp`. Call once during
// display init.
void display_rotation_init(lv_display_t *disp);

// Read by the touch indev callback in app_main.c so it can mirror axes
// when DISPLAY_ROT_270 is active.
display_rot_t display_rotation_get(void);

// Toggle, persist, and apply live. Wired to the rotate button in the
// status bar; LVGL invalidates and re-renders the current screen with
// the new rotation, so no reboot needed.
void display_rotation_toggle(void);
