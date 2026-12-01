#pragma once

#include "lvgl.h"
#include <stdbool.h>

#define UI_COLOR_BG_TOP      lv_color_hex(0x0B0E14)
#define UI_COLOR_BG_BOT      lv_color_hex(0x141926)
#define UI_COLOR_SURFACE     lv_color_hex(0x1A2030)
#define UI_COLOR_SURFACE_HI  lv_color_hex(0x232B3D)
#define UI_COLOR_BORDER      lv_color_hex(0x2A3247)
#define UI_COLOR_BORDER_DIM  lv_color_hex(0x1F2536)
#define UI_COLOR_ACCENT      lv_color_hex(0x6FA8FF)
#define UI_COLOR_ACCENT_DIM  lv_color_hex(0x1F3258)
#define UI_COLOR_TEXT        lv_color_hex(0xEDF1F7)
#define UI_COLOR_TEXT_DIM    lv_color_hex(0x8995A8)
#define UI_COLOR_TEXT_FAINT  lv_color_hex(0x59607A)
#define UI_COLOR_ON          lv_color_hex(0x6BE39B)
#define UI_COLOR_OFF         lv_color_hex(0x515A6F)
/* Home and Settings. Lavender stays clear of Devices sky blue, Schedules
 * green, Scenes amber, and Control pink. */
#define UI_COLOR_HOME        lv_color_hex(0xC4B5FD)
#define UI_COLOR_HOME_FILL   lv_color_hex(0x2E2648)
#define UI_COLOR_HOME_BORDER lv_color_hex(0x7C6AAB)
#define UI_COLOR_HOME_DIM    lv_color_hex(0x3D3360)

void ui_theme_apply_root(lv_obj_t *root);
void ui_theme_style_card(lv_obj_t *card, lv_color_t accent);
void ui_theme_style_tile(lv_obj_t *tile, lv_color_t accent, bool active);

// New "Material 3 dashboard" tile: strong vertical gradient from the accent
// color (top) to deep blue-black (bottom). White text/icon on top reads
// crisply. Use this for the Home-screen cards (animated press feedback).
void ui_theme_style_color_tile(lv_obj_t *tile, lv_color_t accent);
// Muted "off" version for inactive devices on the Home screen.
void ui_theme_style_muted_tile(lv_obj_t *tile, lv_color_t accent);

// Flat (no press animation, no pulse) variants — the device-tile colour
// flip on toggle is enough visual feedback, no extra animation needed.
void ui_theme_style_color_tile_static(lv_obj_t *tile, lv_color_t accent);
void ui_theme_style_muted_tile_static(lv_obj_t *tile, lv_color_t accent);

// Scene tile: solid accent, no press animation, but a 500 ms white glow
// border that fires on click and then disappears.
void ui_theme_style_scene_tile(lv_obj_t *tile, lv_color_t accent);

void ui_theme_style_title(lv_obj_t *label);
void ui_theme_style_subtitle(lv_obj_t *label);
void ui_theme_style_back_btn(lv_obj_t *btn);

// Convenience: build a styled back button with a Material Symbols arrow
// + Montserrat "Back" text and the given click callback. Replaces the
// older "single-label-with-mixed-glyphs" pattern that triggered missing
// glyph warnings (ICON_BACK is U+E5C4, not in Montserrat).
lv_obj_t *ui_theme_make_back_btn(lv_obj_t *parent, lv_event_cb_t cb);
void ui_theme_add_accent_strip(lv_obj_t *parent, lv_color_t accent);

// Gradient sliders for colour/brightness-style controls. Sets the slider
// track to a kind-specific multi-stop gradient, hides the indicator (so
// the knob position is the only "value" cue, which suits hue/CCT where
// "filled" makes no semantic sense), and styles the knob as a white disc
// with a thin dark outline to read against the colourful track.
typedef enum {
    UI_SLIDER_KIND_BRIGHTNESS,
    UI_SLIDER_KIND_HUE,
    UI_SLIDER_KIND_SATURATION,
    UI_SLIDER_KIND_CCT,
} ui_slider_kind_t;
void ui_theme_style_gradient_slider(lv_obj_t *slider, ui_slider_kind_t kind);

/* Rounded swatch of a light's hue (0–360) and saturation (0–100).
 * Value stays full so the colour stays readable next to a brightness percent. */
lv_obj_t *ui_color_chip(lv_obj_t *parent, int hue, int sat);
