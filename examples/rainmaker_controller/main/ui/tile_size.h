/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Persisted tile-size preferences for grid screens (Devices and Scenes).
 * Independent setting per scope so the user can have, e.g., Large device
 * tiles + Small scene tiles. The screen rebuilds the grid geometry on
 * every entry from the current value, so a Settings change takes effect
 * on next visit. */

#pragma once

#include "lvgl.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    TILE_SCOPE_DEVICES = 0,
    TILE_SCOPE_SCENES  = 1,
} tile_scope_t;

typedef enum {
    TILE_SIZE_SMALL  = 0,
    TILE_SIZE_MEDIUM = 1,    /* default for both scopes */
    TILE_SIZE_LARGE  = 2,
} tile_size_t;

typedef struct {
    int32_t            tile_w;
    int32_t            tile_h;
    int32_t            cols;
    int32_t            rows;
    int32_t            col_gap;
    int32_t            row_gap;
    int32_t            tiles_per_page;     /* cols * rows */
    const lv_font_t   *icon_font;
    const lv_font_t   *name_font;
} tile_geom_t;

/** @brief One-time init: load saved values for both scopes from NVS. */
void tile_size_init(void);

/** @brief Current preset for the given scope. */
tile_size_t tile_size_get(tile_scope_t scope);

/** @brief Persist + update for the given scope. */
void tile_size_set(tile_scope_t scope, tile_size_t v);

/** @brief Resolve a (scope, preset) into geometry numbers + fonts. */
void tile_size_geom(tile_scope_t scope, tile_size_t v, tile_geom_t *out);

#ifdef __cplusplus
}
#endif
