#include "group_params.h"

#include "rmaker_data.h"
#include "esp_log.h"
#include "nvs.h"
#include "cJSON.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *TAG = "ui_group";

#define GROUP_FILTER_MAX 64

static const group_preset_t s_presets[] = {
    { "ctrl-away",    "Away",    "Lights off",       false, false, 0,  0    },
    { "ctrl-home",    "Home",    "Warm, medium",     true,  true,  50, 2700 },
    { "ctrl-reading", "Reading", "Neutral, bright",  true,  true,  80, 4000 },
    { "ctrl-sunrise", "Sunrise", "Cool, medium",     true,  true,  50, 5500 },
    { "ctrl-sunset",  "Sunset",  "Warm, low",        true,  true,  20, 2200 },
};

const group_preset_t *group_presets(size_t *count)
{
    if (count) *count = sizeof(s_presets) / sizeof(s_presets[0]);
    return s_presets;
}

static char *s_filter_ids[GROUP_FILTER_MAX];
static size_t s_filter_count;
static bool s_filter_valid;
static rmaker_data_scope_t s_filter_scope;
static char *s_filter_home;
static char *s_filter_room;

static bool contains_ci(const char *hay, const char *needle)
{
    if (!hay || !needle || !needle[0]) return false;
    size_t n = strlen(needle);
    for (const char *p = hay; *p; p++) {
        size_t i = 0;
        while (i < n && p[i] &&
               tolower((unsigned char)p[i]) == tolower((unsigned char)needle[i])) {
            i++;
        }
        if (i == n) return true;
    }
    return false;
}

static bool same_str(const char *a, const char *b)
{
    if (!a || !a[0]) return !b || !b[0];
    if (!b) return false;
    return strcmp(a, b) == 0;
}

static char *dup_or_null(const char *s)
{
    if (!s || !s[0]) return NULL;
    return strdup(s);
}

void group_control_set_filter(const char **node_ids, size_t count)
{
    for (size_t i = 0; i < s_filter_count; i++) free(s_filter_ids[i]);
    s_filter_count = 0;
    free(s_filter_home);
    free(s_filter_room);
    s_filter_home = NULL;
    s_filter_room = NULL;

    rmaker_data_lock();
    s_filter_scope = rmaker_data_get_scope();
    s_filter_home  = dup_or_null(rmaker_data_get_scope_home_id());
    s_filter_room  = dup_or_null(rmaker_data_get_scope_room_id());
    rmaker_data_unlock();

    if (node_ids) {
        for (size_t i = 0; i < count && s_filter_count < GROUP_FILTER_MAX; i++) {
            if (!node_ids[i] || !node_ids[i][0]) continue;
            bool seen = false;
            for (size_t j = 0; j < s_filter_count; j++) {
                if (strcmp(s_filter_ids[j], node_ids[i]) == 0) {
                    seen = true;
                    break;
                }
            }
            if (seen) continue;
            char *copy = strdup(node_ids[i]);
            if (copy) s_filter_ids[s_filter_count++] = copy;
        }
    }
    s_filter_valid = true;
}

void group_control_clear_filter(void)
{
    for (size_t i = 0; i < s_filter_count; i++) free(s_filter_ids[i]);
    s_filter_count = 0;
    free(s_filter_home);
    free(s_filter_room);
    s_filter_home = NULL;
    s_filter_room = NULL;
    s_filter_valid = false;
}

static bool filter_matches_scope(void)
{
    if (!s_filter_valid) return false;
    if (rmaker_data_get_scope() != s_filter_scope) return false;
    rmaker_data_lock();
    bool ok = same_str(rmaker_data_get_scope_home_id(), s_filter_home) &&
              same_str(rmaker_data_get_scope_room_id(), s_filter_room);
    rmaker_data_unlock();
    return ok;
}

static bool id_in_filter(const char *node_id)
{
    for (size_t i = 0; i < s_filter_count; i++) {
        if (node_id && strcmp(s_filter_ids[i], node_id) == 0) return true;
    }
    return false;
}

static const rmaker_param_t *find_param(const rmaker_device_t *dev, const char *type, const char *name)
{
    if (!dev) return NULL;
    for (size_t i = 0; i < dev->params_count; i++) {
        const rmaker_param_t *p = &dev->params[i];
        if (type && p->type && strcmp(p->type, type) == 0) return p;
    }
    if (!name) return NULL;
    for (size_t i = 0; i < dev->params_count; i++) {
        const rmaker_param_t *p = &dev->params[i];
        if (p->name && strcmp(p->name, name) == 0) return p;
    }
    return NULL;
}

static bool is_light(const rmaker_device_t *dev)
{
    if (!dev) return false;
    if (contains_ci(dev->type, "light")) return true;
    if (find_param(dev, "esp.param.brightness", NULL)) return true;
    return false;
}

static int clamp_param(const rmaker_param_t *p, int v)
{
    if (p->i_min < p->i_max) {
        if (v < p->i_min) v = (int)p->i_min;
        if (v > p->i_max) v = (int)p->i_max;
    }
    return v;
}

static int map_brightness(const rmaker_param_t *p, int pct)
{
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    int max = 100;
    if (p->i_max > p->i_min && p->i_max > 0) max = (int)p->i_max;
    return clamp_param(p, pct * max / 100);
}

static int map_hue(const rmaker_param_t *p, int hue)
{
    if (hue < 0) hue = 0;
    if (hue > 360) hue = 360;
    if (p->i_max > 100) return clamp_param(p, hue);
    return clamp_param(p, hue * 100 / 360);
}

static int map_cct(const rmaker_param_t *p, int kelvin)
{
    /* Kelvin range (typical RainMaker CCT). A 0-100 param is a warm-cool
     * percentage: 2200 K sits low, 6500 K sits high. */
    if (p->i_max > 1000) return clamp_param(p, kelvin);
    int pct = (kelvin - 2000) * 100 / 4500;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    return clamp_param(p, pct);
}

static cJSON *device_payload(const rmaker_device_t *dev, const group_light_cmd_t *cmd)
{
    const rmaker_param_t *power = find_param(dev, "esp.param.power", "Power");
    const rmaker_param_t *bri   = find_param(dev, "esp.param.brightness", "Brightness");
    const rmaker_param_t *cct   = find_param(dev, "esp.param.cct", "CCT");
    const rmaker_param_t *hue   = find_param(dev, "esp.param.hue", "Hue");
    const rmaker_param_t *sat   = find_param(dev, "esp.param.saturation", "Saturation");
    cJSON *obj = cJSON_CreateObject();
    if (!obj) return NULL;
    bool any = false;
    if (cmd->set_power && power && power->writable && power->name &&
        power->dtype == RMAKER_PARAM_BOOL) {
        cJSON_AddBoolToObject(obj, power->name, cmd->power);
        /* Cache still says on until the next fetch. The master switch
         * reads that cache and would flip back on after a turn-off. */
        ((rmaker_param_t *)power)->value.b = cmd->power;
        any = true;
    }
    if (cmd->set_brightness && bri && bri->writable && bri->name &&
        (bri->dtype == RMAKER_PARAM_INT || bri->dtype == RMAKER_PARAM_FLOAT)) {
        cJSON_AddNumberToObject(obj, bri->name, map_brightness(bri, cmd->brightness_pct));
        any = true;
    }
    if (cmd->set_cct && cct && cct->writable && cct->name &&
        (cct->dtype == RMAKER_PARAM_INT || cct->dtype == RMAKER_PARAM_FLOAT)) {
        cJSON_AddNumberToObject(obj, cct->name, map_cct(cct, cmd->cct_kelvin));
        any = true;
    }
    if (cmd->set_hue && hue && hue->writable && hue->name &&
        (hue->dtype == RMAKER_PARAM_INT || hue->dtype == RMAKER_PARAM_FLOAT)) {
        cJSON_AddNumberToObject(obj, hue->name, map_hue(hue, cmd->hue));
        any = true;
    }
    if (cmd->set_saturation && sat && sat->writable && sat->name &&
        (sat->dtype == RMAKER_PARAM_INT || sat->dtype == RMAKER_PARAM_FLOAT)) {
        cJSON_AddNumberToObject(obj, sat->name, map_brightness(sat, cmd->saturation_pct));
        any = true;
    }
    if (!any) {
        cJSON_Delete(obj);
        return NULL;
    }
    return obj;
}

static void flush_multi(cJSON **arr)
{
    if (!arr || !*arr) return;
    if (cJSON_GetArraySize(*arr) == 0) {
        cJSON_Delete(*arr);
        *arr = cJSON_CreateArray();
        return;
    }
    char *text = cJSON_PrintUnformatted(*arr);
    if (text) {
        rmaker_data_request_multi_set(text);
        free(text);
    }
    cJSON_Delete(*arr);
    *arr = cJSON_CreateArray();
}

static void push_entry(cJSON **arr, cJSON *entry)
{
    if (!entry) return;
    if (!*arr) *arr = cJSON_CreateArray();
    cJSON_AddItemToArray(*arr, entry);
    if (cJSON_GetArraySize(*arr) >= RMAKER_DATA_MULTI_SET_MAX_PER_REQUEST) {
        flush_multi(arr);
    }
}

static cJSON *make_entry(const char *node_id, cJSON *payload)
{
    cJSON *entry = cJSON_CreateObject();
    if (!entry) {
        cJSON_Delete(payload);
        return NULL;
    }
    cJSON_AddStringToObject(entry, "node_id", node_id);
    cJSON_AddItemToObject(entry, "payload", payload);
    return entry;
}

static cJSON *light_params_object(const rmaker_node_t *node, const group_light_cmd_t *cmd)
{
    cJSON *payload = cJSON_CreateObject();
    if (!payload) return NULL;
    bool any = false;
    for (size_t d = 0; d < node->devices_count; d++) {
        const rmaker_device_t *dev = &node->devices[d];
        if (!is_light(dev) || !dev->name) continue;
        cJSON *one = device_payload(dev, cmd);
        if (!one) continue;
        cJSON_AddItemToObject(payload, dev->name, one);
        any = true;
    }
    if (!any) {
        cJSON_Delete(payload);
        return NULL;
    }
    return payload;
}

#define SCENE_SNAP_MAX 48
#define SCENE_SLOT_MAX 16

typedef struct {
    char *node_id;
    char *dev_name;
    group_light_cmd_t cmd;
} scene_snap_t;

typedef struct {
    char *key;
    int kind;
    int index;
    bool snap_held;
    size_t snap_n;
    scene_snap_t snaps[SCENE_SNAP_MAX];
} scene_slot_t;

static scene_slot_t s_slots[SCENE_SLOT_MAX];
static char s_room_key[64] = "all";

static int param_int(const rmaker_param_t *p)
{
    if (!p) return 0;
    if (p->dtype == RMAKER_PARAM_FLOAT) return (int)(p->value.f + (p->value.f >= 0 ? 0.5f : -0.5f));
    return (int)p->value.i;
}

static int unmap_pct(const rmaker_param_t *p)
{
    int max = 100;
    if (p->i_max > p->i_min && p->i_max > 0) max = (int)p->i_max;
    int pct = max > 0 ? param_int(p) * 100 / max : 0;
    if (pct < 0) pct = 0;
    if (pct > 100) pct = 100;
    return pct;
}

static int unmap_cct(const rmaker_param_t *p)
{
    int v = param_int(p);
    if (p->i_max > 1000) return v;
    return 2000 + v * 4500 / 100;
}

static int unmap_hue(const rmaker_param_t *p)
{
    int v = param_int(p);
    if (p->i_max > 100) return v;
    return v * 360 / 100;
}

static void slot_clear_snaps(scene_slot_t *slot)
{
    if (!slot) return;
    for (size_t i = 0; i < slot->snap_n; i++) {
        free(slot->snaps[i].node_id);
        free(slot->snaps[i].dev_name);
        slot->snaps[i].node_id = NULL;
        slot->snaps[i].dev_name = NULL;
    }
    slot->snap_n = 0;
    slot->snap_held = false;
    slot->kind = 0;
    slot->index = -1;
}

static scene_slot_t *slot_find(const char *key, bool create)
{
    if (!key || !key[0]) key = "all";
    for (size_t i = 0; i < SCENE_SLOT_MAX; i++) {
        if (s_slots[i].key && strcmp(s_slots[i].key, key) == 0) return &s_slots[i];
    }
    if (!create) return NULL;
    for (size_t i = 0; i < SCENE_SLOT_MAX; i++) {
        if (s_slots[i].key) continue;
        s_slots[i].key = strdup(key);
        if (!s_slots[i].key) return NULL;
        s_slots[i].kind = 0;
        s_slots[i].index = -1;
        return &s_slots[i];
    }
    return NULL;
}

static scene_slot_t *slot_current(bool create)
{
    return slot_find(s_room_key[0] ? s_room_key : "all", create);
}

static bool room_is_all(void)
{
    const char *key = s_room_key[0] ? s_room_key : "all";
    return strcmp(key, "all") == 0;
}

/* Drop every room record except `keep` (NULL clears them all). */
static void clear_other_slots(const char *keep)
{
    for (size_t i = 0; i < SCENE_SLOT_MAX; i++) {
        scene_slot_t *slot = &s_slots[i];
        if (!slot->key) continue;
        if (keep && strcmp(slot->key, keep) == 0) continue;
        slot_clear_snaps(slot);
    }
}

/* The highlight to draw: this room's own scene, or All's scene when
 * the room has not chosen a later one. */
static scene_slot_t *slot_shown(void)
{
    scene_slot_t *slot = slot_current(false);
    if (slot && slot->snap_held) return slot;
    if (room_is_all()) return slot;
    scene_slot_t *all = slot_find("all", false);
    if (all && all->snap_held) return all;
    return slot;
}

static void snap_capture(scene_slot_t *slot)
{
    slot_clear_snaps(slot);
    bool restrict_to_filter = filter_matches_scope();
    rmaker_data_lock();
    size_t count = 0;
    const rmaker_node_t *nodes = rmaker_data_nodes(&count);
    for (size_t i = 0; i < count && slot->snap_n < SCENE_SNAP_MAX; i++) {
        const rmaker_node_t *n = &nodes[i];
        if (!n->id) continue;
        if (restrict_to_filter && !id_in_filter(n->id)) continue;
        for (size_t d = 0; d < n->devices_count && slot->snap_n < SCENE_SNAP_MAX; d++) {
            const rmaker_device_t *dev = &n->devices[d];
            if (!is_light(dev) || !dev->name) continue;
            const rmaker_param_t *power = find_param(dev, "esp.param.power", "Power");
            const rmaker_param_t *bri   = find_param(dev, "esp.param.brightness", "Brightness");
            const rmaker_param_t *cct   = find_param(dev, "esp.param.cct", "CCT");
            const rmaker_param_t *hue   = find_param(dev, "esp.param.hue", "Hue");
            const rmaker_param_t *sat   = find_param(dev, "esp.param.saturation", "Saturation");
            scene_snap_t *s = &slot->snaps[slot->snap_n];
            memset(s, 0, sizeof(*s));
            s->node_id = strdup(n->id);
            s->dev_name = strdup(dev->name);
            if (!s->node_id || !s->dev_name) {
                free(s->node_id);
                free(s->dev_name);
                continue;
            }
            if (power && power->dtype == RMAKER_PARAM_BOOL) {
                s->cmd.set_power = true;
                s->cmd.power = power->value.b;
            }
            if (bri && (bri->dtype == RMAKER_PARAM_INT || bri->dtype == RMAKER_PARAM_FLOAT)) {
                s->cmd.set_brightness = true;
                s->cmd.brightness_pct = unmap_pct(bri);
            }
            if (cct && (cct->dtype == RMAKER_PARAM_INT || cct->dtype == RMAKER_PARAM_FLOAT)) {
                s->cmd.set_cct = true;
                s->cmd.cct_kelvin = unmap_cct(cct);
            }
            if (hue && (hue->dtype == RMAKER_PARAM_INT || hue->dtype == RMAKER_PARAM_FLOAT)) {
                s->cmd.set_hue = true;
                s->cmd.hue = unmap_hue(hue);
            }
            if (sat && (sat->dtype == RMAKER_PARAM_INT || sat->dtype == RMAKER_PARAM_FLOAT)) {
                s->cmd.set_saturation = true;
                s->cmd.saturation_pct = unmap_pct(sat);
            }
            slot->snap_n++;
        }
    }
    rmaker_data_unlock();
    slot->snap_held = slot->snap_n > 0;
}

static void snap_restore(scene_slot_t *slot)
{
    cJSON *arr = cJSON_CreateArray();
    if (!arr) return;
    rmaker_data_lock();
    size_t count = 0;
    const rmaker_node_t *nodes = rmaker_data_nodes(&count);
    bool any_power = false;
    for (size_t s = 0; s < slot->snap_n; s++) {
        const rmaker_node_t *node = NULL;
        for (size_t i = 0; i < count; i++) {
            if (nodes[i].id && strcmp(nodes[i].id, slot->snaps[s].node_id) == 0) {
                node = &nodes[i];
                break;
            }
        }
        if (!node || !node->online) continue;
        for (size_t d = 0; d < node->devices_count; d++) {
            const rmaker_device_t *dev = &node->devices[d];
            if (!dev->name || strcmp(dev->name, slot->snaps[s].dev_name) != 0) continue;
            cJSON *one = device_payload(dev, &slot->snaps[s].cmd);
            if (!one) break;
            cJSON *payload = cJSON_CreateObject();
            if (!payload) {
                cJSON_Delete(one);
                break;
            }
            cJSON_AddItemToObject(payload, dev->name, one);
            push_entry(&arr, make_entry(node->id, payload));
            if (slot->snaps[s].cmd.set_power) any_power = true;
            break;
        }
    }
    rmaker_data_unlock();
    if (any_power) rmaker_data_notify_changed();
    if (arr && cJSON_GetArraySize(arr) > 0) {
        char *text = cJSON_PrintUnformatted(arr);
        if (text) {
            rmaker_data_request_multi_set(text);
            free(text);
        }
    }
    cJSON_Delete(arr);
}

void group_scene_set_room(const char *room_key)
{
    if (!room_key || !room_key[0]) room_key = "all";
    snprintf(s_room_key, sizeof(s_room_key), "%s", room_key);
}

const char *group_scene_room(void)
{
    return s_room_key[0] ? s_room_key : "all";
}

bool group_scene_engage(int kind, int index, const group_light_cmd_t *cmd)
{
    if (!cmd || kind == 0 || index < 0) return false;
    scene_slot_t *slot = slot_current(true);
    if (!slot) return false;
    if (slot->snap_held && slot->kind == kind && slot->index == index) {
        snap_restore(slot);
        slot_clear_snaps(slot);
        if (room_is_all()) clear_other_slots(NULL);
        ESP_LOGI(TAG, "scene off %s, restored", s_room_key);
        return false;
    }
    /* All wins: rooms go back to showing this scene, not their old one. */
    if (room_is_all()) clear_other_slots("all");
    if (!slot->snap_held) snap_capture(slot);
    slot->kind = kind;
    slot->index = index;
    group_lights_apply(cmd);
    return true;
}

void group_scene_dismiss(void)
{
    scene_slot_t *slot = slot_current(false);
    if (slot) slot_clear_snaps(slot);
}

bool group_scene_is(int kind, int index)
{
    scene_slot_t *slot = slot_shown();
    return slot && slot->snap_held && slot->kind == kind && slot->index == index;
}

void group_scene_active(int *kind, int *index)
{
    scene_slot_t *slot = slot_shown();
    if (!slot || !slot->snap_held) slot = NULL;
    if (kind) *kind = slot ? slot->kind : 0;
    if (index) *index = slot ? slot->index : -1;
}

void group_scene_reindex(int kind, int index)
{
    for (size_t i = 0; i < SCENE_SLOT_MAX; i++) {
        scene_slot_t *slot = &s_slots[i];
        if (!slot->key || slot->kind != kind) continue;
        if (slot->index == index) slot_clear_snaps(slot);
        else if (slot->index > index) slot->index--;
    }
}

void group_lights_apply(const group_light_cmd_t *cmd)
{
    if (!cmd) return;
    cJSON *arr = cJSON_CreateArray();
    if (!arr) return;

    /* Decide the filter before taking the cache lock. filter_matches_scope
     * takes that lock itself, and the mutex is not recursive. */
    bool restrict_to_filter = filter_matches_scope();

    rmaker_data_lock();
    size_t count = 0;
    const rmaker_node_t *nodes = rmaker_data_nodes(&count);
    for (size_t i = 0; i < count; i++) {
        const rmaker_node_t *n = &nodes[i];
        if (!n->online || !n->id) continue;
        if (restrict_to_filter && !id_in_filter(n->id)) continue;
        cJSON *payload = light_params_object(n, cmd);
        if (!payload) continue;
        push_entry(&arr, make_entry(n->id, payload));
    }
    rmaker_data_unlock();
    if (cmd->set_power) rmaker_data_notify_changed();

    if (arr && cJSON_GetArraySize(arr) > 0) {
        char *text = cJSON_PrintUnformatted(arr);
        if (text) {
            rmaker_data_request_multi_set(text);
            free(text);
        }
    }
    cJSON_Delete(arr);
    ESP_LOGI(TAG, "group apply power=%d bri=%d cct=%d",
             cmd->set_power ? (int)cmd->power : -1,
             cmd->set_brightness ? cmd->brightness_pct : -1,
             cmd->set_cct ? cmd->cct_kelvin : -1);
}

static bool seed_already_done(void)
{
    uint8_t v = 0;
    nvs_handle_t h;
    if (nvs_open("ui", NVS_READONLY, &h) != ESP_OK) return false;
    nvs_get_u8(h, "scn_seed", &v);
    nvs_close(h);
    return v == 1;
}

static void mark_seed_done(void)
{
    nvs_handle_t h;
    if (nvs_open("ui", NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_u8(h, "scn_seed", 1);
    nvs_commit(h);
    nvs_close(h);
}

static cJSON *scene_body(const rmaker_node_t *node, const group_preset_t *preset)
{
    group_light_cmd_t cmd = {
        .set_power = true,
        .power = preset->power,
        .set_brightness = preset->set_level,
        .brightness_pct = preset->brightness_pct,
        .set_cct = preset->set_level,
        .cct_kelvin = preset->cct_kelvin,
    };
    cJSON *action = light_params_object(node, &cmd);
    if (!action) return NULL;

    cJSON *scene = cJSON_CreateObject();
    if (!scene) {
        cJSON_Delete(action);
        return NULL;
    }
    cJSON_AddStringToObject(scene, "id", preset->id);
    cJSON_AddStringToObject(scene, "name", preset->name);
    cJSON_AddStringToObject(scene, "info", preset->info);
    cJSON_AddStringToObject(scene, "operation", "add");
    cJSON_AddItemToObject(scene, "action", action);

    cJSON *list = cJSON_CreateArray();
    cJSON_AddItemToArray(list, scene);

    cJSON *param = cJSON_CreateObject();
    cJSON_AddItemToObject(param, node->scene_param, list);

    cJSON *payload = cJSON_CreateObject();
    cJSON_AddItemToObject(payload, node->scene_service, param);
    return payload;
}

static bool s_seed_inflight;

void group_scenes_seed_if_needed(void)
{
    if (s_seed_inflight || seed_already_done()) return;

    cJSON *arr = cJSON_CreateArray();
    if (!arr) return;
    int queued = 0;
    bool restrict_to_filter = filter_matches_scope();

    rmaker_data_lock();
    size_t count = 0;
    const rmaker_node_t *nodes = rmaker_data_nodes(&count);
    size_t preset_count = 0;
    const group_preset_t *presets = group_presets(&preset_count);
    for (size_t p = 0; p < preset_count; p++) {
        for (size_t i = 0; i < count; i++) {
            const rmaker_node_t *n = &nodes[i];
            if (!n->id || !n->scene_service || !n->scene_param) continue;
            if (restrict_to_filter && !id_in_filter(n->id)) continue;
            cJSON *payload = scene_body(n, &presets[p]);
            if (!payload) continue;
            push_entry(&arr, make_entry(n->id, payload));
            queued++;
        }
    }
    rmaker_data_unlock();

    if (arr && cJSON_GetArraySize(arr) > 0) {
        char *text = cJSON_PrintUnformatted(arr);
        if (text) {
            rmaker_data_request_multi_set(text);
            free(text);
        }
    }
    cJSON_Delete(arr);

    if (queued == 0) return;
    s_seed_inflight = true;
    mark_seed_done();
    ESP_LOGI(TAG, "seeded %d preset scene writes", queued);
}
