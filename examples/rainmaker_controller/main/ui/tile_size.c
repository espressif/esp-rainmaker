/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include "tile_size.h"
#include "icons.h"

#include "esp_log.h"
#include "nvs.h"

static const char *TAG           = "ui_tile_size";
static const char *NVS_NAMESPACE = "ui";
static const char *NVS_KEY_DEV   = "tile_dev";
static const char *NVS_KEY_SCN   = "tile_scn";

static tile_size_t s_devices = TILE_SIZE_MEDIUM;
static tile_size_t s_scenes  = TILE_SIZE_MEDIUM;

static const char *nvs_key_for(tile_scope_t scope)
{
    return scope == TILE_SCOPE_SCENES ? NVS_KEY_SCN : NVS_KEY_DEV;
}

static tile_size_t *slot_for(tile_scope_t scope)
{
    return scope == TILE_SCOPE_SCENES ? &s_scenes : &s_devices;
}

void tile_size_init(void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        uint8_t v = 0;
        if (nvs_get_u8(h, NVS_KEY_DEV, &v) == ESP_OK && v <= TILE_SIZE_LARGE) {
            s_devices = (tile_size_t)v;
        }
        if (nvs_get_u8(h, NVS_KEY_SCN, &v) == ESP_OK && v <= TILE_SIZE_LARGE) {
            s_scenes = (tile_size_t)v;
        }
        nvs_close(h);
    }
    ESP_LOGI(TAG, "init: devices=%d scenes=%d", (int)s_devices, (int)s_scenes);
}

tile_size_t tile_size_get(tile_scope_t scope)
{
    return *slot_for(scope);
}

void tile_size_set(tile_scope_t scope, tile_size_t v)
{
    if (v > TILE_SIZE_LARGE) return;
    tile_size_t *slot = slot_for(scope);
    if (v == *slot) return;
    *slot = v;

    nvs_handle_t h;
    if (nvs_open(NVS_NAMESPACE, NVS_READWRITE, &h) == ESP_OK) {
        nvs_set_u8(h, nvs_key_for(scope), (uint8_t)v);
        nvs_commit(h);
        nvs_close(h);
    }
    ESP_LOGI(TAG, "set: scope=%d -> %d", (int)scope, (int)v);
}

/* ---- Geometry tables --------------------------------------------------- */

/* Devices: 16:10ish landscape tiles. Large fills both rows snugly; Small
 * goes 6×3 = 18 per page for "wall of devices" households. */
static void devices_geom(tile_size_t v, tile_geom_t *out)
{
    switch (v) {
    case TILE_SIZE_SMALL:
        out->tile_w     = 192;
        out->tile_h     = 128;
        out->cols       = 6;
        out->rows       = 3;
        out->col_gap    = 12;
        out->row_gap    = 12;
        out->icon_font  = UI_ICON_FONT_M;
        out->name_font  = &lv_font_montserrat_20;
        break;
    case TILE_SIZE_LARGE:
        out->tile_w     = 384;
        out->tile_h     = 220;
        out->cols       = 3;
        out->rows       = 2;
        out->col_gap    = 16;
        out->row_gap    = 16;
        out->icon_font  = UI_ICON_FONT_L;
        out->name_font  = &lv_font_montserrat_32;
        break;
    case TILE_SIZE_MEDIUM:
    default:
        out->tile_w     = 280;
        out->tile_h     = 180;
        out->cols       = 4;
        out->rows       = 2;
        out->col_gap    = 16;
        out->row_gap    = 16;
        out->icon_font  = UI_ICON_FONT_L;
        out->name_font  = &lv_font_montserrat_24;
        break;
    }
}

/* Scenes: square tiles, mostly icon-driven so smaller sizes still read
 * well. Two rows everywhere; tiles_per_page sized so most homes' scene
 * counts fit on a single page. */
static void scenes_geom(tile_size_t v, tile_geom_t *out)
{
    switch (v) {
    case TILE_SIZE_SMALL:
        out->tile_w     = 144;
        out->tile_h     = 144;
        out->cols       = 7;
        out->rows       = 2;
        out->col_gap    = 14;
        out->row_gap    = 14;
        out->icon_font  = UI_ICON_FONT_M;
        out->name_font  = &lv_font_montserrat_16;
        break;
    case TILE_SIZE_LARGE:
        /* 720-px panel, theme root pad_all=32 (top+bottom) + 170 px grid
         * y-offset → grid has 486 px of content-area height. Two rows +
         * row_gap must fit in that: 2*tile_h + row_gap <= 486. 232 + 14
         * gives 478 with a few pixels of slack. */
        out->tile_w     = 232;
        out->tile_h     = 232;
        out->cols       = 4;
        out->rows       = 2;
        out->col_gap    = 18;
        out->row_gap    = 14;
        out->icon_font  = UI_ICON_FONT_L;
        out->name_font  = &lv_font_montserrat_32;
        break;
    case TILE_SIZE_MEDIUM:
    default:
        /* 184 (not 220) keeps the Small/Medium/Large progression roughly
         * geometric (144 → 184 → 232, ~1.27× per step). At 220, Medium
         * was within 5% of Large and the step felt invisible.
         *
         * cols=6 (not 5) reflects what LV_FLEX_FLOW_ROW_WRAP actually
         * packs into the 1216 px content width: 6 × 184 + 5 × 18 = 1194,
         * fits with 22 px slack. Setting cols=5 here caused
         * tiles_per_page to under-count (10 instead of 12), so the page
         * slicer left 2 visual slots empty on every page. */
        out->tile_w     = 184;
        out->tile_h     = 184;
        out->cols       = 6;
        out->rows       = 2;
        out->col_gap    = 18;
        out->row_gap    = 18;
        out->icon_font  = UI_ICON_FONT_L;
        out->name_font  = &lv_font_montserrat_24;
        break;
    }
}

void tile_size_geom(tile_scope_t scope, tile_size_t v, tile_geom_t *out)
{
    if (!out) return;
    if (scope == TILE_SCOPE_SCENES) scenes_geom(v, out);
    else                            devices_geom(v, out);
    out->tiles_per_page = out->cols * out->rows;
}
