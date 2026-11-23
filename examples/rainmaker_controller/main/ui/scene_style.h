/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Per-scene icon + color override.
 *
 * The Scenes screen renders each tile with an icon + accent picked by a
 * heuristic substring match on the scene name (style_for_scene()). When
 * a scene has been customised through the scene-detail picker, the
 * override here wins. Auto values fall back to the heuristic.
 *
 * Persistence: a single NVS blob holding a small fixed-size table of
 * (node_id, scene_id, icon_idx, color_idx) entries. Lookup is linear —
 * scene counts here are small (a few dozen at most). */

#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SCENE_STYLE_AUTO            0xFFu
#define SCENE_ICON_PRESET_COUNT     13
#define SCENE_COLOR_PRESET_COUNT    10

/* The seven preset scene icons (indices 0..6), exposed so the detail
 * picker can render them directly. Mirrors the heuristic mapping in
 * screen_scenes.c. */
extern const char * const scene_icon_presets[SCENE_ICON_PRESET_COUNT];

/* Friendly label for each icon preset, for the picker's tooltip / aria. */
extern const char * const scene_icon_labels[SCENE_ICON_PRESET_COUNT];

/* Ten pickable accent colors. */
extern const uint32_t     scene_color_presets[SCENE_COLOR_PRESET_COUNT];

typedef struct {
    uint8_t icon_idx;    /* 0..SCENE_ICON_PRESET_COUNT-1, or SCENE_STYLE_AUTO */
    uint8_t color_idx;   /* 0..SCENE_COLOR_PRESET_COUNT-1, or SCENE_STYLE_AUTO */
} scene_style_t;

#define SCENE_STYLE_AUTO_BOTH ((scene_style_t){ SCENE_STYLE_AUTO, SCENE_STYLE_AUTO })

/** @brief Load the persisted blob from NVS. Idempotent. */
void scene_style_init(void);

/** @brief Look up the override for a (node, scene). Returns
 *         {AUTO, AUTO} if not customised. */
scene_style_t scene_style_get(const char *node_id, const char *scene_id);

/** @brief Set / update the override for a (node, scene). If both indices
 *         are AUTO, the entry is removed (saves NVS space). */
void scene_style_set(const char *node_id, const char *scene_id,
                     scene_style_t st);

/** @brief Heuristic mapping from a scene name to (icon glyph, accent
 *         colour). Substring match on common scene names (morning, movie,
 *         relax, etc.); falls back to a generic party glyph + pink.
 *         Always writes to *icon_out and *color_out. */
void scene_style_heuristic(const char *scene_name,
                           const char **icon_out, uint32_t *color_out);

/** @brief Combined heuristic + override resolution. Looks up the override
 *         for (node_id, scene_id) and applies it on top of the heuristic
 *         derived from scene_name. AUTO axes fall through to the
 *         heuristic. Always writes to *icon_out and *color_out. */
void scene_style_resolve(const char *node_id, const char *scene_id,
                         const char *scene_name,
                         const char **icon_out, uint32_t *color_out);

#ifdef __cplusplus
}
#endif
