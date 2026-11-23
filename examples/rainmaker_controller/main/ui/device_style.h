/*
 * SPDX-FileCopyrightText: 2026 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Apache-2.0
 */

/* Per-device icon + colour override.
 *
 * The Devices screen renders each tile with an icon + accent picked by
 * style_for_type() (heuristic on esp.device.lightbulb / fan / etc.).
 * When a device has been customised through the device-detail picker,
 * the override here wins. Auto values fall back to the heuristic.
 *
 * Storage shape mirrors scene_style.c — single NVS blob with a small
 * fixed-size table of (node_id, device_name, icon_idx, color_idx) entries. */

#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define DEVICE_STYLE_AUTO            0xFFu
#define DEVICE_ICON_PRESET_COUNT     17   /* lights + HVAC + lamps + outlet + lock + bolt */
#define DEVICE_COLOR_PRESET_COUNT    10

/* Pickable device-icon presets, in display order. Mirrors and extends
 * what style_for_type() in screen_devices.c recognises. */
extern const char * const device_icon_presets[DEVICE_ICON_PRESET_COUNT];

/* Friendly label for each preset, used as accessible button text and as
 * a fallback when the icon font is disabled. */
extern const char * const device_icon_labels[DEVICE_ICON_PRESET_COUNT];

/* Same colour palette as scene_style. */
extern const uint32_t     device_color_presets[DEVICE_COLOR_PRESET_COUNT];

typedef struct {
    uint8_t icon_idx;    /* 0..DEVICE_ICON_PRESET_COUNT-1, or DEVICE_STYLE_AUTO */
    uint8_t color_idx;   /* 0..DEVICE_COLOR_PRESET_COUNT-1, or DEVICE_STYLE_AUTO */
} device_style_t;

#define DEVICE_STYLE_AUTO_BOTH ((device_style_t){ DEVICE_STYLE_AUTO, DEVICE_STYLE_AUTO })

void           device_style_init(void);
device_style_t device_style_get(const char *node_id, const char *device_name);
void           device_style_set(const char *node_id, const char *device_name,
                                device_style_t st);

/** @brief Heuristic mapping from a device type (e.g. "esp.device.fan") to
 *         (icon glyph, accent colour). Falls back to a generic grid glyph
 *         + blue for unrecognised types. Always writes to *icon_out and
 *         *color_out. */
void device_style_heuristic(const char *device_type,
                            const char **icon_out, uint32_t *color_out);

/** @brief Combined heuristic + override resolution. Looks up the override
 *         for (node_id, device_name) and applies it on top of the
 *         heuristic derived from device_type. AUTO axes fall through to
 *         the heuristic. Always writes to *icon_out and *color_out. */
void device_style_resolve(const char *node_id, const char *device_name,
                          const char *device_type,
                          const char **icon_out, uint32_t *color_out);

#ifdef __cplusplus
}
#endif
