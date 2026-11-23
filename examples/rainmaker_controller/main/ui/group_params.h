#pragma once

#include <stdbool.h>
#include <stddef.h>

/* Shared "current group" light commands.
 *
 * The devices page publishes the node ids the user is looking at
 * (home, room tab, or every device). Scene presets apply to that same
 * set. When the filter is stale (scope changed elsewhere) the command
 * falls back to every light in the current cache.
 */

typedef struct {
    bool set_power;
    bool power;
    bool set_brightness;
    int  brightness_pct;   /* 0-100, mapped onto the param's own range */
    bool set_cct;
    int  cct_kelvin;
    bool set_hue;
    int  hue;              /* 0-360 */
    bool set_saturation;
    int  saturation_pct;   /* 0-100 */
} group_light_cmd_t;

typedef struct {
    const char *id;
    const char *name;
    const char *info;
    bool        power;
    bool        set_level;
    int         brightness_pct;
    int         cct_kelvin;
} group_preset_t;

const group_preset_t *group_presets(size_t *count);

/* Replace the node-id filter used by group_lights_apply(). Copies ids. */
void group_control_set_filter(const char **node_ids, size_t count);

/* Drop the filter so the next apply hits every light in the cache. */
void group_control_clear_filter(void);

/* Queue rmaker_data_request_multi_set() for online lights in the
 * current group. Safe on the LVGL task (HTTPS stays on the data worker). */
void group_lights_apply(const group_light_cmd_t *cmd);

/* kind 1 = preset, 2 = user scene.
 * Each room keeps its own scene. All replaces every room: after All is
 * set to scene C, rooms that do not pick a newer scene show C. Turning
 * All off clears those highlights too, so the previous per-room scenes
 * do not come back. A room can still pick its own scene afterwards. */
void group_scene_set_room(const char *room_key);
const char *group_scene_room(void);
bool group_scene_engage(int kind, int index, const group_light_cmd_t *cmd);
void group_scene_dismiss(void);
bool group_scene_is(int kind, int index);
void group_scene_active(int *kind, int *index);
/* A user scene at `index` was removed. Clear rooms that used it and
 * shift higher indexes down. */
void group_scene_reindex(int kind, int index);

/* First visit writes the five presets into each node's Scenes service
 * (operation: add) so the phone app lists the same names. Later visits
 * do nothing. Direct taps still push params and do not depend on this. */
void group_scenes_seed_if_needed(void);
