/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "device_style.h"
#include "icons.h"

#include "esp_log.h"
#include "nvs.h"
#include <string.h>

static const char *TAG           = "device_style";
static const char *NVS_NAMESPACE = "ui";
static const char *NVS_KEY       = "dev_styles";

const char * const device_icon_presets[DEVICE_ICON_PRESET_COUNT] = {
    ICON_DEV_LIGHT,           /* 0:  standard bulb */
    ICON_DEV_LIGHT_CEILING,   /* 1:  ceiling pendant */
    ICON_DEV_LIGHT_FANCY,     /* 2:  sparkle / "idea" bulb */
    ICON_DEV_LIGHT_NIGHT,     /* 3:  nightlight */
    ICON_DEV_FAN,             /* 4 */
    ICON_DEV_AC,              /* 5 */
    ICON_DEV_THERMOSTAT,      /* 6 */
    ICON_DEV_BLINDS,          /* 7 */
    ICON_DEV_CURTAIN,         /* 8 */
    ICON_DINE_LAMP,           /* 9:  table / dining pendant lamp */
    ICON_DEV_LIGHT_FLOOR,     /* 10: floor lamp */
    ICON_DEV_LIGHT_TABLE,     /* 11: table lamp */
    ICON_DEV_LIGHT_DOWN,      /* 12: downlight / hanging light */
    ICON_DEV_LIGHT_STRIP,     /* 13: LED light strip */
    ICON_DEV_OUTLET,          /* 14: smart plug */
    ICON_DEV_LOCK,            /* 15: smart lock */
    ICON_DEV_BOLT,            /* 16: energy / generic high-load */
};

const char * const device_icon_labels[DEVICE_ICON_PRESET_COUNT] = {
    "Bulb", "Ceiling", "Fancy", "Nightlight",
    "Fan", "AC", "Thermostat", "Blinds", "Curtain",
    "Dining", "Floor", "Table", "Downlight", "Strip",
    "Outlet", "Lock", "Bolt",
};

const uint32_t device_color_presets[DEVICE_COLOR_PRESET_COUNT] = {
    0xFFB347, 0x4FC3F7, 0xFF7043, 0x5C6BC0, 0xE91E63,
    0x42A5F5, 0x66BB6A, 0xAB47BC, 0xFFEE58, 0x26A69A,
};

#define MAX_ENTRIES   32
#define ID_MAX        33    /* 32-char id + NUL — covers RainMaker UUIDs */

typedef struct {
    char    node_id[ID_MAX];
    char    device_name[ID_MAX];
    uint8_t icon_idx;
    uint8_t color_idx;
} entry_t;

static entry_t s_entries[MAX_ENTRIES];
static size_t  s_count   = 0;
static bool    s_inited  = false;

static int find_idx(const char *node_id, const char *device_name)
{
    if (!node_id || !device_name) return -1;
    for (size_t i = 0; i < s_count; i++) {
        if (strcmp(s_entries[i].node_id,     node_id)     == 0 &&
            strcmp(s_entries[i].device_name, device_name) == 0) {
            return (int)i;
        }
    }
    return -1;
}

static void persist(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) != ESP_OK) return;
    nvs_set_blob(h, NVS_KEY, s_entries, s_count * sizeof(entry_t));
    nvs_commit(h);
    nvs_close(h);
}

void device_style_init(void)
{
    if (s_inited) return;
    s_inited = true;

    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) != ESP_OK) {
        ESP_LOGI(TAG, "init: empty (no NVS namespace)");
        return;
    }
    size_t blob_sz = sizeof(s_entries);
    if (nvs_get_blob(h, NVS_KEY, s_entries, &blob_sz) == ESP_OK) {
        s_count = blob_sz / sizeof(entry_t);
        if (s_count > MAX_ENTRIES) s_count = MAX_ENTRIES;
    }
    nvs_close(h);
    ESP_LOGI(TAG, "init: %u entries", (unsigned)s_count);
}

device_style_t device_style_get(const char *node_id, const char *device_name)
{
    if (!s_inited) device_style_init();
    int idx = find_idx(node_id, device_name);
    if (idx < 0) return DEVICE_STYLE_AUTO_BOTH;
    return (device_style_t){
        .icon_idx  = s_entries[idx].icon_idx,
        .color_idx = s_entries[idx].color_idx,
    };
}

void device_style_set(const char *node_id, const char *device_name,
                      device_style_t st)
{
    if (!s_inited)                  device_style_init();
    if (!node_id || !device_name)   return;

    bool both_auto = (st.icon_idx  == DEVICE_STYLE_AUTO &&
                      st.color_idx == DEVICE_STYLE_AUTO);

    int idx = find_idx(node_id, device_name);
    if (idx < 0) {
        if (both_auto)              return;
        if (s_count >= MAX_ENTRIES) {
            ESP_LOGW(TAG, "table full, dropping customisation");
            return;
        }
        idx = (int)s_count++;
        strlcpy(s_entries[idx].node_id,     node_id,     ID_MAX);
        strlcpy(s_entries[idx].device_name, device_name, ID_MAX);
    } else if (both_auto) {
        for (size_t i = (size_t)idx; i + 1 < s_count; i++) {
            s_entries[i] = s_entries[i + 1];
        }
        memset(&s_entries[s_count - 1], 0, sizeof(entry_t));
        s_count--;
        persist();
        ESP_LOGI(TAG, "cleared override (%s, %s)", node_id, device_name);
        return;
    }

    s_entries[idx].icon_idx  = st.icon_idx;
    s_entries[idx].color_idx = st.color_idx;
    persist();
    ESP_LOGI(TAG, "set (%s, %s) -> icon=%u color=%u",
             node_id, device_name,
             (unsigned)st.icon_idx, (unsigned)st.color_idx);
}

void device_style_heuristic(const char *type,
                            const char **icon_out, uint32_t *color_out)
{
    if (!type) {
        *icon_out  = ICON_GRID;
        *color_out = 0x6FA8FF;
        return;
    }
    if (!strcmp(type, "esp.device.lightbulb")) {
        *icon_out = ICON_DEV_LIGHT;   *color_out = 0xFFB347; return;
    }
    /* "Switch" can control anything (dual-key wall switches in particular
     * often aren't lights), so default to bolt instead of a bulb. Users
     * can still pick the bulb glyph through the per-device picker. */
    if (!strcmp(type, "esp.device.switch")) {
        *icon_out = ICON_DEV_BOLT;    *color_out = 0xE6A23C; return;
    }
    if (!strcmp(type, "esp.device.fan")) {
        *icon_out = ICON_DEV_FAN;     *color_out = 0x4FC3F7; return;
    }
    if (!strcmp(type, "esp.device.air-conditioner")) {
        *icon_out = ICON_DEV_AC;      *color_out = 0x4DD0E1; return;
    }
    if (!strcmp(type, "esp.device.blinds-internal") ||
        !strcmp(type, "esp.device.blinds-external") ||
        !strcmp(type, "esp.device.blinds")) {
        *icon_out = ICON_DEV_BLINDS;  *color_out = 0xBA68C8; return;
    }
    if (!strcmp(type, "esp.device.curtain")) {
        *icon_out = ICON_DEV_CURTAIN; *color_out = 0xBA68C8; return;
    }
    *icon_out  = ICON_GRID;
    *color_out = 0x6FA8FF;
}

void device_style_resolve(const char *node_id, const char *device_name,
                          const char *device_type,
                          const char **icon_out, uint32_t *color_out)
{
    device_style_heuristic(device_type, icon_out, color_out);
    device_style_t ovr = device_style_get(node_id, device_name);
    if (ovr.icon_idx  != DEVICE_STYLE_AUTO &&
        ovr.icon_idx  <  DEVICE_ICON_PRESET_COUNT) {
        *icon_out = device_icon_presets[ovr.icon_idx];
    }
    if (ovr.color_idx != DEVICE_STYLE_AUTO &&
        ovr.color_idx <  DEVICE_COLOR_PRESET_COUNT) {
        *color_out = device_color_presets[ovr.color_idx];
    }
}
