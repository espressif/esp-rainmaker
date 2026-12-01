/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "scene_style.h"
#include "icons.h"

#include "esp_log.h"
#include "nvs.h"
#include <string.h>
#include <strings.h>

static const char *TAG           = "scene_style";
static const char *NVS_NAMESPACE = "ui";
static const char *NVS_KEY       = "scene_styles";

/* Public preset tables. Indices match the heuristic styles in
 * screen_scenes.c so an override can be expressed as 0..6 ↔ same icon. */
const char * const scene_icon_presets[SCENE_ICON_PRESET_COUNT] = {
    ICON_SCENE_MORNING,
    ICON_SCENE_DAY,
    ICON_SCENE_EVENING,
    ICON_SCENE_NIGHT,
    ICON_SCENE_PARTY,
    ICON_SCENE_MOVIE,
    ICON_SCENE_AWAY,
    ICON_SCENE_READING,
    ICON_SCENE_RELAX,
    ICON_SCENE_WORK,
    ICON_SCENE_DINNER,
    ICON_SCENE_WORKOUT,
    ICON_DINE_LAMP,           /* 12: shared lamp glyph */
};

const char * const scene_icon_labels[SCENE_ICON_PRESET_COUNT] = {
    "Morning", "Day", "Evening", "Night", "Party", "Movie", "Away",
    "Reading", "Relax", "Work", "Dinner", "Workout", "Lamp",
};

const uint32_t scene_color_presets[SCENE_COLOR_PRESET_COUNT] = {
    0xFFB347,   /* amber */
    0x4FC3F7,   /* sky */
    0xFF7043,   /* coral */
    0x5C6BC0,   /* indigo */
    0xE91E63,   /* pink */
    0x42A5F5,   /* blue */
    0x66BB6A,   /* green */
    0xAB47BC,   /* purple */
    0xFFEE58,   /* yellow */
    0x26A69A,   /* teal */
};

/* Backing store. Linear scan. Cap is generous — a typical user has
 * single-digit customised scenes. */
#define MAX_ENTRIES   32
#define ID_MAX        33     /* 32 char id + NUL — covers RainMaker UUIDs */

typedef struct {
    char    node_id[ID_MAX];
    char    scene_id[ID_MAX];
    uint8_t icon_idx;
    uint8_t color_idx;
} entry_t;

static entry_t s_entries[MAX_ENTRIES];
static size_t  s_count = 0;
static bool    s_inited = false;

static int find_idx(const char *node_id, const char *scene_id)
{
    if (!node_id || !scene_id) return -1;
    for (size_t i = 0; i < s_count; i++) {
        if (strcmp(s_entries[i].node_id,  node_id)  == 0 &&
            strcmp(s_entries[i].scene_id, scene_id) == 0) {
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

void scene_style_init(void)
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

scene_style_t scene_style_get(const char *node_id, const char *scene_id)
{
    if (!s_inited) scene_style_init();
    int idx = find_idx(node_id, scene_id);
    if (idx < 0) return SCENE_STYLE_AUTO_BOTH;
    return (scene_style_t){
        .icon_idx  = s_entries[idx].icon_idx,
        .color_idx = s_entries[idx].color_idx,
    };
}

void scene_style_set(const char *node_id, const char *scene_id,
                     scene_style_t st)
{
    if (!s_inited)            scene_style_init();
    if (!node_id || !scene_id) return;

    bool both_auto = (st.icon_idx  == SCENE_STYLE_AUTO &&
                      st.color_idx == SCENE_STYLE_AUTO);

    int idx = find_idx(node_id, scene_id);
    if (idx < 0) {
        if (both_auto)              return;     /* nothing to do */
        if (s_count >= MAX_ENTRIES) {
            ESP_LOGW(TAG, "table full, dropping customisation");
            return;
        }
        idx = (int)s_count++;
        strlcpy(s_entries[idx].node_id,  node_id,  ID_MAX);
        strlcpy(s_entries[idx].scene_id, scene_id, ID_MAX);
    } else if (both_auto) {
        /* Remove entry: shift tail down to keep the array compact. */
        for (size_t i = (size_t)idx; i + 1 < s_count; i++) {
            s_entries[i] = s_entries[i + 1];
        }
        memset(&s_entries[s_count - 1], 0, sizeof(entry_t));
        s_count--;
        persist();
        ESP_LOGI(TAG, "cleared override (%s, %s)", node_id, scene_id);
        return;
    }

    s_entries[idx].icon_idx  = st.icon_idx;
    s_entries[idx].color_idx = st.color_idx;
    persist();
    ESP_LOGI(TAG, "set (%s, %s) -> icon=%u color=%u",
             node_id, scene_id, (unsigned)st.icon_idx, (unsigned)st.color_idx);
}

/* Substring-keyed heuristic. Order matters — more-specific patterns first
 * (e.g. "movie night" needs to pick the movie glyph, not bedtime). Returns
 * a generic party glyph + pink for unrecognised names. */
void scene_style_heuristic(const char *scene_name,
                           const char **icon_out, uint32_t *color_out)
{
    *icon_out  = ICON_SCENE_PARTY;
    *color_out = 0xE91E63;
    if (!scene_name) return;
    const char *n = scene_name;

    /* Time-of-day scenes. */
    if (strcasestr(n, "morning") || strcasestr(n, "wake")    ||
        strcasestr(n, "rise")    || strcasestr(n, "dawn")) {
        *icon_out = ICON_SCENE_MORNING; *color_out = 0xFFB347; return;
    }
    if (strcasestr(n, "evening") || strcasestr(n, "sunset") ||
        strcasestr(n, "dusk")    || strcasestr(n, "twilight") ||
        strcasestr(n, "relax")   || strcasestr(n, "lounge") ||
        strcasestr(n, "chill")   || strcasestr(n, "calm")) {
        *icon_out = ICON_SCENE_EVENING; *color_out = 0xFF7043; return;
    }
    if (strcasestr(n, "night")     || strcasestr(n, "bed")  ||
        strcasestr(n, "sleep")     || strcasestr(n, "goodnight") ||
        strcasestr(n, "rest")      || strcasestr(n, "midnight")) {
        *icon_out = ICON_SCENE_NIGHT; *color_out = 0x5C6BC0; return;
    }
    if (strcasestr(n, "day")  || strcasestr(n, "noon") ||
        strcasestr(n, "read") || strcasestr(n, "study") ||
        strcasestr(n, "work") || strcasestr(n, "office") ||
        strcasestr(n, "focus")|| strcasestr(n, "bright")) {
        *icon_out = ICON_SCENE_DAY; *color_out = 0x4FC3F7; return;
    }

    /* Activity scenes — match before time-of-day so "movie night" picks
     * the movie glyph, not bedtime. */
    if (strcasestr(n, "movie")  || strcasestr(n, "cinema") ||
        strcasestr(n, "film")   || strcasestr(n, " tv ")   ||
        strncasecmp(n, "tv ", 3) == 0 ||
        strcasestr(n, "watch")  || strcasestr(n, "stream") ||
        strcasestr(n, "show")   || strcasestr(n, "netflix")) {
        *icon_out = ICON_SCENE_MOVIE; *color_out = 0x42A5F5; return;
    }
    if (strcasestr(n, "dinner")    || strcasestr(n, "lunch") ||
        strcasestr(n, "breakfast") || strcasestr(n, "dining") ||
        strcasestr(n, "meal")      || strcasestr(n, "brunch") ||
        strcasestr(n, "kitchen")   || strcasestr(n, "cook")) {
        *icon_out = ICON_SCENE_DINNER; *color_out = 0xFF7043; return;
    }
    if (strcasestr(n, "party")    || strcasestr(n, "celebrate") ||
        strcasestr(n, "birthday") || strcasestr(n, "guest")) {
        *icon_out = ICON_SCENE_PARTY; *color_out = 0xE91E63; return;
    }
    if (strcasestr(n, "read") || strcasestr(n, "book") ||
        strcasestr(n, "study")) {
        *icon_out = ICON_SCENE_READING; *color_out = 0xAB47BC; return;
    }
    if (strcasestr(n, "work") || strcasestr(n, "office") ||
        strcasestr(n, "focus") || strcasestr(n, "meeting")) {
        *icon_out = ICON_SCENE_WORK; *color_out = 0x26A69A; return;
    }
    if (strcasestr(n, "workout")  || strcasestr(n, "fitness") ||
        strcasestr(n, "exercise") || strcasestr(n, "yoga") ||
        strcasestr(n, "gym")) {
        *icon_out = ICON_SCENE_WORKOUT; *color_out = 0xFFEE58; return;
    }
    if (strcasestr(n, "relax") || strcasestr(n, "lounge") ||
        strcasestr(n, "chill") || strcasestr(n, "calm") ||
        strcasestr(n, "spa")) {
        *icon_out = ICON_SCENE_RELAX; *color_out = 0xFF7043; return;
    }
    if (strcasestr(n, "away")    || strcasestr(n, "vacation") ||
        strcasestr(n, "leave")   || strcasestr(n, "out")  ||
        strcasestr(n, "depart")  || strcasestr(n, "exit") ||
        strcasestr(n, "going")   || strcasestr(n, "trip") ||
        strcasestr(n, "holiday")) {
        *icon_out = ICON_SCENE_AWAY; *color_out = 0x66BB6A; return;
    }
}

void scene_style_resolve(const char *node_id, const char *scene_id,
                         const char *scene_name,
                         const char **icon_out, uint32_t *color_out)
{
    scene_style_heuristic(scene_name, icon_out, color_out);
    scene_style_t ovr = scene_style_get(node_id, scene_id);
    if (ovr.icon_idx  != SCENE_STYLE_AUTO &&
        ovr.icon_idx  <  SCENE_ICON_PRESET_COUNT) {
        *icon_out = scene_icon_presets[ovr.icon_idx];
    }
    if (ovr.color_idx != SCENE_STYLE_AUTO &&
        ovr.color_idx <  SCENE_COLOR_PRESET_COUNT) {
        *color_out = scene_color_presets[ovr.color_idx];
    }
}
