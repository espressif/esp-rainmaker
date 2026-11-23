#pragma once

#include "lvgl.h"

typedef void (*ui_screen_show_fn_t)(void);

void ui_show_splash(void);
void ui_show_home(void);
/* Full-screen BLE provisioning QR. Shown instead of Home until the station
 * has an IP. Safe to call from the LVGL task. */
void ui_show_provision(void);
/* Splash / Home / the setup page call this after a network-phase change.
 * Leaves Settings, Devices and Scenes alone. */
void ui_route_network_phase(void);
bool ui_splash_is_active(void);
bool ui_home_is_active(void);
// Repaint the status-bar controller-name label after a rename pushed by
// the phone app. Safe no-op when no status bar is currently alive
// (between screens). Must be called from the LVGL task.
void ui_refresh_controller_name(void);
void ui_show_scenes(void);

typedef struct {
    char name[32];
    bool power;
    int  brightness_pct;
    bool color;
    int  cct_kelvin;
    int  hue;
    int  saturation_pct;
    const char *icon;
} ui_user_scene_info_t;

size_t ui_user_scene_count(void);
bool ui_user_scene_get(size_t index, ui_user_scene_info_t *out);
void ui_show_control(void);
void ui_show_devices(void);
void ui_show_device_detail(const char *node_id, const char *device_name);
/* Where Back on the device page returns. Defaults to the devices list. */
void ui_device_detail_set_back(ui_screen_show_fn_t fn);
void ui_show_scene_detail(const char *node_id, const char *scene_id);
void ui_show_settings(void);
void ui_show_rooms(void);
void ui_show_device_admin(void);
void ui_show_schedules(void);
void ui_show_schedule_detail(const char *node_id, const char *schedule_id);
/* Remember a schedule write in the local list before the cloud GET
 * catches up. `payload` is the {"Schedule":{"Schedules":[...]}} body. */
void ui_schedules_note_write(const char *node_id, const char *payload);
/* True when the local list has this schedule id on node_id with `device` in the action. */
bool ui_schedules_has_device(const char *sched_id, const char *node_id, const char *device);
/* Unique node ids that currently hold sched_id. Returns how many were written. */
size_t ui_schedules_node_ids(const char *sched_id, char ids[][64], size_t max);
/* Copy the stored name and trigger of sched_id into the edit form.
 * prefer_node picks that node's copy when several nodes share the id. */
typedef struct {
    char name[48];
    bool enabled;
    bool power_on;
    int day_mask;
    int minutes;
    bool found;
} ui_schedule_form_t;
bool ui_schedules_load_form(const char *sched_id, const char *prefer_node, ui_schedule_form_t *out);
/* Replace one node's schedule rows from an MQTT report. `schedules_json`
 * is the Schedules array text (not the whole params object). */
void ui_schedules_apply_reported(const char *node_id, const char *schedules_json);
void ui_show_add_device(void);

/* Drop any cached Devices screen so the next ui_show_devices() rebuilds
 * its object tree from scratch. Only relevant with screen persistence
 * enabled; a no-op otherwise. Call after any setting that changes the
 * grid's *structure* (tile-size preset, scope selection, etc.) — pure
 * data updates (MQTT push, single-device repaint) are already handled
 * by the live data-change callback. */
void ui_devices_invalidate(void);

/* Settings is opened from the gear icon in the status bar — present on
 * every top-level screen. Each top-level screen calls this with its own
 * `ui_show_*` so that "back" from Settings returns to that screen
 * instead of always jumping to Home. Detail screens (device / scene)
 * leave it alone, so back from their Settings naturally lands on the
 * parent grid screen. */
void ui_set_settings_back(ui_screen_show_fn_t fn);
